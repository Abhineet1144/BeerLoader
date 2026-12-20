#define _GNU_SOURCE
#include "bd12.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Root arguments as push constants (BEER_BD12_ROOT_PUSH=1).
 *
 * The per-draw path builds a set-0 descriptor set from the bound root signature for every draw; engines change root
 * descriptor addresses and table handles on nearly every draw, so that set is rebuilt each time and dominates the
 * render thread. Here, as vkd3d-proton does, DXIL shaders are translated for their root signature instead: the push
 * block carries the root arguments themselves (root CBV/SRV/UAV GPU addresses, each table's first heap index, root
 * constants) and tables are read straight from the heap: with descriptor buffers (bd12_heapdb.c) the heaps are
 * sets 0/1 and static samplers set 2 of a device-owned layout; otherwise the bindless heap mirror is set 1 and
 * static samplers stay in a per-draw set 0. A draw then only pushes the arguments that changed. D3D12 limits a root signature to 64 DWORDs, which is
 * the layout below at most (a root descriptor costs two words), plus one word kept zero for direct heap access. */

static pthread_mutex_t g_layout_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t rp_trace_hash(void);

/* Pipelines built with root-signature translation vs. falling back to per-draw descriptors (logged every 200). */
void bd12_root_push_count(int graphics, int used)
{
    static uint64_t counts[2][2];
    const uint64_t total = __atomic_add_fetch(&counts[graphics][used], 1, __ATOMIC_RELAXED) +
                           __atomic_load_n(&counts[graphics][!used], __ATOMIC_RELAXED);
    if (total == 1 || total % 200 == 0)
        fprintf(stderr, "[BD12] root-push %s pipelines: %llu of %llu\n", graphics ? "graphics" : "compute",
                (unsigned long long)__atomic_load_n(&counts[graphics][1], __ATOMIC_RELAXED),
                (unsigned long long)total);
}

int bd12_root_push_enabled(BD12Device *device)
{
    /* -1 unset: root push where the heaps are descriptor buffers (the default); 0 off; 1 forced on, which also
     * allows the heap-mirror variant when descriptor buffers are unavailable or disabled. */
    static int value = -2;
    if (value == -2) {
        const char *on = getenv("BEER_BD12_ROOT_PUSH");
        value = !on ? -1 : *on && strcmp(on, "0") != 0;
    }
    if (!value || !device || !device->modern || !device->modern->descriptor_indexing ||
        !device->modern->buffer_device_address)
        return 0;
    return value > 0 || device->db != NULL;
}

static uint64_t fnv_words(uint64_t h, const uint32_t *words, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        for (int b = 0; b < 4; ++b) { h ^= (words[i] >> (b * 8)) & 0xffu; h *= 1099511628211ull; }
    }
    return h;
}

static void build_layout(BD12RootSignature *rs)
{
    rs->root_layout_state = -1;
    uint32_t range_total = 0;
    for (uint32_t i = 0; i < rs->parameter_count; ++i)
        if (rs->parameters[i].type == BD12_ROOT_TABLE) range_total += rs->parameters[i].range_count;
    BeerD3D12RootLayout *layout = calloc(1, sizeof(*layout));
    BeerD3D12RootRange *ranges = calloc(range_total ? range_total : 1, sizeof(*ranges));
    if (!layout || !ranges || rs->static_count > 64) { free(layout); free(ranges); return; }
    uint32_t descriptors = 0, words = 0, next_range = 0;
    uint64_t h = 1469598103934665603ull;
    /* Descriptor-buffer heaps (bd12_heapdb.c) need the mutable-heap binding model. */
    layout->heap_model = rs->device && rs->device->db ? BEER_HEAP_MODEL_MUTABLE : BEER_HEAP_MODEL_CLASSES;
    layout->accel_in_heap = layout->heap_model == BEER_HEAP_MODEL_MUTABLE && bd12_db_accel_in_heap(rs->device);
    {   /* 2: dxil-spirv shaders may also take a TLAS from ResourceDescriptorHeap[] on this path (opt-in
         * BEER_BD12_RS_HEAP_TLAS=1 until tested across games; part of the hash below) */
        static int heap_tlas = -1;
        if (heap_tlas < 0) { const char *v = getenv("BEER_BD12_RS_HEAP_TLAS"); heap_tlas = v && *v && strcmp(v, "0"); }
        if (layout->accel_in_heap && heap_tlas) layout->accel_in_heap = 2;
    }
    /* Storage-buffer mode: raw/structured heap views are SSBOs with set-3 offsets and counter addresses. */
    /* 3 = the SSBO policy (every raw/structured heap view an SSBO with set-3 offsets), part of the hash. */
    layout->ssbo_heap = layout->heap_model == BEER_HEAP_MODEL_MUTABLE &&
                        bd12_db_ssbo(rs->device, &layout->ssbo_alignment) ?
                        (bd12_db_split_raw(rs->device) ? 4u : 3u) : 0u;   /* 4: SSBOs in their own array, set 4 */
    {
        /* accel_in_heap joins the hash only when set, so layouts without it keep their hash (and the on-disk
         * translations made before it existed). */
        const uint32_t model[5] = { 0x6d6f646cu, layout->heap_model, layout->accel_in_heap, layout->ssbo_heap,
                                    layout->ssbo_alignment };
        h = fnv_words(h, model, layout->ssbo_heap ? 5 : layout->accel_in_heap ? 3 : 2);
    }
    /* Root CBVs as pushed uniform buffers (bd12_heapdb.c); joins the hash only when set. */
    layout->cbv_push_set = layout->heap_model == BEER_HEAP_MODEL_MUTABLE ? bd12_db_cbv_push_set(rs->device) : 0;
    if (layout->cbv_push_set) {
        const uint32_t cbv[2] = { 0x63627670u, layout->cbv_push_set };
        h = fnv_words(h, cbv, 2);
    }
    /* Sampler tables as their own sets (bd12_heapdb.c); joins the hash only when set. */
    layout->sampler_table_set = layout->heap_model == BEER_HEAP_MODEL_MUTABLE ? bd12_db_sampler_table_set(rs->device) : 0;
    if (layout->sampler_table_set) {
        const uint32_t tables[3] = { 0x736d7074u, layout->sampler_table_set, BEER_SAMPLER_TABLE_SLOTS };
        h = fnv_words(h, tables, 3);
    }
    layout->param_count = rs->parameter_count;
    for (uint32_t i = 0; i < rs->parameter_count; ++i) {
        const BD12RootParameter *p = &rs->parameters[i];
        BeerD3D12RootParam *out = &layout->params[i];
        out->type = p->type;
        out->visibility = p->visibility;
        out->shader_register = p->shader_register;
        out->space = p->space;
        out->dword_count = p->dword_count;
        switch (p->type) {
        case BD12_ROOT_TABLE: {
            out->push_index = words++;
            out->ranges = &ranges[next_range];
            out->range_count = p->range_count;
            uint32_t running = 0;
            for (uint32_t r = 0; r < p->range_count; ++r) {
                const BD12DescriptorRange *src = &p->ranges[r];
                BeerD3D12RootRange *dst = &ranges[next_range++];
                const uint32_t offset = src->offset == BD12_RANGE_APPEND ? running : src->offset;
                *dst = (BeerD3D12RootRange){ src->type, src->count, src->base_register, src->space, offset };
                running = src->count == UINT32_MAX ? offset : offset + src->count;
                h = fnv_words(h, (const uint32_t *)dst, sizeof(*dst) / 4);
            }
            break;
        }
        case BD12_ROOT_CONSTANTS: out->push_index = words; words += p->dword_count; break;
        default: out->push_index = descriptors++; break;
        }
        const uint32_t key[7] = { out->type, out->visibility, out->shader_register, out->space, out->dword_count,
                                  out->range_count, out->push_index };
        h = fnv_words(h, key, 7);
    }
    layout->zero_word = words++;
    layout->descriptor_count = descriptors;
    layout->word_count = words;
    layout->static_count = rs->static_count;
    for (uint32_t i = 0; i < rs->static_count; ++i) {
        layout->static_register[i] = rs->statics[i].reg;
        layout->static_space[i] = rs->statics[i].space;
        const uint32_t key[2] = { rs->statics[i].reg, rs->statics[i].space };
        h = fnv_words(h, key, 2);
    }
    layout->hash = h ? h : 1;
    const uint32_t bytes = descriptors * 8 + words * 4;
    const uint32_t limit = rs->device && rs->device->db ? bd12_db_push_size(rs->device) :
                           rs->device && rs->device->max_push_constants ? rs->device->max_push_constants : 128;
    if (bytes > limit || bytes > sizeof(((BD12CmdList *)0)->root_push_last[0])) {
        static int logged;
        if (logged++ < 4)
            fprintf(stderr, "[BD12] root signature needs %u push-constant bytes (limit %u): per-draw descriptors\n",
                    bytes, limit);
        free(layout);
        free(ranges);
        return;
    }
    rs->root_layout = layout;
    rs->root_ranges = ranges;
    rs->root_push_bytes = bytes;
    rs->root_layout_state = 1;
}

