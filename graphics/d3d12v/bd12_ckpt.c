#define _GNU_SOURCE
#include "bd12.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

/* BEER_VK_CHECKPOINTS=1 (VK_NV_device_diagnostic_checkpoints): every recorded draw, copy, clear and dispatch drops a
 * numbered checkpoint into its command buffer. After a GPU fault or hang the driver reports the last checkpoint each
 * pipeline stage reached; bd12_ckpt_dump matches those numbers against a ring of what each one was. */

#define RING 16384u

typedef struct { uint64_t seq; uint32_t kind; uint32_t w, h, d; uint64_t a, b; const void *list; uint64_t args, count; } Entry;
static __thread uint64_t t_last_seq;

static Entry g_ring[RING];
static uint64_t g_seq;
static PFN_vkCmdSetCheckpointNV g_set;
typedef void (*GetCheckpointFn)(VkQueue, uint32_t *, VkCheckpointDataNV *);
static GetCheckpointFn g_get;
static BD12Device *g_device;
static int g_state;   /* 0 unknown, 1 enabled, -1 disabled */

static int enabled(BD12Device *device)
{
    if (g_state) return g_state > 0;
    g_state = -1;
    if (!getenv("BEER_VK_CHECKPOINTS")) return 0;
    PFN_vkGetDeviceProcAddr get_device = beer_vulkan_get_device_proc_addr();
    g_set = (PFN_vkCmdSetCheckpointNV)get_device(device->device, "vkCmdSetCheckpointNV");
    g_get = (GetCheckpointFn)get_device(device->device, "vkGetQueueCheckpointDataNV");
    if (!g_set || !g_get) {
        fprintf(stderr, "[BD12] VK_NV_device_diagnostic_checkpoints is not available\n");
        return 0;
    }
    g_device = device;
    g_state = 1;
    fprintf(stderr, "[BD12] GPU checkpoints enabled\n");
    return 1;
}

uint64_t bd12_ckpt_last_seq(void) { return t_last_seq; }

void bd12_ckpt_mark(BD12CmdList *list, uint32_t kind, uint64_t a, uint64_t b, uint32_t w, uint32_t h, uint32_t d)
{
    if (!enabled(list->device)) return;
    const uint64_t seq = __atomic_add_fetch(&g_seq, 1, __ATOMIC_RELAXED);
    g_ring[seq % RING] = (Entry){ seq, kind, w, h, d, a, b, list, 0, 0 };
    t_last_seq = seq;
    g_set(list->command_buffer, (const void *)(uintptr_t)seq);
}

/* Indirect draws: the GPU addresses of the argument and count buffers, attached to the mark just recorded. */
void bd12_ckpt_args(uint64_t args_va, uint64_t count_va)
{
    if (g_state <= 0 || !t_last_seq) return;
    Entry *e = &g_ring[t_last_seq % RING];
    if (e->seq != t_last_seq) return;
    e->args = args_va;
    e->count = count_va;
}

static void print_entry(const Entry *e)
{
    fprintf(stderr, "kind=%u a=%llx b=%llx dims=%ux%ux%u list=%p", e->kind, (unsigned long long)e->a,
            (unsigned long long)e->b, e->w, e->h, e->d, e->list);
    if (e->args) fprintf(stderr, " args=%llx count=%llx", (unsigned long long)e->args, (unsigned long long)e->count);
}

