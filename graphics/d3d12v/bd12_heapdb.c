#define _GNU_SOURCE
#include "bd12.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* D3D12 descriptor heaps as Vulkan descriptor buffers (VK_EXT_descriptor_buffer + VK_EXT_mutable_descriptor_type).
 *
 * Every CBV/SRV/UAV and sampler heap carries the Vulkan descriptor bytes of its descriptors next to BD12's own
 * descriptor records. For a shader-visible heap those bytes live in a host-visible descriptor buffer, so creating
 * a view or copying descriptors into the heap is the GPU-visible write: no descriptor sets, update calls, locks or
 * per-draw resolving. CPU-only heaps keep the bytes in host memory and CopyDescriptors copies them over.
 *
 * Shaders translated for their root signature (bd12_rootpush.c, BEER_HEAP_MODEL_MUTABLE) see:
 *   set 0, binding 0: the CBV/SRV/UAV heap, one array of mutable descriptors indexed by heap slot;
 *   set 1, binding 0: the sampler heap;
 *   set 2, binding i: the root signature's static sampler i (embedded immutable samplers).
 * Sets 0 and 1 and the push-constant range are identical in every such pipeline layout, so the heaps stay bound
 * across pipeline and root-signature changes; only set 2 follows the root signature.
 *
 * A D3D12 CPU descriptor handle is a pointer into a heap's descriptor array. Heaps created through the API live in
 * granule-aligned mappings registered in a lock-free table, so the heap of any handle is found in O(1). */

#define GRANULE_SHIFT 20u                       /* 1 MiB: 8192 descriptors */
#define GRANULE ((size_t)1 << GRANULE_SHIFT)
#define REG_SLOTS 65536u
#define HEAP_SLOTS (1u << 20)                   /* descriptors addressable through set 0 */
#define SAMPLER_SLOTS 2048u                     /* D3D12 sampler heap limit */
#define MAX_STATIC 64u
#define META_BYTES 16u                          /* per heap slot: u32 offset, u32 size, u64 counter address */

/* T_ACCEL is last: it joins the mutable type list only with ray tracing on and a driver that accepts it
 * (db->mutable_count), so heaps without it keep exactly the layout and stride they had before. */
enum { T_SAMPLED, T_STORAGE_IMAGE, T_UNIFORM_TEXEL, T_STORAGE_TEXEL, T_UBO, T_SSBO, T_ACCEL, T_COUNT };
static const VkDescriptorType k_mutable_types[T_COUNT] = {
    VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
    VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR
};

typedef struct BD12DbLayout {
    VkDescriptorSetLayout statics;              /* set 2 */
    VkPipelineLayout layout;
    uint32_t static_count;
    VkSampler samplers[MAX_STATIC];
} BD12DbLayout;

struct BD12DescriptorBuffers {
    PFN_vkGetDescriptorEXT GetDescriptor;
    PFN_vkGetDescriptorSetLayoutSizeEXT GetLayoutSize;
    PFN_vkGetDescriptorSetLayoutBindingOffsetEXT GetBindingOffset;
    PFN_vkCmdBindDescriptorBuffersEXT CmdBindBuffers;
    PFN_vkCmdSetDescriptorBufferOffsetsEXT CmdSetOffsets;
    PFN_vkCmdBindDescriptorBufferEmbeddedSamplersEXT CmdBindEmbedded;
    PFN_vkCmdPushDescriptorSetKHR CmdPushDescriptorSet;
    /* Root CBVs as uniform buffers: a push-descriptor set after the other sets (index cbv_set), one uniform buffer per
     * root descriptor slot. vkd3d-proton does the same on NVIDIA, whose constant-buffer path is much faster than
     * reading through a raw address (it measured ~15%). 0 = off (root CBVs are addresses in the push block). */
    VkDescriptorSetLayout cbv_layout;
    uint32_t cbv_set;
    /* Sampler tables as their own sets (BEER_BD12_SAMPLER_SETS=1, see BeerD3D12RootLayout.sampler_table_set):
     * BEER_SAMPLER_TABLE_SETS copies of table_layout after the other sets, each bound into the sampler heap's
     * buffer at its table's first descriptor. table_bias: where the heap's descriptor 0 lies relative to the
     * layout's binding 0. */
    VkDescriptorSetLayout table_layout;
    uint32_t table_set;
    VkDeviceSize table_bias;
    /* Nonzero: the driver's set-offset alignment is coarser than a sampler descriptor (NVIDIA: 64 against 4 bytes),
     * so a set cannot start at any descriptor. Each sampler heap buffer then carries, after its descriptors, one
     * aligned copy ("window") of BEER_SAMPLER_TABLE_SLOTS descriptors per possible table start, kept current by the
     * descriptor writes (sampler_windows_update); a table's set is bound at its start's window. This is the bytes
     * per window. */
    uint32_t table_window;
    uint32_t type_size[T_COUNT];
    uint32_t mutable_count;       /* entries of k_mutable_types in the heap's mutable list (T_ACCEL or T_SSBO + 1) */
    uint32_t sampler_size;
    uint32_t resource_stride, sampler_stride;
    VkDeviceSize resource_offset, sampler_offset;   /* binding 0 within its set */
    VkDeviceSize offset_alignment;
    uint64_t max_texel_elements;
    int null_descriptor;
    VkDescriptorSetLayout resource_layout, sampler_layout;
    uint32_t push_size;
    VkShaderStageFlags push_stages;
    int32_t memory_type;
    /* Storage-buffer mode (BEER_BD12_SSBO): raw/structured views are SSBOs in the heap, with each heap's metadata
     * ({offset, size} inside the aligned SSBO and the UAV counter address, META_BYTES per slot) bound as set 3. */
    int ssbo;
    int split;                                  /* set 4: the per-slot storage-buffer array (heap->raw) */
    VkDescriptorSetLayout meta_layout;          /* set 3: binding 0, the bound heap's metadata buffer */
    VkDeviceSize meta_desc_size;
    VkDeviceSize ssbo_alignment;                /* minStorageBufferOffsetAlignment */
    /* Bound when a list has no heap of that kind: shaders must not read them, but sets 0 and 1 need a buffer. */
    BD12DescriptorHeap *dummy[2];
    pthread_mutex_t lock;                       /* layouts */
    BD12DbLayout **layouts;
    size_t layout_count, layout_capacity;
    /* Images referenced by heap descriptors whose first-use layout transition is not recorded yet. */
    pthread_mutex_t pending_lock;
    BD12Image **pending;
    size_t pending_count, pending_capacity;
};

/* Handle -> heap registry ----------------------------------------------------------------------------------------- */

typedef struct {
    uintptr_t key;                              /* granule index + 1; 0 = never used */
    BD12DescriptorHeap *heap;                   /* NULL = granule free again */
} RegSlot;
static RegSlot g_reg[REG_SLOTS];
static pthread_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t reg_hash(uintptr_t key)
{
    uint64_t h = key * 0x9E3779B97F4A7C15ull;
    return (uint32_t)(h >> 40) & (REG_SLOTS - 1);
}

/* Readers never lock: a slot's key is written once and only its heap pointer changes afterwards. */
BD12DescriptorHeap *bd12_heap_from_cpu(const void *handle)
{
    const uintptr_t key = ((uintptr_t)handle >> GRANULE_SHIFT) + 1;
    for (uint32_t i = reg_hash(key), n = 0; n < REG_SLOTS; i = (i + 1) & (REG_SLOTS - 1), ++n) {
        const uintptr_t k = __atomic_load_n(&g_reg[i].key, __ATOMIC_ACQUIRE);
        if (!k) return NULL;
        if (k == key) {
            BD12DescriptorHeap *heap = __atomic_load_n(&g_reg[i].heap, __ATOMIC_ACQUIRE);
            if (!heap) return NULL;
            const BD12Descriptor *d = handle;
            return d >= heap->descriptors && d < heap->descriptors + heap->count ? heap : NULL;
        }
    }
    return NULL;
}