const BeerD3D12RootLayout *bd12_root_layout(BD12RootSignature *rs)
{
    if (!rs) return NULL;
    int state = __atomic_load_n(&rs->root_layout_state, __ATOMIC_ACQUIRE);
    if (!state) {
        pthread_mutex_lock(&g_layout_lock);
        if (!rs->root_layout_state) build_layout(rs);
        pthread_mutex_unlock(&g_layout_lock);
        state = __atomic_load_n(&rs->root_layout_state, __ATOMIC_ACQUIRE);
    }
    return state > 0 ? rs->root_layout : NULL;
}

/* The push block for `state`: root descriptor addresses, then the words (tables' first heap index, constants). */
static void build_push(BD12CmdList *list, const BD12BindState *state, uint8_t *out, uint32_t bytes)
{
    BD12RootSignature *rs = state->root_signature;
    const BeerD3D12RootLayout *layout = rs->root_layout;
    memset(out, 0, bytes);
    uint32_t *words = (uint32_t *)(out + layout->descriptor_count * 8);
    for (uint32_t i = 0; i < layout->param_count; ++i) {
        const BeerD3D12RootParam *p = &layout->params[i];
        const BD12RootArgument *arg = &state->arguments[i];
        switch (p->type) {
        case BEER_ROOT_TABLE: {
            const int samplers = p->range_count && p->ranges[0].type == BEER_D3D12_SHADER_DESCRIPTOR_SAMPLER;
            const BD12DescriptorHeap *heap = list->heaps[samplers ? 1 : 0];
            if (heap && arg->value >= heap->gpu_base &&
                arg->value < heap->gpu_base + (uint64_t)heap->count * BD12_DESCRIPTOR_INCREMENT)
                words[p->push_index] = (uint32_t)((arg->value - heap->gpu_base) / BD12_DESCRIPTOR_INCREMENT);
            else if (rp_trace_hash()) {   /* BEER_BD12_TRACE_CS diagnostics: tables left unset (pushed as index 0) */
                static int logged;
                if (logged < 12) {
                    ++logged;
                    fprintf(stderr, "[BD12] root push: table param %u handle 0x%llx outside the bound %s heap "
                            "(%p base 0x%llx, %u descriptors)\n", i, (unsigned long long)arg->value,
                            samplers ? "sampler" : "resource", (const void *)heap,
                            heap ? (unsigned long long)heap->gpu_base : 0ull, heap ? heap->count : 0u);
                }
            }
            break;
        }
        case BEER_ROOT_CONSTANTS:
            memcpy(&words[p->push_index], arg->constants, p->dword_count * 4u);
            break;
        default:
            memcpy(out + p->push_index * 8, &arg->value, 8);
            break;
        }
    }
}

int bd12_cmd_push_root_arguments(BD12CmdList *list, BD12BindState *state, VkPipelineBindPoint point,
                                 VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t push_bytes,
                                 uint64_t layout_hash, const BD12DbLayout *db_layout)
{
    const BD12RootSignature *rs = state->root_signature;
    if (!rs || !rs->root_layout || rs->root_layout->hash != layout_hash || rs->root_push_bytes != push_bytes)
        return 0;   /* the bound signature's layout differs from the one the pipeline was translated for */
    const int which = point == VK_PIPELINE_BIND_POINT_COMPUTE;
    uint64_t key;
    if (db_layout) {
        /* Every descriptor-buffer layout has the same push range, so pushed arguments survive pipeline and root
         * signature changes: one compatibility class (key 1). */
        bd12_db_bind(list, point, db_layout);
        if (rs->root_layout->cbv_push_set) bd12_db_push_cbvs(list, point, db_layout, state);
        if (rs->root_layout->sampler_table_set) bd12_db_bind_sampler_tables(list, point, db_layout, state);
        layout = bd12_db_pipeline_layout(db_layout);
        stages = bd12_db_push_stages(list->device);
        key = 1;
    } else {
        if (!bd12_mirror_bind(list, point, layout)) return 0;   /* bd12_mirror_prepare ran before rendering began */
        key = (uint64_t)(uintptr_t)layout;
        if (key == 1) key = 2;
    }
    uint8_t block[256];
    build_push(list, state, block, push_bytes);
    if (list->root_push_key[which] == key && list->root_push_size[which] == push_bytes &&
        !memcmp(list->root_push_last[which], block, push_bytes))
        return 1;
    list->device->vk.CmdPushConstants(list->command_buffer, layout, stages, 0, push_bytes, block);
    memcpy(list->root_push_last[which], block, push_bytes);
    /* The push-constant store is shared by all bind points: the other point's cached block was just overwritten.
     * (Skipping a push because only this point's cache matched made RE8's SM 6.5 compute shaders read the graphics or
     * per-draw pipeline's constants as heap indices: wrong buffers written, overexposure, GPU hangs.) */
    list->root_push_key[!which] = 0;
    list->root_push_key[which] = key;
    list->root_push_size[which] = push_bytes;
    return 1;
}

