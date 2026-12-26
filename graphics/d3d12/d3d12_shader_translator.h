#ifndef BEER_D3D12_SHADER_TRANSLATOR_H
#define BEER_D3D12_SHADER_TRANSLATOR_H

#include <stddef.h>
#include <stdint.h>

#define BEER_D3D12_MAX_SHADER_DESCRIPTORS 128

typedef enum BeerD3D12ShaderDescriptorType {
    BEER_D3D12_SHADER_DESCRIPTOR_SRV = 0,
    BEER_D3D12_SHADER_DESCRIPTOR_UAV = 1,
    BEER_D3D12_SHADER_DESCRIPTOR_CBV = 2,
    BEER_D3D12_SHADER_DESCRIPTOR_SAMPLER = 3
} BeerD3D12ShaderDescriptorType;

typedef enum BeerD3D12ShaderResourceType {
    BEER_D3D12_SHADER_RESOURCE_NONE = 0,
    BEER_D3D12_SHADER_RESOURCE_BUFFER = 1,
    BEER_D3D12_SHADER_RESOURCE_TEXTURE_1D = 2,
    BEER_D3D12_SHADER_RESOURCE_TEXTURE_2D = 3,
    BEER_D3D12_SHADER_RESOURCE_TEXTURE_2D_MS = 4,
    BEER_D3D12_SHADER_RESOURCE_TEXTURE_3D = 5,
    BEER_D3D12_SHADER_RESOURCE_TEXTURE_CUBE = 6,
    BEER_D3D12_SHADER_RESOURCE_TEXTURE_1D_ARRAY = 7,
    BEER_D3D12_SHADER_RESOURCE_TEXTURE_2D_ARRAY = 8,
    BEER_D3D12_SHADER_RESOURCE_TEXTURE_2D_MS_ARRAY = 9,
    BEER_D3D12_SHADER_RESOURCE_TEXTURE_CUBE_ARRAY = 10,
    BEER_D3D12_SHADER_RESOURCE_ACCEL = 11          /* ray tracing acceleration structure */
} BeerD3D12ShaderResourceType;

typedef struct BeerD3D12ShaderDescriptor {
    uint32_t type;
    uint32_t register_space;
    uint32_t register_index;
    uint32_t resource_type;
    uint32_t resource_data_type;
    uint32_t flags;
    uint32_t count;
    uint32_t set;
    uint32_t binding;
    /* Bindless: the resource is an array indexed into the whole descriptor
     * heap (set 1 of the pipeline layout) instead of owning a set-0 binding.
     * push_word is the push-constant word that carries the heap index of the
     * array's first element; heap_class selects the heap-mirror binding
     * (0 sampled image, 1 storage image, 2 uniform texel, 3 storage texel). */
    uint32_t bindless;
    uint32_t push_word;
    uint32_t heap_class;
    /* A raw or structured buffer bound as a Vulkan storage buffer instead of a texel buffer: shaders that access
     * them in ways texel buffers cannot express (64-bit raw loads and stores) are translated this way. */
    uint32_t ssbo;
} BeerD3D12ShaderDescriptor;

/* Process-wide binding numbers of DXR libraries (BEER_BD12_RT_LIBRARIES=1 and the other stable-code switches): one block
 * per kind of descriptor, so that one fixed Vulkan layout fits every library (graphics/d3d12v/bd12_rtpipe.c). */
#define BEER_RT_BLOCK 32u
enum { BEER_RT_CBV, BEER_RT_SRV_IMAGE, BEER_RT_SRV_TEXEL, BEER_RT_SRV_SSBO, BEER_RT_ACCEL, BEER_RT_UAV_IMAGE, BEER_RT_UAV_TEXEL,
       BEER_RT_UAV_SSBO, BEER_RT_SAMPLER, BEER_RT_BLOCKS };

typedef struct BeerD3D12TranslatedShader {
    uint8_t *spirv;
    size_t spirv_size;
    BeerD3D12ShaderDescriptor descriptors[BEER_D3D12_MAX_SHADER_DESCRIPTORS];
    uint32_t descriptor_count;
    uint64_t shader_hash;
    uint64_t root_layout_hash;   /* nonzero: translated for a root signature (beer_d3d12_translate_shader_rs) */
} BeerD3D12TranslatedShader;