static int reg_set(uintptr_t first_granule, size_t granules, BD12DescriptorHeap *heap)
{
    pthread_mutex_lock(&g_reg_lock);
    size_t done = 0;
    for (; done < granules; ++done) {
        const uintptr_t key = first_granule + done + 1;
        uint32_t i = reg_hash(key), n = 0;
        for (; n < REG_SLOTS; i = (i + 1) & (REG_SLOTS - 1), ++n)
            if (!g_reg[i].key || g_reg[i].key == key) break;
        if (n == REG_SLOTS) break;
        __atomic_store_n(&g_reg[i].heap, heap, __ATOMIC_RELEASE);
        if (!g_reg[i].key) __atomic_store_n(&g_reg[i].key, key, __ATOMIC_RELEASE);
    }
    if (done < granules && heap) {   /* table full: undo, the heap stays unregistered */
        for (size_t j = 0; j < done; ++j) {
            const uintptr_t key = first_granule + j + 1;
            for (uint32_t i = reg_hash(key);; i = (i + 1) & (REG_SLOTS - 1))
                if (g_reg[i].key == key) { __atomic_store_n(&g_reg[i].heap, NULL, __ATOMIC_RELEASE); break; }
        }
    }
    pthread_mutex_unlock(&g_reg_lock);
    return done == granules;
}

/* Heap storage ---------------------------------------------------------------------------------------------------- */

static void *map_aligned(size_t bytes)
{
    const size_t total = bytes + GRANULE;
    uint8_t *raw = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (raw == MAP_FAILED) return NULL;
    uint8_t *start = (uint8_t *)(((uintptr_t)raw + GRANULE - 1) & ~(uintptr_t)(GRANULE - 1));
    if (start > raw) munmap(raw, (size_t)(start - raw));
    const size_t tail = (size_t)(raw + total - (start + bytes));
    if (tail) munmap(start + bytes, tail);
    return start;
}

static int heap_buffer_create(BD12Device *device, BD12DescriptorHeap *heap, VkDeviceSize bytes, int samplers)
{
    struct BD12DescriptorBuffers *db = device->db;
    /* Storage-buffer mode: after the heap's descriptors, the set-3 descriptor (aligned for descriptor-buffer offsets)
     * and then the metadata it points at. */
    const int meta = db->ssbo && !samplers;
    VkDeviceSize meta_data = 0;
    if (meta && db->split) {   /* the raw array: a second copy of the set-0 layout (binding offset included) */
        const VkDeviceSize a = db->offset_alignment ? db->offset_alignment : 64;
        heap->raw_set_offset = (bytes + a - 1) / a * a;
        bytes = heap->raw_set_offset + db->resource_offset + (VkDeviceSize)heap->count * db->resource_stride;
    }
    if (samplers && db->table_window) {   /* the table windows (struct BD12DescriptorBuffers.table_window) */
        const VkDeviceSize a = db->offset_alignment ? db->offset_alignment : 64;
        heap->table_windows = (bytes + a - 1) / a * a;
        bytes = heap->table_windows + (VkDeviceSize)heap->count * db->table_window;
    }
    if (meta) {
        const VkDeviceSize a = db->offset_alignment ? db->offset_alignment : 64;
        heap->meta_desc_offset = (bytes + a - 1) / a * a;
        meta_data = (heap->meta_desc_offset + db->meta_desc_size + 255) & ~(VkDeviceSize)255;
        bytes = meta_data + (VkDeviceSize)heap->count * META_BYTES;
    }
    VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bytes,
        .usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                 (samplers ? VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT
                           : VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT) |
                 (meta ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : 0),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    BD12_SHARE(info);
    if (device->vk.CreateBuffer(device->device, &info, NULL, &heap->db_buffer) != VK_SUCCESS) return 0;
    VkMemoryRequirements req;
    device->vk.GetBufferMemoryRequirements(device->device, heap->db_buffer, &req);
    int32_t type = -1;
    for (int pass = 0; pass < 2 && type < 0; ++pass)
        for (uint32_t i = 0; i < device->memory.memoryTypeCount; ++i) {
            const VkMemoryPropertyFlags f = device->memory.memoryTypes[i].propertyFlags;
            const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                               (pass == 0 ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : 0);
            if ((req.memoryTypeBits & (1u << i)) && (f & want) == want) { type = (int32_t)i; break; }
        }
    VkMemoryAllocateFlagsInfo flags = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT
    };
    VkMemoryAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &flags,
        .allocationSize = req.size,
        .memoryTypeIndex = (uint32_t)type
    };
    void *mapped = NULL;
    if (type < 0 ||
        device->vk.AllocateMemory(device->device, &allocate, NULL, &heap->db_memory) != VK_SUCCESS ||
        device->vk.BindBufferMemory(device->device, heap->db_buffer, heap->db_memory, 0) != VK_SUCCESS ||
        device->vk.MapMemory(device->device, heap->db_memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
        if (heap->db_memory) device->vk.FreeMemory(device->device, heap->db_memory, NULL);
        device->vk.DestroyBuffer(device->device, heap->db_buffer, NULL);
        heap->db_buffer = VK_NULL_HANDLE;
        heap->db_memory = VK_NULL_HANDLE;
        return 0;
    }
    memset(mapped, 0, bytes);
    VkBufferDeviceAddressInfo address = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
        .buffer = heap->db_buffer
    };
    heap->db_address = device->vk.GetBufferDeviceAddress(device->device, &address);
    heap->payload = (uint8_t *)mapped + (samplers ? db->sampler_offset : db->resource_offset);
    if (meta && db->split) heap->raw = (uint8_t *)mapped + heap->raw_set_offset + db->resource_offset;
    if (meta) {
        heap->meta = (uint8_t *)mapped + meta_data;
        VkDescriptorAddressInfoEXT target = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
            .address = heap->db_address + meta_data,
            .range = (VkDeviceSize)heap->count * META_BYTES
        };
        VkDescriptorGetInfoEXT get = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                                       .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                       .data.pStorageBuffer = &target };
        db->GetDescriptor(device->device, &get, db->type_size[T_SSBO], (uint8_t *)mapped + heap->meta_desc_offset);
    }
    return 1;
}

static BD12DescriptorHeap *descriptor_heap_create(BD12Device *device, uint32_t type, uint32_t count, uint32_t flags);

/* Vulkan descriptor storage for `heap` (called once its descriptors exist). */
static void heap_attach_payload(BD12DescriptorHeap *heap)
{
    BD12Device *device = heap->device;
    struct BD12DescriptorBuffers *db = device ? device->db : NULL;
    if (!db || (heap->flags & BD12_HEAP_FLAG_NO_PAYLOAD)) return;
    const int samplers = heap->type == 1;
    const uint32_t stride = samplers ? db->sampler_stride : db->resource_stride;
    const uint32_t limit = samplers ? SAMPLER_SLOTS : HEAP_SLOTS;
    heap->payload_stride = stride;
    if (heap->flags & BD12_HEAP_FLAG_SHADER_VISIBLE) {
        if (heap->count > limit) {
            fprintf(stderr, "[BD12] %s heap of %u descriptors exceeds the descriptor-buffer layout (%u)\n",
                    samplers ? "sampler" : "CBV/SRV/UAV", heap->count, limit);
            heap->payload_stride = 0;
            return;
        }
        const VkDeviceSize offset = samplers ? db->sampler_offset : db->resource_offset;
        /* sampler heaps: room for a sampler-table set placed at the last descriptor */
        if (!heap_buffer_create(device, heap, offset + (VkDeviceSize)(heap->count + (samplers ? BEER_SAMPLER_TABLE_SLOTS : 0u)) * stride, samplers)) {
            fprintf(stderr, "[BD12] descriptor buffer for a %u-descriptor heap failed\n", heap->count);
            heap->payload_stride = 0;
        }
        return;
    }
    heap->payload = calloc(heap->count, stride);
    if (!heap->payload) heap->payload_stride = 0;
    if (db->ssbo && !samplers) heap->meta = calloc(heap->count, META_BYTES);   /* copied with the descriptors */
    if (db->ssbo && db->split && !samplers) heap->raw = calloc(heap->count, stride);
}

/* BEER_BD12_PROF: descriptor heaps created/destroyed (shader-visible ones get a driver allocation) and time spent. */
uint64_t g_bd12_dheap_stats[4];   /* created, shader-visible created, destroyed, ns */

