#ifndef BD12_H
#define BD12_H

/* BD12: GPU-resident D3D12-on-Vulkan core (vkd3d-style 1:1 mapping).
 *
 *   ID3D12Device          -> BD12Device       (shared Vulkan 1.3 device)
 *   ID3D12Heap            -> BD12Heap         (VkDeviceMemory)
 *   ID3D12Resource        -> BD12Buffer       (VkBuffer bound into a heap)
 *   GPU virtual address   -> VkBuffer device address + sorted VA table
 *   ID3D12Fence           -> BD12Fence        (timeline VkSemaphore)
 *   ID3D12CommandQueue    -> BD12Queue        (vkQueueSubmit2, one per Execute)
 *   ID3D12CommandAllocator-> BD12CmdAllocator (VkCommandPool)
 *   ID3D12GraphicsCommandList -> BD12CmdList  (VkCommandBuffer recorded at
 *                                              call time, no snapshots)
 *
 * This layer is host-ABI C with no COM; the COM vtables are a thin shim added
 * on top in a later milestone. */

#include "vulkan_context.h"
#include "d3d12_shader_translator.h"
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

/* D3D12_RESOURCE_STATES values (identical numeric encoding). */
enum {
    BD12_STATE_COMMON = 0,
    BD12_STATE_VERTEX_AND_CONSTANT_BUFFER = 0x1,
    BD12_STATE_INDEX_BUFFER = 0x2,
    BD12_STATE_RENDER_TARGET = 0x4,
    BD12_STATE_UNORDERED_ACCESS = 0x8,
    BD12_STATE_DEPTH_WRITE = 0x10,
    BD12_STATE_DEPTH_READ = 0x20,
    BD12_STATE_NON_PIXEL_SHADER_RESOURCE = 0x40,
    BD12_STATE_PIXEL_SHADER_RESOURCE = 0x80,
    BD12_STATE_STREAM_OUT = 0x100,
    BD12_STATE_INDIRECT_ARGUMENT = 0x200,
    BD12_STATE_COPY_DEST = 0x400,
    BD12_STATE_COPY_SOURCE = 0x800,
    BD12_STATE_RESOLVE_DEST = 0x1000,
    BD12_STATE_RESOLVE_SOURCE = 0x2000,
    BD12_STATE_DEPTH_READ_STENCIL_WRITE = 0x4000,   /* BD11: read-only depth (sampleable) with a writable stencil */
    BD12_STATE_GENERIC_READ = 0xac3,
    BD12_STATE_SHADING_RATE_SOURCE = 0x1000000,     /* VRS image read by the rasterizer */
    BD12_STATE_PRESENT = 0
};

/* Enhanced barriers (ID3D12GraphicsCommandList7::Barrier, ID3D12Device10) expressed in the legacy states above, which
 * already carry BD12's Vulkan stage/access/layout mapping (bd12_state_sync, bd12_layout_for_state). */
#define BD12_BARRIER_LAYOUT_UNDEFINED 0xffffffffu
#define BD12_BARRIER_ACCESS_NO_ACCESS 0x80000000u
#define BD12_BARRIER_SYNC_NONE 0u

/* D3D12_BARRIER_LAYOUT -> the D3D12_RESOURCE_STATES whose image layout and accesses it stands for. Queue-specific
 * layouts (DIRECT_QUEUE_*, COMPUTE_QUEUE_*) are their generic counterparts; COMMON/PRESENT/UNDEFINED are COMMON. */
static inline uint32_t bd12_state_for_barrier_layout(uint32_t layout)
{
    switch (layout) {
    case 1: case 19: case 25:  return BD12_STATE_NON_PIXEL_SHADER_RESOURCE | BD12_STATE_PIXEL_SHADER_RESOURCE |
                                      BD12_STATE_COPY_SOURCE;                                   /* GENERIC_READ */
    case 2:                    return BD12_STATE_RENDER_TARGET;
    case 3: case 20: case 26:  return BD12_STATE_UNORDERED_ACCESS;
    case 4:                    return BD12_STATE_DEPTH_WRITE;
    case 5:                    return BD12_STATE_DEPTH_READ;
    case 6: case 21: case 27:  return BD12_STATE_NON_PIXEL_SHADER_RESOURCE | BD12_STATE_PIXEL_SHADER_RESOURCE;
    case 7: case 22: case 28:  return BD12_STATE_COPY_SOURCE;
    case 8: case 23: case 29:  return BD12_STATE_COPY_DEST;
    case 9:                    return BD12_STATE_RESOLVE_SOURCE;
    case 10:                   return BD12_STATE_RESOLVE_DEST;
    case 11:                   return BD12_STATE_SHADING_RATE_SOURCE;
    default:                   return BD12_STATE_COMMON;    /* COMMON/PRESENT, *_QUEUE_COMMON, UNDEFINED, video */
    }
}

/* D3D12_BARRIER_ACCESS -> D3D12_RESOURCE_STATES with the same accesses. COMMON (0) is every access (state COMMON). */
static inline uint32_t bd12_state_for_barrier_access(uint32_t access)
{
    if (!access) return BD12_STATE_COMMON;
    uint32_t state = 0;
    if (access & 0x3u)     state |= BD12_STATE_VERTEX_AND_CONSTANT_BUFFER;   /* VERTEX_BUFFER | CONSTANT_BUFFER */
    if (access & 0x4u)     state |= BD12_STATE_INDEX_BUFFER;
    if (access & 0x8u)     state |= BD12_STATE_RENDER_TARGET;
    if (access & 0x10u)    state |= BD12_STATE_UNORDERED_ACCESS;
    if (access & 0x20u)    state |= BD12_STATE_DEPTH_WRITE;
    if (access & 0x40u)    state |= BD12_STATE_DEPTH_READ;
    if (access & 0x80u)    state |= BD12_STATE_NON_PIXEL_SHADER_RESOURCE | BD12_STATE_PIXEL_SHADER_RESOURCE;
    if (access & 0x100u)   state |= BD12_STATE_STREAM_OUT;
    if (access & 0x200u)   state |= BD12_STATE_INDIRECT_ARGUMENT;   /* INDIRECT_ARGUMENT / PREDICATION */
    if (access & 0x400u)   state |= BD12_STATE_COPY_DEST;
    if (access & 0x800u)   state |= BD12_STATE_COPY_SOURCE;
    if (access & 0x1000u)  state |= BD12_STATE_RESOLVE_DEST;
    if (access & 0x2000u)  state |= BD12_STATE_RESOLVE_SOURCE;
    if (access & 0xc000u)  state |= 0x400000u;                       /* RAYTRACING_ACCELERATION_STRUCTURE read/write */
    if (access & 0x10000u) state |= BD12_STATE_SHADING_RATE_SOURCE;
    return state ? state : BD12_STATE_COMMON;                         /* video accesses: everything */
}

typedef enum {
    BD12_HEAP_DEFAULT = 1,
    BD12_HEAP_UPLOAD = 2,
    BD12_HEAP_READBACK = 3
} BD12HeapType;

typedef struct BD12Device BD12Device;
typedef struct BD12RtPipeline BD12RtPipeline;

typedef struct {
    uint64_t va;
    uint64_t size;
    struct BD12Buffer *buffer;
} BD12VaEntry;

struct BD12Device {
    VkInstance instance;
    VkPhysicalDevice physical_device;
    PFN_vkGetPhysicalDeviceFormatProperties get_format_properties;   /* CheckFeatureSupport(FORMAT_SUPPORT) */
    VkDevice device;
    VkQueue queue;
    uint32_t queue_family;
    uint32_t compute_family, copy_family;
    VkPipelineCache pipeline_cache;      /* persisted under ~/.cache/beer between runs */
    char pipeline_cache_path[512];
    /* What compiled pipelines depend on: vendorID, deviceID, driverVersion and the Vulkan pipelineCacheUUID.
     * ID3D12PipelineLibrary blobs carry it and are refused on another GPU or driver. */
    uint8_t pipeline_identity[28];
    uint32_t pipeline_cache_new;         /* pipelines built since the last save */
    uint64_t pipeline_cache_saved_ms;
    uint64_t pipeline_cache_last_new_ms;   /* when the newest pipeline was built (burst-end saves) */
    uint64_t pipeline_cache_hash;        /* of the data last loaded or written: unchanged data is not rewritten */
    const BeerVulkanModern *modern;
    /* D3D12 variable-rate shading (modern->vrs_tier > 0): vkCmdSetFragmentShadingRateKHR. */
    PFN_vkCmdSetFragmentShadingRateKHR CmdSetFragmentShadingRateKHR;
    /* D3D12 mesh shaders (modern->mesh_shader_tier > 0): VK_EXT_mesh_shader draws. */
    PFN_vkCmdDrawMeshTasksEXT CmdDrawMeshTasksEXT;
    PFN_vkCmdDrawMeshTasksIndirectEXT CmdDrawMeshTasksIndirectEXT;
    PFN_vkCmdDrawMeshTasksIndirectCountEXT CmdDrawMeshTasksIndirectCountEXT;
    VkPhysicalDeviceMemoryProperties memory;
    char device_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    uint32_t buffer_memory_bits;
    int32_t memory_type[4];       /* indexed by BD12HeapType */
    int32_t upload_sysmem_type;
    VkDeviceSize buffer_image_granularity;   /* buffers and optimal images sharing a block stay this far apart */   /* system-memory UPLOAD type (memory_type[UPLOAD] may be resizable-BAR VRAM) */
    int readback_coherent;
    VkDeviceSize min_uniform_alignment;
    VkDeviceSize max_uniform_range;
    uint32_t wave_lane_min;       /* Vulkan subgroup size range, reported as D3D12 wave widths */
    uint32_t wave_lane_max;
    uint32_t total_lane_count;     /* D3D12 OPTIONS1.TotalLaneCount: SIMD lanes across the whole GPU */
    VkDeviceSize min_uniform_texel_alignment;
    VkDeviceSize min_storage_texel_alignment;
    VkDeviceSize min_storage_buffer_alignment;
    uint32_t max_framebuffer_width, max_framebuffer_height;   /* render area of attachment-less rendering */
    uint32_t max_push_constants;  /* VkPhysicalDeviceLimits::maxPushConstantsSize */
    int uniform_texel_single_alignment;
    int storage_texel_single_alignment;

    pthread_mutex_t view_lock;    /* image views, samplers, acceleration structures; buffer views have per-buffer locks */
    pthread_rwlock_t va_lock;   /* lookups (every root descriptor, from all recording threads) share it */
    /* Sorted by va, newest first among equal VAs, in chunks of up to BD12_VA_CHUNK entries: a flat sorted array
     * moved ~90 KB per insert/remove at Onimusha's ~7600 entries (5-7 us each, ~45 ms per 2 s while streaming). */
    struct BD12VaChunk **va_chunks;
    uint64_t *va_chunk_max;       /* last (largest) va of each chunk; chunks are never empty */
    size_t va_nchunks, va_chunk_cap, va_count;

    struct BD12SamplerEntry *samplers; /* deduplicated, live until destroy */
    size_t sampler_count, sampler_capacity;

    struct {
#define BD12_VK_FN(name) PFN_vk##name name;
#include "bd12_vk_functions.h"
#undef BD12_VK_FN
    } vk;
    uint64_t epoch;               /* advances once per presented frame */
    /* Batched heap zero fills: every default heap is cleared by a transfer fill. Fills are recorded into one command
     * buffer and submitted together ahead of the next queue submit instead of one submission per heap. */
    pthread_mutex_t zero_lock;
    VkCommandPool zero_pool;
    /* BD12_LIST_BARRIER_SUBMIT: one prebuilt full barrier appended to every queue submission. */
    pthread_mutex_t submit_barrier_lock;
    VkCommandPool submit_barrier_pool[3];     /* per queue family: graphics, compute-only, copy */
    VkCommandBuffer submit_barrier_cb[3];
    VkCommandBuffer zero_cb;       /* batch being recorded */
    VkSemaphore zero_sem;          /* timeline: value of the newest submitted batch */
    uint64_t zero_recorded, zero_submitted;
    VkCommandBuffer zero_inflight[16];
    uint64_t zero_inflight_value[16];
    uint32_t zero_inflight_count;
    struct BD12DescriptorBuffers *db; /* descriptor heaps as descriptor buffers (bd12_heapdb.c); NULL = unavailable */
    struct BD12MemPool *mem_pools;    /* sub-allocation blocks per BD12HeapType (bd12_device.c) */
    int rt_enabled;               /* acceleration structures usable */
    uint32_t rt_handle_size, rt_base_alignment, rt_handle_alignment, rt_max_recursion, rt_max_stride;
    struct {
#define BD12_VK_RT_FN(name) PFN_vk##name name;
#include "bd12_vk_rt_functions.h"
#undef BD12_VK_RT_FN
    } vk_rt;
};