/* BEER_BD12_TRACE_CS=<16-digit hash> (diagnostic): for root-push dispatches of that compute shader, each descriptor
 * table's first descriptor is logged when the dispatch is recorded and compared again when its command list is
 * submitted. Root push reads heap descriptors when the GPU runs; the per-draw path copies them at recording. */
typedef struct { const BD12CmdList *list; const BD12Descriptor *slot; BD12Descriptor snap; uint32_t param, index; } RpTrace;
static RpTrace g_rp_trace[64];
static uint32_t g_rp_trace_count, g_rp_trace_logged;
static pthread_mutex_t g_rp_trace_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t rp_trace_hash(void)
{
    static uint64_t hash = 1;
    if (hash == 1) { const char *v = getenv("BEER_BD12_TRACE_CS"); hash = v ? strtoull(v, NULL, 16) : 0; }
    return hash;
}

static void rp_print(const char *what, uint32_t param, uint32_t index, const BD12Descriptor *d)
{
    fprintf(stderr, "[RPTRACE] %s param %u slot %u: kind %d flags %u va 0x%llx offset %llu range %llu format %d "
            "counter 0x%llx bufsize %llu serial %llu\n",
            what, param, index, (int)d->kind, d->flags,
            d->source_buffer ? (unsigned long long)d->source_buffer->va : 0ull, (unsigned long long)d->offset,
            (unsigned long long)d->range, (int)d->format, (unsigned long long)d->counter_va,
            d->source_buffer ? (unsigned long long)d->source_buffer->size : 0ull, (unsigned long long)d->buffer_serial);
}
/* The storage-buffer metadata the shader reads for heap slot `index` (bd12_heapdb.c: offset, size, counter). */
static void rp_print_meta(const BD12DescriptorHeap *heap, uint32_t index)
{
    if (!heap->meta) return;
    uint32_t off, size; uint64_t counter;
    memcpy(&off, heap->meta + (size_t)index * 16, 4);
    memcpy(&size, heap->meta + (size_t)index * 16 + 4, 4);
    memcpy(&counter, heap->meta + (size_t)index * 16 + 8, 8);
    fprintf(stderr, "[RPTRACE]     meta slot %u: offset %u size %u counter 0x%llx\n", index, off, size,
            (unsigned long long)counter);
}

/* BEER_BD12_SNAP_CS=1 (with BEER_BD12_TRACE_CS=<hash>): before each dispatch of that shader, GPU copies of the first
 * 256 bytes of every root CBV/SRV go into a readback ring, followed by a GPU-written sequence number. After a hang,
 * bd12_rp_snap_dump (SIGUSR1 dump, device lost) prints the newest entries the GPU reached: exactly what the hung
 * dispatch read. Diagnostic only (the copies add a dependency before the dispatch). */
#define SNAP_RING 32
#define SNAP_ROOTS 4
#define SNAP_BYTES 256
#define SNAP_HEAP_BYTES 512
/* + the SM 6.6 heap record: ResourceDescriptorHeap[root constant word 2] at byte offset root constant word 0 (the
 * pattern of GoT's hanging cloth solver 524c7c2e7e8bd58d, whose loop count is read from that record). */
#define SNAP_CHAIN_BYTES 512   /* the constraint buffer: heap[record[header + 116]] (GPU-only in GoT) */
/* + every heap view the solver's header names (header + 4 + 16*k, k < SNAP_HDR): its first bytes at dispatch time,
 * with the Vulkan descriptor bytes and SSBO metadata the GPU reads for that slot (recorded on the CPU: they are host
 * memory, read by the GPU when it runs). */
#define SNAP_HDR 12
#define SNAP_HDR_BYTES 256
#define SNAP_HDR_BASE (16 + SNAP_ROOTS * SNAP_BYTES + SNAP_HEAP_BYTES + SNAP_CHAIN_BYTES)
#define SNAP_ENTRY (SNAP_HDR_BASE + SNAP_HDR * SNAP_HDR_BYTES)
static BD12Buffer *g_snap;
static uint32_t g_snap_next;
static struct { uint32_t seq, x, y, z; uint64_t va[SNAP_ROOTS]; uint32_t param[SNAP_ROOTS];
                uint32_t rc[4], heap_slot; uint64_t heap_va; int heap_ok;
                const BD12DescriptorHeap *heap; const BD12Buffer *buffer; VkDeviceSize at;
                uint32_t chain_slot; uint64_t chain_size; int chain_ok;
                uint32_t hdr_offset, hdr_slot[SNAP_HDR]; int hdr_ok[SNAP_HDR], hdr_kind[SNAP_HDR];
                uint32_t hdr_flags[SNAP_HDR]; uint64_t hdr_view[SNAP_HDR][3];   /* offset, range, buffer size */
                uint8_t hdr_payload[SNAP_HDR][32], hdr_metab[SNAP_HDR][16]; } g_snap_meta[SNAP_RING];

static int snap_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("BEER_BD12_SNAP_CS") != NULL;
    return on;
}

static const BD12DescriptorHeap *g_rec_last_heap;
static uint32_t g_rec_last_rc[4];
static uint64_t g_rec_last_hash;
static void rec_print(const BD12DescriptorHeap *heap, const uint32_t rc[4], uint64_t shader_hash, uint32_t x, uint32_t y,
                      uint32_t z);
/* BEER_BD12_REC_CS=<hash> (diagnostic): for the first dispatches of that compute shader, reads its SM 6.6 heap record
 * (ResourceDescriptorHeap[root constant word 2] at byte offset root constant word 0; GoT's pattern) on the CPU and
 * prints, for every record word that is a heap index, the descriptor kind behind it. Shows descriptor-type
 * mismatches between what the shader declares at an offset and what the slot holds. */