void bd12_ind_args_dump(void);   /* bd12_bind.c, BEER_BD12_IND_ARGS */
void bd12_snap_tcbv_dump(void);   /* bd12_bind.c, BEER_BD12_SNAP_TCBV */
void bd12_spv_loopcount_dump(void);   /* below, BEER_SPV_LOOPCOUNT */
void bd12_tlas_snapshot_dump(void);   /* bd12_raytracing.c */
void bd12_ckpt_dump(void)
{
    bd12_ind_args_dump();
    bd12_snap_tcbv_dump();
    bd12_spv_loopcount_dump();
    bd12_tlas_snapshot_dump();
    if (g_state <= 0 || !g_device) return;
    static int busy;
    if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) return;
    VkCheckpointDataNV data[16];
    uint32_t count = 16;
    /* Multi-queue (BEER_BD12_MULTI_QUEUE): the other queues' last checkpoints, one line each. */
    for (uint32_t q = 1; q < beer_vulkan_queue_count(); ++q) {
        count = 16;
        for (uint32_t i = 0; i < 16; ++i) data[i] = (VkCheckpointDataNV){ .sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV };
        g_get(beer_vulkan_queue_at(q), &count, data);
        for (uint32_t i = 0; i < count && i < 16; ++i) {
            const uint64_t seq = (uint64_t)(uintptr_t)data[i].pCheckpointMarker;
            const Entry *e = &g_ring[seq % RING];
            fprintf(stderr, "[CKPT] queue %u stage=0x%x seq=%llu %s", q, (unsigned)data[i].stage, (unsigned long long)seq,
                    e->seq == seq ? "" : "(overwritten) ");
            if (e->seq == seq) print_entry(e);
            fprintf(stderr, "\n");
        }
    }
    count = 16;
    for (uint32_t i = 0; i < 16; ++i) data[i] = (VkCheckpointDataNV){ .sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV };
    g_get(g_device->queue, &count, data);
    fprintf(stderr, "[CKPT] %u checkpoint record(s); last recorded sequence %llu\n", count, (unsigned long long)g_seq);
    for (uint32_t i = 0; i < count && i < 16; ++i) {
        const uint64_t seq = (uint64_t)(uintptr_t)data[i].pCheckpointMarker;
        const Entry *e = &g_ring[seq % RING];
        fprintf(stderr, "[CKPT]   stage=0x%x seq=%llu %s", (unsigned)data[i].stage, (unsigned long long)seq,
                e->seq == seq ? "" : "(overwritten) ");
        if (e->seq == seq) print_entry(e);
        fprintf(stderr, "\n");
    }
    /* Everything the reported command lists recorded between the oldest and newest reported marks: the operation
     * that hung is among these (sequence numbers are global, so other lists' marks in the range are skipped). */
    uint64_t lo = UINT64_MAX, hi = 0;
    const void *lists[16]; uint32_t nl = 0;
    for (uint32_t i = 0; i < count && i < 16; ++i) {
        const uint64_t seq = (uint64_t)(uintptr_t)data[i].pCheckpointMarker;
        const Entry *e = &g_ring[seq % RING];
        if (seq < lo) lo = seq;
        if (seq > hi) hi = seq;
        if (e->seq == seq) lists[nl++] = e->list;
    }
    if (hi >= lo && hi - lo < RING) {
        uint32_t printed = 0;
        for (uint64_t seq = lo; seq <= hi + 8 && printed < 400; ++seq) {
            const Entry *e = &g_ring[seq % RING];
            if (e->seq != seq) continue;
            int mine = 0;
            for (uint32_t i = 0; i < nl; ++i) mine |= e->list == lists[i];
            if (!mine) continue;
            fprintf(stderr, "[CKPT]     seq=%llu ", (unsigned long long)seq);
            print_entry(e);
            fprintf(stderr, "\n");
            ++printed;
        }
    }
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}

/* Memory-corruption canary: the device limits never change after creation. A mismatch names the step after which
 * something overwrote the device structure. */
static uint64_t g_canary[2];
static BD12Device *g_canary_device;
static int g_canary_reported;

void bd12_canary_arm(BD12Device *device)
{
    g_canary_device = device;
    g_canary[0] = device->min_uniform_texel_alignment;
    g_canary[1] = device->min_storage_texel_alignment;
}