typedef struct {
    BD12Device *device;
    VkDeviceMemory memory;        /* bind at `base` + the resource's heap offset */
    VkDeviceSize size;
    BD12HeapType type;
    void *mapped;                 /* persistent mapping for UPLOAD/READBACK (already at `base`) */
    VkBuffer zero_buffer;         /* DEFAULT heap zero-fill, freed with heap */
    uint64_t zero_value;          /* device zero-fill timeline value that covers this heap (0 = none) */
    struct BD12MemBlock *block;   /* sub-allocated from this block (bd12_heap_create), else dedicated memory */
    VkDeviceSize base;            /* offset of the heap in `memory` */
    VkDeviceSize align;           /* sub-allocation alignment; 0 = derived from the size (any placed resource) */
    int rebar;                    /* dedicated UPLOAD memory in resizable-BAR VRAM (counted in the ReBAR cap) */
    int high_priority;            /* BEER_BD12_PAGEABLE: holds a GPU-written image, kept in video memory */
    int evicted;                  /* the game called Evict on it and has not made it resident again */
    float game_priority;          /* SetResidencyPriority, 0..1; 0 = not set */
    int accounted;                /* heap_live/heap_bytes already released (queued for the background free) */
    struct BD12HeapTag *reap_next;/* background free queue link (bd12_device.c) */
    int had_accel;                /* an acceleration structure was created in it (AS quarantine on free) */
    struct BD12Buffer *zombies;   /* released placed buffers that held acceleration structures */
    uint64_t quarantine_ns;       /* when its release was deferred */
} BD12Heap;
int beer_vulkan_pageable_memory(void);
/* Residency hints from the game: evict 1 = Evict, 0 = MakeResident, -1 = priority (D3D12_RESIDENCY_PRIORITY). */
void bd12_heap_residency(BD12Heap *heap, int evict, uint32_t priority);

/* Cached typed views over a buffer range (texel-buffer SRV/UAV descriptors). Unpinned views are freed once no
 * lookup has used them for a number of frames; pinned ones stay while a long-lived descriptor set (a heap mirror
 * slot) holds them. */
typedef struct {
    VkFormat format;
    VkDeviceSize offset, range;
    VkBufferView view;
    uint64_t last_use;            /* device epoch of the last lookup */
    uint32_t pins;                /* heap-mirror slots holding this view; it is never freed while non-zero */
} BD12BufferView;

typedef struct BD12Buffer {
    BD12Device *device;
    pthread_mutex_t view_lock;    /* this buffer's view cache (zero-initialised = default mutex); see bd12_descriptors.c */
    BD12BufferView *views;
    uint32_t view_count, view_capacity;
    uint32_t *view_hash;          /* open-addressed index into views (0 = empty, else index+1) */
    uint32_t view_hash_mask;
    uint32_t view_gc_threshold;   /* view count that triggers the next age-out pass */
    VkBuffer buffer;
    BD12Heap *heap;
    int owns_heap;
    VkDeviceSize heap_offset;
    VkDeviceSize size;
    uint64_t va;                  /* D3D12 GPU virtual address */
    void *cpu;                    /* heap->mapped + offset, or NULL */
    uint32_t serial;              /* unique per buffer: descriptors remember it to detect pointer reuse */
    int sparse;                   /* D3D12 reserved buffer: sparse residency, no heap; tiles bound by UpdateTileMappings */
    struct BD12AccelStruct *accel;/* acceleration structures placed in it */
    uint32_t accel_count, accel_capacity;
    int zombie;                   /* released by the game, kept addressable until its heap goes (bd12_buffer_destroy) */
    struct BD12Buffer *zombie_next;
    uint8_t mon_cat;              /* resource monitor category (BD12_MON_*) its size is counted under */
    uint8_t mon_owned;            /* its heap (owned) is counted in g_bd12_mon_owned_bytes */
} BD12Buffer;

typedef struct BD12AccelStruct {
    VkDeviceSize offset, size;
    VkAccelerationStructureTypeKHR type;
    VkAccelerationStructureKHR handle;
    /* Each triangle geometry's maxVertex at the last full build: a Vulkan update must repeat it exactly, while D3D12
     * titles may pass a different VertexCount when they update (RE8 does). */
    uint32_t *max_vertex;
    uint32_t geometry_count;
    uint32_t built;               /* diagnostic BEER_BD12_AS_FREEZE: built at least once */
} BD12AccelStruct;

typedef struct BD12SamplerEntry {
    VkSamplerCreateInfo info;
    VkSampler sampler;
} BD12SamplerEntry;

typedef struct {
    VkImageViewType type;
    VkFormat format;
    VkImageAspectFlags aspect;
    uint32_t base_mip, mip_count, base_layer, layer_count;
    uint32_t swizzle;             /* BD12_SWIZZLE packing, 0 = identity */
    VkImageView view;
} BD12ImageViewEntry;

typedef struct {
    VkImageType type;
    VkFormat format;
    uint32_t width, height;
    uint32_t depth_or_layers;     /* depth for 3D, array size otherwise */
    uint32_t mip_levels;
    uint32_t samples;
    int allow_render_target, allow_depth_stencil, allow_uav, cube_compatible;
    int typeless;                 /* DXGI *_TYPELESS resource format: views may use any format of its family */
} BD12ImageDesc;

/* ID3D12Resource (texture). Layouts are derived from D3D12 resource states
 * (BD12 never tracks layouts): COMMON/UAV -> GENERAL, RENDER_TARGET ->
 * COLOR_ATTACHMENT, SRV -> SHADER_READ_ONLY, COPY_* -> TRANSFER_*, etc. The
 * first command-list use transitions the whole image from UNDEFINED into the
 * layout of its creation state, like vkd3d. */
typedef struct BD12Image {
    BD12Device *device;
    VkImage image;
    BD12Heap *heap;
    int owns_heap;
    VkDeviceSize heap_offset;
    BD12ImageDesc desc;
    VkImageUsageFlags usage;
    VkImageAspectFlags aspect;    /* every aspect of the format */
    uint32_t initial_state;
    int initialized;              /* guarded by device->view_lock */
    BD12ImageViewEntry *views;
    uint32_t view_count, view_capacity;
    uint32_t serial;              /* unique per image (see BD12Descriptor.image_serial) */
    /* D3D12 reserved resource on sparse residency (bd12_image_create_sparse): tiles are bound by UpdateTileMappings;
     * `heap` (owned) backs only the packed mip tail. */
    int sparse;
    uint32_t sparse_block[3];     /* texels per tile: the D3D12 standard tile shape */
    uint32_t sparse_tail_lod;     /* first mip of the packed tail */
    VkDeviceSize mon_bytes;       /* resource monitor: the driver's size for it, counted under mon_cat */
    uint8_t mon_cat;
} BD12Image;

typedef struct {
    BD12Device *device;
    VkSemaphore semaphore;
    uint64_t last_use;            /* retire serial of the newest submission that waits on or signals it */
    uint64_t signaled;            /* highest value signaled or queued; Vulkan timelines only move forward */
} BD12Fence;

typedef struct {
    BD12Fence *fence;
    uint64_t value;
} BD12FenceOp;

typedef struct {
    BD12Device *device;
    VkQueue queue;
    uint32_t index;               /* queue index in the shared family (beer_vulkan_queue_at); 0 = main queue */
    uint64_t submit_count;        /* vkQueueSubmit2 calls, for diagnostics */
} BD12Queue;

/* D3D12_DESCRIPTOR_RANGE_TYPE / shader descriptor classes. */
enum {
    BD12_RANGE_SRV = 0,
    BD12_RANGE_UAV = 1,
    BD12_RANGE_CBV = 2,
    BD12_RANGE_SAMPLER = 3,
    BD12_RANGE_APPEND = 0xffffffffu
};

typedef enum {
    BD12_DESC_NONE = 0,
    BD12_DESC_CBV,
    BD12_DESC_SRV_BUFFER,         /* uniform texel buffer */
    BD12_DESC_UAV_BUFFER,         /* storage texel buffer */
    BD12_DESC_SRV_IMAGE,
    BD12_DESC_UAV_IMAGE,
    BD12_DESC_SAMPLER,
    BD12_DESC_RTV,
    BD12_DESC_DSV,
    BD12_DESC_SRV_AS              /* ray tracing acceleration structure; `offset` holds its GPU VA */
} BD12DescriptorKind;

/* One D3D12 descriptor. The heap is plain host memory: descriptors are
 * resolved into Vulkan descriptor sets at record time, or (descriptor
 * buffers, bd12_heapdb.c) also encoded into the heap's payload on write. */
