#define _GNU_SOURCE
#include "bd12.h"
#include "d3d12_shader_translator.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

/* SPIR-V opcodes used by the bounded dispatch flight recorder. */
#define BD12_SPV_OP_CONTROL_BARRIER 224u
#define BD12_SPV_OP_LOOP_MERGE 246u

/* Bridge: DXBC compute shader -> translated SPIR-V + reflection ->
 * BD12 compute pipeline with a record-time-resolved set-0 layout. */
__thread uint32_t g_bd12_compute_root_push_bytes;   /* read by bd12_compute_pipeline_build */

static BD12ComputePipeline *create_dxbc(BD12Device *device, const uint8_t *dxbc, size_t dxbc_size, uint64_t hash,
                                        const BD12RootSignature *rs);

BD12ComputePipeline *bd12_compute_pipeline_create_dxbc(
    BD12Device *device, const uint8_t *dxbc, size_t dxbc_size, uint64_t hash)
{
    return create_dxbc(device, dxbc, dxbc_size, hash, NULL);
}

/* BEER_BD12_CS_WATCH=<hash>[,<hash>...] (diagnostic): logs those compute PSOs' creation and counts their dispatches
 * (bd12_cs_watch_count, printed every 600 presents). Tells "never dispatched" apart from "PSO never created". */
static uint64_t g_cs_watch[64];
static uint64_t g_cs_watch_hits[64];
static int g_cs_watch_n = -1;
int bd12_cs_watch_index(uint64_t hash)
{
    if (g_cs_watch_n < 0) {
        int n = 0;
        const char *v = getenv("BEER_BD12_CS_WATCH");
        while (v && *v && n < 64) {
            char *end;
            g_cs_watch[n] = strtoull(v, &end, 16);
            if (end == v) break;
            ++n;
            v = *end == ',' ? end + 1 : end;
        }
        g_cs_watch_n = n;
    }
    for (int i = 0; i < g_cs_watch_n; ++i) if (g_cs_watch[i] == hash) return i;
    return -1;
}
void bd12_cs_watch_count(uint64_t hash)
{
    if (!g_cs_watch_n) return;
    const int i = bd12_cs_watch_index(hash);
    if (i >= 0) __atomic_add_fetch(&g_cs_watch_hits[i], 1, __ATOMIC_RELAXED);
}
void bd12_cs_watch_report(void)
{
    static unsigned presents;
    if (g_cs_watch_n <= 0 || ++presents % 600) return;
    for (int i = 0; i < g_cs_watch_n; ++i)
        fprintf(stderr, "[CSWATCH] %016llx dispatches %llu (after %u presents)\n", (unsigned long long)g_cs_watch[i],
                (unsigned long long)__atomic_load_n(&g_cs_watch_hits[i], __ATOMIC_RELAXED), presents);
}
BD12ComputePipeline *bd12_compute_pipeline_create_dxbc_rs(
    BD12Device *device, const uint8_t *dxbc, size_t dxbc_size, uint64_t hash, BD12RootSignature *root_signature)
{
    BD12ComputePipeline *result = NULL;
    if (root_signature && bd12_root_push_enabled(device) && bd12_root_layout(root_signature)) {
        BD12ComputePipeline *pipeline = create_dxbc(device, dxbc, dxbc_size, hash, root_signature);
        bd12_root_push_count(0, pipeline != NULL);
        result = pipeline;   /* otherwise: per-dispatch descriptors */
    }
    if (!result) result = create_dxbc(device, dxbc, dxbc_size, hash, NULL);
    if (bd12_cs_watch_index(hash) >= 0)
        fprintf(stderr, "[CSWATCH] compute PSO %016llx: %s\n", (unsigned long long)hash,
                result ? (result->db_layout ? "created (root push)" : "created (per-dispatch descriptors)") : "FAILED");
    return result;
}