void bd12_canary_check(const char *where)
{
    BD12Device *device = g_canary_device;
    if (!device || g_canary_reported) return;
    if (device->min_uniform_texel_alignment == g_canary[0] && device->min_storage_texel_alignment == g_canary[1]) return;
    g_canary_reported = 1;
    fprintf(stderr, "[CANARY] device structure was overwritten; first noticed at: %s (uniform %llu->%llu storage %llu->%llu)\n",
            where, (unsigned long long)g_canary[0], (unsigned long long)device->min_uniform_texel_alignment,
            (unsigned long long)g_canary[1], (unsigned long long)device->min_storage_texel_alignment);
}

/* Diagnostic BEER_SPV_LOOPCOUNT=<hash>[,<hash>...] (up to 4 compute shaders): their SPIR-V is patched before the
 * pipeline is created. Every loop header (the block holding OpLoopMerge) atomically increments its own counter, and
 * main's entry block increments counter 63 (invocations). The counters live in an upload-heap buffer the shader
 * reaches through its GPU address (an OpBitcast of a uvec2 constant to a PhysicalStorageBuffer pointer, the pattern
 * dxil-spirv already uses). bd12_spv_loopcount_dump (hang dump) prints them twice, 0.5 s apart: the loop still
 * running in a hung dispatch is the one whose count rises. Loops are numbered in SPIR-V order (= spirv-cross order). */
#define LC_SHADERS 4u
#define LC_SLOTS 64u
static BD12Buffer *g_lc;
static uint64_t g_lc_hash[LC_SHADERS];
static uint32_t g_lc_watch[LC_SHADERS][2];
static uint32_t g_lc_loops[LC_SHADERS], g_lc_arrays[LC_SHADERS], g_lc_var_id[LC_SHADERS][16];
static pthread_mutex_t g_lc_lock = PTHREAD_MUTEX_INITIALIZER;

static int lc_listed(uint64_t hash)
{
    static const char *v = (const char *)1;
    if (v == (const char *)1) v = getenv("BEER_SPV_LOOPCOUNT");
    for (const char *p = v; p && *p;) {
        char *end;
        const uint64_t h = strtoull(p, &end, 16);
        if (end == p) break;
        if (h == hash) return 1;
        p = *end == ',' ? end + 1 : NULL;
    }
    return 0;
}

typedef struct { uint32_t *w; size_t n, cap; } Spv;
static int spv_put(Spv *s, const uint32_t *words, size_t count)
{
    if (s->n + count > s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 4096;
        while (cap < s->n + count) cap *= 2;
        uint32_t *w = realloc(s->w, cap * 4);
        if (!w) return 0;
        s->w = w; s->cap = cap;
    }
    memcpy(s->w + s->n, words, count * 4);
    s->n += count;
    return 1;
}
#define SPV(...) do { const uint32_t ins_[] = { __VA_ARGS__ }; ok &= spv_put(&out, ins_, sizeof(ins_) / 4); } while (0)
#define OPW(op, wc) (((uint32_t)(wc) << 16) | (uint32_t)(op))

