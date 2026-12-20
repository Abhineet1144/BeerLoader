/* Beer shader compiler (BSC): Beer's own DXIL -> SPIR-V translator (experimental).
 *
 * Enabled with BEER_SHADER_TRANSLATOR=beer (falls back to dxil-spirv for shaders it cannot translate) or
 * =beer-strict (no fallback: such shaders fail, so gaps show). Translates root-signature shaders
 * (BeerD3D12RootLayout, mutable heap model) for vertex, pixel and compute stages. */
#ifndef BEER_BSC_H
#define BEER_BSC_H

#include <stddef.h>
#include <stdint.h>

#include "d3d12_shader_translator.h"

enum { BSC_MODE_OFF = 0, BSC_MODE_FALLBACK = 1, BSC_MODE_STRICT = 2 };
/* BEER_SHADER_TRANSLATOR: off (default), beer, beer-strict */
int bsc_mode(void);

/* Translates a DXIL container for `layout`. Returns 1 and fills out->spirv (malloc'd) on success; 0 with a reason in
 * `error` when the shader uses something BSC does not support yet. */
int bsc_translate_rs(const uint8_t *container, size_t size, const BeerD3D12RootLayout *layout,
                     BeerD3D12TranslatedShader *out, char *error, size_t error_size);
/* A mesh pipeline's pixel shader, linked to its mesh shader's outputs. */
int bsc_translate_rs_linked(const uint8_t *container, size_t size, const BeerD3D12RootLayout *layout,
                            const uint8_t *mesh_shader, size_t mesh_shader_size, BeerD3D12TranslatedShader *out,
                            char *error, size_t error_size);

/* ---- DXR libraries ----
 * Entry points of a lib_6_x library, translated one at a time in the binding model of Beer's DXR pipelines
 * (beer_d3d12_dxil_translate_library): set-0 descriptors numbered per pipeline, the heap mirror as set 1 (one array per
 * class) with heap indices in push words, and the local root signature in the shader record. The caller answers each
 * resource through `resolve` (the same assignment dxil-spirv's remappers make, so both translators agree on a pipeline's
 * layout). */
typedef struct BscLibQuery {
    uint32_t cls;                 /* 0 SRV, 1 UAV, 2 CBV, 3 sampler */
    uint32_t kind;                /* DXIL resource kind (BSC_RK_*) */
    uint32_t space, reg, range;   /* range: descriptors (UINT32_MAX unbounded); heap accesses: all ones */
    int heap;                     /* SM 6.6 ResourceDescriptorHeap / SamplerDescriptorHeap access */
    int local_table;              /* a register of a local root signature descriptor table */
} BscLibQuery;
enum { BSC_LB_SET = 1,            /* set/binding: one descriptor (count 1) or an array of `count` */
       BSC_LB_HEAP = 2 };         /* set/binding array, element push[push_word] + offset (+ the shader's index) */
typedef struct BscLibBind {
    uint32_t mode, set, binding, count;
    uint32_t push_word;           /* BSC_LB_HEAP: the push word with the base slot (UINT32_MAX: none, local tables) */
    uint32_t offset;
    int ssbo;                     /* raw / structured buffer as a storage buffer (else a texel buffer: unsupported) */
} BscLibBind;
typedef int (*BscLibResolve)(void *user, const BscLibQuery *q, BscLibBind *out);
typedef struct BscLibContext {
    BscLibResolve resolve;
    void *user;
    uint32_t push_words;          /* u32 push constants (RT_PUSH_WORDS) */
    const BeerD3D12LocalParam *local;   /* the entry point's local root signature */
    uint32_t local_count;
    uint32_t sbt_log2;            /* local table handles: heap index = low word >> sbt_log2 */
} BscLibContext;
/* Names and kinds of a library's entry points; returns the count (0: not a library). names[i] is the demangled
 * export name, kinds[i] the DXIL shader kind (7 raygen, 8 intersection, 9 any hit, 10 closest hit, 11 miss, 12
 * callable). */
uint32_t bsc_library_exports(const uint8_t *container, size_t size, char (*names)[128], uint32_t *kinds, uint32_t max);
/* Translates export `name` (demangled). Returns 1 and a malloc'd module in *spirv. */
int bsc_translate_library_entry(const uint8_t *container, size_t size, const char *name, const BscLibContext *ctx,
                                uint8_t **spirv, size_t *spirv_size, char *error, size_t error_size);

/* BEER_BSC_ONLY / BEER_BSC_SKIP hash lists (bisecting); BEER_BSC_LOG=1 logs each translated shader. */
int bsc_wants(uint64_t shader_hash);
void bsc_log_translated(uint64_t shader_hash, size_t spirv_size);
extern __thread int bsc_last_flat;   /* the last translation on this thread used the state-machine fallback */

/* Counters for the log: translated / fell back, and the most common reasons. */
void bsc_note_result(int ok, const char *reason);
void bsc_print_stats(void);

#endif