static BD12ComputePipeline *create_dxbc(BD12Device *device, const uint8_t *dxbc, size_t dxbc_size, uint64_t hash,
                                        const BD12RootSignature *rs)
{
    const uint64_t t_begin = bd12_prof_now();   /* 0 unless BEER_BD12_PROF / BEER_BD12_HITCH */
    const BeerD3D12TranslatedShader *shader = rs ?
        beer_d3d12_translate_shader_rs(dxbc, dxbc_size, hash, rs->root_layout) :
        beer_d3d12_translate_shader(dxbc, dxbc_size, hash);
    if (!shader) return NULL;
    const uint64_t t_translated = bd12_prof_now();
    BD12ShaderBinding bindings[BEER_D3D12_MAX_SHADER_DESCRIPTORS];
    for (uint32_t i = 0; i < shader->descriptor_count; ++i) {
        const BeerD3D12ShaderDescriptor *d = &shader->descriptors[i];
        bindings[i] = (BD12ShaderBinding){
            .type = d->type,              /* enum values match BD12_RANGE_* */
            .space = d->register_space,
            .reg = d->register_index,
            .is_buffer = d->resource_type == BEER_D3D12_SHADER_RESOURCE_BUFFER,
            .is_accel = d->resource_type == BEER_D3D12_SHADER_RESOURCE_ACCEL,
            .count = d->count ? d->count : 1,
            .binding = d->binding,
            .bindless = d->bindless,
            .push_word = d->push_word,
            .heap_class = d->heap_class,
            .is_ssbo = d->ssbo
        };
    }
    BD12ComputePipeline *pipeline;
    g_bd12_stats_hash = shader->shader_hash;   /* BEER_BD12_PIPE_STATS */
    if (rs && rs->root_layout->heap_model == BEER_HEAP_MODEL_MUTABLE) {
        const BD12DbLayout *db_layout = bd12_db_layout(rs);
        pipeline = db_layout ? bd12_compute_pipeline_build_db(device, (const uint32_t *)shader->spirv,
                                                              shader->spirv_size, db_layout, rs->root_push_bytes,
                                                              rs->root_layout->hash)
                             : NULL;
    } else {
        g_bd12_compute_root_push_bytes = rs ? rs->root_push_bytes : 0;
        pipeline = bd12_compute_pipeline_create_bound(device, (const uint32_t *)shader->spirv, shader->spirv_size,
                                                      bindings, shader->descriptor_count);
        g_bd12_compute_root_push_bytes = 0;
        if (pipeline && rs) pipeline->root_layout_hash = rs->root_layout->hash;
    }
    g_bd12_stats_hash = 0;
    if (!pipeline) return NULL;
    if (t_begin && bd12_prof_now() - t_begin > 100000000ull)
        fprintf(stderr, "[SLOWPSO] compute %016llx dxbc=%zuB spirv=%zuB: translate %.0f ms, vulkan %.0f ms, tid %ld\n",
                (unsigned long long)hash, dxbc_size, (size_t)shader->spirv_size, (t_translated - t_begin) / 1e6,
                (bd12_prof_now() - t_translated) / 1e6, (long)syscall(SYS_gettid));
    pipeline->shader_hash = shader->shader_hash;
    const char *dump_dir = getenv("BEER_BD12_DUMP_SPIRV");
    if (dump_dir && *dump_dir) {
        char path[512];
        snprintf(path, sizeof(path), "%s/bd12-%016llx.spv", dump_dir,
                 (unsigned long long)shader->shader_hash);
        FILE *out = fopen(path, "wb");
        if (out) {
            fwrite(shader->spirv, 1, shader->spirv_size, out);
            fclose(out);
        }
    }
    for (uint32_t i = 0; i < shader->descriptor_count; ++i) {
        const BeerD3D12ShaderDescriptor *d = &shader->descriptors[i];
        if (d->type == BEER_D3D12_SHADER_DESCRIPTOR_UAV &&
            d->resource_type == BEER_D3D12_SHADER_RESOURCE_TEXTURE_3D)
            pipeline->writes_3d_storage_image = 1;
    }
    const uint32_t *words = (const uint32_t *)shader->spirv;
    const size_t word_count = shader->spirv_size / sizeof(*words);
    for (size_t at = 5; at < word_count; ) {
        const uint32_t instruction = words[at];
        const uint32_t length = instruction >> 16;
        const uint32_t opcode = instruction & 0xffffu;
        if (!length || length > word_count - at) break;
        pipeline->loop_count += opcode == BD12_SPV_OP_LOOP_MERGE;
        pipeline->control_barrier_count +=
            opcode == BD12_SPV_OP_CONTROL_BARRIER;
        at += length;
    }
    return pipeline;
}