/* Returns a malloc'd patched module (and its size) or NULL to use the original. */
uint32_t *bd12_spv_loopcount(BD12Device *device, uint64_t hash, const uint32_t *in, size_t bytes, size_t *out_bytes)
{
    if (!hash || !lc_listed(hash) || bytes < 20 || in[0] != 0x07230203u) return NULL;
    const size_t n = bytes / 4;
    uint32_t uint_id = 0, v2_id = 0, entry_id = 0, memory_model = 0, addressing = 0, loops = 0, bool_id = 0;
    /* BEER_SPV_WATCH=<id>[,<id>] (spirv-cross _<id>, a uint SSA value or a Function variable of main): at every
     * descriptor-array access in main whose index is >= BEER_SPV_WATCH_MIN (default 1000000), the watched values
     * are recorded (highest and lowest), to see which input produced a bad bindless index. */
    /* BEER_SPV_CLAMP=<n>: every uint descriptor-array index is masked to 20 bits (an NVIDIA bindless handle) and
     * replaced by 0 when still >= n, to test whether an out-of-heap index is what hangs. */
    uint32_t clamp_n = 0;
    {   const char *c = getenv("BEER_SPV_CLAMP"); if (c && *c) clamp_n = (uint32_t)strtoul(c, NULL, 0); }
    uint32_t watch[2] = { 0 }, nwatch = 0, watch_fvar[2] = { 0 }, watch_min = 1000000, watch_array = 0;
    {   const char *w = getenv("BEER_SPV_WATCH"), *m = getenv("BEER_SPV_WATCH_MIN");
        for (const char *q = w; q && *q && nwatch < 2;) {
            char *end; const unsigned long v = strtoul(q, &end, 10);
            if (end == q) break;
            watch[nwatch++] = (uint32_t)v;
            q = *end == ',' ? end + 1 : NULL;
        }
        if (m && *m) watch_min = (uint32_t)strtoul(m, NULL, 0);
        const char *wa = getenv("BEER_SPV_WATCH_ARRAY");   /* only accesses into this descriptor array (_<id>) */
        if (wa && *wa) watch_array = (uint32_t)strtoul(wa, NULL, 10);
    }
    size_t annot_end = 0, types_end = 0, entry_insert = 0;
    int has_psb = 0, in_entry = 0, entry_label = 0;
    /* Descriptor arrays (variables of pointer-to-runtime-array type) and each id's result type, for index recording. */
    uint32_t rta[64], nrta = 0, rta_ptr[64], nrta_ptr = 0, rta_var[16], nrta_var = 0;
    uint32_t *id_type = calloc(in[3] + 1, sizeof(uint32_t));
    uint8_t *is_type = calloc(in[3] + 1, 1);
    if (!id_type || !is_type) { free(id_type); free(is_type); return NULL; }
    for (size_t i = 5; i < n;) {
        const uint32_t op = in[i] & 0xffffu, wc = in[i] >> 16;
        if (!wc || i + wc > n) return NULL;
        switch (op) {
        case 17: if (in[i + 1] == 5347) has_psb = 1; break;                       /* OpCapability PSB addresses */
        case 14: addressing = in[i + 1]; memory_model = in[i + 2]; break;         /* OpMemoryModel */
        case 15: if (!entry_id) entry_id = in[i + 2]; break;                      /* OpEntryPoint */
        case 71: case 72: case 73: case 74: case 75: case 332: case 5632: case 5633: annot_end = i + wc; break;
        case 20: if (!bool_id) bool_id = in[i + 1]; break;
        case 21: if (in[i + 2] == 32 && in[i + 3] == 0 && !uint_id) uint_id = in[i + 1]; break;
        case 23: if (in[i + 2] == uint_id && uint_id && in[i + 3] == 2 && !v2_id) v2_id = in[i + 1]; break;
        case 54: if (!types_end) types_end = i; in_entry = in[i + 2] == entry_id; entry_label = 0; break;
        case 248: if (in_entry && !entry_label) { entry_label = 1; entry_insert = i + wc; } break;
        case 59: case 8: case 317: if (in_entry && entry_label == 1 && entry_insert == i) entry_insert = i + wc; break;
        case 246: ++loops; break;
        case 29: if (nrta < 64) rta[nrta++] = in[i + 1]; break;                   /* OpTypeRuntimeArray */
        case 32: for (uint32_t k = 0; k < nrta; ++k)                               /* OpTypePointer to one */
                     if (in[i + 3] == rta[k] && nrta_ptr < 64) { rta_ptr[nrta_ptr++] = in[i + 1]; break; }
                 break;
        default: if (in_entry && entry_label == 1 && entry_insert && i >= entry_insert) entry_label = 2; break;
        }
        if (op >= 19 && op <= 39 && wc >= 2 && in[i + 1] <= in[3]) is_type[in[i + 1]] = 1;   /* OpType* */
        if (op == 59 && wc >= 4) {                                                 /* OpVariable */
            for (uint32_t k = 0; k < nrta_ptr; ++k)
                if (in[i + 1] == rta_ptr[k] && nrta_var < 16) { rta_var[nrta_var++] = in[i + 2]; break; }
            for (uint32_t k = 0; k < nwatch; ++k) if (in[i + 2] == watch[k] && in[i + 3] == 7) watch_fvar[k] = 1;
        }
        if (op == 245 && wc >= 3) {                                                /* OpPhi: cannot shadow */
            for (uint32_t k = 0; k < nwatch; ++k) if (in[i + 2] == watch[k]) watch_fvar[k] = 2;
        }
        if (wc >= 3 && in[i + 1] <= in[3] && is_type[in[i + 1]] && in[i + 2] <= in[3] && !(op >= 19 && op <= 39))
            id_type[in[i + 2]] = in[i + 1];
        i += wc;
    }
    if (!has_psb || addressing != 5348 || !uint_id || !types_end || !annot_end || !entry_insert || loops >= 40) {
        fprintf(stderr, "[SPVLC] %016llx: cannot patch (psb %d addressing %u uint %u loops %u)\n",
                (unsigned long long)hash, has_psb, addressing, uint_id, loops);
        return NULL;
    }
    pthread_mutex_lock(&g_lc_lock);
    if (!g_lc) {
        g_lc = bd12_buffer_create_committed(device, BD12_HEAP_UPLOAD, LC_SHADERS * LC_SLOTS * 4);
        if (g_lc && g_lc->cpu) memset(g_lc->cpu, 0, LC_SHADERS * LC_SLOTS * 4);
    }
    uint32_t slot = LC_SHADERS;
    for (uint32_t k = 0; k < LC_SHADERS; ++k)
        if (g_lc_hash[k] == hash || !g_lc_hash[k]) { slot = k; g_lc_hash[k] = hash; g_lc_loops[k] = loops; break; }
    pthread_mutex_unlock(&g_lc_lock);
    if (!g_lc || !g_lc->cpu || slot == LC_SHADERS) return NULL;
    const uint64_t addr = g_lc->va + (uint64_t)slot * LC_SLOTS * 4;

    uint32_t bound = in[3];
    const uint32_t v2 = v2_id ? v2_id : bound++;
    const uint32_t c_lo = bound++, c_hi = bound++, c_addr = bound++, c_len = bound++, arr = bound++, st = bound++,
                   p_st = bound++, p_u = bound++, c0 = bound++, c1 = bound++, c_entry = bound++, c_exit = bound++;
    int out_entry = 0;   /* second pass: inside main */
    uint32_t c_var[16];
    for (uint32_t k = 0; k < nrta_var; ++k) c_var[k] = bound++;
    uint32_t c_idx[LC_SLOTS];
    for (uint32_t k = 0; k < loops; ++k) c_idx[k] = bound++;
    if (!bool_id) nwatch = 0;
    for (uint32_t k = 0; k < nwatch; ++k)
        if (watch_fvar[k] == 2) { fprintf(stderr, "[SPVLC] watch _%u is a phi: not supported\n", watch[k]); nwatch = 0; }
    /* A watched SSA value is copied into a Function variable (initialised to 0xffffffff) right after its definition,
     * so it can be read at accesses it does not dominate. */
    const uint32_t p_fu = bound++, c_none = bound++;
    uint32_t shadow[2] = { 0 };
    for (uint32_t k = 0; k < nwatch; ++k) if (!watch_fvar[k]) shadow[k] = bound++;
    if (!bool_id) clamp_n = 0;
    const uint32_t c_mask = bound++, c_clamp = bound++;
    Spv deco = { 0 };
    size_t deco_at = 0;
    const uint32_t c_thr = bound++, c_ws[6] = { bound, bound + 1, bound + 2, bound + 3, bound + 4, bound + 5 };
    bound += 6;
    Spv out = { 0 };
    int ok = 1;
    uint32_t loop_no = 0;
    ok &= spv_put(&out, in, 5);
    if (memory_model == 3) SPV(OPW(17, 2), 5346);   /* Vulkan memory model: Device scope needs its capability */
    for (size_t i = 5; i < n && ok;) {
        const uint32_t op = in[i] & 0xffffu, wc = in[i] >> 16;
        if (i == types_end) {
            if (!v2_id) SPV(OPW(23, 4), v2, uint_id, 2);
            SPV(OPW(43, 4), uint_id, c_lo, (uint32_t)addr);
            SPV(OPW(43, 4), uint_id, c_hi, (uint32_t)(addr >> 32));
            SPV(OPW(44, 5), v2, c_addr, c_lo, c_hi);
            SPV(OPW(43, 4), uint_id, c_len, LC_SLOTS);
            SPV(OPW(28, 4), arr, uint_id, c_len);
            SPV(OPW(30, 3), st, arr);
            SPV(OPW(32, 4), p_st, 5349, st);
            SPV(OPW(32, 4), p_u, 5349, uint_id);
            SPV(OPW(43, 4), uint_id, c0, 0);
            SPV(OPW(43, 4), uint_id, c1, 1);
            SPV(OPW(43, 4), uint_id, c_entry, LC_SLOTS - 1);
            SPV(OPW(43, 4), uint_id, c_exit, LC_SLOTS - 2);
            for (uint32_t k = 0; k < nrta_var; ++k) SPV(OPW(43, 4), uint_id, c_var[k], 40 + k);
            for (uint32_t k = 0; k < loops; ++k) SPV(OPW(43, 4), uint_id, c_idx[k], k);
            SPV(OPW(43, 4), uint_id, c_thr, watch_min);
            SPV(OPW(43, 4), uint_id, c_mask, 0xfffffu);
            SPV(OPW(43, 4), uint_id, c_clamp, clamp_n);
            SPV(OPW(32, 4), p_fu, 7, uint_id);
            SPV(OPW(43, 4), uint_id, c_none, 0xffffffffu);
            for (uint32_t k = 0; k < 6; ++k) SPV(OPW(43, 4), uint_id, c_ws[k], 56 + k);
        }
        if (op == 54) out_entry = in[i + 2] == entry_id;
        if (i == entry_insert) {
            for (uint32_t k = 0; k < nwatch; ++k) if (shadow[k]) SPV(OPW(59, 4), p_fu, shadow[k], 7);
            for (uint32_t k = 0; k < nwatch; ++k) if (shadow[k]) SPV(OPW(62, 3), shadow[k], c_none);
        }
        if (op == 246 || i == entry_insert || (out_entry && op == 253)) {   /* loop header / main entry / main return */
            const uint32_t idx = op == 246 ? c_idx[loop_no] : op == 253 ? c_exit : c_entry;
            const uint32_t p = bound++, e = bound++, r = bound++;
            SPV(OPW(124, 4), p_st, p, c_addr);
            SPV(OPW(65, 6), p_u, e, p, c0, idx);
            SPV(OPW(234, 7), uint_id, r, e, c1, c0, c1);   /* scope Device (1), semantics relaxed (0), +1 */
            if (op == 246) ++loop_no;
        }
        if ((op == 65 || op == 66) && wc >= 5 && out_entry >= 0) {   /* OpAccessChain into a descriptor array */
            for (uint32_t k = 0; k < nrta_var; ++k) {
                if (in[i + 3] != rta_var[k] || in[i + 4] > in[3] || id_type[in[i + 4]] != uint_id) continue;
                const uint32_t p = bound++, e = bound++, r = bound++;
                SPV(OPW(124, 4), p_st, p, c_addr);
                SPV(OPW(65, 6), p_u, e, p, c0, c_var[k]);
                SPV(OPW(239, 7), uint_id, r, e, c1, c0, in[i + 4]);   /* OpAtomicUMax */
                if (nwatch && out_entry == 1 && (!watch_array || rta_var[k] == watch_array)) {
                    /* slots 56+2w / 57+2w: highest / ~lowest watched value at a bad access, 60: bad accesses,
                     * 61: highest first watched value at a good access */
                    const uint32_t bad = bound++, inv = bound++;
                    SPV(OPW(174, 5), bool_id, bad, in[i + 4], c_thr);        /* OpUGreaterThanEqual */
                    SPV(OPW(168, 4), bool_id, inv, bad);                     /* OpLogicalNot */
                    for (uint32_t w = 0; w < nwatch; ++w) {
                        uint32_t v = watch[w];
                        if (watch_fvar[w] || shadow[w]) {
                            v = bound++; SPV(OPW(61, 4), uint_id, v, shadow[w] ? shadow[w] : watch[w]);
                        }
                        const uint32_t nv = bound++, s1 = bound++, s2 = bound++;
                        SPV(OPW(200, 4), uint_id, nv, v);                    /* OpNot */
                        SPV(OPW(169, 6), uint_id, s1, bad, v, c0);           /* OpSelect */
                        SPV(OPW(169, 6), uint_id, s2, bad, nv, c0);
                        const uint32_t sl[2] = { c_ws[2 * w], c_ws[2 * w + 1] }, val[2] = { s1, s2 };
                        for (int q = 0; q < 2; ++q) {
                            const uint32_t pp = bound++, ee = bound++, rr = bound++;
                            SPV(OPW(124, 4), p_st, pp, c_addr);
                            SPV(OPW(65, 6), p_u, ee, pp, c0, sl[q]);
                            SPV(OPW(239, 7), uint_id, rr, ee, c1, c0, val[q]);
                        }
                        if (w == 0) {
                            const uint32_t s3 = bound++, pp = bound++, ee = bound++, rr = bound++;
                            SPV(OPW(169, 6), uint_id, s3, inv, v, c0);
                            SPV(OPW(124, 4), p_st, pp, c_addr);
                            SPV(OPW(65, 6), p_u, ee, pp, c0, c_ws[5]);
                            SPV(OPW(239, 7), uint_id, rr, ee, c1, c0, s3);
                        }
                    }
                    const uint32_t one = bound++, pp = bound++, ee = bound++, rr = bound++;
                    SPV(OPW(169, 6), uint_id, one, bad, c1, c0);
                    SPV(OPW(124, 4), p_st, pp, c_addr);
                    SPV(OPW(65, 6), p_u, ee, pp, c0, c_ws[4]);
                    SPV(OPW(234, 7), uint_id, rr, ee, c1, c0, one);
                }
                break;
            }
        }
        int replaced = 0;
        if (clamp_n && (op == 65 || op == 66) && wc >= 5 && in[i + 4] <= in[3] && id_type[in[i + 4]] == uint_id) {
            for (uint32_t k = 0; k < nrta_var; ++k) {
                if (in[i + 3] != rta_var[k]) continue;
                const uint32_t a = bound++, lt = bound++, sel = bound++;
                SPV(OPW(199, 5), uint_id, a, in[i + 4], c_mask);        /* OpBitwiseAnd */
                SPV(OPW(176, 5), bool_id, lt, a, c_clamp);              /* OpULessThan */
                SPV(OPW(169, 6), uint_id, sel, lt, a, c0);              /* OpSelect */
                const uint32_t nu[] = { OPW(71, 3), sel, 5300 };        /* NonUniform: the original may be */
                ok &= spv_put(&deco, nu, 3);
                ok &= spv_put(&out, in + i, 4);
                SPV(sel);
                if (wc > 5) ok &= spv_put(&out, in + i + 5, wc - 5);
                replaced = 1;
                break;
            }
        }
        if (!replaced) ok &= spv_put(&out, in + i, wc);
        if (out_entry == 1 && wc >= 3 && op != 54)
            for (uint32_t k = 0; k < nwatch; ++k)
                if (shadow[k] && in[i + 2] == watch[k]) SPV(OPW(62, 3), shadow[k], watch[k]);
        if (i + wc == annot_end) {
            deco_at = out.n;
            SPV(OPW(71, 3), st, 2);              /* Block */
            SPV(OPW(72, 5), st, 0, 35, 0);       /* member 0 Offset 0 */
            SPV(OPW(71, 4), arr, 6, 4);          /* ArrayStride 4 */
        }
        i += wc;
    }
    free(id_type); free(is_type);
    if (ok && deco.n) {   /* decorations of the clamped indices go with the other annotations */
        ok &= spv_put(&out, deco.w, deco.n);   /* grow */
        if (ok) {
            memmove(out.w + deco_at + deco.n, out.w + deco_at, (out.n - deco.n - deco_at) * 4);
            memcpy(out.w + deco_at, deco.w, deco.n * 4);
        }
    }
    free(deco.w);
    if (!ok) { free(out.w); return NULL; }
    out.w[3] = bound;
    *out_bytes = out.n * 4;
    fprintf(stderr, "[SPVLC] %016llx: %u loops instrumented, %u descriptor arrays index-recorded, counters at %llx (slot %u)\n",
            (unsigned long long)hash, loops, nrta_var, (unsigned long long)addr, slot);
    g_lc_arrays[slot] = nrta_var;
    g_lc_watch[slot][0] = nwatch ? watch[0] : 0; g_lc_watch[slot][1] = nwatch > 1 ? watch[1] : 0;
    for (uint32_t k = 0; k < nrta_var; ++k) g_lc_var_id[slot][k] = rta_var[k];
    return out.w;
}