BD12DescriptorHeap *bd12_descriptor_heap_create_ex(BD12Device *device, uint32_t type, uint32_t count, uint32_t flags)
{
    const uint64_t t0 = bd12_prof_now();
    BD12DescriptorHeap *heap = descriptor_heap_create(device, type, count, flags);
    __atomic_add_fetch(&g_bd12_dheap_stats[0], 1, __ATOMIC_RELAXED);
    if (flags & BD12_HEAP_FLAG_SHADER_VISIBLE) __atomic_add_fetch(&g_bd12_dheap_stats[1], 1, __ATOMIC_RELAXED);
    if (bd12_prof_enabled()) __atomic_add_fetch(&g_bd12_dheap_stats[3], bd12_prof_now() - t0, __ATOMIC_RELAXED);
    return heap;
}

static BD12DescriptorHeap *descriptor_heap_create(BD12Device *device, uint32_t type, uint32_t count, uint32_t flags)
{
    if (!count) return NULL;
    BD12DescriptorHeap *heap = calloc(1, sizeof(*heap));
    if (!heap) return NULL;
    heap->device = device;
    heap->type = type;
    heap->count = count;
    heap->flags = flags;
    heap->gpu_base = bd12_heap_next_gpu_base();
    const size_t bytes = ((size_t)count * sizeof(BD12Descriptor) + GRANULE - 1) & ~(GRANULE - 1);
    heap->region = map_aligned(bytes);
    if (!heap->region) { free(heap); return NULL; }
    heap->region_bytes = bytes;
    heap->descriptors = heap->region;
    if (!reg_set((uintptr_t)heap->region >> GRANULE_SHIFT, bytes >> GRANULE_SHIFT, heap)) {
        static int warned;
        if (!warned++) fprintf(stderr, "[BD12] descriptor heap registry full: heap writes skip Vulkan descriptors\n");
    } else {
        heap_attach_payload(heap);
    }
    return heap;
}

/* Releases what bd12_descriptor_heap_create_ex added; 1 when the heap was one of those. */
int bd12_heapdb_heap_destroy(BD12DescriptorHeap *heap)
{
    if (!heap->region) return 0;
    __atomic_add_fetch(&g_bd12_dheap_stats[2], 1, __ATOMIC_RELAXED);
    BD12Device *device = heap->device;
    reg_set((uintptr_t)heap->region >> GRANULE_SHIFT, heap->region_bytes >> GRANULE_SHIFT, NULL);
    if (heap->db_buffer) {
        device->vk.DestroyBuffer(device->device, heap->db_buffer, NULL);
        device->vk.FreeMemory(device->device, heap->db_memory, NULL);
    } else {
        free(heap->payload);
        free(heap->raw);
        free(heap->meta);   /* CPU heaps only: a shader-visible heap's metadata lives in its descriptor buffer */
    }
    munmap(heap->region, heap->region_bytes);
    return 1;
}

/* Descriptor encoding --------------------------------------------------------------------------------------------- */

static uint32_t type_size(const struct BD12DescriptorBuffers *db, VkDescriptorType type)
{
    for (uint32_t i = 0; i < db->mutable_count; ++i)
        if (k_mutable_types[i] == type) return db->type_size[i];
    return type == VK_DESCRIPTOR_TYPE_SAMPLER ? db->sampler_size : 0;
}

static void queue_init(struct BD12DescriptorBuffers *db, BD12Image *image)
{
    if (!image || __atomic_load_n(&image->initialized, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&db->pending_lock);
    for (size_t i = db->pending_count; i-- > 0 && i + 8 >= db->pending_count; )
        if (db->pending[i] == image) { pthread_mutex_unlock(&db->pending_lock); return; }
    if (db->pending_count == db->pending_capacity) {
        const size_t capacity = db->pending_capacity ? db->pending_capacity * 2 : 256;
        BD12Image **grown = realloc(db->pending, capacity * sizeof(*grown));
        if (!grown) { pthread_mutex_unlock(&db->pending_lock); return; }
        db->pending = grown;
        db->pending_capacity = capacity;
    }
    db->pending[db->pending_count++] = image;
    pthread_mutex_unlock(&db->pending_lock);
}

void bd12_db_forget_image(BD12Image *image)
{
    struct BD12DescriptorBuffers *db = image && image->device ? image->device->db : NULL;
    if (!db) return;
    pthread_mutex_lock(&db->pending_lock);
    for (size_t i = 0; i < db->pending_count; ) {
        if (db->pending[i] == image) db->pending[i] = db->pending[--db->pending_count];
        else ++i;
    }
    pthread_mutex_unlock(&db->pending_lock);
}

/* A texel-buffer view of `d`, checked like bd12_buffer_view: 0 when the range is not addressable. */
static int texel_address(BD12Device *device, const BD12Descriptor *d, int storage, VkDescriptorAddressInfoEXT *out)
{
    const BD12Buffer *buffer = d->source_buffer;
    if (!buffer || !buffer->va || d->format == VK_FORMAT_UNDEFINED || d->offset >= buffer->size) return 0;
    uint32_t texel = 0;
    bd12_format_block(d->format, VK_IMAGE_ASPECT_COLOR_BIT, NULL, NULL, &texel);
    if (!texel) return 0;
    VkDeviceSize alignment = storage ? device->min_storage_texel_alignment : device->min_uniform_texel_alignment;
    if ((storage ? device->storage_texel_single_alignment : device->uniform_texel_single_alignment) &&
        texel < alignment)
        alignment = texel;
    if (alignment > 1 && d->offset % alignment) return 0;
    VkDeviceSize range = d->range;
    if (range == VK_WHOLE_SIZE || d->offset + range > buffer->size) range = buffer->size - d->offset;
    range -= range % texel;
    const uint64_t max_bytes = device->db->max_texel_elements * texel;
    if (range > max_bytes) range = max_bytes;
    if (!range) return 0;
    *out = (VkDescriptorAddressInfoEXT){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
        .address = buffer->va + d->offset,
        .range = range,
        .format = d->format
    };
    return 1;
}

/* Writes the Vulkan descriptor for `d` to `out` (`stride` bytes). `null_type` is the descriptor type a null
 * descriptor in this slot stands for (VK_DESCRIPTOR_TYPE_MAX_ENUM: unknown, zero bytes). */
/* Storage-buffer mode: a raw/structured view as an SSBO. The descriptor's base is aligned down to
 * minStorageBufferOffsetAlignment; the shader adds the remainder (`meta` offset) and bounds-checks against `meta` size,
 * as dxil-spirv's SSBO offset buffer expects. 0 when the view has no buffer. */
static int ssbo_address(const struct BD12DescriptorBuffers *db, const BD12Descriptor *d, VkDescriptorAddressInfoEXT *out,
                        uint32_t *offset, uint32_t *size)
{
    const BD12Buffer *buffer = d->source_buffer;
    if (!buffer || !buffer->va || d->offset >= buffer->size) return 0;
    VkDeviceSize range = d->range;
    if (range == VK_WHOLE_SIZE || d->offset + range > buffer->size) range = buffer->size - d->offset;
    if (!range || range > UINT32_MAX) return 0;
    const VkDeviceAddress start = buffer->va + d->offset;
    const VkDeviceSize align = db->ssbo_alignment ? db->ssbo_alignment : 16;
    const VkDeviceAddress base = start & ~(VkDeviceAddress)(align - 1);
    *offset = (uint32_t)(start - base);
    *size = (uint32_t)range;
    *out = (VkDescriptorAddressInfoEXT){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
        .address = base,
        .range = (start - base) + range
    };
    return 1;
}

/* Split mode: the storage-buffer descriptor of slot `d` for set 4 (`raw`, `stride` bytes): every buffer view, typed
 * or not, as an SSBO over its range; anything else a null SSBO. Also fills the {offset, size} metadata. */
static void encode_raw(BD12Device *device, const BD12Descriptor *d, uint8_t *raw, uint32_t stride, uint8_t *meta)
{
    struct BD12DescriptorBuffers *db = device->db;
    VkDescriptorAddressInfoEXT address;
    uint32_t meta_offset = 0, meta_size = 0;
    VkDescriptorGetInfoEXT info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                                    .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER };
    const int buffer_view = d->kind == BD12_DESC_SRV_BUFFER || d->kind == BD12_DESC_UAV_BUFFER;
    if (buffer_view && ssbo_address(db, d, &address, &meta_offset, &meta_size)) {
        info.data.pStorageBuffer = &address;
        if (meta) { memcpy(meta, &meta_offset, 4); memcpy(meta + 4, &meta_size, 4); }
    }
    const uint32_t size = db->type_size[T_SSBO];
    if (!size || size > stride || (!info.data.pStorageBuffer && !db->null_descriptor)) {
        memset(raw, 0, stride);
        return;
    }
    db->GetDescriptor(device->device, &info, size, raw);
    if (size < stride) memset(raw + size, 0, stride - size);
}