/* Bindless index robustness. D3D12 leaves a resource-heap index past the heap undefined, and NVIDIA's D3D12 driver
 * treats it as a 20-bit hardware handle, so a game's stray index samples some descriptor and goes on. Through
 * Vulkan descriptor buffers the same index addresses far outside the descriptor buffer and the waves stall:
 * Pragmata's material pass reads texture index 0x80010004 at the title and hung the GPU (Xid 109). Every uint index
 * into a runtime array of textures or samplers is therefore clamped to the D3D12 heap maximum (umin with 999,999:
 * valid indices are unchanged; one ALU op per access, buffer arrays are left alone). BEER_BD12_HEAP_CLAMP=0 turns it
 * off. Returns a malloc'd module (and its size) or NULL when nothing needs changing. */
int bd12_heap_clamp_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("BEER_BD12_HEAP_CLAMP"); on = !(v && *v == '0'); }
    return on;
}

/* BEER_BD12_HEAP_CLAMP_BUFFERS=1 (opt-in, per game): the clamp also covers runtime arrays of buffer blocks (the SSBO/UBO heap
 * arrays) and the index into the heap's offset/size table (a lone SSBO whose only member is a runtime array of
 * uvec2, indexed with 2 * slot). RE8's ray-traced shadow pass eca0c15f9fa350f2 picks vertex/index buffers by an index
 * read from hit data; a stray index there addresses far outside the descriptor buffer (Xid 109 at 1.3x).
 * Not a default: tried 2026-12-26, PBZ's material pipelines then took 132 s of driver time after a level load (up to
 * 24 s each, again on the fifth launch) instead of 8.5 s, and meshes stayed missing for over a minute. */
static int heap_clamp_buffers(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("BEER_BD12_HEAP_CLAMP_BUFFERS");
        on = v && *v == '1';
    }
    return on;
}
/* An access chain whose index must be clamped: returns the operand position of that index (4: descriptor array
 * element, 5: offset/size table entry), or 0. */
static uint32_t clamp_site(const uint32_t *in, size_t i, uint32_t id_bound, const uint8_t *flags,
                           const uint32_t *id_type, uint32_t uint_id)
{
    const uint32_t op = in[i] & 0xffffu, wc = in[i] >> 16;
    if ((op != 65 && op != 66) || wc < 5 || !uint_id || in[i + 3] > id_bound) return 0;
    if ((flags[in[i + 3]] & 2) && in[i + 4] <= id_bound && id_type[in[i + 4]] == uint_id) return 4;
    if ((flags[in[i + 3]] & 32) && wc >= 6 && in[i + 5] <= id_bound && id_type[in[i + 5]] == uint_id) return 5;
    return 0;
}