void bd12_spv_loopcount_dump(void)
{
    if (!g_lc || !g_lc->cpu) return;
    uint32_t before[LC_SHADERS * LC_SLOTS];
    memcpy(before, g_lc->cpu, sizeof(before));
    usleep(500000);
    const volatile uint32_t *now = (const volatile uint32_t *)g_lc->cpu;
    for (uint32_t s = 0; s < LC_SHADERS && g_lc_hash[s]; ++s) {
        fprintf(stderr, "[SPVLC] %016llx: invocations %u (+%u in 0.5 s), returned %u, in flight %d\n",
                (unsigned long long)g_lc_hash[s], now[s * LC_SLOTS + LC_SLOTS - 1],
                now[s * LC_SLOTS + LC_SLOTS - 1] - before[s * LC_SLOTS + LC_SLOTS - 1], now[s * LC_SLOTS + LC_SLOTS - 2],
                (int)(now[s * LC_SLOTS + LC_SLOTS - 1] - now[s * LC_SLOTS + LC_SLOTS - 2]));
        for (uint32_t k = 0; k < g_lc_loops[s]; ++k) {
            const uint32_t a = before[s * LC_SLOTS + k], b = now[s * LC_SLOTS + k];
            fprintf(stderr, "[SPVLC]   loop %2u: %10u%s\n", k, b, b != a ? "  <-- still running" : "");
        }
        for (uint32_t k = 0; k < g_lc_arrays[s]; ++k)
            fprintf(stderr, "[SPVLC]   descriptor array %u (spirv-cross _%u): highest index %u\n", k, g_lc_var_id[s][k],
                    now[s * LC_SLOTS + 40 + k]);
        const volatile uint32_t *c = now + s * LC_SLOTS;
        if (g_lc_watch[s][0])
            fprintf(stderr, "[SPVLC]   bad-index accesses %u; good accesses: highest _%u = %u\n", c[60], g_lc_watch[s][0], c[61]);
        for (uint32_t w = 0; w < 2; ++w)
            if (g_lc_watch[s][w])
                fprintf(stderr, "[SPVLC]   at bad accesses: _%u in [%u (0x%x), %u (0x%x)]\n", g_lc_watch[s][w],
                        c[57 + 2 * w] ? ~c[57 + 2 * w] : 0u, c[57 + 2 * w] ? ~c[57 + 2 * w] : 0u, c[56 + 2 * w],
                        c[56 + 2 * w]);
    }
}