static void encode_slot(BD12Device *device, const BD12Descriptor *d, VkDescriptorType null_type, uint8_t *out,
                        uint32_t stride, uint8_t *meta);

/* Slot `d`: its set-0 descriptor in `out`, metadata, and (split mode) its set-4 storage-buffer descriptor in `raw`.
 * The raw encode runs last: it adds the {offset, size} of typed views, which the set-0 path leaves zero. */
static void encode(BD12Device *device, const BD12Descriptor *d, VkDescriptorType null_type, uint8_t *out,
                   uint32_t stride, uint8_t *meta, uint8_t *raw)
{
    encode_slot(device, d, null_type, out, stride, meta);
    if (raw) encode_raw(device, d, raw, stride, meta);
}

static void encode_slot(BD12Device *device, const BD12Descriptor *d, VkDescriptorType null_type, uint8_t *out,
                        uint32_t stride, uint8_t *meta)
{
    struct BD12DescriptorBuffers *db = device->db;
    VkDescriptorImageInfo image;
    VkDescriptorAddressInfoEXT address;
    VkDescriptorGetInfoEXT info = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT };
    uint32_t meta_offset = 0, meta_size = 0;
    /* Every raw/structured view is an SSBO in set 0, except in split mode: shaders then read SSBOs from set 4 and set 0
     * keeps an R32_UINT texel view, since D3D12 also lets a shader read a raw/structured view as a typed Buffer<uint>
     * (GoT's 7633df4f89d9e63e: texelFetch on an SSBO descriptor hung the GPU; vkd3d-proton writes both too). */
    const int untyped = db->ssbo && !db->split && (d->flags & BD12_DESC_FLAG_UNTYPED);
    if (meta) {   /* {offset, size} for SSBO views; the counter address for UAVs that have one */
        memset(meta, 0, META_BYTES);
        memcpy(meta + 8, &d->counter_va, 8);
    }
    switch (d->kind) {
    case BD12_DESC_SRV_IMAGE:
    case BD12_DESC_UAV_IMAGE: {
        const int storage = d->kind == BD12_DESC_UAV_IMAGE;
        info.type = storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        if (!d->image_view) break;
        image = (VkDescriptorImageInfo){ VK_NULL_HANDLE, d->image_view,
                                         d->image_layout ? d->image_layout : VK_IMAGE_LAYOUT_GENERAL };
        if (storage) info.data.pStorageImage = &image; else info.data.pSampledImage = &image;
        queue_init(db, d->image);
        break;
    }
    case BD12_DESC_SRV_BUFFER:
    case BD12_DESC_UAV_BUFFER: {
        const int storage = d->kind == BD12_DESC_UAV_BUFFER;
        if (untyped) {
            info.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            if (!ssbo_address(db, d, &address, &meta_offset, &meta_size)) break;
            info.data.pStorageBuffer = &address;
            if (meta) { memcpy(meta, &meta_offset, 4); memcpy(meta + 4, &meta_size, 4); }
            break;
        }
        info.type = storage ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
        if (!texel_address(device, d, storage, &address)) break;
        if (storage) info.data.pStorageTexelBuffer = &address; else info.data.pUniformTexelBuffer = &address;
        break;
    }
    case BD12_DESC_CBV:
        info.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        if (!d->source_buffer || !d->source_buffer->va || !d->range) break;
        address = (VkDescriptorAddressInfoEXT){
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
            .address = d->source_buffer->va + d->offset,
            .range = d->range
        };
        info.data.pUniformBuffer = &address;
        break;
    case BD12_DESC_SRV_AS:           /* a TLAS SRV: `offset` is the structure's GPU address (bd12_raytracing.c) */
        info.type = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        info.data.accelerationStructure = d->offset;
        break;
    case BD12_DESC_SAMPLER:
        info.type = VK_DESCRIPTOR_TYPE_SAMPLER;
        if (d->sampler) info.data.pSampler = &d->sampler;
        break;
    default:
        /* A null raw/structured view (flagged untyped when it was cleared) stands for a null SSBO. */
        info.type = untyped && (null_type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
                                null_type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)
                        ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : null_type;
        break;
    }
    const int is_null = !info.data.pSampler;   /* every member of the union is a pointer */
    const uint32_t size = info.type == VK_DESCRIPTOR_TYPE_MAX_ENUM ? 0 : type_size(db, info.type);
    if (!size || size > stride || (is_null && (!db->null_descriptor || info.type == VK_DESCRIPTOR_TYPE_SAMPLER))) {
        memset(out, 0, stride);
        return;
    }
    db->GetDescriptor(device->device, &info, size, out);
    if (size < stride) memset(out + size, 0, stride - size);
}

/* Diagnostic (BEER_BD12_SNAP_CS): encodes heap slot `index` again from its record into `out` (and `meta`), to compare
 * with the bytes the GPU reads. 0 when the heap has no descriptor bytes. */
int bd12_heap_encode_probe(BD12DescriptorHeap *heap, uint32_t index, uint8_t *out, uint32_t out_size, uint8_t *meta)
{
    if (!heap || !heap->payload || index >= heap->count || heap->payload_stride > out_size) return 0;
    encode(heap->device, &heap->descriptors[index], VK_DESCRIPTOR_TYPE_MAX_ENUM, out, heap->payload_stride,
           heap->meta ? meta : NULL, NULL);
    return 1;
}

/* Copies descriptors [index, index + count) of a sampler heap into every table window that shows them. */
static void sampler_windows_update(BD12DescriptorHeap *heap, uint32_t index, uint32_t count)
{
    const struct BD12DescriptorBuffers *db = heap->device->db;
    const uint32_t stride = heap->payload_stride, end = index + count;
    uint8_t *windows = heap->payload - db->sampler_offset + heap->table_windows + db->table_bias;
    for (uint32_t s = index >= BEER_SAMPLER_TABLE_SLOTS ? index - BEER_SAMPLER_TABLE_SLOTS + 1 : 0; s < end; ++s) {
        const uint32_t from = s > index ? s : index;
        const uint32_t to = s + BEER_SAMPLER_TABLE_SLOTS < end ? s + BEER_SAMPLER_TABLE_SLOTS : end;
        memcpy(windows + (size_t)s * db->table_window + (size_t)(from - s) * stride,
               heap->payload + (size_t)from * stride, (size_t)(to - from) * stride);
    }
}
#define SAMPLER_WINDOWS(heap, index, count) \
    do { if ((heap)->table_windows && (heap)->payload_stride && (count)) sampler_windows_update(heap, index, count); } while (0)

/* BEER_BD12_MIRROR_SAMPLER_GEN=1 (off by default until tested in games): sampler writes and copies that arrive here
 * (CreateSampler and CopyDescriptors write the heap's records directly, not through bd12_descriptor_write_sampler)
 * bump the heap's generation, so the heap mirror's sampler array (SamplerDescriptorHeap[] in ray-tracing and bindless
 * pipelines, mirror_refresh_samplers) is rewritten at its next bind. Without it the mirror keeps the samplers the heap
 * held at its first bind. */
static void sampler_heap_changed(BD12DescriptorHeap *heap)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("BEER_BD12_MIRROR_SAMPLER_GEN"); on = v && *v == '1'; }
    if (on && heap->type == 1) __atomic_add_fetch(&heap->sampler_gen, 1, __ATOMIC_RELAXED);
}