uint32_t *bd12_spv_heap_clamp(const uint32_t *in, size_t bytes, size_t *out_bytes)
{
    if (!bd12_heap_clamp_enabled() || bytes < 20 || (bytes & 3) || in[0] != 0x07230203u) return NULL;
    const int buffers = heap_clamp_buffers();
    const size_t n = bytes / 4;
    const uint32_t id_bound = in[3];
    uint32_t uint_id = 0, glsl_id = 0, rta[64], nrta = 0, rta_ptr[64], nrta_ptr = 0;
    uint32_t tab_rta[8], ntab_rta = 0, tab_struct[8], ntab_struct = 0, tab_ptr[8], ntab_ptr = 0;
    size_t annot_end = 0, types_end = 0;
    uint32_t *id_type = calloc(id_bound + 1, sizeof(uint32_t));
    uint8_t *flags = calloc(id_bound + 1, 1);   /* 1 type, 2 descriptor array variable, 4 decorated NonUniform,
                                                    8 image/sampler type (with buffers: or struct), 16 uvec2 type,
                                                    32 offset/size table variable */
    if (!id_type || !flags) { free(id_type); free(flags); return NULL; }
    uint32_t sites = 0;
    for (size_t i = 5; i < n;) {
        const uint32_t op = in[i] & 0xffffu, wc = in[i] >> 16;
        if (!wc || i + wc > n) { free(id_type); free(flags); return NULL; }
        if (op == 71 && wc >= 3 && in[i + 2] == 5300 && in[i + 1] <= id_bound) flags[in[i + 1]] |= 4;
        if ((op == 71 || op == 72 || op == 73 || op == 74 || op == 75 || op == 332 || op == 5632 || op == 5633))
            annot_end = i + wc;
        if (op == 54 && !types_end) types_end = i;
        if (op == 11 && wc >= 6 && !memcmp(in + i + 2, "GLSL.std.450", 12)) glsl_id = in[i + 1];   /* OpExtInstImport */
        if (op == 21 && wc >= 4 && in[i + 2] == 32 && in[i + 3] == 0 && !uint_id) uint_id = in[i + 1];
        if (op == 29 && nrta < 64 && in[i + 2] <= id_bound && (flags[in[i + 2]] & 8)) rta[nrta++] = in[i + 1];
        if ((op == 25 || op == 26 || op == 27) && in[i + 1] <= id_bound) flags[in[i + 1]] |= 8;   /* image/sampler types */
        if (buffers) {
            if (op == 23 && wc >= 4 && uint_id && in[i + 2] == uint_id && in[i + 3] == 2 && in[i + 1] <= id_bound)
                flags[in[i + 1]] |= 16;
            if (op == 29 && ntab_rta < 8 && in[i + 2] <= id_bound && (flags[in[i + 2]] & 16)) tab_rta[ntab_rta++] = in[i + 1];
            if (op == 30 && in[i + 1] <= id_bound) {
                flags[in[i + 1]] |= 8;   /* buffer block: a runtime array of these is a heap array */
                if (wc == 3 && ntab_struct < 8)
                    for (uint32_t k = 0; k < ntab_rta; ++k)
                        if (in[i + 2] == tab_rta[k]) { tab_struct[ntab_struct++] = in[i + 1]; break; }
            }
            if (op == 32 && wc >= 4 && ntab_ptr < 8)
                for (uint32_t k = 0; k < ntab_struct; ++k)
                    if (in[i + 3] == tab_struct[k]) { tab_ptr[ntab_ptr++] = in[i + 1]; break; }
            if (op == 59 && wc >= 4 && in[i + 2] <= id_bound)
                for (uint32_t k = 0; k < ntab_ptr; ++k)
                    if (in[i + 1] == tab_ptr[k]) { flags[in[i + 2]] |= 32; break; }
        }
        if (op == 32 && wc >= 4)
            for (uint32_t k = 0; k < nrta; ++k)
                if (in[i + 3] == rta[k] && nrta_ptr < 64) { rta_ptr[nrta_ptr++] = in[i + 1]; break; }
        if (op >= 19 && op <= 39 && wc >= 2 && in[i + 1] <= id_bound) flags[in[i + 1]] |= 1;
        if (op == 59 && wc >= 4 && in[i + 2] <= id_bound)
            for (uint32_t k = 0; k < nrta_ptr; ++k)
                if (in[i + 1] == rta_ptr[k]) { flags[in[i + 2]] |= 2; break; }
        if (wc >= 3 && in[i + 1] <= id_bound && (flags[in[i + 1]] & 1) && in[i + 2] <= id_bound && !(op >= 19 && op <= 39))
            id_type[in[i + 2]] = in[i + 1];
        if (clamp_site(in, i, id_bound, flags, id_type, uint_id)) ++sites;
        i += wc;
    }
    if (!sites || !uint_id || !annot_end || !types_end || annot_end > types_end) {
        free(id_type); free(flags); return NULL;
    }
    uint32_t bound = id_bound;
    const uint32_t c_max = bound++;
    const uint32_t c_max2 = buffers ? bound++ : 0;   /* the offset/size table is indexed with 2 * slot */
    const int add_import = !glsl_id;   /* no GLSL.std.450 yet: import it (before OpMemoryModel) */
    if (add_import) glsl_id = bound++;
    uint32_t *out = malloc((n + 8 + 6 + (size_t)sites * (7 + 3)) * 4);   /* per site: 7 new words, 3 decoration */
    if (!out) { free(id_type); free(flags); return NULL; }
    size_t o = 0;
    memcpy(out, in, 5 * 4);
    o = 5;
    /* NonUniform decorations for the new indices go right after the existing annotations: count them first. */
    uint32_t nu_sites = 0;
    for (size_t i = 5; i < n;) {
        const uint32_t wc = in[i] >> 16;
        const uint32_t pos = clamp_site(in, i, id_bound, flags, id_type, uint_id);
        if (pos && (flags[in[i + pos]] & 4)) ++nu_sites;
        i += wc;
    }
    const uint32_t next_sel = bound;   /* one new id per site, in site order */
    for (size_t i = 5; i < n;) {
        const uint32_t op = in[i] & 0xffffu, wc = in[i] >> 16;
        const uint32_t pos = clamp_site(in, i, id_bound, flags, id_type, uint_id);
        if (op == 14 && add_import) {
            out[o++] = (6u << 16) | 11; out[o++] = glsl_id;
            memcpy(out + o, "GLSL.std.450\0\0\0", 16); o += 4;
        }
        if (i == types_end) {
            out[o++] = (4u << 16) | 43; out[o++] = uint_id; out[o++] = c_max; out[o++] = 999999u;
            if (buffers) { out[o++] = (4u << 16) | 43; out[o++] = uint_id; out[o++] = c_max2; out[o++] = 1999999u; }
        }
        if (pos) {
            const uint32_t sel = bound++;   /* OpExtInst UMin (GLSL.std.450 #38) */
            out[o++] = (7u << 16) | 12; out[o++] = uint_id; out[o++] = sel; out[o++] = glsl_id; out[o++] = 38;
            out[o++] = in[i + pos]; out[o++] = pos == 4 ? c_max : c_max2;
            memcpy(out + o, in + i, pos * 4); o += pos;
            out[o++] = sel;
            if (wc > pos + 1) { memcpy(out + o, in + i + pos + 1, (wc - pos - 1) * 4); o += wc - pos - 1; }
        } else {
            memcpy(out + o, in + i, wc * 4); o += wc;
        }
        if (i + wc == annot_end && nu_sites) {   /* the decorations, predicting each site's sel id */
            uint32_t s = next_sel;
            for (size_t j = 5; j < n;) {
                const uint32_t wc2 = in[j] >> 16;
                const uint32_t pos2 = clamp_site(in, j, id_bound, flags, id_type, uint_id);
                if (pos2) {
                    if (flags[in[j + pos2]] & 4) { out[o++] = (3u << 16) | 71; out[o++] = s; out[o++] = 5300; }
                    ++s;
                }
                j += wc2;
            }
        }
        i += wc;
    }
    free(id_type); free(flags);
    out[3] = bound;
    *out_bytes = o * 4;
    return out;
}