#define BD12_DESC_FLAG_UNTYPED 1u   /* buffer SRV/UAV of a raw or structured view (not a typed buffer) */
#define BD12_DESC_FLAG_SSBO 2u      /* untyped and SSBO-eligible: a raw view, or structured with a stride multiple of 16
                                     * (the rule the shader side applies to dxil-spirv's binding alignment) */
typedef struct {
    uint32_t kind;
    uint32_t flags;               /* BD12_DESC_FLAG_* (fills the padding after `kind`) */
    VkBuffer buffer;              /* CBV */
    VkDeviceSize offset, range;   /* CBV or source buffer byte range */
    struct BD12Buffer *source_buffer; /* diagnostic source for buffer views */
    VkBufferView buffer_view;     /* texel buffers */
    VkImageView image_view;
    VkImageLayout image_layout;
    VkSampler sampler;
    struct BD12Image *image;      /* first-use layout initialization */
    VkFormat format;              /* RTV/DSV */
    VkImageAspectFlags aspect;    /* DSV */
    uint32_t width, height, layer_count; /* RTV/DSV */
    uint32_t view_mip, view_base_layer, view_layers; /* image views, for clears */
    uint32_t buffer_serial, image_serial;  /* identity of source_buffer / image when written (pointers get reused) */
    uint64_t counter_va;          /* buffer UAV: its UAV counter's GPU address (counter resource + CounterOffsetInBytes) */
} __attribute__((aligned(128))) BD12Descriptor;   /* power-of-two stride: ray tracing shader records index the heap by shifting */
_Static_assert(sizeof(BD12Descriptor) == 128, "descriptor stride must stay 128 bytes (DXIL SBT shift)");

/* The guest sees descriptors as opaque handles advanced by this increment, so
 * the CPU handle of descriptor i is simply &descriptors[i]. */
#define BD12_DESCRIPTOR_INCREMENT ((uint32_t)sizeof(BD12Descriptor))

typedef struct {
    BD12Device *device;
    uint32_t type;                /* 0 = CBV/SRV/UAV, 1 = sampler */
    uint32_t count;
    BD12Descriptor *descriptors;
    uint64_t gpu_base;            /* fake GPU handle range, unique per heap */
    struct BD12HeapMirror *mirror;/* Vulkan mirror for bindless access, lazily */
    uint32_t sampler_gen;         /* sampler heaps: bumped on every descriptor write/copy */
    uint32_t flags;               /* BD12_HEAP_FLAG_* */
    void *region;                 /* mapping holding `descriptors` (bd12_heapdb.c) */
    size_t region_bytes;
    /* Vulkan descriptor bytes, one `payload_stride` record per descriptor (NULL without descriptor buffers).
     * Shader-visible heaps point into their mapped descriptor buffer, so a descriptor write is the GPU write. */
    uint8_t *payload;
    uint32_t payload_stride;
    VkBuffer db_buffer;
    VkDeviceMemory db_memory;
    VkDeviceAddress db_address;
    VkDeviceSize table_windows;              /* sampler heaps: buffer offset of the table windows (0 = none) */
    /* Storage-buffer mode (bd12_heapdb.c, BEER_BD12_SSBO): 16 bytes per descriptor for shaders, {offset, size} of a
     * raw/structured view inside its aligned SSBO and its UAV counter address. Shader-visible heaps keep it in their
     * descriptor buffer (`meta_desc_offset`: the set-3 storage-buffer descriptor pointing at it). */
    uint8_t *meta;
    VkDeviceSize meta_desc_offset;
    /* Split raw/typed mode (with `meta`): a second array of `payload_stride` records, one per slot, holding the
     * storage-buffer descriptor of every buffer view, typed ones included, as vkd3d-proton's split raw set does: D3D12
     * lets a shader read a typed buffer SRV/UAV as a raw/structured buffer. Shaders see it as set 4
     * (`raw_set_offset` into the descriptor buffer). */
    uint8_t *raw;
    VkDeviceSize raw_set_offset;
    /* Per-draw descriptor resolving (bd12_resolve_descriptor_set) has read this heap: from then on every write
     * advances write_epoch, which its set cache checks. Heaps it never reads (CPU-only heaps, heaps only read
     * through descriptor buffers) cost writers nothing. */
    uint32_t legacy_reads;
    uint64_t write_epoch;
} BD12DescriptorHeap;

/* A write to `heap`'s descriptors. A plain load and store, not an atomic add: concurrent writers may advance the
 * epoch only once, which still marks the change, and descriptor writes on many threads do not serialize on it. */
static inline void bd12_heap_note_write(BD12DescriptorHeap *heap)
{
    if (__atomic_load_n(&heap->legacy_reads, __ATOMIC_RELAXED))
        __atomic_store_n(&heap->write_epoch, __atomic_load_n(&heap->write_epoch, __ATOMIC_RELAXED) + 1,
                         __ATOMIC_RELEASE);
}

#define BD12_HEAP_FLAG_SHADER_VISIBLE 1u
#define BD12_HEAP_FLAG_NO_PAYLOAD 2u   /* RTV/DSV heaps: never read by shaders */

typedef enum {
    BD12_ROOT_TABLE = 0,
    BD12_ROOT_CONSTANTS = 1,
    BD12_ROOT_CBV = 2,
    BD12_ROOT_SRV = 3,
    BD12_ROOT_UAV = 4
} BD12RootParameterType;

typedef struct {
    uint32_t type;                /* BD12_RANGE_* */
    uint32_t count;               /* UINT32_MAX = unbounded */
    uint32_t base_register;
    uint32_t space;
    uint32_t offset;              /* BD12_RANGE_APPEND = after previous range */
} BD12DescriptorRange;

typedef struct {
    uint32_t type;                /* BD12RootParameterType */
    uint32_t visibility;
    uint32_t shader_register;     /* CONSTANTS/CBV/SRV/UAV */
    uint32_t space;
    uint32_t dword_count;         /* CONSTANTS */
    BD12DescriptorRange *ranges;  /* TABLE (owned copy) */
    uint32_t range_count;
} BD12RootParameter;

#define BD12_MAX_ROOT_PARAMETERS 64
#define BD12_MAX_ROOT_CONSTANTS 64

typedef struct {
    uint32_t reg, space;
    VkSamplerCreateInfo info;
} BD12StaticSampler;

typedef struct {
    BD12Device *device;
    uint32_t parameter_count;
    BD12RootParameter parameters[BD12_MAX_ROOT_PARAMETERS];
    BD12StaticSampler *statics;
    uint32_t static_count;
    uint32_t serial;              /* unique per root signature (binding candidate caches key on it) */
    /* Root-argument push layout (bd12_root_layout), built on first use; root_layout_state 1 = built, -1 = none. */
    BeerD3D12RootLayout *root_layout;
    BeerD3D12RootRange *root_ranges;
    int root_layout_state;
    uint32_t root_push_bytes;
    const struct BD12DbLayout *db_layout;   /* descriptor-buffer pipeline layout (bd12_db_layout), lazily */
} BD12RootSignature;

/* A shader descriptor declaration with its Vulkan binding in set 0; this is
 * the reflection the DXBC translator reports for every D3D register. */
typedef struct {
    uint32_t type;                /* BD12_RANGE_* */
    uint32_t space;
    uint32_t reg;
    uint32_t is_buffer;           /* resource is a buffer (else an image) */
    uint32_t count;
    uint32_t binding;             /* Vulkan binding in set 0 (dense once the pipeline is built) */
    uint32_t stage;               /* translator stage namespace: 0 compute, 1 vertex, 2 pixel, ... */
    uint32_t source_binding;      /* binding number the translator put in the SPIR-V */
    uint32_t bindless;            /* heap array (set 1), not a set-0 binding */
    uint32_t push_word;           /* bindless: push-constant word with the heap index */
    uint32_t heap_class;          /* bindless: heap-mirror binding 0..3 */
    uint32_t is_accel;            /* SRV is a ray tracing acceleration structure */
    uint32_t is_ssbo;             /* raw/structured buffer bound as a storage buffer (not a texel buffer) */
    /* Root parameters that can satisfy this binding, found once per root signature (resolve_one). */
    uint32_t cand_serial;         /* root signature serial the list below was built for (0 = none) */
    uint32_t cand_count;          /* 0xff = too many, scan every parameter */
    uint8_t cand[32];
} BD12ShaderBinding;

/* The translator numbers bindings stage*0x10000 + class*0x2000 + register, up
 * to several hundred thousand. NVIDIA sizes per-layout host tables by the
 * highest binding index (~8.6 MB per descriptor set layout, thousands of
 * pipelines), so a pipeline renumbers its bindings densely from *next and gets
 * a rewritten copy of the SPIR-V (free() it). `bindings` is updated in place
 * (source_binding/stage keep the translator's identity). Returns NULL on
 * allocation failure. */
uint32_t *bd12_densify_bindings(const uint32_t *spirv, size_t spirv_bytes,
                                BD12ShaderBinding *bindings, uint32_t count,
                                uint32_t *next);

typedef struct {
    BD12Device *device;
    VkPipelineLayout layout;
    VkPipeline pipeline;
    uint32_t push_bytes;
    VkDescriptorSetLayout set_layout; /* bound pipelines only */
    BD12ShaderBinding *bindless;      /* heap-array bindings (set 1) */
    uint32_t bindless_count, bindless_words;
    BD12ShaderBinding *bindings;
    VkDescriptorType *binding_types;  /* parallel to bindings */
    uint32_t binding_count;
    uint64_t shader_hash;             /* DXBC hash, zero for raw SPIR-V */
    uint32_t loop_count;
    uint32_t control_barrier_count;
    int writes_3d_storage_image;
    uint32_t root_push_bytes;         /* nonzero: root arguments as push constants (bd12_rootpush.c) */
    uint64_t root_layout_hash;        /* root-signature layout the shader was translated for */
    const struct BD12DbLayout *db_layout; /* descriptor-buffer pipeline (layout owned by the device) */
} BD12ComputePipeline;

typedef struct {
    uint64_t value;               /* root CBV/SRV/UAV VA, or table GPU handle */
    uint32_t constants[BD12_MAX_ROOT_CONSTANTS];
    VkBuffer cbv_buffer;          /* scratch copy of constants, valid until */
    VkDeviceSize cbv_offset;      /* the constants change again */
    int cbv_valid;
} BD12RootArgument;

typedef struct {
    BD12RootSignature *root_signature;
    BD12RootArgument arguments[BD12_MAX_ROOT_PARAMETERS];
    uint64_t epoch;               /* bumped whenever the root signature or an argument changes value */
} BD12BindState;

/* Every write into a descriptor (view creation, copies): resolved descriptor sets built before it may be stale. */
extern uint64_t g_bd12_descriptor_epoch;
/* BEER_BD12_PROF: root-argument changes that actually change a value, [graphics, compute] x [constants, address,
 * table]. */
extern uint64_t g_bd12_root_changes[2][3];
#define BD12_ROOT_CHANGED(compute, kind) __atomic_add_fetch(&g_bd12_root_changes[compute][kind], 1, __ATOMIC_RELAXED)
#define BD12_DESCRIPTORS_WRITTEN() __atomic_add_fetch(&g_bd12_descriptor_epoch, 1, __ATOMIC_RELAXED)

/* Per-list cache of resolved set-0 descriptor sets (bd12_resolve_descriptor_set). */
#define BD12_RESOLVE_CACHE 8
typedef struct {
    VkDescriptorSetLayout layout;
    const void *bindings;
    uint32_t binding_count;
    uint64_t state_epoch, descriptor_epoch;
    const void *heaps[2];
    VkDescriptorSet set;
    /* The root parameters the bindings can read (their candidate lists) and the values they had: the set stays
     * valid while those are unchanged, whatever else the bind state did. nrel == 0xff: compare state_epoch. */
    const void *root_signature;
    uint8_t nrel;
    uint8_t rel[16];
    uint64_t rel_value[16], rel_extra[16];
} BD12ResolveCacheEntry;

/* Per-allocator record-time storage: descriptor pools and constant scratch.
 * Both are recycled when the allocator is reset (after the GPU is done). */
typedef struct {
    BD12Device *device;
    VkCommandPool pool;
    VkDescriptorPool *descriptor_pools;
    uint32_t descriptor_pool_count, descriptor_pool_capacity;
    uint32_t descriptor_pool_current;
    BD12Buffer **scratch;
    uint32_t scratch_count, scratch_capacity;
    uint32_t scratch_current;
    VkDeviceSize scratch_offset;
    struct BD12SetCache *set_cache;   /* descriptor sets written so far, reused for identical contents */
    int family;    /* BD12_FAMILY_*: the queue family its lists run on */
} BD12CmdAllocator;

/* Graphics pipelines (M4) -------------------------------------------------- */
typedef struct {
    const uint32_t *spirv;
    size_t spirv_bytes;
    const BD12ShaderBinding *bindings;  /* binding = stage*0x10000 + ... */
    uint32_t binding_count;
} BD12ShaderCode;

typedef struct {
    uint32_t location, binding, offset;
    VkFormat format;
    int per_instance;
} BD12VertexAttribute;

typedef struct {
    int blend_enable;
    VkBlendFactor src_color, dst_color, src_alpha, dst_alpha;
    VkBlendOp color_op, alpha_op;
    uint32_t write_mask;          /* VkColorComponentFlags */
    int logic_enable;
    VkLogicOp logic_op;
} BD12BlendTarget;

typedef struct {
    BD12ShaderCode vs, ps;        /* ps.spirv may be NULL (depth-only) */
    BD12ShaderCode hs, ds, gs;    /* optional; hs and ds come together */
    BD12ShaderCode as, ms;        /* mesh pipeline: ms (and optional as) replace vs/hs/ds/gs and vertex input */
    uint32_t patch_control_points; /* tessellation input patch size */
    const BD12VertexAttribute *attributes;
    uint32_t attribute_count;
    VkPrimitiveTopology topology;
    VkPolygonMode fill_mode;
    VkCullModeFlags cull_mode;
    int front_ccw;
    int depth_clip_enable;        /* off -> depth clamp */
    int depth_bias_enable;
    float depth_bias, depth_bias_clamp, slope_scaled_bias;
    int depth_test, depth_write;
    int depth_bounds;             /* depth-bounds test on; the bounds are dynamic state (OMSetDepthBounds) */
    VkCompareOp depth_func;
    int stencil_test;
    VkStencilOpState stencil_front, stencil_back;
    uint32_t rt_count;
    VkFormat rt_formats[8];
    BD12BlendTarget blend[8];
    VkFormat ds_format;
    uint32_t samples;
    int alpha_to_coverage;
    int primitive_restart;        /* strip topologies only */
    uint32_t root_push_bytes;     /* nonzero: shaders translated for the root signature (bd12_rootpush.c) */
    uint64_t root_layout_hash;
    const struct BD12DbLayout *db_layout; /* descriptor-buffer pipeline: use this layout, no set 0 */
} BD12GraphicsPipelineDesc;

typedef struct {
    BD12Device *device;
    VkPipelineLayout layout;
    VkPipeline pipeline;
    VkDescriptorSetLayout set_layout;
    BD12ShaderBinding *bindless;      /* heap-array bindings (set 1) */
    uint32_t bindless_count, bindless_words;
    BD12ShaderBinding *bindings;
    VkDescriptorType *binding_types;
    uint32_t binding_count;
    uint32_t vertex_slot_count;   /* highest used vertex buffer slot + 1 */
    uint64_t shader_hash;         /* combined SPIR-V hash for diagnostics */
    VkShaderStageFlags stages;    /* every stage the pipeline carries */
    int tessellated;              /* draws must use a patch list */
    int mesh;                     /* mesh/amplification pipeline: DispatchMesh only, no vertex input */
    int depth_bounds;             /* created with the depth-bounds test and dynamic bounds */
    uint32_t root_push_bytes;     /* nonzero: root arguments as push constants (bd12_rootpush.c) */
    uint64_t root_layout_hash;
    const struct BD12DbLayout *db_layout; /* descriptor-buffer pipeline (layout owned by the device) */
} BD12GraphicsPipeline;

#define BD12_MAX_VERTEX_BUFFERS 16
#define BD12_MAX_RENDER_TARGETS 8
#define BD12_MAX_VIEWPORTS 16

typedef struct {
    VkBuffer buffer;
    VkDeviceSize offset, size;
    uint32_t stride;
    uint64_t va;                  /* GPU VA it was bound from, re-checked at draw time */
} BD12VertexBuffer;

enum {
    BD12_DIRTY_VIEWPORT = 1u << 0,
    BD12_DIRTY_SCISSOR = 1u << 1,
    BD12_DIRTY_VERTEX = 1u << 2,
    BD12_DIRTY_INDEX = 1u << 3,
    BD12_DIRTY_TOPOLOGY = 1u << 4,
    BD12_DIRTY_BLEND = 1u << 5,
    BD12_DIRTY_STENCIL = 1u << 6,
    BD12_DIRTY_PIPELINE = 1u << 7,
    BD12_DIRTY_SHADING_RATE = 1u << 8,
    BD12_DIRTY_DEPTH_BOUNDS = 1u << 9,
    BD12_DIRTY_ALL = 0x3ffu
};

typedef struct {
    BD12GraphicsPipeline *pipeline;
    BD12Descriptor rtv[BD12_MAX_RENDER_TARGETS];
    uint32_t rtv_count;
    BD12Descriptor dsv;
    int has_dsv;
    int rendering;                /* vkCmdBeginRendering is open */
    VkViewport viewports[BD12_MAX_VIEWPORTS];
    VkRect2D scissors[BD12_MAX_VIEWPORTS];
    uint32_t viewport_count, scissor_count;
    BD12VertexBuffer vertex_buffers[BD12_MAX_VERTEX_BUFFERS];
    VkBuffer index_buffer;
    uint64_t index_va;            /* GPU VA it was bound from, re-checked at draw time */
    VkDeviceSize index_offset;
    VkIndexType index_type;
    VkPrimitiveTopology topology;
    uint32_t patch_points;        /* control points when topology is a patch list */
    VkPrimitiveTopology bound_topology; /* last value given to the command buffer */
    VkDescriptorSet bound_set;    /* set 0 last bound; valid while the pipeline is not dirty */
    float blend_constants[4];
    uint32_t stencil_ref;
    float depth_bounds[2];        /* OMSetDepthBounds min, max (D3D12 default 0, 1) */
    /* RSSetShadingRate / RSSetShadingRateImage (zero = 1x1, passthrough, no image). */
    uint32_t shading_rate;        /* D3D12_SHADING_RATE: (log2 width << 2) | log2 height */
    uint32_t shading_combiners[2];/* D3D12_SHADING_RATE_COMBINER for per-primitive and image rates */
    struct BD12Image *shading_rate_image;
    VkImageView shading_rate_view;
    uint32_t dirty;
    BD12Descriptor cap_rtv[BD12_MAX_RENDER_TARGETS]; /* render-target dump (diagnostic) */
    uint32_t cap_rtv_count;
    uint64_t cap_hash;
    BD12Descriptor cap_dsv;
    int cap_has_dsv;
    int cap_clear_depth;
    uint32_t cap_draws;
} BD12GfxState;

#define BD12_FLIGHT_DISPATCHES 64
#define BD12_FLIGHT_OPS 64

typedef struct {
    uint64_t shader_hash;
    uint32_t x, y, z;
    uint32_t loop_count, control_barrier_count;
    uint32_t segment;
    uint8_t indirect;
    uint8_t writes_3d_storage_image;
    uint8_t watchdog;
} BD12DispatchFlight;

typedef enum {
    BD12_FLIGHT_DRAW,
    BD12_FLIGHT_DRAW_INDEXED,
    BD12_FLIGHT_DRAW_INDIRECT,
    BD12_FLIGHT_DRAW_INDEXED_INDIRECT,
    BD12_FLIGHT_COPY_BUFFER,
    BD12_FLIGHT_COPY_BUFFER_IMAGE,
    BD12_FLIGHT_COPY_IMAGE_BUFFER,
    BD12_FLIGHT_COPY_IMAGE,
    BD12_FLIGHT_CLEAR,
    BD12_FLIGHT_RESOLVE
} BD12FlightOpType;

typedef struct {
    uint64_t pipeline_hash;
    uint64_t amount;
    uint32_t type;
    uint32_t width, height, depth;
    uint32_t segment;
} BD12FlightOp;

typedef struct BD12CmdList {
    /* Diagnostic (multi-queue): the lane timeline and serial of the newest submission that used this list. */
    BD12Fence *inflight_fence;
    uint64_t inflight_serial;
    BD12Device *device;
    BD12CmdAllocator *allocator;
    VkCommandBuffer command_buffer; /* current recording segment */
    VkCommandBuffer *command_buffers;
    uint32_t command_buffer_count, command_buffer_capacity;
    /* Segments allocated from the pool so far. Re-recording a list reuses them
     * instead of allocating new ones (the old handles could still be in flight
     * and cannot be freed here). */
    uint32_t command_buffer_allocated;

    int recording;
    int empty;   /* a D3D12 list that recorded no command yet, only state (bd12_com_list.c); see queue_execute */
    BD12ResolveCacheEntry resolve_cache[2][BD12_RESOLVE_CACHE];   /* [graphics, compute] */
    /* Root arguments last pushed per bind point (bd12_cmd_push_root_arguments), [graphics, compute]. */
    uint64_t root_push_key[2];    /* 0 = nothing valid; else the push-constant compatibility class pushed */
    uint32_t root_push_size[2];
    uint8_t root_push_last[2][256];
    /* Descriptor-buffer binding state (bd12_heapdb.c), [graphics, compute] where indexed. */
    const BD12DescriptorHeap *db_heaps[2];  /* heaps whose buffers are bound; NULL = none bound */
    uint8_t db_offsets_valid[2];
    VkPipeline bound_compute;                /* compute pipeline last bound by bind_compute_db (0 = unknown) */
    const struct BD12DbLayout *db_static[2]; /* layout whose immutable samplers (set 2) are bound */
    /* Root CBVs pushed as uniform buffers (bd12_db_push_cbvs): the address pushed last per binding and bind point. */
    uint64_t cbv_pushed[2][32];
    uint32_t cbv_pushed_valid[2];            /* bit i: cbv_pushed[point][i] is what the command buffer holds */
    /* Sampler-table sets (bd12_db_bind_sampler_tables): the offset each set was last given, per bind point. */
    VkDeviceSize sampler_set_offset[2][4];
    uint32_t sampler_sets_valid[2];
    /* Barrier batching (bd12_cmd_barrier_batch_begin): one ResourceBarrier call becomes one vkCmdPipelineBarrier2. */
    int barrier_batching;
    /* Occlusion queries recorded inside render passes (BEER_BD12_QUERY_IN_PASS, bd12_cmd_begin_query_in_pass):
     * state 1 begun by the title but not yet in Vulkan (waits for the next draw), 2 active inside the open pass,
     * 3 ended early because the pass closed first. */
    struct { VkQueryPool pool; uint32_t index, state; } pass_queries[8];
    uint32_t pass_query_count;
    uint32_t batch_image_count;
    VkImageMemoryBarrier2 batch_images[32];
    int rt_writes;   /* DispatchRays since the last barrier that covered its writes (bd12_cmd_cover_rt_writes) */
    VkMemoryBarrier2 batch_memory;            /* buffer and UAV barriers merged; srcStageMask 0 = none */
    uint32_t resolve_cache_next[2];
    /* Optional descriptor-set resolver (BD11): when set, draws and dispatches ask it for the
     * set-0 descriptor set instead of resolving against a root signature. */
    BD12RtPipeline *rt_pipeline;  /* SetPipelineState1 */
    VkDescriptorSet (*resolve_hook)(struct BD12CmdList *list, void *user,
                                    const BD12ShaderBinding *bindings,
                                    const VkDescriptorType *types, uint32_t binding_count,
                                    VkDescriptorSetLayout set_layout, int compute);
    void *resolve_user;
    BD12DescriptorHeap *heaps[2]; /* current CBV/SRV/UAV and sampler heaps */
    BD12ComputePipeline *compute_pipeline;
    BD12BindState compute;
    BD12BindState graphics;
    BD12GfxState gfx;
    /* Fixed-size rolling metadata only; no resource references are retained. */
    BD12DispatchFlight dispatch_flight[BD12_FLIGHT_DISPATCHES];
    uint64_t dispatch_count;
    BD12FlightOp op_flight[BD12_FLIGHT_OPS];
    uint64_t op_count;
    struct BD12GpuProfList *gpuprof;   /* BEER_BD12_GPU_PROF: per-list timestamp pools (bd12_gpuprof.c) */
    struct BD12AsBatch *as_batch;      /* acceleration-structure builds waiting to be recorded as one call */
    uint32_t mon_draws, mon_dispatches;   /* resource monitor: recorded since the list began */
} BD12CmdList;
/* Records the queued acceleration-structure builds of `list` (one vkCmdBuildAccelerationStructuresKHR); every other
 * recording first calls this (bd12_raytracing.c). */
void bd12_as_batch_flush(BD12CmdList *list);

/* Device ------------------------------------------------------------- */
BD12Device *bd12_device_create(void);
void bd12_pipeline_cache_note_new(BD12Device *device);
/* The session VkPipelineCache for a pipeline creation; pair with bd12_pipeline_cache_release (the in-memory cache is
 * replaced when it grows past its budget, which waits for creations in progress). */
VkPipelineCache bd12_pipeline_cache_acquire(BD12Device *device);
void bd12_pipeline_cache_release(void);
void bd12_pipeline_cache_save(BD12Device *device);
void bd12_device_destroy(BD12Device *device);

/* Heaps and buffers ---------------------------------------------------- */
BD12Heap *bd12_heap_create(BD12Device *device, BD12HeapType type,
                           VkDeviceSize size);
BD12Heap *bd12_heap_create_unzeroed(BD12Device *device, BD12HeapType type,
                                    VkDeviceSize size);
/* Memory for one committed image: `size` and `alignment` from its VkMemoryRequirements, packed at that alignment
 * instead of D3D12's 64 KiB heap granularity (which multiplied the VRAM of games with many small textures). */
BD12Heap *bd12_heap_create_for_image(BD12Device *device, VkDeviceSize size, VkDeviceSize alignment, int zero);
void bd12_heap_destroy(BD12Heap *heap);
/* Placed buffer. offset must satisfy the buffer's alignment (64 KiB-aligned
 * placement always does). */
BD12Buffer *bd12_buffer_create_placed(BD12Heap *heap, VkDeviceSize offset,
                                      VkDeviceSize size);
/* Committed buffer: dedicated heap of the requested type. */
/* A D3D12 reserved buffer on sparse residency (64 KiB tiles bound later); NULL when unavailable. */
BD12Buffer *bd12_buffer_create_sparse(BD12Device *device, VkDeviceSize size);
BD12Buffer *bd12_buffer_create_committed(BD12Device *device, BD12HeapType type,
                                         VkDeviceSize size);
void bd12_buffer_destroy(BD12Buffer *buffer);
/* Maps a GPU virtual address back to its buffer; returns NULL if unmapped. */
BD12Buffer *bd12_va_resolve(BD12Device *device, uint64_t va,
                            VkDeviceSize *offset);

/* Fences and queues ----------------------------------------------------- */
BD12Fence *bd12_fence_create(BD12Device *device, uint64_t initial);
void bd12_fence_destroy(BD12Fence *fence);
uint64_t bd12_fence_completed(BD12Fence *fence);
int bd12_fence_signal_cpu(BD12Fence *fence, uint64_t value);
int bd12_fence_claim(BD12Fence *fence, uint64_t value);
/* Nonzero when the fence reached value within timeout_ns. */
int bd12_fence_wait(BD12Fence *fence, uint64_t value, uint64_t timeout_ns);

BD12Queue *bd12_queue_create(BD12Device *device);
/* A queue on Vulkan queue `index` of the shared family (falls back to the main queue past the count). */
BD12Queue *bd12_queue_create_at(BD12Device *device, uint32_t index);
void bd12_queue_destroy(BD12Queue *queue);
/* One vkQueueSubmit2 carrying every command buffer, wait and signal. */
VkResult bd12_queue_submit(BD12Queue *queue, BD12CmdList *const *lists,
                           uint32_t list_count, const BD12FenceOp *waits,
                           uint32_t wait_count, const BD12FenceOp *signals,
                           uint32_t signal_count);

/* Command recording ----------------------------------------------------- */
BD12CmdAllocator *bd12_cmd_allocator_create(BD12Device *device);
/* For lists of one D3D12 type; falls back to the graphics family when that kind has no family of its own. */
enum { BD12_FAMILY_GRAPHICS, BD12_FAMILY_COMPUTE, BD12_FAMILY_COPY };
BD12CmdAllocator *bd12_cmd_allocator_create_for(BD12Device *device, int family);
/* vkCmdPipelineBarrier2 for a list: drops the stages a compute-only or copy queue does not have. */
void bd12_cmd_pipeline_barrier(BD12CmdList *list, const VkDependencyInfo *dependency);
/* Resources used by both queue families are created for concurrent use (no ownership transfers in D3D12). */
#define BD12_SHARE(info) do { if (bd12_family_count() > 1) { (info).sharingMode = VK_SHARING_MODE_CONCURRENT; \
        (info).queueFamilyIndexCount = bd12_family_count(); (info).pQueueFamilyIndices = bd12_families(); } } while (0)
