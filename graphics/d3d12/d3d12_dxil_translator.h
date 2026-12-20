#ifndef BEER_D3D12_DXIL_TRANSLATOR_H
#define BEER_D3D12_DXIL_TRANSLATOR_H

#include "d3d12_shader_translator.h"

/* Nonzero when a DXBC container carries a DXIL (shader model 6) program. */
int beer_d3d12_is_dxil(const uint8_t *dxbc, size_t size);
/* Nonzero when dxil-spirv can be loaded, i.e. DXIL (shader model 6) shaders can be translated. */
int beer_d3d12_dxil_available(void);
/* File the dxil-spirv library was loaded from (NULL when unavailable): part of the shader disk-cache key. */
const char *beer_d3d12_dxil_library_path(void);

/* Device shader capabilities that change the generated SPIR-V (vkd3d-proton's target extensions). Set once before
 * the first translation; part of the shader disk-cache key. */
typedef struct BeerD3D12DxilCaps {
    int scalar_block_layout;    /* scalarBlockLayout: vectorized SSBO access with scalar alignment */
    int raw_access_chains;      /* VK_NV_raw_access_chains: SSBO access with explicit byte offsets and alignment */
    uint32_t vendor_id;         /* PCI vendor: NVIDIA (0x10de) needs conservative SSBO vectorization, AMD (0x1002)
                                 * bounds-checks SSBO access per component */
    int barycentrics;           /* VK_KHR_fragment_shader_barycentric: SV_Barycentrics as BaryCoordKHR */
    int native_16bit;           /* shaderFloat16 + shaderInt16 + 16-bit storage: min precision may run as real 16-bit */
} BeerD3D12DxilCaps;
void beer_d3d12_dxil_set_caps(const BeerD3D12DxilCaps *caps);
/* Key of the current caps (0 when unset). */
uint64_t beer_d3d12_dxil_caps_key(void);

/* Translates a DXIL container with dxil-spirv. `stage_namespace` is the binding
 * namespace (0 compute, 1 vertex, 2 pixel, ...) used to number descriptors.
 * Fills out->spirv (malloc'd), spirv_size and the descriptor list. */
int beer_d3d12_dxil_translate(const uint8_t *container, size_t size,
                              uint32_t stage_namespace,
                              BeerD3D12TranslatedShader *out);
/* The same for a root-signature layout (BeerD3D12RootLayout): 0 when the shader needs something it cannot
 * express that way. */
int beer_d3d12_dxil_translate_rs(const uint8_t *container, size_t size, uint32_t stage_namespace,
                                 const BeerD3D12RootLayout *layout, BeerD3D12TranslatedShader *out);
/* A pixel shader of a mesh pipeline: its inputs take the locations and per-primitive flags of `mesh_shader`'s outputs
 * (matched by semantic, as D3D12 links the stages). */
int beer_d3d12_dxil_translate_rs_linked(const uint8_t *container, size_t size, uint32_t stage_namespace,
                                        const BeerD3D12RootLayout *layout, const uint8_t *mesh_shader,
                                        size_t mesh_shader_size, BeerD3D12TranslatedShader *out);
/* Identity of a mesh shader's output linkage (0: none); translations made with it are cached under it. */
uint64_t beer_d3d12_dxil_stage_link_hash(const uint8_t *mesh_shader, size_t mesh_shader_size);

/* One translated ray tracing entry point (raygen, miss, hit, intersection, callable). */
typedef struct BeerD3D12RtShader {
    char name[128];              /* demangled export name, e.g. "RG_Main" */
    uint32_t stage;              /* dxil_spv_shader_stage value (8 closest hit, 9 miss, 10 any hit, 11 raygen, ...) */
    uint8_t *spirv;              /* malloc'd */
    size_t spirv_size;
    int uses_heap;               /* reads a local-root-signature descriptor table: needs the heap mirror (set 1) */
} BeerD3D12RtShader;

/* Local root signature of an entry point (by its name inside the library), or NULL when it has none. */
typedef const BeerD3D12LocalParam *(*BeerD3D12LocalSigLookup)(void *user, const char *entry, uint32_t *count);

/* Translates the entry points of a DXIL library. `local_sig` (may be NULL) gives each entry point's local root
 * signature: its arguments are read from the shader record (dxil-spirv add_local_root_*). Descriptors are collected into `shared` (one binding space for the
 * whole pipeline: the same register always gets the same binding, bindless arrays the same push word), so every shader
 * of a state object can use one pipeline layout. `max` entries of `out` are filled; *count receives how many. */
int beer_d3d12_dxil_translate_library(const uint8_t *container, size_t size, BeerD3D12TranslatedShader *shared,
                                      BeerD3D12RtShader *out, uint32_t max, uint32_t *count,
                                      BeerD3D12LocalSigLookup local_sig, void *local_user);

/* The same with BSC only (no dxil-spirv fallback): 0 with the reason in `error` when an entry point is not supported.
 * beer_d3d12_dxil_translate_library tries it first under BEER_SHADER_TRANSLATOR=beer / beer-strict. */
int beer_d3d12_bsc_translate_library(const uint8_t *container, size_t size, BeerD3D12TranslatedShader *shared,
                                     BeerD3D12RtShader *out, uint32_t max, uint32_t *count,
                                     BeerD3D12LocalSigLookup local_sig, void *local_user, char *error, size_t error_size);

#endif