void bd12_heap_written(const void *first, uint32_t count, VkDescriptorType null_type)
{
    BD12DescriptorHeap *heap = bd12_heap_from_cpu(first);
    if (!heap) { BD12_DESCRIPTORS_WRITTEN(); return; }   /* unknown heap: every resolved set may be stale */
    bd12_heap_note_write(heap);
    sampler_heap_changed(heap);
    const uint32_t index = (uint32_t)((const BD12Descriptor *)first - heap->descriptors);
    if (index + count > heap->count) count = heap->count - index;
    if (heap->payload_stride) {
        for (uint32_t i = 0; i < count; ++i)
            encode(heap->device, &heap->descriptors[index + i], null_type,
                   heap->payload + (size_t)(index + i) * heap->payload_stride, heap->payload_stride,
                   heap->meta ? heap->meta + (size_t)(index + i) * META_BYTES : NULL,
                   heap->raw ? heap->raw + (size_t)(index + i) * heap->payload_stride : NULL);
        SAMPLER_WINDOWS(heap, index, count);
    }
    if (heap->mirror) bd12_mirror_write(heap, index, count);
}

void bd12_heap_copied(const void *dst, const void *src, uint32_t count)
{
    BD12DescriptorHeap *to = bd12_heap_from_cpu(dst);
    if (!to) { BD12_DESCRIPTORS_WRITTEN(); return; }
    bd12_heap_note_write(to);
    sampler_heap_changed(to);
    const uint32_t index = (uint32_t)((const BD12Descriptor *)dst - to->descriptors);
    if (index + count > to->count) count = to->count - index;
    if (to->payload_stride) {
        BD12DescriptorHeap *from = bd12_heap_from_cpu(src);
        const uint32_t from_index = from ? (uint32_t)((const BD12Descriptor *)src - from->descriptors) : 0;
        if (from && from->payload_stride == to->payload_stride && from_index + count <= from->count &&
            !from->meta == !to->meta && !from->raw == !to->raw) {
            memmove(to->payload + (size_t)index * to->payload_stride,
                    from->payload + (size_t)from_index * from->payload_stride,
                    (size_t)count * to->payload_stride);
            if (to->raw)
                memmove(to->raw + (size_t)index * to->payload_stride, from->raw + (size_t)from_index * from->payload_stride,
                        (size_t)count * to->payload_stride);
            if (to->meta)
                memmove(to->meta + (size_t)index * META_BYTES, from->meta + (size_t)from_index * META_BYTES,
                        (size_t)count * META_BYTES);
        } else {   /* source without Vulkan descriptors (or another kind of heap): encode from the records */
            for (uint32_t i = 0; i < count; ++i)
                encode(to->device, &to->descriptors[index + i], VK_DESCRIPTOR_TYPE_MAX_ENUM,
                       to->payload + (size_t)(index + i) * to->payload_stride, to->payload_stride,
                       to->meta ? to->meta + (size_t)(index + i) * META_BYTES : NULL,
                       to->raw ? to->raw + (size_t)(index + i) * to->payload_stride : NULL);
        }
        SAMPLER_WINDOWS(to, index, count);
    }
    if (to->mirror) bd12_mirror_write(to, index, count);
}

/* Layouts --------------------------------------------------------------------------------------------------------- */

static VkDescriptorSetLayout heap_set_layout_flags(BD12Device *device, int samplers, uint32_t count,
                                                   VkDescriptorBindingFlags flags);

/* The heap array (binding 0, the set's last binding) is variable-count: a bound descriptor heap is often smaller than
 * the layout's maximum, and a fixed count would describe descriptors past the end of the bound descriptor buffer
 * (VUID-vkCmdSetDescriptorBufferOffsetsEXT-pOffsets-08063; RE8 crashed in the NVIDIA driver's vkCmdDispatch). */
static VkDescriptorSetLayout heap_set_layout(BD12Device *device, int samplers, uint32_t count)
{
    VkDescriptorSetLayout layout = heap_set_layout_flags(device, samplers, count,
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT);
    return layout ? layout : heap_set_layout_flags(device, samplers, count, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT);
}

static VkDescriptorSetLayout heap_set_layout_flags(BD12Device *device, int samplers, uint32_t count,
                                                   VkDescriptorBindingFlags flags)
{
    const VkMutableDescriptorTypeListEXT list = { device->db->mutable_count, k_mutable_types };
    const VkMutableDescriptorTypeCreateInfoEXT mutable_info = {
        .sType = VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT,
        .mutableDescriptorTypeListCount = 1,
        .pMutableDescriptorTypeLists = &list
    };
    const VkDescriptorSetLayoutBindingFlagsCreateInfo flags_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .pNext = samplers ? NULL : &mutable_info,
        .bindingCount = 1,
        .pBindingFlags = &flags
    };
    const VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = samplers ? VK_DESCRIPTOR_TYPE_SAMPLER : VK_DESCRIPTOR_TYPE_MUTABLE_EXT,
        .descriptorCount = count,
        .stageFlags = VK_SHADER_STAGE_ALL
    };
    const VkDescriptorSetLayoutCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &flags_info,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT,
        .bindingCount = 1,
        .pBindings = &binding
    };
    PFN_vkGetDescriptorSetLayoutSupport support =
        (PFN_vkGetDescriptorSetLayoutSupport)beer_vulkan_get_device_proc_addr()(device->device,
                                                                                "vkGetDescriptorSetLayoutSupport");
    if (support) {
        VkDescriptorSetLayoutSupport result = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_SUPPORT };
        support(device->device, &info, &result);
        if (!result.supported) return VK_NULL_HANDLE;
    }
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    if (device->vk.CreateDescriptorSetLayout(device->device, &info, NULL, &layout) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return layout;
}

static BD12DbLayout *layout_create(BD12Device *device, const VkSampler *samplers, uint32_t count)
{
    struct BD12DescriptorBuffers *db = device->db;
    BD12DbLayout *entry = calloc(1, sizeof(*entry));
    if (!entry) return NULL;
    entry->static_count = count;
    memcpy(entry->samplers, samplers, count * sizeof(*samplers));
    VkDescriptorSetLayoutBinding bindings[MAX_STATIC];
    for (uint32_t i = 0; i < count; ++i)
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_ALL,
            .pImmutableSamplers = &entry->samplers[i]
        };
    const VkDescriptorSetLayoutCreateInfo set_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT |
                 (count ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_EMBEDDED_IMMUTABLE_SAMPLERS_BIT_EXT : 0),
        .bindingCount = count,
        .pBindings = bindings
    };
    if (device->vk.CreateDescriptorSetLayout(device->device, &set_info, NULL, &entry->statics) != VK_SUCCESS) {
        free(entry);
        return NULL;
    }
    VkDescriptorSetLayout sets[6 + BEER_SAMPLER_TABLE_SETS] = { db->resource_layout, db->sampler_layout, entry->statics,
                                                                db->meta_layout, db->resource_layout };
    if (db->cbv_set) sets[db->cbv_set] = db->cbv_layout;
    for (uint32_t i = 0; db->table_set && i < BEER_SAMPLER_TABLE_SETS; ++i) sets[db->table_set + i] = db->table_layout;
    const VkPushConstantRange range = { db->push_stages, 0, db->push_size };
    const VkPipelineLayoutCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        /* set 3: the heap's storage-buffer metadata; set 4: its storage-buffer array (split mode) */
        .setLayoutCount = (db->ssbo ? (db->split ? 5u : 4u) : 3u) + (db->cbv_set ? 1u : 0u) +
                          (db->table_set ? BEER_SAMPLER_TABLE_SETS : 0u),
        .pSetLayouts = sets,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range
    };
    if (device->vk.CreatePipelineLayout(device->device, &info, NULL, &entry->layout) != VK_SUCCESS) {
        device->vk.DestroyDescriptorSetLayout(device->device, entry->statics, NULL);
        free(entry);
        return NULL;
    }
    return entry;
}

/* The pipeline layout for root signature `rs`. Layouts are shared by every root signature with the same static
 * samplers and live as long as the device. */