uint32_t bd12_family_count(void);
const uint32_t *bd12_families(void);
/* BEER_BD12_TIMELINE=1: GPU start and end of every queue submission; gfx_timeline writes the newest ones to a file. */
int bd12_timeline_wrap(BD12Queue *queue, uint32_t lists, const BD12FenceOp *waits, uint32_t wait_count,
                       const BD12FenceOp *signals, uint32_t signal_count, VkCommandBuffer *begin, VkCommandBuffer *end);
int bd12_timeline_write(const char *path);
extern int g_bd12_timeline_live;
void bd12_cmd_allocator_destroy(BD12CmdAllocator *allocator);
int bd12_cmd_allocator_reset(BD12CmdAllocator *allocator);

BD12CmdList *bd12_cmd_list_create(BD12CmdAllocator *allocator);
void bd12_cmd_list_destroy(BD12CmdList *list, BD12CmdAllocator *allocator);
int bd12_cmd_list_begin(BD12CmdList *list);
/* How work of separate submissions on a queue is ordered (D3D12 makes earlier work visible at ExecuteCommandLists
 * boundaries): NONE where the driver serializes submissions itself (NVIDIA, AMD, RADV), SUBMIT = one full barrier
 * per submission (other drivers), LIST = a full barrier at the start of every command list (old behaviour).
 * BEER_BD12_LIST_BARRIER=none|submit|list overrides. */
enum { BD12_LIST_BARRIER_NONE, BD12_LIST_BARRIER_SUBMIT, BD12_LIST_BARRIER_LIST };
int bd12_list_barrier_mode(void);
int bd12_cmd_list_end(BD12CmdList *list);
/* Starts another primary command-buffer segment in the same D3D12 list. */
int bd12_cmd_append_segment(BD12CmdList *list);
/* Bounded metadata recorder; retains no Vulkan or resource references. */
void bd12_cmd_record_flight_op(BD12CmdList *list, BD12FlightOpType type,
                               uint64_t pipeline_hash, uint64_t amount,
                               uint32_t width, uint32_t height, uint32_t depth);