void bd12_rp_rec_dump(BD12CmdList *list, const BD12BindState *state, uint64_t shader_hash, uint32_t x, uint32_t y,
                      uint32_t z)
{
    static uint64_t want = 1;
    static int printed;
    if (want == 1) { const char *v = getenv("BEER_BD12_REC_CS"); want = v ? strtoull(v, NULL, 16) : 0; }
    if (!want || shader_hash != want || !state->root_signature || !state->root_signature->root_layout) return;
    const BeerD3D12RootLayout *layout = state->root_signature->root_layout;
    const BD12DescriptorHeap *heap = list->heaps[0];
    if (!heap) return;
    /* The shader's push block exactly as recorded (root descriptor addresses first, then table indices and
     * constants at their push_index): `registers._m0.._m3` in its translation are its first four words. */
    uint32_t rc[4] = {0};
    {
        uint8_t push[256] = {0};
        const uint32_t bytes = state->root_signature->root_push_bytes;
        if (bytes && bytes <= sizeof(push)) {
            build_push(list, state, push, bytes);
            memcpy(rc, push, bytes < 16 ? bytes : 16);
        }
    }
    {
        static const BeerD3D12RootLayout *shown;
        if (shown != layout) {
            shown = layout;
            fprintf(stderr, "[REC] layout: %u params, %u root descriptors, push %u bytes\n", layout->param_count,
                    layout->descriptor_count, state->root_signature->root_push_bytes);
            for (uint32_t i = 0; i < layout->param_count; ++i)
                fprintf(stderr, "[REC]   param %u type %u reg %u space %u push %u ranges %u\n", i, layout->params[i].type,
                        layout->params[i].shader_register, layout->params[i].space, layout->params[i].push_index,
                        layout->params[i].range_count);
        }
    }
    pthread_mutex_lock(&g_rp_trace_lock);
    g_rec_last_heap = heap;   /* bd12_rp_snap_dump reads the record again at hang time (the game fills it per frame) */
    memcpy(g_rec_last_rc, rc, sizeof(rc));
    g_rec_last_hash = shader_hash;
    if (printed >= 6 || (!x && !y && !z && printed >= 1)) { pthread_mutex_unlock(&g_rp_trace_lock); return; }
    ++printed;
    rec_print(heap, rc, shader_hash, x, y, z);
    pthread_mutex_unlock(&g_rp_trace_lock);
}

static void rec_print(const BD12DescriptorHeap *heap, const uint32_t rc[4], uint64_t shader_hash, uint32_t x, uint32_t y,
                      uint32_t z)
{
    fprintf(stderr, "[REC] cs=%016llx groups=%u,%u,%u rc=%08x %08x %08x %08x\n", (unsigned long long)shader_hash, x, y, z,
            rc[0], rc[1], rc[2], rc[3]);
    if (rc[2] >= heap->count) { fprintf(stderr, "[REC]   record slot %u out of heap\n", rc[2]); return; }
    const BD12Descriptor *rd = &heap->descriptors[rc[2]];
    const BD12Buffer *rb = rd->source_buffer;
    fprintf(stderr, "[REC]   record slot %u: kind %u flags %u off %llu range %llu %s\n", rc[2], rd->kind, rd->flags,
            (unsigned long long)rd->offset, (unsigned long long)rd->range, rb && rb->cpu ? "CPU-visible" : "GPU-only");
    if (!rb || !rb->cpu) return;
    for (uint32_t off = 0; off < 512; off += 4) {
        const VkDeviceSize at = rd->offset + rc[0] + off;
        if (at + 4 > rb->size) break;
        uint32_t v;
        memcpy(&v, (const uint8_t *)rb->cpu + at, 4);
        if (!v || v >= heap->count) continue;
        const BD12Descriptor *d = &heap->descriptors[v];
        fprintf(stderr, "[REC]   +%-3u slot %-7u kind %u flags %u fmt %d range %llu view %s%s\n", off, v, d->kind, d->flags,
                (int)d->format, (unsigned long long)d->range, d->image_view ? "image" : d->source_buffer ? "buffer" : "-",
                "");
    }
}

void bd12_rp_rec_hang_dump(void)
{
    if (!g_rec_last_heap) return;
    fprintf(stderr, "[REC] at dump time, the last recorded dispatch's record:\n");
    rec_print(g_rec_last_heap, g_rec_last_rc, g_rec_last_hash, 0, 0, 0);
}