/* Root-signature layout for root-signature translation: the root arguments are passed as push constants, laid out
 * as `descriptor_count` 64-bit GPU addresses (root CBV/SRV/UAV, in push_index order) followed by `word_count`
 * 32-bit words (each table's first heap index, root constants, and one word kept zero for direct heap access).
 * Descriptor tables are read straight from the bindless heap mirror (set 1); static samplers stay set-0 bindings. */
#define BEER_ROOT_TABLE 0u
#define BEER_ROOT_CONSTANTS 1u
#define BEER_ROOT_CBV 2u
#define BEER_ROOT_SRV 3u
#define BEER_ROOT_UAV 4u
typedef struct {
    uint32_t type;               /* BEER_D3D12_SHADER_DESCRIPTOR_* (SRV, UAV, CBV, SAMPLER) */
    uint32_t count;              /* UINT32_MAX = unbounded */
    uint32_t base_register, space;
    uint32_t offset;             /* descriptors from the table start (appended ranges resolved) */
} BeerD3D12RootRange;
typedef struct {
    uint32_t type;               /* BEER_ROOT_* */
    uint32_t visibility;         /* D3D12_SHADER_VISIBILITY */
    uint32_t shader_register, space, dword_count;
    const BeerD3D12RootRange *ranges;
    uint32_t range_count;
    uint32_t push_index;         /* descriptor slot (CBV/SRV/UAV) or first word (table, constants) */
} BeerD3D12RootParam;
typedef struct {
    uint32_t param_count;
    BeerD3D12RootParam params[64];
    uint32_t static_count;
    uint32_t static_register[64], static_space[64];
    uint32_t descriptor_count, word_count, zero_word;
    /* Where heap descriptors live. BEER_HEAP_MODEL_CLASSES: set 1, one array per class (bindings 0-5, samplers 5),
     * static samplers in set 0 at translator-assigned bindings. BEER_HEAP_MODEL_MUTABLE: set 0 binding 0 is one
     * mutable-type array for the CBV/SRV/UAV heap, set 1 binding 0 the sampler heap, set 2 binding i static
     * sampler i (immutable). */
    uint32_t heap_model;
    uint32_t accel_in_heap;      /* MUTABLE model: the mutable array also holds acceleration structures (TLAS SRVs) */
    uint32_t ssbo_heap;          /* MUTABLE model: raw/structured views are SSBOs; set 3 binding 0 holds per-slot
                                  * {offset, size} (16-byte records) and the UAV counter address (bytes 8-15);
                                  * 4 = split raw/typed: heap SSBOs are read from set 4 binding 0 instead of set 0 */
    uint32_t ssbo_alignment;     /* the SSBO base alignment the offsets correct for */
    uint32_t cbv_push_set;       /* nonzero: root CBVs are uniform buffers in this (push-descriptor) set, binding =
                                  * the parameter's push_index; 0: GPU addresses in the push block */
    uint32_t sampler_table_set;  /* nonzero: sampler tables are their own sets, starting at this set index (the Nth
                                  * sampler table of the signature is set sampler_table_set + N). Each is
                                  * BEER_SAMPLER_TABLE_SLOTS single sampler bindings placed at the table's start in
                                  * the sampler heap, so binding = the sampler's offset in its table and the shader
                                  * needs no computed index. On NVIDIA a dispatch whose shader indexes a sampler
                                  * array dynamically costs ~2.6 us of GPU time even when it is empty (0.24 us with
                                  * a fixed binding). 0: samplers are read from the heap array (set 1). */
    uint64_t hash;               /* of everything above that affects translation */
} BeerD3D12RootLayout;
#define BEER_SAMPLER_TABLE_SETS 4u
#define BEER_SAMPLER_TABLE_SLOTS 32u
/* Which sampler-table set root parameter `param` uses (0..BEER_SAMPLER_TABLE_SETS-1), or -1: not a sampler table,
 * or sampler table sets are off. A sampler past BEER_SAMPLER_TABLE_SLOTS in its table still reads the heap array. */