void bd12_cmd_copy_buffer(BD12CmdList *list, BD12Buffer *dst,
                          VkDeviceSize dst_offset, BD12Buffer *src,
                          VkDeviceSize src_offset, VkDeviceSize size);
/* D3D12 ResourceBarrier TRANSITION / UAV for buffers. */
void bd12_cmd_transition_buffer(BD12CmdList *list, BD12Buffer *buffer,
                                uint32_t before, uint32_t after);
void bd12_cmd_uav_barrier_buffer(BD12CmdList *list, BD12Buffer *buffer);
void bd12_cmd_uav_barrier_all(BD12CmdList *list);
/* Makes prior GPU writes to a READBACK buffer visible to the host. */
void bd12_cmd_host_visibility(BD12CmdList *list, BD12Buffer *buffer);

/* Descriptor heaps ------------------------------------------------------- */
BD12DescriptorHeap *bd12_descriptor_heap_create(BD12Device *device,
                                                uint32_t type, uint32_t count);
void bd12_descriptor_heap_destroy(BD12DescriptorHeap *heap);
static inline uint64_t bd12_descriptor_gpu_handle(const BD12DescriptorHeap *heap,
                                                  uint32_t index)
{
    return heap->gpu_base + (uint64_t)index * BD12_DESCRIPTOR_INCREMENT;
}
/* Buffer SRV/UAV: typed texel-buffer view (R32_UINT for raw/structured). */
int bd12_descriptor_write_buffer_srv(BD12DescriptorHeap *heap, uint32_t index,
                                     BD12Buffer *buffer, VkDeviceSize offset,
                                     VkDeviceSize size, VkFormat format);
int bd12_descriptor_write_buffer_uav(BD12DescriptorHeap *heap, uint32_t index,
                                     BD12Buffer *buffer, VkDeviceSize offset,
                                     VkDeviceSize size, VkFormat format);
int bd12_descriptor_write_cbv(BD12DescriptorHeap *heap, uint32_t index,
                              BD12Buffer *buffer, VkDeviceSize offset,
                              VkDeviceSize size);
void bd12_descriptor_copy(BD12DescriptorHeap *dst, uint32_t dst_index,
                          const BD12DescriptorHeap *src, uint32_t src_index,
                          uint32_t count);
/* Cached typed view over a buffer range; NULL on failure. */
VkBufferView bd12_buffer_view(BD12Buffer *buffer, VkFormat format,
                              VkDeviceSize offset, VkDeviceSize range,
                              int storage);
/* Same, for a view that a long-lived descriptor keeps referencing: never aged out. */
VkBufferView bd12_buffer_view_pinned(BD12Buffer *buffer, VkFormat format,
                                     VkDeviceSize offset, VkDeviceSize range,
                                     int storage);
/* Called once per presented frame; unpinned views unused for a while are freed. */
void bd12_device_advance_epoch(BD12Device *device);

/* Root signatures --------------------------------------------------------- */
BD12RootSignature *bd12_root_signature_create(
    BD12Device *device, const BD12RootParameter *parameters, uint32_t count);
void bd12_root_signature_destroy(BD12RootSignature *signature);
/* Static samplers resolve sampler bindings by register/space. */
int bd12_root_signature_set_static_samplers(BD12RootSignature *signature,
                                            const BD12StaticSampler *samplers,
                                            uint32_t count);

/* Pipelines ------------------------------------------------------------------ */
/* Push-constant-only compute pipeline (no descriptors). */
BD12ComputePipeline *bd12_compute_pipeline_create(BD12Device *device,
                                                  const uint32_t *spirv,
                                                  size_t spirv_bytes,
                                                  uint32_t push_bytes);
/* Internal: shared pipeline builder (set_layout may be VK_NULL_HANDLE; the
 * pipeline takes ownership of a non-null set layout). */
BD12ComputePipeline *bd12_compute_pipeline_build(
    BD12Device *device, const uint32_t *spirv, size_t spirv_bytes,
    uint32_t push_bytes, VkDescriptorSetLayout set_layout,
    uint32_t bindless_words);
/* Root-signature-bound compute pipeline: set 0 is built from the shader's
 * reflected bindings and resolved against the root signature at dispatch. */
BD12ComputePipeline *bd12_compute_pipeline_create_bound(
    BD12Device *device, const uint32_t *spirv, size_t spirv_bytes,
    const BD12ShaderBinding *bindings, uint32_t binding_count);
/* Same, from DXBC through the shared vkd3d-shader translator (bd12_translate.c). */
BD12ComputePipeline *bd12_compute_pipeline_create_dxbc(
    BD12Device *device, const uint8_t *dxbc, size_t dxbc_size, uint64_t hash);
/* The same for `root_signature` (may be NULL): with BEER_BD12_ROOT_PUSH a DXIL shader is translated for its root
 * signature (root arguments as push constants, tables through the heap mirror), else as above. */
BD12ComputePipeline *bd12_compute_pipeline_create_dxbc_rs(
    BD12Device *device, const uint8_t *dxbc, size_t dxbc_size, uint64_t hash, BD12RootSignature *root_signature);

/* Root arguments as push constants (bd12_rootpush.c) ------------------------------------------------------- */
/* Nonzero when BEER_BD12_ROOT_PUSH is on and the device supports it. */
int bd12_root_push_enabled(BD12Device *device);
void bd12_root_push_count(int graphics, int used);
/* The signature's push layout, or NULL when it does not fit the device's push-constant space. */
const BeerD3D12RootLayout *bd12_root_layout(BD12RootSignature *signature);
/* Binds the heaps (descriptor buffers when `db_layout` is set, else the mirror as set 1) and pushes the root
 * arguments of `state` when they changed since the last push on this bind point. 0 when the bound root signature
 * is not the layout the pipeline was translated for (`layout_hash`) or the heap is unavailable. */
int bd12_cmd_push_root_arguments(BD12CmdList *list, BD12BindState *state, VkPipelineBindPoint point,
                                 VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t push_bytes,
                                 uint64_t layout_hash, const struct BD12DbLayout *db_layout);
/* Binds the heap mirror set (set 1) with the sampler heap the list has bound. */
int bd12_mirror_bind(BD12CmdList *list, VkPipelineBindPoint point, VkPipelineLayout layout);
void bd12_compute_pipeline_destroy(BD12ComputePipeline *pipeline);
/* BEER_BD12_PIPE_STATS=all|<hash>[,<hash>...] (diagnostic, bd12_cmd.c): driver register/instruction statistics of
 * those pipelines (VK_KHR_pipeline_executable_properties), printed as [PIPESTATS] lines after creation. Compute
 * pipelines take their hash from g_bd12_stats_hash, set around their creation. Hashes match on their low 56 bits
 * (the form BEER_BD12_GPU_PROF prints). */
extern __thread uint64_t g_bd12_stats_hash;
VkPipelineCreateFlags bd12_pipe_stats_flags(uint64_t hash);
void bd12_pipe_stats_log(BD12Device *device, VkPipeline pipeline, uint64_t hash, const char *kind);
void bd12_cmd_dispatch(BD12CmdList *list, BD12ComputePipeline *pipeline,
                       const void *push, uint32_t x, uint32_t y, uint32_t z);

/* D3D12 state setters and bound dispatch (descriptor resolution at record
 * time into per-allocator descriptor sets). */
void bd12_cmd_set_descriptor_heaps(BD12CmdList *list,
                                   BD12DescriptorHeap *cbv_srv_uav,
                                   BD12DescriptorHeap *sampler);
void bd12_root_arguments_carry(const BD12RootSignature *from, const BD12RootSignature *to, BD12RootArgument *arguments);
void bd12_cmd_set_compute_root_signature(BD12CmdList *list,
                                         BD12RootSignature *signature);
void bd12_cmd_set_pipeline(BD12CmdList *list, BD12ComputePipeline *pipeline);
void bd12_cmd_set_compute_root_constants(BD12CmdList *list, uint32_t parameter,
                                         const uint32_t *data, uint32_t count,
                                         uint32_t dest_offset);
void bd12_cmd_set_compute_root_va(BD12CmdList *list, uint32_t parameter,
                                  uint64_t gpu_va);
void bd12_cmd_set_compute_root_table(BD12CmdList *list, uint32_t parameter,
                                     uint64_t gpu_handle);
/* Returns 0 (and records nothing) when a required binding cannot resolve. */
int bd12_cmd_dispatch_bound(BD12CmdList *list, uint32_t x, uint32_t y,
                            uint32_t z);

int bd12_cmd_dispatch_indirect_bound(BD12CmdList *list, BD12Buffer *args,
                                     VkDeviceSize offset);

/* Graphics (M4) ------------------------------------------------------------ */
BD12GraphicsPipeline *bd12_graphics_pipeline_create(
    BD12Device *device, const BD12GraphicsPipelineDesc *desc);
void bd12_graphics_pipeline_destroy(BD12GraphicsPipeline *pipeline);
/* Shared layouts (bd12_graphics.c): identical descriptor-set and pipeline layouts are one Vulkan object owned by the
 * device, as vkd3d-proton shares them per root signature, instead of one pair per pipeline. Callers never destroy
 * them. Returns VK_NULL_HANDLE on failure. */
VkDescriptorSetLayout bd12_shared_set_layout(BD12Device *device, const VkDescriptorSetLayoutCreateInfo *info);
VkPipelineLayout bd12_shared_pipeline_layout(BD12Device *device, const VkPipelineLayoutCreateInfo *info);
/* Closes an open vkCmdBeginRendering; every non-draw command calls this. */
void bd12_cmd_end_rendering(BD12CmdList *list);
/* Set-0 layouts mark array bindings PARTIALLY_BOUND (descriptor indexing) so a draw writes array elements only up
 * to the last one its root signature supplies. Fills flags[] (one per binding) and *info, and returns the pNext to
 * chain into VkDescriptorSetLayoutCreateInfo, or NULL when unsupported or disabled (BEER_BD12_NO_PARTIAL_ARRAYS=1). */
const void *bd12_layout_partial_arrays(BD12Device *device, const VkDescriptorSetLayoutBinding *bindings,
                                       uint32_t count, VkDescriptorBindingFlags *flags,
                                       VkDescriptorSetLayoutBindingFlagsCreateInfo *info);
int bd12_partial_arrays_enabled(BD12Device *device);
int bd12_binding_descriptor_type(const BD12ShaderBinding *binding,
                                 VkDescriptorType *type);
/* Allocates a descriptor set from the allocator's record-time pools (valid until it is reset). */
VkDescriptorSet bd12_allocate_descriptor_set(BD12CmdAllocator *allocator,
                                             VkDescriptorSetLayout layout);
/* A set holding exactly `writes` (their dstSet is ignored and overwritten): an identical set written earlier
 * from this allocator in the same frame, or a fresh one. Most draws bind the same resources as a recent draw,
 * and vkAllocateDescriptorSets + vkUpdateDescriptorSets per draw dominated driver time. */
VkDescriptorSet bd12_descriptor_set_for_writes(BD12CmdAllocator *allocator,
                                               VkDescriptorSetLayout layout,
                                               VkWriteDescriptorSet *writes,
                                               uint32_t count);
void bd12_set_cache_clear(BD12CmdAllocator *allocator);
void bd12_set_cache_free(BD12CmdAllocator *allocator);
VkDescriptorSet bd12_resolve_descriptor_set(
    BD12CmdList *list, BD12BindState *state, const BD12ShaderBinding *bindings,
    const VkDescriptorType *types, uint32_t binding_count,
    VkDescriptorSetLayout set_layout);

int bd12_descriptor_write_rtv(BD12DescriptorHeap *heap, uint32_t index,
                              BD12Image *image, VkFormat format, uint32_t mip,
                              uint32_t base_layer, uint32_t layer_count);
int bd12_descriptor_write_dsv(BD12DescriptorHeap *heap, uint32_t index,
                              BD12Image *image, VkFormat format, uint32_t mip,
                              uint32_t base_layer, uint32_t layer_count,
                              int read_only_depth, int read_only_stencil);

void bd12_cmd_set_graphics_root_signature(BD12CmdList *list,
                                          BD12RootSignature *signature);
void bd12_cmd_set_graphics_root_constants(BD12CmdList *list, uint32_t parameter,
                                          const uint32_t *data, uint32_t count,
                                          uint32_t dest_offset);
void bd12_cmd_set_graphics_root_va(BD12CmdList *list, uint32_t parameter,
                                   uint64_t gpu_va);
void bd12_cmd_set_graphics_root_table(BD12CmdList *list, uint32_t parameter,
                                      uint64_t gpu_handle);
void bd12_cmd_set_graphics_pipeline(BD12CmdList *list,
                                    BD12GraphicsPipeline *pipeline);
/* Descriptors are copied by value, like D3D12 OMSetRenderTargets. */
void bd12_cmd_set_render_targets(BD12CmdList *list,
                                 const BD12Descriptor *const *rtvs,
                                 uint32_t rtv_count, const BD12Descriptor *dsv);