/* Diagnostic BEER_SPV_FMINMAX=1: GLSL.std.450 NMin/NMax/NClamp (NaN-aware, how DXIL min/max/clamp are translated)
 * become FMin/FMax/FClamp, in place. They differ only for NaN operands: measures what the NaN handling costs. */
static uint32_t spv_fminmax(uint32_t *w, size_t n)
{
    uint32_t glsl = 0, changed = 0;
    for (size_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xffffu, wc = w[i] >> 16;
        if (!wc || i + wc > n) break;
        if (op == 11 && wc >= 6 && !memcmp(w + i + 2, "GLSL.std.450", 12)) glsl = w[i + 1];
        if (op == 12 && wc >= 5 && glsl && w[i + 3] == glsl) {
            const uint32_t e = w[i + 4];
            if (e == 79) { w[i + 4] = 37; ++changed; }        /* NMin -> FMin */
            else if (e == 80) { w[i + 4] = 40; ++changed; }   /* NMax -> FMax */
            else if (e == 81) { w[i + 4] = 43; ++changed; }   /* NClamp -> FClamp */
        }
        i += wc;
    }
    return changed;
}
static int fminmax_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("BEER_SPV_FMINMAX");
        on = v && *v == '1';
        if (on) fprintf(stderr, "[BD12] BEER_SPV_FMINMAX=1: NMin/NMax/NClamp -> FMin/FMax/FClamp in every shader (diagnostic)\n");
    }
    return on;
}