const BD12DbLayout *bd12_db_layout(const BD12RootSignature *rs)
{
    BD12Device *device = rs ? rs->device : NULL;
    struct BD12DescriptorBuffers *db = device ? device->db : NULL;
    if (!db) return NULL;
    const BD12DbLayout *cached = __atomic_load_n(&rs->db_layout, __ATOMIC_ACQUIRE);
    if (cached) return cached;
    if (rs->static_count > MAX_STATIC) return NULL;
    VkSampler samplers[MAX_STATIC];
    for (uint32_t i = 0; i < rs->static_count; ++i) {
        samplers[i] = bd12_sampler_get(device, &rs->statics[i].info);
        if (!samplers[i]) return NULL;
    }
    pthread_mutex_lock(&db->lock);
    BD12DbLayout *found = NULL;
    for (size_t i = 0; i < db->layout_count && !found; ++i)
        if (db->layouts[i]->static_count == rs->static_count &&
            !memcmp(db->layouts[i]->samplers, samplers, rs->static_count * sizeof(*samplers)))
            found = db->layouts[i];
    if (!found && (found = layout_create(device, samplers, rs->static_count))) {
        if (db->layout_count == db->layout_capacity) {
            const size_t capacity = db->layout_capacity ? db->layout_capacity * 2 : 32;
            BD12DbLayout **grown = realloc(db->layouts, capacity * sizeof(*grown));
            if (grown) { db->layouts = grown; db->layout_capacity = capacity; }
        }
        if (db->layout_count < db->layout_capacity) db->layouts[db->layout_count++] = found;
        /* else: kept alive by the root signature pointer below; never freed */
    }
    pthread_mutex_unlock(&db->lock);
    /* The root signature's cache of this lookup (the layout itself is immutable). */
    if (found) __atomic_store_n(&((BD12RootSignature *)rs)->db_layout, found, __ATOMIC_RELEASE);
    return found;
}

VkPipelineLayout bd12_db_pipeline_layout(const BD12DbLayout *layout)
{
    return layout ? layout->layout : VK_NULL_HANDLE;
}

uint32_t bd12_db_push_size(const BD12Device *device)
{
    return device && device->db ? device->db->push_size : 0;
}

VkShaderStageFlags bd12_db_push_stages(const BD12Device *device)
{
    return device && device->db ? device->db->push_stages : 0;
}

/* Storage-buffer mode: raw/structured heap views are SSBOs with set-3 metadata (alignment in *alignment). */
int bd12_db_split_raw(const BD12Device *device)
{
    return device && device->db && device->db->ssbo && device->db->split;
}

int bd12_db_ssbo(const BD12Device *device, uint32_t *alignment)
{
    const struct BD12DescriptorBuffers *db = device ? device->db : NULL;
    if (alignment) *alignment = db && db->ssbo ? (uint32_t)db->ssbo_alignment : 0;
    return db && db->ssbo;
}

/* Heap descriptors can be acceleration structures: root-signature shaders read a TLAS straight from the heap. */
int bd12_db_accel_in_heap(const BD12Device *device)
{
    return device && device->db && device->db->mutable_count == T_COUNT;
}

uint32_t bd12_db_cbv_push_set(const BD12Device *device)
{
    return device && device->db ? device->db->cbv_set : 0;
}

uint32_t bd12_db_sampler_table_set(const BD12Device *device)
{
    return device && device->db ? device->db->table_set : 0;
}

/* Recording ------------------------------------------------------------------------------------------------------- */

void bd12_cmd_invalidate_point(BD12CmdList *list, int which)
{
    list->cbv_pushed_valid[which] = 0;
    list->sampler_sets_valid[which] = 0;
    if (which) list->bound_compute = VK_NULL_HANDLE;
    list->root_push_key[which] = 0;
    list->db_offsets_valid[which] = 0;
    list->db_static[which] = NULL;
}

void bd12_cmd_invalidate_bindings(BD12CmdList *list)
{
    bd12_cmd_invalidate_point(list, 0);
    bd12_cmd_invalidate_point(list, 1);
    list->db_heaps[0] = list->db_heaps[1] = NULL;
}

/* Before a draw or dispatch, outside rendering: records pending first-use image transitions. 0 when the bound
 * heaps cannot be read through descriptor buffers. */
int bd12_db_prepare(BD12CmdList *list)
{
    struct BD12DescriptorBuffers *db = list->device->db;
    if (!db) return 0;
    const BD12DescriptorHeap *resources = list->heaps[0], *samplers = list->heaps[1];
    if ((resources && !resources->db_buffer) || (samplers && !samplers->db_buffer)) {
        static int warned;
        if (!warned++) fprintf(stderr, "[BD12] bound descriptor heap has no descriptor buffer: draws dropped\n");
        return 0;
    }
    if (__atomic_load_n(&db->pending_count, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(&db->pending_lock);
        BD12Image **pending = db->pending;
        const size_t count = db->pending_count;
        db->pending = NULL;
        db->pending_count = db->pending_capacity = 0;
        pthread_mutex_unlock(&db->pending_lock);
        for (size_t i = 0; i < count; ++i) bd12_image_ensure_initialized(list, pending[i]);
        free(pending);
    }
    return 1;
}

/* Binds the heaps (sets 0 and 1) and `layout`'s static samplers (set 2) where the list's bindings differ. */
void bd12_db_bind(BD12CmdList *list, VkPipelineBindPoint point, const BD12DbLayout *layout)
{
    struct BD12DescriptorBuffers *db = list->device->db;
    const int which = point == VK_PIPELINE_BIND_POINT_COMPUTE;
    const BD12DescriptorHeap *heaps[2] = {
        list->heaps[0] ? list->heaps[0] : db->dummy[0],
        list->heaps[1] ? list->heaps[1] : db->dummy[1]
    };
    if (heaps[0] != list->db_heaps[0] || heaps[1] != list->db_heaps[1]) {
        const VkDescriptorBufferBindingInfoEXT buffers[2] = {
            { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT, .address = heaps[0]->db_address,
              .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT },
            { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT, .address = heaps[1]->db_address,
              .usage = VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT }
        };
        db->CmdBindBuffers(list->command_buffer, 2, buffers);
        list->db_heaps[0] = heaps[0];
        list->db_heaps[1] = heaps[1];
        list->db_offsets_valid[0] = list->db_offsets_valid[1] = 0;
        list->cbv_pushed_valid[0] = list->cbv_pushed_valid[1] = 0;
        list->sampler_sets_valid[0] = list->sampler_sets_valid[1] = 0;
    }
    if (!list->db_offsets_valid[which]) {
        static const uint32_t indices[2] = { 0, 1 };
        static const VkDeviceSize offsets[2] = { 0, 0 };
        db->CmdSetOffsets(list->command_buffer, point, layout->layout, 0, 2, indices, offsets);
        if (db->ssbo) {   /* set 3: the resource heap's metadata descriptor, inside the same descriptor buffer */
            static const uint32_t meta_index = 0;
            const VkDeviceSize meta_offset = heaps[0]->meta_desc_offset;
            db->CmdSetOffsets(list->command_buffer, point, layout->layout, 3, 1, &meta_index, &meta_offset);
            if (db->split) {   /* set 4: the storage-buffer array, a second copy of the set-0 layout */
                static const uint32_t raw_index = 0;
                const VkDeviceSize raw_offset = heaps[0]->raw_set_offset;
                db->CmdSetOffsets(list->command_buffer, point, layout->layout, 4, 1, &raw_index, &raw_offset);
            }
        }
        list->db_offsets_valid[which] = 1;
        list->db_static[which] = NULL;
    }
    if (list->db_static[which] != layout) {
        if (layout->static_count) db->CmdBindEmbedded(list->command_buffer, point, layout->layout, 2);
        list->db_static[which] = layout;
        list->cbv_pushed_valid[which] = 0;   /* another pipeline layout: the sets after the static samplers are disturbed */
        list->sampler_sets_valid[which] = 0;
    }
}

/* Points each sampler-table set at its table's first descriptor in the bound sampler heap (the sets whose table
 * moved since the list last set them for this bind point). */
void bd12_db_bind_sampler_tables(BD12CmdList *list, VkPipelineBindPoint point, const BD12DbLayout *layout,
                                 const BD12BindState *state)
{
    struct BD12DescriptorBuffers *db = list->device->db;
    const BeerD3D12RootLayout *rl = state->root_signature->root_layout;
    const BD12DescriptorHeap *heap = list->heaps[1];   /* NULL: the dummy heap is bound (bd12_db_bind) */
    const BD12DescriptorHeap *bound = heap ? heap : db->dummy[1];
    if (!db->table_set || !rl->sampler_table_set) return;
    const int which = point == VK_PIPELINE_BIND_POINT_COMPUTE;
    uint32_t valid = list->sampler_sets_valid[which];
    int ordinal = -1;
    for (uint32_t i = 0; i < rl->param_count && ordinal + 1 < (int)BEER_SAMPLER_TABLE_SETS; ++i) {
        const BeerD3D12RootParam *p = &rl->params[i];
        if (p->type != BEER_ROOT_TABLE || !p->range_count || p->ranges[0].type != BEER_D3D12_SHADER_DESCRIPTOR_SAMPLER)
            continue;
        if (beer_root_sampler_table_ordinal(rl, i) < 0) continue;
        ++ordinal;
        const uint64_t va = state->arguments[i].value;
        /* a table that is not set (or not in the bound heap) reads from descriptor 0, like the heap array did */
        const int inside = heap && va >= heap->gpu_base &&
                           va < heap->gpu_base + (uint64_t)heap->count * BD12_DESCRIPTOR_INCREMENT;
        const VkDeviceSize start = inside ? (va - heap->gpu_base) / BD12_DESCRIPTOR_INCREMENT : 0;
        const VkDeviceSize offset = db->table_window ? bound->table_windows + start * db->table_window :
                                    start * db->sampler_stride + db->table_bias;
        const uint32_t bit = 1u << ordinal;
        if ((valid & bit) && list->sampler_set_offset[which][ordinal] == offset) continue;
        static const uint32_t sampler_buffer = 1;
        db->CmdSetOffsets(list->command_buffer, point, layout->layout, db->table_set + (uint32_t)ordinal, 1,
                          &sampler_buffer, &offset);
        list->sampler_set_offset[which][ordinal] = offset;
        valid |= bit;
    }
    list->sampler_sets_valid[which] = valid;
}

void bd12_db_push_cbvs(BD12CmdList *list, VkPipelineBindPoint point, const BD12DbLayout *layout,
                       const BD12BindState *state)
{
    struct BD12DescriptorBuffers *db = list->device->db;
    const BeerD3D12RootLayout *rl = state->root_signature->root_layout;
    const int which = point == VK_PIPELINE_BIND_POINT_COMPUTE;
    VkDescriptorBufferInfo infos[32];
    VkWriteDescriptorSet writes[32];
    uint32_t count = 0;
    uint32_t valid = list->cbv_pushed_valid[which];
    for (uint32_t i = 0; i < rl->param_count; ++i) {
        const BeerD3D12RootParam *p = &rl->params[i];
        if (p->type != BEER_ROOT_CBV || p->push_index >= 32) continue;
        const uint64_t va = state->arguments[i].value;
        const uint32_t bit = 1u << p->push_index;
        if ((valid & bit) && list->cbv_pushed[which][p->push_index] == va) continue;
        VkDeviceSize offset = 0;
        BD12Buffer *buffer = va ? bd12_va_resolve(list->device, va, &offset) : NULL;
        if (!buffer && !db->null_descriptor) continue;   /* nothing valid to bind: the shader must not read it */
        infos[count] = buffer ? (VkDescriptorBufferInfo){ buffer->buffer, offset,
                                    buffer->size - offset < 65536 ? buffer->size - offset : 65536 }
                              : (VkDescriptorBufferInfo){ VK_NULL_HANDLE, 0, VK_WHOLE_SIZE };
        writes[count] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = p->push_index, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &infos[count]
        };
        ++count;
        list->cbv_pushed[which][p->push_index] = va;
        valid |= bit;
    }
    if (count) db->CmdPushDescriptorSet(list->command_buffer, point, layout->layout, db->cbv_set, count, writes);
    list->cbv_pushed_valid[which] = valid;
}