void bd12_cmd_set_viewports(BD12CmdList *list, const VkViewport *viewports,
                            uint32_t count);   /* D3D convention (y down) */
void bd12_cmd_set_scissors(BD12CmdList *list, const VkRect2D *rects,
                           uint32_t count);
void bd12_cmd_set_topology(BD12CmdList *list, VkPrimitiveTopology topology);
/* D3D_PRIMITIVE_TOPOLOGY value; patch lists are mapped or dropped (no tessellation stages). */
void bd12_cmd_set_d3d_topology(BD12CmdList *list, uint32_t d3d_topology);
void bd12_cmd_set_vertex_buffers(BD12CmdList *list, uint32_t start,
                                 const uint64_t *gpu_va, const uint32_t *sizes,
                                 const uint32_t *strides, uint32_t count);
void bd12_cmd_set_index_buffer(BD12CmdList *list, uint64_t gpu_va,
                               uint32_t size, VkIndexType type);
void bd12_cmd_set_blend_constants(BD12CmdList *list, const float rgba[4]);
void bd12_cmd_set_stencil_ref(BD12CmdList *list, uint32_t ref);
void bd12_cmd_set_depth_bounds(BD12CmdList *list, float min, float max);
/* Depth-bounds test (OPTIONS2.DepthBoundsTestSupported, OMSetDepthBounds): opt-in BEER_BD12_DEPTH_BOUNDS=1 where the
 * Vulkan device has depthBounds. */
int bd12_depth_bounds_enabled(void);
/* ID3D12GraphicsCommandList5::RSSetShadingRate (combiners may be NULL) and RSSetShadingRateImage (NULL clears). */
void bd12_cmd_set_shading_rate(BD12CmdList *list, uint32_t rate, const uint32_t *combiners);
void bd12_cmd_set_shading_rate_image(BD12CmdList *list, struct BD12Image *image);
/* ID3D12GraphicsCommandList6::DispatchMesh and ExecuteIndirect DISPATCH_MESH arguments (count_buffer may be NULL). */
int bd12_cmd_dispatch_mesh(BD12CmdList *list, uint32_t x, uint32_t y, uint32_t z);
int bd12_cmd_dispatch_mesh_indirect(BD12CmdList *list, BD12Buffer *args, VkDeviceSize offset,
                                    BD12Buffer *count_buffer, VkDeviceSize count_offset,
                                    uint32_t max_count, uint32_t stride);

int bd12_cmd_draw(BD12CmdList *list, uint32_t vertex_count,
                  uint32_t instance_count, uint32_t first_vertex,
                  uint32_t first_instance);
int bd12_cmd_draw_indexed(BD12CmdList *list, uint32_t index_count,
                          uint32_t instance_count, uint32_t first_index,
                          int32_t base_vertex, uint32_t first_instance);
/* Argument layouts match D3D12_DRAW(_INDEXED)_ARGUMENTS. */
int bd12_cmd_draw_indirect(BD12CmdList *list, BD12Buffer *args,
                           VkDeviceSize offset, uint32_t count,
                           uint32_t stride);
int bd12_cmd_draw_indexed_indirect(BD12CmdList *list, BD12Buffer *args,
                                   VkDeviceSize offset, uint32_t count,
                                   uint32_t stride);

int bd12_cmd_draw_indirect_count(BD12CmdList *list, BD12Buffer *args,
                                 VkDeviceSize offset, BD12Buffer *count_buffer,
                                 VkDeviceSize count_offset, uint32_t max_count,
                                 uint32_t stride);
int bd12_cmd_draw_indexed_indirect_count(
    BD12CmdList *list, BD12Buffer *args, VkDeviceSize offset,
    BD12Buffer *count_buffer, VkDeviceSize count_offset, uint32_t max_count,
    uint32_t stride);

void bd12_cmd_clear_rtv(BD12CmdList *list, const BD12Descriptor *rtv,
                        const float color[4], uint32_t rect_count,
                        const VkRect2D *rects);
void bd12_cmd_clear_dsv(BD12CmdList *list, const BD12Descriptor *dsv,
                        VkImageAspectFlags aspects, float depth,
                        uint32_t stencil, uint32_t rect_count,
                        const VkRect2D *rects);

/* D3D12_RESOURCE_STATES -> Vulkan synchronization2 stage/access. */
VkPipelineStageFlags2 bd12_all_stages_no_indirect(void);
void bd12_cmd_indirect_sync(BD12CmdList *list);
void bd12_state_sync(uint32_t state, int is_source,
                     VkPipelineStageFlags2 *stage, VkAccessFlags2 *access);

/* Images (M3) ------------------------------------------------------------ */
/* Placed texture in a DEFAULT heap; initial_state is the D3D12 creation state. */
BD12Image *bd12_image_create_placed(BD12Heap *heap, VkDeviceSize offset,
                                    const BD12ImageDesc *desc,
                                    uint32_t initial_state);
/* A D3D12 reserved resource as a sparse-residency image whose tiles are the D3D12 standard shape `block` and whose
 * packed tail starts at `standard_mips` (GetResourceTiling's layout). NULL when sparse residency is unavailable or
 * the driver's layout differs; the caller then makes the resource fully resident. */
BD12Image *bd12_image_create_sparse(BD12Device *device, const BD12ImageDesc *desc, uint32_t initial_state,
                                    const uint32_t block[3], uint32_t standard_mips);
BD12Image *bd12_image_create_committed(BD12Device *device,
                                       const BD12ImageDesc *desc,
                                       uint32_t initial_state);
void bd12_image_destroy(BD12Image *image);
VkImageLayout bd12_layout_for_state(uint32_t state, int is_depth_stencil);
/* Cached view; NULL on failure. aspect 0 = sampled default (depth if the
 * format has depth, else color). */
VkImageView bd12_image_view(BD12Image *image, VkImageViewType type,
                            VkFormat format, VkImageAspectFlags aspect,
                            uint32_t base_mip,
                            uint32_t mip_count, uint32_t base_layer,
                            uint32_t layer_count);
/* Component swizzle of a sampled view, one VkComponentSwizzle per byte (r, g, b, a from the low byte); 0 is the
 * identity. bd12_dxgi_view_swizzle gives the mapping D3D defines for a view format (A8_UNORM reads (0,0,0,R)
 * from its R8 storage). Storage (UAV) views always use the identity. */
#define BD12_SWIZZLE(r, g, b, a) ((uint32_t)(r) | ((uint32_t)(g) << 8) | ((uint32_t)(b) << 16) | ((uint32_t)(a) << 24))
uint32_t bd12_dxgi_view_swizzle(uint32_t dxgi_format);
VkImageView bd12_image_view_swizzled(BD12Image *image, VkImageViewType type,
                                     VkFormat format, VkImageAspectFlags aspect,
                                     uint32_t base_mip, uint32_t mip_count,
                                     uint32_t base_layer, uint32_t layer_count,
                                     uint32_t swizzle);
/* Texel/block geometry of a format aspect. */
void bd12_format_block(VkFormat format, VkImageAspectFlags aspect,
                       uint32_t *block_width, uint32_t *block_height,
                       uint32_t *block_bytes);

#define BD12_ALL_SUBRESOURCES 0xffffffffu
/* D3D12 ResourceBarrier TRANSITION for a texture. subresource is the D3D12
 * index (mip + layer * mips + plane * mips * layers) or ALL_SUBRESOURCES. */
void bd12_cmd_transition_image(BD12CmdList *list, BD12Image *image,
                               uint32_t subresource, uint32_t before,
                               uint32_t after);
void bd12_cmd_uav_barrier_image(BD12CmdList *list, BD12Image *image);
/* Internal: called by every command that touches a texture. */
void bd12_image_ensure_initialized(BD12CmdList *list, BD12Image *image);

typedef struct {
    uint32_t subresource;
    int32_t x, y, z;
} BD12ImagePoint;

/* D3D12 CopyTextureRegion with a placed footprint (buffer <-> texture). The
 * buffer row pitch is in bytes. */
void bd12_cmd_copy_buffer_to_image(BD12CmdList *list, BD12Image *dst,
                                   BD12ImagePoint at, BD12Buffer *src,
                                   VkDeviceSize src_offset, uint32_t row_pitch,
                                   uint32_t width, uint32_t height,
                                   uint32_t depth);
void bd12_cmd_copy_image_to_buffer(BD12CmdList *list, BD12Buffer *dst,
                                   VkDeviceSize dst_offset, uint32_t row_pitch,
                                   BD12Image *src, BD12ImagePoint from,
                                   uint32_t width, uint32_t height,
                                   uint32_t depth);
void bd12_cmd_copy_image(BD12CmdList *list, BD12Image *dst, BD12ImagePoint at,
                         BD12Image *src, BD12ImagePoint from, uint32_t width,
                         uint32_t height, uint32_t depth);
void bd12_cmd_copy_image_depth_stencil(BD12CmdList *list, BD12Image *dst, BD12ImagePoint at,
                                       BD12Image *src, BD12ImagePoint from, uint32_t width,
                                       uint32_t height, uint32_t depth);

/* Image and sampler descriptors. */
int bd12_descriptor_write_image_srv_aspect(BD12DescriptorHeap *heap, uint32_t index,
                                           BD12Image *image, VkImageViewType type,
                                           VkFormat format, uint32_t base_mip,
                                           uint32_t mip_count, uint32_t base_layer,
                                           uint32_t layer_count,
                                           VkImageAspectFlags aspect);
int bd12_descriptor_write_image_srv(BD12DescriptorHeap *heap, uint32_t index,
                                    BD12Image *image, VkImageViewType type,
                                    VkFormat format, uint32_t base_mip,
                                    uint32_t mip_count, uint32_t base_layer,
                                    uint32_t layer_count);
/* As bd12_descriptor_write_image_srv, with the view's component swizzle (bd12_dxgi_view_swizzle). */
int bd12_descriptor_write_image_srv_view(BD12DescriptorHeap *heap, uint32_t index,
                                         BD12Image *image, VkImageViewType type,
                                         VkFormat format, uint32_t base_mip,
                                         uint32_t mip_count, uint32_t base_layer,
                                         uint32_t layer_count, VkImageAspectFlags aspect, uint32_t swizzle);
int bd12_descriptor_write_image_srv_mapped(BD12DescriptorHeap *heap, uint32_t index,
                                           BD12Image *image, VkImageViewType type,
                                           VkFormat format, uint32_t base_mip,
                                           uint32_t mip_count, uint32_t base_layer,
                                           uint32_t layer_count, uint32_t swizzle);
int bd12_descriptor_write_image_uav(BD12DescriptorHeap *heap, uint32_t index,
                                    BD12Image *image, VkImageViewType type,
                                    VkFormat format, uint32_t mip,
                                    uint32_t base_layer, uint32_t layer_count);
VkSampler bd12_sampler_get(BD12Device *device, const VkSamplerCreateInfo *info);
/* info is deduplicated device-wide; samplers live until the device dies. */
int bd12_descriptor_write_sampler(BD12DescriptorHeap *heap, uint32_t index,
                                  const VkSamplerCreateInfo *info);

/* Extras (bd12_extra.c) -------------------------------------------------- */
/* Size/alignment a placed image needs in a DEFAULT heap. */
int bd12_image_requirements(BD12Device *device, const BD12ImageDesc *desc,
                            VkDeviceSize *size, VkDeviceSize *alignment);
/* Full memory dependency (UAV barrier on all resources, aliasing barriers). */
void bd12_cmd_global_barrier(BD12CmdList *list);
/* D3D12 aliasing barrier: earlier writes made available before the aliased memory is reused; for an image being
 * activated no visibility is needed (its first use initialises it). */
void bd12_cmd_alias_barrier(BD12CmdList *list, int after_is_image);
int bd12_debug_sync_all(void);
extern int g_bd12_sync_all_live;
extern int g_bd12_rt_sync_live;
extern int g_bd12_defer_live, g_bd12_alias_live;   /* control command gfx_wait_opts; -1 = the environment decides */
int bd12_dispatch_rec_request(const char *dir, uint64_t hash, int count);
void bd12_trace_frame_advance(void);
int bd12_trace_active(void);
void bd12_trace_request(void);
int bd12_debug_dump(void *list_iface, void *resource_iface, const char *name);
int bd12_debug_stretch(void *list_iface, void *source_iface, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                       void *target_iface);
int bd12_cs_watch_index(uint64_t hash);
void bd12_cs_watch_count(uint64_t hash);
void bd12_cs_watch_report(void);
/* D3D12 ClearUnorderedAccessView* on buffers (all four values equal) and
 * images. Colors are raw 32-bit patterns (uint) or floats. */
void bd12_cmd_clear_uav_buffer(BD12CmdList *list, BD12Buffer *buffer,
                               VkDeviceSize offset, VkDeviceSize size,
                               uint32_t value);
void bd12_cmd_clear_uav_image(BD12CmdList *list, const BD12Descriptor *uav,
                              const VkClearColorValue *color);
void bd12_cmd_resolve_image(BD12CmdList *list, BD12Image *dst,
                            uint32_t dst_subresource, BD12Image *src,
                            uint32_t src_subresource);