/* BEER_BD12_SPV_HASH_LOG=<file> (diagnostic): one line per final shader module ("M <hash> <bytes>") and per pipeline
 * creation ("P <kind> <combined module hash> <us>"), to see whether repeat runs hand the driver the same code (its
 * shader disk cache only hits on identical input) and which creations compile instead of hitting the cache. */
static FILE *spv_hash_file(void)
{
    static FILE *f;
    static int state;   /* 0 unknown, 1 on, 2 off */
    if (!state) {
        const char *path = getenv("BEER_BD12_SPV_HASH_LOG");
        f = path && *path ? fopen(path, "a") : NULL;
        if (f) setvbuf(f, NULL, _IOLBF, 0);
        state = f ? 1 : 2;
    }
    return state == 1 ? f : NULL;
}
static __thread uint64_t t_spv_combined;
static uint64_t spv_fnv(const void *data, size_t bytes)
{
    const uint8_t *b = data;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < bytes; ++i) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}
uint64_t bd12_spv_hash_now_ns(void)
{
    if (!spv_hash_file()) return 0;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
void bd12_spv_hash_pipeline(const char *kind, uint64_t start_ns)
{
    FILE *f = spv_hash_file();
    if (!f || !start_ns) return;
    const uint64_t us = (bd12_spv_hash_now_ns() - start_ns) / 1000u;
    fprintf(f, "P %s %016llx %llu %llu %ld\n", kind, (unsigned long long)t_spv_combined, (unsigned long long)us,
            (unsigned long long)(start_ns / 1000u), (long)syscall(SYS_gettid));
    t_spv_combined = 0;
}

/* vkCreateShaderModule with the bindless index clamp applied (the original module if the driver rejects it). */
VkResult bd12_create_shader_module(BD12Device *device, const uint32_t *code, size_t bytes, VkShaderModule *module)
{
    size_t patched_bytes = 0;
    uint32_t *patched = bd12_spv_heap_clamp(code, bytes, &patched_bytes);
    if (fminmax_on()) {
        if (!patched && (patched = malloc(bytes))) { memcpy(patched, code, bytes); patched_bytes = bytes; }
        if (patched) {
            static _Atomic uint64_t total, modules;
            const uint64_t t = atomic_fetch_add(&total, spv_fminmax(patched, patched_bytes / 4));
            const uint64_t m = atomic_fetch_add(&modules, 1) + 1;
            if (!(m & (m - 1)) && m >= 64)
                fprintf(stderr, "[BD12] FMINMAX: %llu modules, %llu min/max/clamp rewritten\n", (unsigned long long)m,
                        (unsigned long long)t);
        }
    }
    VkShaderModuleCreateInfo info = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                      .codeSize = patched ? patched_bytes : bytes, .pCode = patched ? patched : code };
    if (spv_hash_file()) {
        const uint64_t h = spv_fnv(info.pCode, info.codeSize);
        t_spv_combined = t_spv_combined * 31u + h;
        fprintf(spv_hash_file(), "M %016llx %zu\n", (unsigned long long)h, info.codeSize);
    }
    VkResult r = device->vk.CreateShaderModule(device->device, &info, NULL, module);
    if (patched && r != VK_SUCCESS) {
        static _Atomic int warned;
        if (!atomic_exchange(&warned, 1)) fprintf(stderr, "[BD12] heap-index clamp: module rejected (%d), using the original\n", (int)r);
        info.codeSize = bytes; info.pCode = code;
        r = device->vk.CreateShaderModule(device->device, &info, NULL, module);
    }
    free(patched);
    return r;
}