/* Device ---------------------------------------------------------------------------------------------------------- */

void bd12_db_init(BD12Device *device)
{
    const char *on = getenv("BEER_BD12_ROOT_PUSH");
    if ((on && (!*on || !strcmp(on, "0"))) || !device->modern->descriptor_buffer) return;   /* default on */
    struct BD12DescriptorBuffers *db = calloc(1, sizeof(*db));
    if (!db) return;
    PFN_vkGetDeviceProcAddr get = beer_vulkan_get_device_proc_addr();
#define LOAD(field, name) db->field = (void *)get(device->device, name)
    LOAD(GetDescriptor, "vkGetDescriptorEXT");
    LOAD(GetLayoutSize, "vkGetDescriptorSetLayoutSizeEXT");
    LOAD(GetBindingOffset, "vkGetDescriptorSetLayoutBindingOffsetEXT");
    LOAD(CmdBindBuffers, "vkCmdBindDescriptorBuffersEXT");
    LOAD(CmdSetOffsets, "vkCmdSetDescriptorBufferOffsetsEXT");
    LOAD(CmdBindEmbedded, "vkCmdBindDescriptorBufferEmbeddedSamplersEXT");
#undef LOAD
    PFN_vkGetPhysicalDeviceProperties2 get_properties2 = (PFN_vkGetPhysicalDeviceProperties2)
        beer_vulkan_get_instance_proc_addr()(device->instance, "vkGetPhysicalDeviceProperties2");
    if (!db->GetDescriptor || !db->GetLayoutSize || !db->GetBindingOffset || !db->CmdBindBuffers ||
        !db->CmdSetOffsets || !db->CmdBindEmbedded || !get_properties2) {
        free(db);
        return;
    }
    VkPhysicalDeviceDescriptorBufferPropertiesEXT props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT
    };
    VkPhysicalDeviceProperties2 properties = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                               .pNext = &props };
    get_properties2(device->physical_device, &properties);
    const int robust = beer_vulkan_enabled_features()->robustBufferAccess;
    db->type_size[T_SAMPLED] = (uint32_t)props.sampledImageDescriptorSize;
    db->type_size[T_STORAGE_IMAGE] = (uint32_t)props.storageImageDescriptorSize;
    db->type_size[T_UNIFORM_TEXEL] = (uint32_t)(robust ? props.robustUniformTexelBufferDescriptorSize
                                                       : props.uniformTexelBufferDescriptorSize);
    db->type_size[T_STORAGE_TEXEL] = (uint32_t)(robust ? props.robustStorageTexelBufferDescriptorSize
                                                       : props.storageTexelBufferDescriptorSize);
    db->type_size[T_UBO] = (uint32_t)(robust ? props.robustUniformBufferDescriptorSize
                                             : props.uniformBufferDescriptorSize);
    db->type_size[T_SSBO] = (uint32_t)(robust ? props.robustStorageBufferDescriptorSize
                                              : props.storageBufferDescriptorSize);
    db->sampler_size = (uint32_t)props.samplerDescriptorSize;
    db->type_size[T_ACCEL] = (uint32_t)props.accelerationStructureDescriptorSize;
    db->mutable_count = device->rt_enabled && db->type_size[T_ACCEL] ? T_COUNT : T_ACCEL;
    db->offset_alignment = props.descriptorBufferOffsetAlignment;
    db->max_texel_elements = properties.properties.limits.maxTexelBufferElements;
    db->null_descriptor = device->modern->null_descriptor;
    db->push_size = device->max_push_constants < 256 ? device->max_push_constants : 256;
    db->push_stages = VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT;
    if (device->modern->mesh_shader_tier)          /* mesh pipelines share the one root-argument push range */
        db->push_stages |= VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT;
    pthread_mutex_init(&db->lock, NULL);
    pthread_mutex_init(&db->pending_lock, NULL);
    if (getenv("BEER_BD12_HITCH_SYSCALL"))
        fprintf(stderr, "[LOCKS] heapdb: lock=%p pending=%p\n", (void *)&db->lock, (void *)&db->pending_lock);
    device->db = db;   /* heap_set_layout and the dummy heaps read it */
    db->resource_layout = heap_set_layout(device, 0, HEAP_SLOTS);
    if (!db->resource_layout && db->mutable_count == T_COUNT) {   /* the driver refuses AS in a mutable list */
        db->mutable_count = T_ACCEL;
        db->resource_layout = heap_set_layout(device, 0, HEAP_SLOTS);
    }
    db->sampler_layout = heap_set_layout(device, 1, SAMPLER_SLOTS);
    if (!db->resource_layout || !db->sampler_layout) goto fail;
    VkDeviceSize resource_size = 0, sampler_size = 0;
    db->GetLayoutSize(device->device, db->resource_layout, &resource_size);
    db->GetLayoutSize(device->device, db->sampler_layout, &sampler_size);
    db->GetBindingOffset(device->device, db->resource_layout, 0, &db->resource_offset);
    db->GetBindingOffset(device->device, db->sampler_layout, 0, &db->sampler_offset);
    /* A mutable descriptor's size is the largest of its types (the binding's stride). */
    db->resource_stride = (uint32_t)((resource_size - db->resource_offset) / HEAP_SLOTS);
    db->sampler_stride = (uint32_t)((sampler_size - db->sampler_offset) / SAMPLER_SLOTS);
    uint32_t largest = 0;
    for (uint32_t i = 0; i < db->mutable_count; ++i) if (db->type_size[i] > largest) largest = db->type_size[i];
    if (!db->resource_stride || db->resource_stride < largest || db->sampler_stride < db->sampler_size) goto fail;
    {   /* Raw/structured buffers as storage buffers (offset emulation, UAV counters): the default; BEER_BD12_SSBO=0 off */
        const char *v = getenv("BEER_BD12_SSBO");
        if (!(v && (!*v || !strcmp(v, "0"))) && db->type_size[T_SSBO] && db->type_size[T_SSBO] <= db->resource_stride) {
            const VkDescriptorSetLayoutBinding binding = {
                .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_ALL
            };
            const VkDescriptorSetLayoutCreateInfo meta_info = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT,
                .bindingCount = 1, .pBindings = &binding
            };
            if (device->vk.CreateDescriptorSetLayout(device->device, &meta_info, NULL, &db->meta_layout) == VK_SUCCESS) {
                db->GetLayoutSize(device->device, db->meta_layout, &db->meta_desc_size);
                db->ssbo_alignment = device->min_storage_buffer_alignment ? device->min_storage_buffer_alignment : 16;
                /* With VK_NV_raw_access_chains (opt-in BEER_VK_RAW_ACCESS_CHAINS=1) dxil-spirv's raw chains do not add
                 * the offset-buffer remainder, so every SSBO descriptor must start exactly at its view: D3D12 views
                 * start on 4 bytes, and NVIDIA takes 4-byte aligned storage-buffer descriptors in practice (vkd3d-proton
                 * relies on it too), so the remainder is always 0. */
                if (device->modern && device->modern->raw_access_chains && device->modern->vendor_id == 0x10de) {
                    db->ssbo_alignment = 4;
                    fprintf(stderr, "[BD12] raw access chains: SSBO descriptors 4-byte aligned (exact view starts)\n");
                }
                db->ssbo = 1;
                /* Split raw/typed (default; BEER_BD12_SPLIT_RAW=0 = one mutable descriptor per slot, typed buffer
                 * views then have no SSBO and shaders reading them raw get garbage: GoT's cloth solver hung). */
                const char *split = getenv("BEER_BD12_SPLIT_RAW");
                db->split = !(split && (!*split || !strcmp(split, "0")));
            }
        }
    }
    {   /* Root CBVs as pushed uniform buffers: opt-in with BEER_BD12_CBV_PUSH=1 while it is being measured (it
         * changes every root-signature shader, so the driver recompiles them all once). */
        const char *v = getenv("BEER_BD12_CBV_PUSH");
        db->CmdPushDescriptorSet = (PFN_vkCmdPushDescriptorSetKHR)get(device->device, "vkCmdPushDescriptorSetKHR");
        if (v && *v && strcmp(v, "0") && device->modern->db_push_descriptors && db->CmdPushDescriptorSet) {
            VkDescriptorSetLayoutBinding bindings[32];
            for (uint32_t i = 0; i < 32; ++i)
                bindings[i] = (VkDescriptorSetLayoutBinding){ .binding = i,
                    .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1,
                    .stageFlags = VK_SHADER_STAGE_ALL };
            const VkDescriptorSetLayoutCreateInfo cbv_info = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT |
                         VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                .bindingCount = 32, .pBindings = bindings
            };
            if (device->vk.CreateDescriptorSetLayout(device->device, &cbv_info, NULL, &db->cbv_layout) == VK_SUCCESS)
                db->cbv_set = db->ssbo ? (db->split ? 5u : 4u) : 3u;
        }
        fprintf(stderr, "[BD12] root constant buffers: %s\n", db->cbv_set ? "pushed uniform buffers" :
                "GPU addresses in the push block");
    }
    {   /* Sampler tables as their own sets: opt-in with BEER_BD12_SAMPLER_SETS=1 (it changes every root-signature
         * shader that reads a sampler table, so those are translated and compiled again once). */
        const char *v = getenv("BEER_BD12_SAMPLER_SETS");
        if (v && *v && strcmp(v, "0")) {
            VkDescriptorSetLayoutBinding bindings[BEER_SAMPLER_TABLE_SLOTS];
            for (uint32_t i = 0; i < BEER_SAMPLER_TABLE_SLOTS; ++i)
                bindings[i] = (VkDescriptorSetLayoutBinding){ .binding = i, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
                    .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_ALL };
            const VkDescriptorSetLayoutCreateInfo table_info = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT,
                .bindingCount = BEER_SAMPLER_TABLE_SLOTS, .pBindings = bindings
            };
            const uint32_t first = (db->ssbo ? (db->split ? 5u : 4u) : 3u) + (db->cbv_set ? 1u : 0u);
            int usable = device->vk.CreateDescriptorSetLayout(device->device, &table_info, NULL, &db->table_layout) ==
                         VK_SUCCESS;
            VkDeviceSize first_offset = 0;
            /* The bindings must lie exactly like consecutive descriptors of the sampler heap. */
            for (uint32_t i = 0; usable && i < BEER_SAMPLER_TABLE_SLOTS; ++i) {
                VkDeviceSize offset = 0;
                db->GetBindingOffset(device->device, db->table_layout, i, &offset);
                if (!i) first_offset = offset;
                usable = offset == first_offset + (VkDeviceSize)i * db->sampler_stride;
            }
            const VkDeviceSize align = db->offset_alignment ? db->offset_alignment : 1;
            if (usable && db->sampler_offset >= first_offset && !(db->sampler_stride % align) &&
                !((db->sampler_offset - first_offset) % align)) {
                db->table_set = first;                       /* a set can start at any descriptor of the heap */
                db->table_bias = db->sampler_offset - first_offset;
            } else if (usable) {                             /* aligned windows after the heap's descriptors */
                db->table_set = first;
                db->table_bias = first_offset;               /* binding 0 inside a window */
                db->table_window = (uint32_t)((first_offset + (VkDeviceSize)BEER_SAMPLER_TABLE_SLOTS * db->sampler_stride +
                                               align - 1) / align * align);
            }
            fprintf(stderr, "[BD12] sampler tables: %s\n", !usable ? "heap array (the driver's set layout does not "
                    "match the heap)" : db->table_window ? "their own sets (fixed sampler bindings, aligned windows)" :
                    "their own sets (fixed sampler bindings)");
        }
    }
    db->dummy[0] = bd12_descriptor_heap_create_ex(device, 0, 1, BD12_HEAP_FLAG_SHADER_VISIBLE);
    db->dummy[1] = bd12_descriptor_heap_create_ex(device, 1, 1, BD12_HEAP_FLAG_SHADER_VISIBLE);
    if (!db->dummy[0] || !db->dummy[0]->db_buffer || !db->dummy[1] || !db->dummy[1]->db_buffer) goto fail;
    fprintf(stderr, "[BD12] descriptor heaps are descriptor buffers (resource stride %u, sampler stride %u, "
            "null descriptors %d, acceleration structures %d, storage buffers %d)\n", db->resource_stride,
            db->sampler_stride, db->null_descriptor, db->mutable_count == T_COUNT, db->ssbo);
    return;
fail:
    fprintf(stderr, "[BD12] descriptor buffers unusable: root signatures use the descriptor-set heap\n");
    device->db = NULL;
    /* The layouts and any dummy heap are leaked: this runs once at device creation. */
}