void bd12_rp_snap_dispatch(BD12CmdList *list, const BD12BindState *state, uint64_t shader_hash, uint32_t x, uint32_t y,
                           uint32_t z)
{
    if (!snap_on() || !shader_hash || shader_hash != rp_trace_hash() || !state->root_signature ||
        !state->root_signature->root_layout)
        return;
    const BeerD3D12RootLayout *layout = state->root_signature->root_layout;
    BD12Device *device = list->device;
    pthread_mutex_lock(&g_rp_trace_lock);
    if (!g_snap) g_snap = bd12_buffer_create_committed(device, BD12_HEAP_READBACK, (VkDeviceSize)SNAP_RING * SNAP_ENTRY);
    if (!g_snap || !g_snap->cpu) { pthread_mutex_unlock(&g_rp_trace_lock); return; }
    const uint32_t seq = ++g_snap_next, slot = seq % SNAP_RING;
    memset(&g_snap_meta[slot], 0, sizeof(g_snap_meta[slot]));
    g_snap_meta[slot].seq = seq; g_snap_meta[slot].x = x; g_snap_meta[slot].y = y; g_snap_meta[slot].z = z;
    pthread_mutex_unlock(&g_rp_trace_lock);
    const VkDeviceSize base = (VkDeviceSize)slot * SNAP_ENTRY;
    bd12_cmd_add_memory_barrier(list, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    uint32_t n = 0;
    for (uint32_t i = 0; i < layout->param_count && n < SNAP_ROOTS; ++i) {
        const BeerD3D12RootParam *p = &layout->params[i];
        if (p->type == BEER_ROOT_TABLE || p->type == BEER_ROOT_CONSTANTS || !state->arguments[i].value) continue;
        VkDeviceSize at = 0;
        BD12Buffer *b = bd12_va_resolve(device, state->arguments[i].value, &at);
        g_snap_meta[slot].va[n] = state->arguments[i].value;
        g_snap_meta[slot].param[n] = i;
        if (b && at < b->size) {
            const VkBufferCopy c = { at, base + 16 + (VkDeviceSize)n * SNAP_BYTES,
                                     b->size - at < SNAP_BYTES ? b->size - at : SNAP_BYTES };
            device->vk.CmdCopyBuffer(list->command_buffer, b->buffer, g_snap->buffer, 1, &c);
        }
        ++n;
    }
    for (uint32_t i = 0; i < layout->param_count; ++i)       /* the first root-constant block: words 0..3 */
        if (layout->params[i].type == BEER_ROOT_CONSTANTS) {
            for (int w = 0; w < 4; ++w) g_snap_meta[slot].rc[w] = state->arguments[i].constants[w];
            break;
        }
    {
        const BD12DescriptorHeap *heap = list->heaps[0];
        uint32_t index = UINT32_MAX;
        const uint32_t offset = g_snap_meta[slot].rc[0];
        /* The record lives in the buffer of the first descriptor table the game set (GoT: table 1, a raw SRV). */
        for (uint32_t i = 0; heap && i < layout->param_count && index == UINT32_MAX; ++i)
            if (layout->params[i].type == BEER_ROOT_TABLE && state->arguments[i].value >= heap->gpu_base &&
                state->arguments[i].value < heap->gpu_base + (uint64_t)heap->count * BD12_DESCRIPTOR_INCREMENT)
                index = (uint32_t)((state->arguments[i].value - heap->gpu_base) / BD12_DESCRIPTOR_INCREMENT);
        g_snap_meta[slot].heap_slot = index;
        if (heap && index < heap->count) {
            const BD12Descriptor *d = &heap->descriptors[index];
            BD12Buffer *b = d->source_buffer;
            const VkDeviceSize at = d->offset + offset;
            if (b && at < b->size) {
                g_snap_meta[slot].heap_va = b->va + at;
                g_snap_meta[slot].heap_ok = 1;
                g_snap_meta[slot].heap = heap;
                g_snap_meta[slot].buffer = b;
                g_snap_meta[slot].at = d->offset;
                const VkBufferCopy c = { at, base + 16 + (VkDeviceSize)SNAP_ROOTS * SNAP_BYTES,
                                         b->size - at < SNAP_HEAP_BYTES ? b->size - at : SNAP_HEAP_BYTES };
                device->vk.CmdCopyBuffer(list->command_buffer, b->buffer, g_snap->buffer, 1, &c);
                /* Follow record word +8 (header offset) + 116 to the constraint-buffer slot, read on the CPU now
                 * (the record buffer is an upload heap), and copy that buffer's start on the GPU. */
                if (b->cpu && at + 12 <= b->size) {
                    uint32_t header = 0, chain = UINT32_MAX;
                    memcpy(&header, (const uint8_t *)b->cpu + at + 8, 4);
                    const VkDeviceSize where = d->offset + header + 116;
                    if (where + 4 <= b->size) memcpy(&chain, (const uint8_t *)b->cpu + where, 4);
                    g_snap_meta[slot].chain_slot = chain;
                    g_snap_meta[slot].hdr_offset = header;
                    for (uint32_t k = 0; k < SNAP_HDR; ++k) {
                        uint32_t hi = UINT32_MAX;
                        const VkDeviceSize hw = d->offset + header + 4 + 16 * k;
                        if (hw + 4 <= b->size) memcpy(&hi, (const uint8_t *)b->cpu + hw, 4);
                        g_snap_meta[slot].hdr_slot[k] = hi;
                        if (hi >= heap->count) continue;
                        const BD12Descriptor *hd = &heap->descriptors[hi];
                        g_snap_meta[slot].hdr_kind[k] = (int)hd->kind;
                        g_snap_meta[slot].hdr_flags[k] = hd->flags;
                        g_snap_meta[slot].hdr_view[k][0] = hd->offset;
                        g_snap_meta[slot].hdr_view[k][1] = hd->range;
                        g_snap_meta[slot].hdr_view[k][2] = hd->source_buffer ? hd->source_buffer->size : 0;
                        if (heap->payload)
                            memcpy(g_snap_meta[slot].hdr_payload[k], heap->payload + (size_t)hi * heap->payload_stride,
                                   heap->payload_stride < 32 ? heap->payload_stride : 32);
                        if (heap->meta) memcpy(g_snap_meta[slot].hdr_metab[k], heap->meta + (size_t)hi * 16, 16);
                        BD12Buffer *hb = hd->source_buffer;
                        if (hb && hb->buffer && hd->offset < hb->size) {
                            const VkBufferCopy hc = { hd->offset, base + SNAP_HDR_BASE + (VkDeviceSize)k * SNAP_HDR_BYTES,
                                                      hb->size - hd->offset < SNAP_HDR_BYTES ? hb->size - hd->offset
                                                                                              : SNAP_HDR_BYTES };
                            device->vk.CmdCopyBuffer(list->command_buffer, hb->buffer, g_snap->buffer, 1, &hc);
                            g_snap_meta[slot].hdr_ok[k] = 1;
                        }
                    }
                    if (chain < heap->count) {
                        const BD12Descriptor *cd = &heap->descriptors[chain];
                        BD12Buffer *cb = cd->source_buffer;
                        if (cb && cd->offset < cb->size) {
                            g_snap_meta[slot].chain_size = cd->range;
                            g_snap_meta[slot].chain_ok = 1;
                            const VkBufferCopy cc = { cd->offset,
                                                      base + 16 + (VkDeviceSize)SNAP_ROOTS * SNAP_BYTES + SNAP_HEAP_BYTES,
                                                      cb->size - cd->offset < SNAP_CHAIN_BYTES ? cb->size - cd->offset
                                                                                               : SNAP_CHAIN_BYTES };
                            device->vk.CmdCopyBuffer(list->command_buffer, cb->buffer, g_snap->buffer, 1, &cc);
                        }
                    }
                }
            }
        }
    }
    bd12_cmd_add_memory_barrier(list, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    device->vk.CmdFillBuffer(list->command_buffer, g_snap->buffer, base, 4, seq);   /* reached by the GPU */
    bd12_cmd_add_memory_barrier(list, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
                                VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_HOST_READ_BIT);
}


/* BEER_BD12_SNAP_UAV=<hash>[,<hash>...] (diagnostic, with the BEER_BD12_TRACE_FILE frame trigger): right after each
 * dispatch of those compute shaders in the traced frame, the first 64 bytes of every UAV buffer in its descriptor
 * tables (up to 8 per range) and of its root UAVs go to a readback buffer; SIGUSR1 prints them in dispatch order.
 * Shows which pass of a GPU-driven chain first leaves its outputs (counters, argument records) empty. */
#define UAVSNAP_MAX 512
#define UAVSNAP_BYTES 64
static BD12Buffer *g_uavsnap;
static uint32_t g_uavsnap_count;
static struct { uint64_t hash, va; uint32_t param, slot, x, y, z, order; } g_uavsnap_meta[UAVSNAP_MAX];
static int uavsnap_wanted(uint64_t hash)
{
    static uint64_t list[16];
    static int n = -1;
    if (n < 0) {
        n = 0;
        const char *v = getenv("BEER_BD12_SNAP_UAV");
        while (v && *v && n < 16) {
            char *end;
            list[n] = strtoull(v, &end, 16);
            if (end == v) break;
            ++n;
            v = *end == ',' ? end + 1 : end;
        }
    }
    for (int i = 0; i < n; ++i) if (list[i] == hash) return 1;
    return 0;
}
static void uavsnap_copy(BD12CmdList *list, uint64_t hash, uint64_t va, BD12Buffer *b, VkDeviceSize at, uint32_t param,
                         uint32_t slot, uint32_t x, uint32_t y, uint32_t z, uint32_t order)
{
    if (!b || at >= b->size || g_uavsnap_count >= UAVSNAP_MAX) return;
    const uint32_t i = g_uavsnap_count++;
    g_uavsnap_meta[i] = (typeof(g_uavsnap_meta[0])){ hash, va, param, slot, x, y, z, order };
    const VkBufferCopy c = { at, (VkDeviceSize)i * UAVSNAP_BYTES, b->size - at < UAVSNAP_BYTES ? b->size - at : UAVSNAP_BYTES };
    list->device->vk.CmdCopyBuffer(list->command_buffer, b->buffer, g_uavsnap->buffer, 1, &c);
}
void bd12_rp_snap_uav_after(BD12CmdList *list, const BD12BindState *state, uint64_t shader_hash, uint32_t x, uint32_t y,
                            uint32_t z)
{
    if (!bd12_trace_active() || !shader_hash || !uavsnap_wanted(shader_hash) || !state->root_signature ||
        !state->root_signature->root_layout)
        return;
    const BeerD3D12RootLayout *layout = state->root_signature->root_layout;
    BD12Device *device = list->device;
    static uint32_t order;
    pthread_mutex_lock(&g_rp_trace_lock);
    if (!g_uavsnap) g_uavsnap = bd12_buffer_create_committed(device, BD12_HEAP_READBACK, (VkDeviceSize)UAVSNAP_MAX * UAVSNAP_BYTES);
    if (!g_uavsnap || !g_uavsnap->cpu) { pthread_mutex_unlock(&g_rp_trace_lock); return; }
    ++order;
    bd12_cmd_add_memory_barrier(list, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    for (uint32_t i = 0; i < layout->param_count; ++i) {
        const BeerD3D12RootParam *p = &layout->params[i];
        if (p->type == BEER_ROOT_CONSTANTS) continue;
        if (p->type != BEER_ROOT_TABLE) {
            if (!state->arguments[i].value) continue;
            VkDeviceSize at = 0;
            BD12Buffer *b = bd12_va_resolve(device, state->arguments[i].value, &at);
            uavsnap_copy(list, shader_hash, state->arguments[i].value, b, at, i, UINT32_MAX, x, y, z, order);
            continue;
        }
        if (!p->range_count || p->ranges[0].type == BEER_D3D12_SHADER_DESCRIPTOR_SAMPLER) continue;
        const BD12DescriptorHeap *heap = list->heaps[0];
        const uint64_t v = state->arguments[i].value;
        if (!heap || v < heap->gpu_base || v >= heap->gpu_base + (uint64_t)heap->count * BD12_DESCRIPTOR_INCREMENT) continue;
        const uint32_t base = (uint32_t)((v - heap->gpu_base) / BD12_DESCRIPTOR_INCREMENT);
        for (uint32_t r = 0; r < p->range_count; ++r) {
            if (p->ranges[r].type != BEER_D3D12_SHADER_DESCRIPTOR_UAV) continue;
            const uint32_t n = p->ranges[r].count > 8 ? 8 : p->ranges[r].count;
            for (uint32_t k = 0; k < n; ++k) {
                const uint32_t index = base + p->ranges[r].offset + k;
                if (index >= heap->count) break;
                const BD12Descriptor *d = &heap->descriptors[index];
                if (d->kind != BD12_DESC_UAV_BUFFER || !d->source_buffer) continue;
                uavsnap_copy(list, shader_hash, d->source_buffer->va + d->offset, d->source_buffer, d->offset, i,
                             p->ranges[r].base_register + k, x, y, z, order);
            }
        }
    }
    bd12_cmd_add_memory_barrier(list, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
                                VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT);
    pthread_mutex_unlock(&g_rp_trace_lock);
}
static void uavsnap_dump(void)
{
    if (!g_uavsnap || !g_uavsnap->cpu) return;
    fprintf(stderr, "[UAVSNAP] %u buffers\n", g_uavsnap_count);
    for (uint32_t i = 0; i < g_uavsnap_count; ++i) {
        const uint32_t *w = (const uint32_t *)((const uint8_t *)g_uavsnap->cpu + (size_t)i * UAVSNAP_BYTES);
        fprintf(stderr, "[UAVSNAP] #%u cs=%016llx groups=%u,%u,%u %s%u va=0x%llx:", g_uavsnap_meta[i].order,
                (unsigned long long)g_uavsnap_meta[i].hash, g_uavsnap_meta[i].x, g_uavsnap_meta[i].y, g_uavsnap_meta[i].z,
                g_uavsnap_meta[i].slot == UINT32_MAX ? "root" : "u", g_uavsnap_meta[i].slot == UINT32_MAX ?
                g_uavsnap_meta[i].param : g_uavsnap_meta[i].slot, (unsigned long long)g_uavsnap_meta[i].va);
        for (int k = 0; k < 16; ++k) fprintf(stderr, " %08x", w[k]);
        fputc('\n', stderr);
    }
}
void bd12_rp_rec_hang_dump(void);
void bd12_rp_snap_dump(void)
{
    bd12_rp_rec_hang_dump();
    uavsnap_dump();
    if (!g_snap || !g_snap->cpu) return;
    uint32_t newest = 0;
    for (uint32_t s = 0; s < SNAP_RING; ++s) {
        const uint32_t gpu_seq = *(const volatile uint32_t *)((const uint8_t *)g_snap->cpu + (size_t)s * SNAP_ENTRY);
        if (gpu_seq > newest) newest = gpu_seq;
    }
    fprintf(stderr, "[SNAP] recorded %u traced dispatches; the GPU reached #%u\n", g_snap_next, newest);
    for (uint32_t k = 0; k < 3 && newest > k; ++k) {
        const uint32_t seq = newest - k, slot = seq % SNAP_RING;
        const uint8_t *e = (const uint8_t *)g_snap->cpu + (size_t)slot * SNAP_ENTRY;
        if (*(const uint32_t *)e != seq) continue;
        fprintf(stderr, "[SNAP] #%u groups %ux%ux%u\n", seq, g_snap_meta[slot].x, g_snap_meta[slot].y, g_snap_meta[slot].z);
        for (uint32_t r = 0; r < SNAP_ROOTS && g_snap_meta[slot].va[r]; ++r) {
            const uint32_t *w = (const uint32_t *)(e + 16 + r * SNAP_BYTES);
            fprintf(stderr, "[SNAP]   root param %u va 0x%llx:", g_snap_meta[slot].param[r],
                    (unsigned long long)g_snap_meta[slot].va[r]);
            for (int i = 0; i < 24; ++i) fprintf(stderr, "%s%08x", i % 4 ? " " : "  |", w[i]);
            fputc('\n', stderr);
        }
        fprintf(stderr, "[SNAP]   root constants %08x %08x %08x %08x; heap slot %u va 0x%llx %s\n",
                g_snap_meta[slot].rc[0], g_snap_meta[slot].rc[1], g_snap_meta[slot].rc[2], g_snap_meta[slot].rc[3],
                g_snap_meta[slot].heap_slot, (unsigned long long)g_snap_meta[slot].heap_va,
                g_snap_meta[slot].heap_ok ? "" : "(no buffer)");
        if (g_snap_meta[slot].heap_ok) {
            const uint32_t *w = (const uint32_t *)(e + 16 + SNAP_ROOTS * SNAP_BYTES);
            for (int row = 0; row < SNAP_HEAP_BYTES / 4; row += 16) {
                fprintf(stderr, "[SNAP]   +%03x:", row * 4);
                for (int i = 0; i < 16; ++i) fprintf(stderr, " %08x", w[row + i]);
                fputc('\n', stderr);
            }
            /* GoT's solver reads descriptor indices out of the same buffer (record word +8 is an offset; the
             * constraint-buffer index sits at that offset + 116, and more indices around it). Follow them while the
             * buffer is CPU-visible, and print each indexed heap slot. */
            if (g_snap_meta[slot].chain_ok) {
                const uint32_t *c = (const uint32_t *)(e + 16 + SNAP_ROOTS * SNAP_BYTES + SNAP_HEAP_BYTES);
                const uint32_t entries = (uint32_t)(g_snap_meta[slot].chain_size / 16);
                fprintf(stderr, "[SNAP]   constraint buffer slot %u (%llu bytes, %u entries {flag, first, count, f}) at "
                        "dispatch time:\n", g_snap_meta[slot].chain_slot, (unsigned long long)g_snap_meta[slot].chain_size,
                        entries);
                for (uint32_t i = 0; i < entries && i < 32; ++i)
                    fprintf(stderr, "[SNAP]     [%2u] %08x %08x %08x %08x\n", i, c[i * 4], c[i * 4 + 1], c[i * 4 + 2],
                            c[i * 4 + 3]);
            } else
                fprintf(stderr, "[SNAP]   constraint slot %u not captured\n", g_snap_meta[slot].chain_slot);
            const BD12Buffer *b = g_snap_meta[slot].buffer;
            const BD12DescriptorHeap *heap = g_snap_meta[slot].heap;
            fprintf(stderr, "[SNAP]   record buffer %s (size %llu)\n", b && b->cpu ? "CPU-visible" : "GPU-only",
                    b ? (unsigned long long)b->size : 0ull);
            fprintf(stderr, "[SNAP]   record words: +0f0(240)=%u +0f4(244)=%u +0f8(248)=%u +010(16)=%u +0e8(232)=%u; "
                    "header at %u\n", w[60], w[61], w[62], w[4], w[58], g_snap_meta[slot].hdr_offset);
            for (uint32_t k = 0; k < SNAP_HDR; ++k) {
                const uint32_t hi = g_snap_meta[slot].hdr_slot[k];
                if (hi == UINT32_MAX || !heap || hi >= heap->count) {
                    fprintf(stderr, "[SNAP]   hdr+%u = 0x%x (not a heap index)\n", 4 + 16 * k, hi);
                    continue;
                }
                const uint8_t *pb = g_snap_meta[slot].hdr_payload[k];
                const uint32_t *mb = (const uint32_t *)g_snap_meta[slot].hdr_metab[k];
                uint8_t fresh[128] = {0}, fresh_meta[16] = {0};
                const int enc = bd12_heap_encode_probe((BD12DescriptorHeap *)heap, hi, fresh, sizeof(fresh), fresh_meta);
                const uint32_t cmp = heap->payload_stride < 32 ? heap->payload_stride : 32;
                fprintf(stderr, "[SNAP]   hdr+%u = slot %u: kind %d flags %u off %llu range %llu bufsize %llu | meta "
                        "off %u size %u | payload", 4 + 16 * k, hi, g_snap_meta[slot].hdr_kind[k],
                        g_snap_meta[slot].hdr_flags[k], (unsigned long long)g_snap_meta[slot].hdr_view[k][0],
                        (unsigned long long)g_snap_meta[slot].hdr_view[k][1],
                        (unsigned long long)g_snap_meta[slot].hdr_view[k][2], mb[0], mb[1]);
                for (uint32_t i = 0; i < cmp; i += 4) fprintf(stderr, "%s%08x", i ? " " : " ", *(const uint32_t *)(pb + i));
                fprintf(stderr, " | re-encode %s\n", !enc ? "n/a" :
                        memcmp(fresh, pb, cmp) || memcmp(fresh_meta, mb, 16) ? "DIFFERS" : "same");
                if (g_snap_meta[slot].hdr_ok[k]) {
                    const uint32_t *v = (const uint32_t *)(e + SNAP_HDR_BASE + (size_t)k * SNAP_HDR_BYTES);
                    for (int row = 0; row < SNAP_HDR_BYTES / 4; row += 16) {
                        fprintf(stderr, "[SNAP]       +%03x:", row * 4);
                        for (int i = 0; i < 16; ++i) fprintf(stderr, " %08x", v[row + i]);
                        fputc('\n', stderr);
                    }
                }
            }
            if (b && b->cpu && heap) {
                const uint32_t header = w[2];                    /* record word +8 */
                for (uint32_t k = 0; k < 32; ++k) {
                    const VkDeviceSize byte = g_snap_meta[slot].at + header + 100 + k * 4;
                    if (byte + 4 > b->size) break;
                    uint32_t index;
                    memcpy(&index, (const uint8_t *)b->cpu + byte, 4);
                    if (index >= heap->count) {
                        fprintf(stderr, "[SNAP]     header+%u = 0x%x (not a heap index)\n", 100 + k * 4, index);
                        continue;
                    }
                    const BD12Descriptor *d = &heap->descriptors[index];
                    fprintf(stderr, "[SNAP]     header+%u = slot %u: kind %d flags %u va 0x%llx offset %llu range %llu "
                            "bufsize %llu fmt %d", 100 + k * 4, index, (int)d->kind, d->flags,
                            d->source_buffer ? (unsigned long long)d->source_buffer->va : 0ull,
                            (unsigned long long)d->offset, (unsigned long long)d->range,
                            d->source_buffer ? (unsigned long long)d->source_buffer->size : 0ull, (int)d->format);
                    if (d->source_buffer && d->source_buffer->cpu && d->offset + 64 <= d->source_buffer->size) {
                        const uint32_t *v = (const uint32_t *)((const uint8_t *)d->source_buffer->cpu + d->offset);
                        fprintf(stderr, " | %08x %08x %08x %08x %08x %08x %08x %08x", v[0], v[1], v[2], v[3], v[4], v[5],
                                v[6], v[7]);
                    }
                    fputc('\n', stderr);
                }
            }
        }
    }
}

void bd12_rp_trace_record(BD12CmdList *list, const BD12BindState *state, uint64_t shader_hash)
{
    if (!shader_hash || shader_hash != rp_trace_hash() || !state->root_signature || !state->root_signature->root_layout)
        return;
    const BeerD3D12RootLayout *layout = state->root_signature->root_layout;
    pthread_mutex_lock(&g_rp_trace_lock);
    {
        static const BeerD3D12RootLayout *printed;
        if (printed != layout) {
            printed = layout;
            fprintf(stderr, "[RPTRACE] layout: %u params, %u root descriptors, %u words\n", layout->param_count,
                    layout->descriptor_count, layout->word_count);
            for (uint32_t i = 0; i < layout->param_count; ++i) {
                const BeerD3D12RootParam *p = &layout->params[i];
                fprintf(stderr, "[RPTRACE]   param %u type %u vis %u reg %u space %u push %u:", i, p->type, p->visibility,
                        p->shader_register, p->space, p->push_index);
                for (uint32_t r = 0; r < p->range_count; ++r)
                    fprintf(stderr, " [t%u b%u n%u s%u o%u]", p->ranges[r].type, p->ranges[r].base_register,
                            p->ranges[r].count, p->ranges[r].space, p->ranges[r].offset);
                fprintf(stderr, "\n");
            }
        }
    }
    for (uint32_t i = 0; i < layout->param_count; ++i) {
        const BeerD3D12RootParam *p = &layout->params[i];
        if (p->type != BEER_ROOT_TABLE || !p->range_count) continue;
        const int samplers = p->ranges[0].type == BEER_D3D12_SHADER_DESCRIPTOR_SAMPLER;
        const BD12DescriptorHeap *heap = list->heaps[samplers ? 1 : 0];
        const uint64_t v = state->arguments[i].value;
        if (!heap || v < heap->gpu_base || v >= heap->gpu_base + (uint64_t)heap->count * BD12_DESCRIPTOR_INCREMENT) {
            if (g_rp_trace_logged < 400) { ++g_rp_trace_logged; fprintf(stderr, "[RPTRACE] record param %u: handle 0x%llx not in the bound heap\n", i, (unsigned long long)v); }
            continue;
        }
        const uint32_t base = (uint32_t)((v - heap->gpu_base) / BD12_DESCRIPTOR_INCREMENT);
        for (uint32_t r = 0; r < p->range_count; ++r) {   /* every range of the table, up to 8 descriptors each */
            const uint32_t n = p->ranges[r].count > 8 ? 8 : p->ranges[r].count;
            for (uint32_t k = 0; k < n; ++k) {
                const uint32_t index = base + p->ranges[r].offset + k;
                if (index >= heap->count) break;
                const BD12Descriptor *slot = &heap->descriptors[index];
                if (g_rp_trace_logged < 3000) {
                    ++g_rp_trace_logged;
                    fprintf(stderr, "[RPTRACE] range %u (type %u reg %u space %u) +%u:", r, p->ranges[r].type,
                            p->ranges[r].base_register + k, p->ranges[r].space, k);
                    rp_print(" record", i, index, slot);
                    if (!samplers) rp_print_meta(heap, index);
                }
                if (g_rp_trace_count < 64) g_rp_trace[g_rp_trace_count++] = (RpTrace){ list, slot, *slot, i, index };
            }
        }
    }
    for (uint32_t i = 0; i < layout->param_count && g_rp_trace_logged < 3000; ++i) {   /* root descriptors/constants */
        const BeerD3D12RootParam *p = &layout->params[i];
        if (p->type == BEER_ROOT_TABLE) continue;
        ++g_rp_trace_logged;
        fprintf(stderr, "[RPTRACE] root param %u type %u reg %u space %u value 0x%llx constants 0x%x 0x%x 0x%x 0x%x\n", i,
                p->type, p->shader_register, p->space, (unsigned long long)state->arguments[i].value,
                state->arguments[i].constants[0], state->arguments[i].constants[1],
                state->arguments[i].constants[2], state->arguments[i].constants[3]);
        if (p->type != BEER_ROOT_CONSTANTS && state->arguments[i].value) {
            /* A root CBV/SRV in CPU-visible memory (upload heaps, ReBAR): its first 64 bytes as written at record
             * time (the GPU reads them later, so a later CPU write would differ). */
            VkDeviceSize at = 0;
            BD12Buffer *b = bd12_va_resolve(list->device, state->arguments[i].value, &at);
            if (b && b->cpu && at + 64 <= b->size) {
                const uint32_t *w = (const uint32_t *)((const uint8_t *)b->cpu + at);
                fprintf(stderr, "[RPTRACE]   cpu-visible contents:");
                for (int k = 0; k < 16; ++k) fprintf(stderr, " %08x", w[k]);
                fputc('\n', stderr);
            } else fprintf(stderr, "[RPTRACE]   contents not CPU-visible (buffer %p)\n", (void *)b);
        }
    }
    pthread_mutex_unlock(&g_rp_trace_lock);
}

void bd12_rp_trace_submit(const BD12CmdList *list)
{
    if (!rp_trace_hash()) return;
    pthread_mutex_lock(&g_rp_trace_lock);
    for (uint32_t i = 0; i < g_rp_trace_count; ) {
        RpTrace *e = &g_rp_trace[i];
        if (e->list != list) { ++i; continue; }
        const int changed = memcmp(e->slot, &e->snap, sizeof(e->snap)) != 0;
        if (g_rp_trace_logged < 400) {
            ++g_rp_trace_logged;
            if (changed) rp_print("submit CHANGED", e->param, e->index, e->slot);
            else fprintf(stderr, "[RPTRACE] submit same param %u slot %u\n", e->param, e->index);
        }
        g_rp_trace[i] = g_rp_trace[--g_rp_trace_count];
    }
    pthread_mutex_unlock(&g_rp_trace_lock);
}