/* Copies a buffer range written by the CPU into a command stream (used for
 * small constant updates). */
void bd12_cmd_update_buffer(BD12CmdList *list, BD12Buffer *dst,
                            VkDeviceSize offset, VkDeviceSize size,
                            const void *data);


/* Opt-in host profiler (BEER_BD12_PROF=1): accumulated wall time per section,
 * printed about every two seconds by queue_execute. Racy by design. */
enum { BD12_PROF_EXECUTE, BD12_PROF_SUBMIT, BD12_PROF_PSO, BD12_PROF_RESOLVE,
       BD12_PROF_FENCE_WAIT, BD12_PROF_FINISH, BD12_PROF_PRESENT, BD12_PROF_HEAP_CREATE,
       BD12_PROF_HEAP_DESTROY,
       BD12_PROF_ALLOC_SET, BD12_PROF_UPDATE_SETS,
       BD12_PROF_SUBMIT_LOCK, BD12_PROF_VK_SUBMIT, BD12_PROF_REAP, BD12_PROF_LIST_FINISH,
       BD12_PROF_RESOURCE, BD12_PROF_VIEW, BD12_PROF_DESC_COPY, BD12_PROF_PSO_VK, BD12_PROF_COUNT };
extern uint64_t g_bd12_prof_ns[BD12_PROF_COUNT];
extern uint64_t g_bd12_prof_calls[BD12_PROF_COUNT];
/* The same counters for the calling thread only (the hitch lines show what the presenting thread itself did). */
extern __thread uint64_t g_bd12_tprof_ns[BD12_PROF_COUNT];
extern __thread uint64_t g_bd12_tprof_calls[BD12_PROF_COUNT];
/* Per-draw timing is only read with BEER_BD12_PROF or BEER_BD12_HITCH. This runs for every descriptor copy and view
 * (tens of thousands per frame): the answer is one cached load, and no counter is written when profiling is off. */
static inline int bd12_prof_enabled(void)
{
    static int on = -1;
    int v = on;
    if (v < 0) {
        v = getenv("BEER_BD12_PROF") || getenv("BEER_BD12_HITCH") ? 1 : 0;
        on = v;
    }
    return v;
}
static inline uint64_t bd12_prof_now(void)
{
    if (!bd12_prof_enabled()) return 0;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
#define BD12_PROF_BEGIN() const uint64_t bd12_prof_t0_ = bd12_prof_now()
/* The counters are shared by every thread: do not touch their cache line when profiling is off. */
#define BD12_PROF_END(id) BD12_PROF_ADD(id, bd12_prof_t0_)
#define BD12_PROF_ADD(id, t0) do { if (bd12_prof_enabled()) { const uint64_t d_ = bd12_prof_now() - (t0); \
                               g_bd12_prof_ns[id] += d_; ++g_bd12_prof_calls[id]; \
                               g_bd12_tprof_ns[id] += d_; ++g_bd12_tprof_calls[id]; } } while (0)
void bd12_prof_report(void);
/* Steps inside heap and resource creation (BEER_BD12_PROF / BEER_BD12_HITCH): which part of a create costs. */
enum { BD12_C_DEDICATED, BD12_C_SUBALLOC, BD12_C_ZERO, BD12_C_MAP, BD12_C_IMG_CREATE, BD12_C_IMG_CHECK,
       BD12_C_IMG_BIND, BD12_C_BUF_CREATE, BD12_C_BUF_BIND, BD12_C_VA_INSERT, BD12_C_VA_REMOVE, BD12_C_ALLOC_INFO,
       BD12_C_ZERO_LOCK, BD12_C_ZERO_BEGIN, BD12_C_ZERO_CMD, BD12_C_COUNT };
extern uint64_t g_bd12_cprof_ns[BD12_C_COUNT], g_bd12_cprof_calls[BD12_C_COUNT];
#define BD12_CPROF_ADD(id, t0) do { if (bd12_prof_enabled()) { \
        __atomic_add_fetch(&g_bd12_cprof_ns[id], bd12_prof_now() - (t0), __ATOMIC_RELAXED); \
        __atomic_add_fetch(&g_bd12_cprof_calls[id], 1, __ATOMIC_RELAXED); } } while (0)
void bd12_cprof_print(int reset);
/* BEER_BD12_HITCH=<ms>: for every frame (present to present) slower than that, print what BD12 did in it. */
void bd12_hitch_present(void);
/* Recorded-command counters for the per-frame stats lines (BEER_BD11_STATS): barriers, render passes. */
extern uint64_t g_bd12_cmd_counts[4];
enum { BD12_COUNT_BARRIER, BD12_COUNT_RENDER_PASS, BD12_COUNT_SUBMIT };

/* Resource monitor (the manager's Monitor page, {"cmd":"monitor"}): live bytes and counts of every buffer and image
 * by kind. Updated once per create/destroy with relaxed atomics; nothing runs per frame. */
enum { BD12_MON_TEXTURE, BD12_MON_RENDER_TARGET, BD12_MON_DEPTH, BD12_MON_STORAGE_IMAGE, BD12_MON_STREAMED_TEXTURE,
       BD12_MON_BUFFER, BD12_MON_UPLOAD, BD12_MON_READBACK, BD12_MON_STREAMED_BUFFER, BD12_MON_RAYTRACING,
       BD12_MON_INTERNAL, BD12_MON_COUNT };
extern uint64_t g_bd12_mon_bytes[BD12_MON_COUNT], g_bd12_mon_count[BD12_MON_COUNT];
extern uint64_t g_bd12_mon_owned_bytes;   /* heaps owned by committed resources (the rest are the game's heaps) */
extern uint64_t g_bd12_mon_placed_bytes;  /* resources placed in the game's heaps */
extern uint64_t g_bd12_mon_draws, g_bd12_mon_dispatches;   /* recorded, summed when each list closes */
/* Allocations made by this thread while it is >= 0 go to that category (Beer's own rings and readbacks). */
extern __thread int t_bd12_mon_tag;
void bd12_mon_retag_buffer(BD12Buffer *buffer, int category);
/* Writes the monitor's "gpu_memory" JSON object (no trailing newline). Returns the length. */
size_t bd12_monitor_json(char *out, size_t size);


/* Work BD12 silently could not execute. Every site that skips a draw or
 * dispatch increments a counter; the totals are reported on stderr every few
 * seconds while nonzero so an unsupported path is visible instead of showing up
 * as missing geometry. */
enum {
    BD12_DROP_DRAW_NO_STATE, BD12_DROP_DRAW_NO_DESCRIPTORS,
    BD12_DROP_DISPATCH_NO_STATE, BD12_DROP_DISPATCH_NO_DESCRIPTORS,
    BD12_DROP_INDIRECT_MULTI_ARG, BD12_DROP_INDIRECT_DISPATCH_COUNT,
    BD12_DROP_PSO_FAILED, BD12_DROP_DRAW_PATCH_LIST, BD12_DROP_COUNT
};
extern uint64_t g_bd12_drops[BD12_DROP_COUNT];
#define BD12_DROP(reason) __atomic_add_fetch(&g_bd12_drops[reason], 1, __ATOMIC_RELAXED)


/* Queries (occlusion, timestamp). `index` addresses one query in `pool`. */
void bd12_cmd_begin_query(BD12CmdList *list, VkQueryPool pool, uint32_t index);
void bd12_cmd_end_query(BD12CmdList *list, VkQueryPool pool, uint32_t index);
void bd12_cmd_write_timestamp(BD12CmdList *list, VkQueryPool pool, uint32_t index);
/* Copies query results as 64-bit values into `dst` at `offset`. */
void bd12_cmd_copy_query_results(BD12CmdList *list, VkQueryPool pool,
                                 uint32_t first, uint32_t count,
                                 BD12Buffer *dst, VkDeviceSize offset);

/* Ray tracing acceleration structures (bd12_raytracing.c). `inputs` is a
 * D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS; sizes[] receives
 * result, scratch and update-scratch bytes. */
int bd12_rt_prebuild(BD12Device *device, const void *inputs, uint64_t sizes[3]);
/* `desc` is a D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC. */
void bd12_cmd_build_as(BD12CmdList *list, const void *desc);
void bd12_cmd_copy_as(BD12CmdList *list, uint64_t dst, uint64_t src, uint32_t mode);
void bd12_cmd_emit_as_info(BD12CmdList *list, uint64_t dest, uint32_t type,
                           uint32_t source_count, const uint64_t *sources);
void bd12_rt_buffer_release(BD12Buffer *buffer);
VkAccelerationStructureKHR bd12_rt_as_from_va(BD12Device *device, uint64_t va);
void bd12_rt_load(BD12Device *device);

/* Bindless descriptor heap mirror (bd12_mirror.c): a CBV/SRV/UAV heap's
 * descriptors mirrored into one update-after-bind Vulkan set (set 1) so shaders
 * can index the whole heap. */
#define BD12_MIRROR_COUNT 1000000u
VkDescriptorSetLayout bd12_mirror_layout(BD12Device *device);
void bd12_mirror_forget_image(struct BD12Image *image);
/* Creates the mirror now (call right after creating a shader-visible heap). */
void bd12_mirror_enable(BD12DescriptorHeap *heap);
/* Heap slots [first, first+count) were (re)written; updates the heap's mirror if it has one. */
void bd12_mirror_write(BD12DescriptorHeap *heap, uint32_t first, uint32_t count);
void bd12_mirror_heap_release(BD12DescriptorHeap *heap);
/* Unique GPU-handle window base for a new heap. */
uint64_t bd12_heap_next_gpu_base(void);

/* Descriptor heaps as descriptor buffers (bd12_heapdb.c). */
typedef struct BD12DbLayout BD12DbLayout;
void bd12_db_init(BD12Device *device);
/* Heap with a registered descriptor mapping, so CPU handles into it resolve through bd12_heap_from_cpu; it also
 * gets Vulkan descriptor storage when descriptor buffers are in use. flags: BD12_HEAP_FLAG_*. */
BD12DescriptorHeap *bd12_descriptor_heap_create_ex(BD12Device *device, uint32_t type, uint32_t count, uint32_t flags);
int bd12_heapdb_heap_destroy(BD12DescriptorHeap *heap);
BD12DescriptorHeap *bd12_heap_from_cpu(const void *handle);
/* After writing `count` descriptor records at CPU handle `first`: encodes their Vulkan descriptors (null ones as
 * `null_type`, VK_DESCRIPTOR_TYPE_MAX_ENUM if unknown) and updates the mirror. */
void bd12_heap_written(const void *first, uint32_t count, VkDescriptorType null_type);
int bd12_heap_encode_probe(BD12DescriptorHeap *heap, uint32_t index, uint8_t *out, uint32_t out_size, uint8_t *meta);
/* After copying `count` records from `src` to `dst`: copies their Vulkan descriptors too. */
void bd12_heap_copied(const void *dst, const void *src, uint32_t count);
void bd12_db_forget_image(struct BD12Image *image);
/* Pipeline layout for root-signature pipelines of `rs` (NULL without descriptor buffers). */
const BD12DbLayout *bd12_db_layout(const BD12RootSignature *rs);
VkPipelineLayout bd12_db_pipeline_layout(const BD12DbLayout *layout);
BD12ComputePipeline *bd12_compute_pipeline_build_db(BD12Device *device, const uint32_t *spirv, size_t spirv_bytes,
                                                    const BD12DbLayout *db_layout, uint32_t root_push_bytes,
                                                    uint64_t root_layout_hash);
uint32_t bd12_db_push_size(const BD12Device *device);
VkShaderStageFlags bd12_db_push_stages(const BD12Device *device);
int bd12_db_prepare(BD12CmdList *list);
void bd12_db_bind(BD12CmdList *list, VkPipelineBindPoint point, const BD12DbLayout *layout);
/* Binding-state invalidation: `which` 0 = graphics, 1 = compute. */
void bd12_cmd_invalidate_point(BD12CmdList *list, int which);
int bd12_db_accel_in_heap(const BD12Device *device);
/* The push-descriptor set root CBVs are bound in as uniform buffers (binding = root descriptor slot), 0 when root
 * CBVs stay GPU addresses in the push block. Opt-in: BEER_BD12_CBV_PUSH=1. */
uint32_t bd12_db_cbv_push_set(const BD12Device *device);
/* First set index of the sampler-table sets, 0 when sampler tables are read from the heap array (default).
 * Opt-in: BEER_BD12_SAMPLER_SETS=1. */
uint32_t bd12_db_sampler_table_set(const BD12Device *device);
void bd12_db_bind_sampler_tables(BD12CmdList *list, VkPipelineBindPoint point, const struct BD12DbLayout *layout,
                                 const BD12BindState *state);
/* Pushes the root CBVs of `state` that differ from what the list holds for this bind point. */
void bd12_db_push_cbvs(BD12CmdList *list, VkPipelineBindPoint point, const struct BD12DbLayout *layout,
                       const BD12BindState *state);