static inline int beer_root_sampler_table_ordinal(const BeerD3D12RootLayout *rl, uint32_t param)
{
    if (!rl || !rl->sampler_table_set || param >= rl->param_count) return -1;
    int ordinal = -1;
    for (uint32_t i = 0; i <= param; ++i) {
        const BeerD3D12RootParam *p = &rl->params[i];
        if (p->type != 0u /* BEER_ROOT_TABLE */ || !p->range_count) continue;
        int fits = 1;
        for (uint32_t r = 0; r < p->range_count; ++r) {
            const BeerD3D12RootRange *rr = &p->ranges[r];
            if (rr->type != 3u /* BEER_D3D12_SHADER_DESCRIPTOR_SAMPLER */) fits = 0;
        }
        if (!fits) { if (i == param) return -1; continue; }
        ++ordinal;
        if (i == param) return ordinal < (int)BEER_SAMPLER_TABLE_SETS ? ordinal : -1;
    }
    return -1;
}
#define BEER_HEAP_MODEL_CLASSES 0u
#define BEER_HEAP_MODEL_MUTABLE 1u

/* Like beer_d3d12_translate_shader for a DXIL shader, translated for `layout` (see BeerD3D12RootLayout). Returns
 * NULL when the shader cannot use root-signature translation (DXBC, UAV counters, acceleration structures, ...);
 * the caller then uses beer_d3d12_translate_shader. Cached per (shader, layout). */
const BeerD3D12TranslatedShader *beer_d3d12_translate_shader_rs(
    const uint8_t *dxbc, size_t dxbc_size, uint64_t shader_hash, const BeerD3D12RootLayout *layout);
/* A mesh pipeline's pixel shader: inputs linked to `mesh_shader`'s outputs by semantic (locations, per-primitive). */
const BeerD3D12TranslatedShader *beer_d3d12_translate_shader_rs_linked(
    const uint8_t *dxbc, size_t dxbc_size, uint64_t shader_hash, const BeerD3D12RootLayout *layout,
    const uint8_t *mesh_shader, size_t mesh_shader_size);

/* Automatically scans DXBC resource declarations and translates the shader to
 * Vulkan SPIR-V. Each D3D register receives a deterministic descriptor binding
 * in set zero. Results are cached by shader hash and bytecode identity. */
void beer_d3d12_translator_stats(void);
const BeerD3D12TranslatedShader *beer_d3d12_translate_shader(
    const uint8_t *dxbc, size_t dxbc_size, uint64_t shader_hash);

/* Returns a human-readable reason for the most recent translation failure on
 * the calling thread. The returned pointer remains valid until the next call. */
const char *beer_d3d12_shader_translation_error(void);

/* Releases the process-wide translation cache during final teardown/tests. */
void beer_d3d12_shader_translator_destroy(void);

/* One parameter of a DXR local root signature, i.e. the shader-record arguments that follow the 32-byte shader
 * identifier, in declaration order (the order fixes each argument's offset in the record). */
typedef struct BeerD3D12LocalRange {
    uint32_t resource_class;      /* 0 SRV, 1 UAV, 2 CBV, 3 sampler */
    uint32_t space, base_register, count;   /* count UINT32_MAX = unbounded */
    uint32_t offset;              /* descriptors from the table start (APPEND already resolved) */
} BeerD3D12LocalRange;
#define BEER_D3D12_LOCAL_MAX_RANGES 8
typedef struct BeerD3D12LocalParam {
    uint32_t kind;                /* 0 root constants, 1 root descriptor, 2 descriptor table */
    uint32_t resource_class;      /* root descriptor: 0 SRV, 1 UAV, 2 CBV */
    uint32_t space, reg, words;   /* constants: words = 32-bit values */
    uint32_t range_count;         /* descriptor table */
    BeerD3D12LocalRange ranges[BEER_D3D12_LOCAL_MAX_RANGES];
} BeerD3D12LocalParam;

#endif