int bd12_db_ssbo(const BD12Device *device, uint32_t *alignment);
int bd12_db_split_raw(const BD12Device *device);
void bd12_rp_trace_record(BD12CmdList *list, const BD12BindState *state, uint64_t shader_hash);
void bd12_rp_snap_uav_after(BD12CmdList *list, const BD12BindState *state, uint64_t shader_hash, uint32_t x, uint32_t y,
                            uint32_t z);
void bd12_rp_rec_dump(BD12CmdList *list, const BD12BindState *state, uint64_t shader_hash, uint32_t x, uint32_t y,
                      uint32_t z);
void bd12_rp_snap_dispatch(BD12CmdList *list, const BD12BindState *state, uint64_t shader_hash, uint32_t x, uint32_t y,
                           uint32_t z);
void bd12_rp_snap_dump(void);
void bd12_rp_trace_submit(const BD12CmdList *list);
void bd12_cmd_invalidate_bindings(BD12CmdList *list);
/* Barrier batching: between begin and end, image, buffer and global barriers are collected and recorded as one
 * dependency (ending rendering once). Outside a batch they are recorded immediately. */
int bd12_query_in_pass_enabled(void);
int bd12_cmd_begin_query_in_pass(BD12CmdList *list, VkQueryPool pool, uint32_t index);
void bd12_cmd_pass_queries_start(BD12CmdList *list);
void bd12_cmd_pass_queries_stop(BD12CmdList *list);
void bd12_cmd_reset_queries(BD12CmdList *list, VkQueryPool pool, uint32_t first, uint32_t count);
void bd12_cmd_end_rendering_only(BD12CmdList *list);   /* without recording deferred barriers */
void bd12_cmd_barrier_batch_begin(BD12CmdList *list);
void bd12_cmd_barrier_batch_end(BD12CmdList *list);
void bd12_cmd_barrier_flush(BD12CmdList *list);
void bd12_cmd_add_image_barrier(BD12CmdList *list, const VkImageMemoryBarrier2 *barrier);
void bd12_cmd_add_memory_barrier(BD12CmdList *list, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                                 VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access);
/* Push-constant contents changed outside bd12_cmd_push_root_arguments. A command buffer has one push-constant
 * store shared by every bind point (vkCmdPushConstants takes no bind point), so neither point's cached root
 * arguments are in it any more. */
static inline void bd12_cmd_push_disturbed(BD12CmdList *list)
{
    list->root_push_key[0] = list->root_push_key[1] = 0;
}
/* A draw/dispatch bound descriptor sets or push constants of a non-descriptor-buffer pipeline layout. */
static inline void bd12_cmd_note_set_binding(BD12CmdList *list, int which)
{
    list->db_offsets_valid[which] = 0;
    list->db_static[which] = NULL;
    list->cbv_pushed_valid[which] = 0;
    list->sampler_sets_valid[which] = 0;
    if (which) list->bound_compute = VK_NULL_HANDLE;
    bd12_cmd_push_disturbed(list);
}
/* Before a draw/dispatch outside rendering: creates the bound heap's mirror
 * and initializes images it exposes. Returns 0 if bindless is unavailable. */
int bd12_mirror_prepare(BD12CmdList *list);
int bd12_bindless_heap_index(BD12CmdList *list, BD12BindState *state,
                             const BD12ShaderBinding *b, uint32_t *index);
/* Binds set 1 and pushes the per-binding heap indices. */
int bd12_cmd_bind_bindless(BD12CmdList *list, BD12BindState *state,
                           VkPipelineBindPoint point, VkPipelineLayout layout,
                           VkShaderStageFlags stages,
                           const BD12ShaderBinding *bindless, uint32_t count,
                           uint32_t words);

/* Sampler-feedback resolves (bd12_feedback.c): opaque R64 map <-> R8_UINT MinMip / MipRegionUsed data. */
typedef enum { BD12_FEEDBACK_DECODE_MIN_MIP, BD12_FEEDBACK_DECODE_MIP_USED, BD12_FEEDBACK_ENCODE_MIN_MIP,
               BD12_FEEDBACK_ENCODE_MIP_USED } BD12FeedbackVariant;
typedef struct BD12FeedbackOp {
    BD12FeedbackVariant variant;
    struct BD12Image *map;           /* R64_UINT map, one Vulkan mip */
    uint32_t map_pitch, map_rows;    /* its (padded) extent */
    uint32_t map_layer, layers;      /* first array layer and count */
    uint32_t mips, mip;              /* paired texture mip count; MIP_USED: the mip of this pass */
    uint32_t x0, y0, w, h;           /* region rectangle (in that mip's region grid) */
    struct BD12Image *r8_image;      /* R8_UINT side: an image (subresource r8_mip + layer * r8_mips) ... */
    uint32_t r8_mip, r8_mips, r8_layer;
    int32_t r8_x, r8_y;
    BD12Buffer *r8_buffer;           /* ... or a buffer (tight rows) */
    VkDeviceSize r8_offset;
} BD12FeedbackOp;
int bd12_cmd_feedback_transcode(BD12CmdList *list, const BD12FeedbackOp *op);

int bd12_scratch_alloc(BD12CmdAllocator *a, VkDeviceSize size,
                       BD12Buffer **buffer, VkDeviceSize *offset, void **ptr);

/* Compute buffer capture of a traced frame (bd12_capture.c, diagnostic). */
void bd12_capture_image(BD12CmdList *list, struct BD12Image *image, const char *name);
void bd12_capture_srv_depth(BD12CmdList *list, struct BD12Image *image, uint32_t mip,
                            uint32_t base_layer, uint32_t layers, uint64_t shader, uint32_t reg);
int bd12_capture_rt_enabled(void);
void bd12_capture_rt_pass(BD12CmdList *list);
int bd12_capture_enabled(void);
int bd12_capture_wants(uint64_t hash);
void bd12_capture_begin(void);
void bd12_capture_note(uint32_t cls, uint32_t space, uint32_t reg, VkBuffer buffer,
                       VkDeviceSize offset, VkDeviceSize range);
void bd12_capture_record(BD12CmdList *list, int post, uint64_t hash,
                         uint32_t x, uint32_t y, uint32_t z);
void bd12_capture_note_image(uint32_t reg, uint32_t space, struct BD12Image *image,
                             uint32_t mip);
void bd12_capture_indirect(BD12CmdList *list, uint64_t pso, uint32_t type,
                           BD12Buffer *args, VkDeviceSize arg_offset,
                           BD12Buffer *count, VkDeviceSize count_offset,
                           uint32_t max_count, uint32_t stride);
void bd12_capture_readback(BD12Buffer *dst, VkDeviceSize offset, VkDeviceSize size, uint64_t src_va);
int bd12_capture_rb_pending(void);
void bd12_capture_rb_flush(void);
void bd12_capture_end(void);
void bd12_capture_flush(void);
/* Frame breakdown (manager, gfx_frame_capture): dumps every render pass of the next frame into dir as PPM files, then
 * writes dir/done. Returns 0 while an earlier request is still running. */
int bd12_frame_capture_request(const char *dir, int mode);   /* 0 passes, 1 + compute, 2 every draw/dispatch */
void bd12_capture_dispatch_step(BD12CmdList *list, const BD12BindState *state, uint64_t hash);
void bd12_capture_rays_step(BD12CmdList *list, const uint32_t dims[3]);   /* after a DispatchRays */
void bd12_capture_volume_live(BD12Image *image, int live);                /* 3D UAV images, for the above */
void bd12_capture_draw_step(BD12CmdList *list);
int bd12_frame_capture_state(void);       /* 0 idle, 1 waiting for the frame, 2 written */
int bd12_capture_pending(void);

/* DXR state objects on VK_KHR_ray_tracing_pipeline (bd12_rtpipe.c). A state object keeps its description (library
 * blobs are interned) and is translated and compiled lazily, on the first shader identifier request or dispatch. */
typedef struct BD12RtExport { char name[128]; char rename_from[128]; } BD12RtExport;
typedef struct BD12RtLibrary {
    const uint8_t *code;          /* interned, never freed while the process lives */
    size_t size;
    BD12RtExport *exports;        /* empty = every entry point of the library */
    uint32_t export_count;
} BD12RtLibrary;
typedef struct BD12RtHitGroup {
    char name[128];
    uint32_t type;                /* 0 triangles, 1 procedural */
    char any_hit[128], closest_hit[128], intersection[128];
} BD12RtHitGroup;
/* A local root signature associated with an export (shader or hit group name; "" = the default for exports without an
 * explicit association). Converted at CreateStateObject, so it does not depend on the root signature object living on. */
#define BD12_RT_LOCAL_MAX_PARAMS 32
typedef struct BD12RtLocalSig {
    char export_name[128];
    uint32_t param_count;
    BeerD3D12LocalParam params[BD12_RT_LOCAL_MAX_PARAMS];
} BD12RtLocalSig;
typedef struct BD12RtDesc {
    BD12RtLibrary *libraries;
    uint32_t library_count;
    BD12RtHitGroup *hit_groups;
    uint32_t hit_group_count;
    BD12RtLocalSig *locals;
    uint32_t local_count;
    uint32_t max_payload, max_attributes, max_recursion;
    BD12RootSignature *global_root_signature;
} BD12RtDesc;
typedef struct BD12RtPipeline BD12RtPipeline;

const uint8_t *bd12_rt_intern_blob(const uint8_t *code, size_t size);
BD12RtPipeline *bd12_rt_pipeline_create(BD12Device *device, const BD12RtDesc *desc);   /* takes ownership of desc arrays */
void bd12_rt_pipeline_destroy(BD12RtPipeline *pipeline);
/* The description a state object was created from (collections are merged into the pipelines that use them). */
const BD12RtDesc *bd12_rt_pipeline_desc(const BD12RtPipeline *pipeline);
void bd12_rt_stats_take(uint64_t *dispatches, uint64_t *rays);   /* DispatchRays calls/rays since the last take */
/* 32-byte shader identifier of an export or hit group (builds the pipeline on first use), or NULL. */
const uint8_t *bd12_rt_pipeline_identifier(BD12RtPipeline *pipeline, const char *name);
/* GPU checkpoints (BEER_VK_CHECKPOINTS=1): mark the next command, dump the last reached ones after a fault. */
void bd12_ckpt_mark(BD12CmdList *list, uint32_t kind, uint64_t a, uint64_t b, uint32_t w, uint32_t h, uint32_t d);
void bd12_ckpt_dump(void);
void bd12_srv_dump_draw(BD12CmdList *list, uint64_t pso, const BD12BindState *state);
void bd12_srv_dump_list_end(BD12CmdList *list);
void bd12_srv_dump_write(void);
void bd12_buffer_view_unpin(BD12Device *device, BD12Buffer *buffer, uint32_t serial, VkFormat format, VkDeviceSize offset,
                            VkDeviceSize range);
void bd12_view_stats(uint64_t *views, uint64_t *pinned);
void bd12_buffer_views_release(BD12Buffer *buffer);
void bd12_ckpt_args(uint64_t args_va, uint64_t count_va);
void bd12_zero_flush(BD12Device *device);
/* live-object registry for descriptor-referenced buffers and images (bd12_live.c) */
void bd12_live_add(const void *ptr);
void bd12_live_remove(const void *ptr);
int bd12_live_has(const void *ptr);
uint32_t bd12_live_serial(void);
/* 0 when the buffer/image a descriptor was written for has since been destroyed. */
int bd12_descriptor_alive(const BD12Descriptor *d);
void bd12_canary_arm(BD12Device *device);
void bd12_canary_check(const char *where);
int bd12_cmd_dispatch_rays(BD12CmdList *list, BD12RtPipeline *pipeline, const uint8_t *desc);

/* Shader-constant finder and tweaks (bd12_cbtweak.c): the manager's Graphics window watches the constant buffers
 * every draw uses, scans them for values that react to what you do in the game, and overrides chosen floats. */
extern int g_bd12_cbt_active;   /* nonzero while capture is on or any tweak is enabled */
void bd12_cbt_observe(uint64_t pso_hash, uint32_t stage, uint32_t space, uint32_t reg,
                      BD12Buffer *buffer, VkDeviceSize offset, VkDeviceSize range);
void bd12_cbt_frame_advance(void);
/* BEER_BD12_GPU_PROF=1: GPU time per shader from a timestamp before every draw/dispatch/copy (bd12_gpuprof.c). */
void bd12_gpuprof_list_begin(BD12CmdList *list);
void bd12_gpuprof_mark(BD12CmdList *list, uint32_t kind, uint64_t tag);
void bd12_gpuprof_list_end(BD12CmdList *list);
void bd12_gpuprof_list_destroy(BD12CmdList *list);
void bd12_gpuprof_report(void);
void bd12_cbt_handle(const char *cmd, const char *request, char *out, size_t size);

/* bd12_translate.c: bindless descriptor-index clamp (BEER_BD12_HEAP_CLAMP, default on) and the module helper using it. */
int bd12_heap_clamp_enabled(void);
uint32_t *bd12_spv_heap_clamp(const uint32_t *in, size_t bytes, size_t *out_bytes);
VkResult bd12_create_shader_module(BD12Device *device, const uint32_t *code, size_t bytes, VkShaderModule *module);
uint64_t bd12_spv_hash_now_ns(void);
void bd12_spv_hash_pipeline(const char *kind, uint64_t start_ns);

#endif
