#define _GNU_SOURCE
#include "bd12.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Bindless descriptor heap mirror.
 *
 * BD12 normally resolves a draw's descriptors into a small set 0 at record
 * time. Shader model 6 titles index unbounded texture arrays that cover most
 * of a 1,000,000-entry CBV/SRV/UAV heap, which cannot be resolved per draw.
 * For those, the heap itself is mirrored into one update-after-bind Vulkan
 * set with four arrays (sampled images, storage images, uniform and storage
 * texel buffers), each indexed by heap slot. Every descriptor write updates
 * the mirror immediately; a shader finds its table through a push-constant
 * word holding the heap index of the array's first element. */

/* The pinned buffer view a mirror slot holds (the arguments it was looked up with), so it can be released when the
 * slot is overwritten or the heap goes away. */
typedef struct {
    BD12Buffer *buffer;
    uint32_t serial;
    VkFormat format;
    VkDeviceSize offset, range;
} MirrorPin;

typedef struct BD12HeapMirror {
    uint32_t *as_slots;       /* heap slots holding TLAS SRVs (binding 6), re-resolved at ray tracing binds */
    VkAccelerationStructureKHR *as_written;   /* the handle each as_slots entry was written with */
    uint32_t as_count, as_capacity;
    MirrorPin *pins;          /* BD12_MIRROR_COUNT entries, allocated on the first pin; guarded by lock */
    VkDescriptorPool pool;
    VkDescriptorSet set;
    pthread_mutex_t lock;
    const BD12DescriptorHeap *sampler_heap;   /* sampler heap currently mirrored into binding 5 */
    uint32_t sampler_gen;
    /* Lazy updates: heap slots written since the set was last brought up to date (one bit each), flushed by
     * bd12_mirror_prepare before a draw/dispatch that reads the mirror. */
    uint64_t *dirty;
    uint32_t dirty_words;
    int any_dirty;
} BD12HeapMirror;

/* The mirror is read only by the pipelines that bind it (DXR state objects, per-draw bindless pipelines); with
 * descriptor buffers everything else reads the heap itself. Updating the set on every descriptor write cost PBZ
 * ~2.5 ms of RHI-thread time per frame (~5,100 single-slot vkUpdateDescriptorSets under two locks), so writes only
 * mark their slots and the next bd12_mirror_prepare writes them in runs. Opt-in: BEER_BD12_MIRROR_LAZY=1. */
uint64_t g_bd12_mirror_prof[3];   /* BEER_BD12_PROF: ns, calls, slots spent keeping the mirror in step with the heap */
static int mirror_lazy(void)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("BEER_BD12_MIRROR_LAZY"); on = v && *v && strcmp(v, "0"); }   /* opt-in */
    return on;
}

/* Binding 4 mirrors constant buffers; binding 5 holds the bound sampler heap (at most 2048 entries). Binding 6, with
 * ray tracing and update-after-bind acceleration-structure descriptors, holds TLAS SRVs: DXR libraries read a TLAS
 * through SM 6.6 ResourceDescriptorHeap (PBZ's OcclusionRGS), indexed by heap slot like every other class. */
/* Binding 7 holds raw/structured buffer views as storage buffers: texel buffers cannot do 64-bit raw loads and
 * stores, which DXR libraries do through ResourceDescriptorHeap (PBZ's EvaluateSampledGlobalLightingRGS). Like the
 * per-draw path, a view whose start is not storage-buffer aligned starts at the aligned offset below it. */
#define MIRROR_BINDINGS 8u
#define MIRROR_SAMPLERS 2048u
static uint32_t g_as_count;   /* binding 6 descriptor count (0: unusable); set with the layout */
static uint32_t g_ssbo_count; /* binding 7 descriptor count (0: no binding 7) */
#define MIRROR_COUNT_OF(i) ((i) == 5u ? MIRROR_SAMPLERS : (i) == 6u ? (g_as_count ? g_as_count : 1u) : \
                            (i) == 7u ? g_ssbo_count : BD12_MIRROR_COUNT)
static uint32_t g_binding_count = 6;
static VkDeviceSize g_ssbo_alignment;   /* minStorageBufferOffsetAlignment of the device that made the layout */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static VkDescriptorSetLayout g_layout;
static int g_layout_failed;

/* Images exposed through the mirror whose first-use layout transition has not
 * been recorded yet. */
static BD12Image **g_pending;
static size_t g_pending_count, g_pending_capacity;

static const VkDescriptorType k_types[MIRROR_BINDINGS] = {
    VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
    VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
};

/* Whether the mirror layout has binding 7 (same condition as bd12_mirror_layout): the DXIL library translator asks
 * before any layout exists. */
int beer_d3d12_mirror_has_ssbo(void)
{
    const BeerVulkanModern *m = beer_vulkan_modern();
    return beer_vulkan_ray_tracing_enabled() && m && m->uab_storage_buffers_max && !getenv("BEER_BD12_NO_MIRROR_RT");
}

VkDescriptorSetLayout bd12_mirror_layout(BD12Device *device)
{
    pthread_mutex_lock(&g_lock);
    if (!g_layout && !g_layout_failed) {
        const BeerVulkanModern *m = beer_vulkan_modern();
        /* Bindings 6 and 7 exist for ray tracing (DXR libraries); binding 6 is a 1-entry placeholder when TLAS
         * descriptors cannot be update-after-bind, so binding 7 keeps its number. */
        if (device->rt_enabled && m && m->uab_storage_buffers_max && !getenv("BEER_BD12_NO_MIRROR_RT")) {
            if (m->as_update_after_bind)
                g_as_count = m->as_update_after_bind_max < BD12_MIRROR_COUNT ? m->as_update_after_bind_max : BD12_MIRROR_COUNT;
            g_ssbo_count = m->uab_storage_buffers_max < BD12_MIRROR_COUNT ? m->uab_storage_buffers_max : BD12_MIRROR_COUNT;
            g_ssbo_alignment = device->min_storage_buffer_alignment;
            g_binding_count = MIRROR_BINDINGS;
            fprintf(stderr, "[BD12] heap mirror: %u TLAS and %u storage-buffer slots for ray tracing\n", g_as_count,
                    g_ssbo_count);
        }
        VkDescriptorSetLayoutBinding bindings[MIRROR_BINDINGS];
        VkDescriptorBindingFlags flags[MIRROR_BINDINGS];
        for (uint32_t i = 0; i < g_binding_count; ++i) {
            bindings[i] = (VkDescriptorSetLayoutBinding){
                .binding = i,
                .descriptorType = k_types[i],
                .descriptorCount = MIRROR_COUNT_OF(i),
                /* Mesh pipelines read the heaps through this set too (task/mesh are not in ALL_GRAPHICS). */
                .stageFlags = VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT |
                              (device->CmdDrawMeshTasksEXT ? (VK_SHADER_STAGE_TASK_BIT_EXT |
                                                              VK_SHADER_STAGE_MESH_BIT_EXT) : 0) |
                              (device->rt_enabled ? (VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_ANY_HIT_BIT_KHR |
                                                     VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR | VK_SHADER_STAGE_MISS_BIT_KHR |
                                                     VK_SHADER_STAGE_INTERSECTION_BIT_KHR | VK_SHADER_STAGE_CALLABLE_BIT_KHR) : 0)
            };
            flags[i] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                       VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                       VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
            if (i == 6 && !g_as_count) flags[i] = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;   /* placeholder */
        }
        VkDescriptorSetLayoutBindingFlagsCreateInfo flag_info = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
            .bindingCount = g_binding_count,
            .pBindingFlags = flags
        };
        VkDescriptorSetLayoutCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = &flag_info,
            .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
            .bindingCount = g_binding_count,
            .pBindings = bindings
        };
        if (device->vk.CreateDescriptorSetLayout(device->device, &info, NULL,
                                                 &g_layout) != VK_SUCCESS) {
            fprintf(stderr, "[BD12] bindless heap layout creation failed\n");
            g_layout = VK_NULL_HANDLE;
            g_layout_failed = 1;
        }
    }
    VkDescriptorSetLayout layout = g_layout;
    pthread_mutex_unlock(&g_lock);
    return layout;
}

/* The heap is being destroyed: frees its mirror. */
void bd12_mirror_heap_release(BD12DescriptorHeap *heap)
{
    BD12HeapMirror *mirror = heap->mirror;
    if (!mirror) return;
    if (mirror->pins) {
        for (uint32_t i = 0; i < BD12_MIRROR_COUNT; ++i) {
            const MirrorPin *p = &mirror->pins[i];
            if (p->buffer) bd12_buffer_view_unpin(heap->device, p->buffer, p->serial, p->format, p->offset, p->range);
        }
        free(mirror->pins);
    }
    free(mirror->dirty);
    free(mirror->as_slots);
    free(mirror->as_written);
    heap->device->vk.DestroyDescriptorPool(heap->device->device, mirror->pool, NULL);
    pthread_mutex_destroy(&mirror->lock);
    free(mirror);
    heap->mirror = NULL;
}

static void queue_init(BD12Image *image)
{
    if (!image) return;
    if (g_pending_count == g_pending_capacity) {
        size_t capacity = g_pending_capacity ? g_pending_capacity * 2 : 1024;
        BD12Image **grown = realloc(g_pending, capacity * sizeof(*grown));
        if (!grown) return;
        g_pending = grown;
        g_pending_capacity = capacity;
    }
    g_pending[g_pending_count++] = image;
}

/* binding 7: a raw/structured view as a storage buffer (start aligned down, as the per-draw path does). Written after
 * the slot's own descriptor so the pin bookkeeping of write_range only sees that one. */
static void write_ssbo_slot(BD12HeapMirror *mirror, const BD12Descriptor *d, uint32_t i, VkWriteDescriptorSet *writes,
                            VkDescriptorBufferInfo *buffers, uint32_t *np)
{
    if ((d->kind == BD12_DESC_SRV_BUFFER || d->kind == BD12_DESC_UAV_BUFFER) && (d->flags & BD12_DESC_FLAG_UNTYPED) &&
        i < g_ssbo_count && d->buffer && bd12_descriptor_alive(d)) {
        const VkDeviceSize alignment = g_ssbo_alignment ? g_ssbo_alignment : 16;
        const VkDeviceSize misaligned = d->offset % alignment;
        {   /* how often a view's start had to move (its elements then appear shifted to the shader) */
            static uint64_t total, shifted;
            ++total;
            if (misaligned && ++shifted <= 20)
                fprintf(stderr, "[BD12] mirror storage buffer slot %u: offset %llu not %llu-aligned (%llu of %llu views)\n",
                        i, (unsigned long long)d->offset, (unsigned long long)alignment,
                        (unsigned long long)shifted, (unsigned long long)total);
        }
        const uint32_t k = *np;
        buffers[k] = (VkDescriptorBufferInfo){ d->buffer, d->offset - misaligned, d->range + misaligned };
        writes[k] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = mirror->set,
            .dstBinding = 7,
            .dstArrayElement = i,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &buffers[k]
        };
        *np = k + 1;
    }
}

/* One slot of write_range: appends its descriptor write at writes[*n] when the descriptor is usable, and records a
 * buffer view it pins in mirror->pins[i]. */
static void write_slot(BD12HeapMirror *mirror, const BD12Descriptor *d, uint32_t i, VkWriteDescriptorSet *writes,
                       VkDescriptorImageInfo *images, VkDescriptorBufferInfo *buffers, VkBufferView *views,
                       uint32_t *np)
{
    const uint32_t n = *np;
    uint32_t binding;
    switch (d->kind) {
    case BD12_DESC_SRV_IMAGE: binding = 0; break;
    case BD12_DESC_UAV_IMAGE: binding = 1; break;
    case BD12_DESC_SRV_BUFFER: binding = 2; break;
    case BD12_DESC_UAV_BUFFER: binding = 3; break;
    case BD12_DESC_CBV: binding = 4; break;
    default: return;
    }
    if (!bd12_descriptor_alive(d)) return;
    if (binding == 4) {
        if (!d->buffer) return;
        buffers[n] = (VkDescriptorBufferInfo){ d->buffer, d->offset, d->range };
        writes[n] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = mirror->set,
            .dstBinding = 4,
            .dstArrayElement = i,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .pBufferInfo = &buffers[n]
        };
        *np = n + 1;
        return;
    }
    VkBufferView buffer_view = d->buffer_view;
    if (binding >= 2 && !buffer_view && d->source_buffer) {
        if (!mirror->pins) mirror->pins = calloc(BD12_MIRROR_COUNT, sizeof(*mirror->pins));
        if (!mirror->pins) return;                 /* cannot track the pin: leave the slot as it was */
        buffer_view = bd12_buffer_view_pinned(d->source_buffer, d->format, d->offset, d->range, binding == 3);
        if (buffer_view)
            mirror->pins[i] = (MirrorPin){ d->source_buffer, d->buffer_serial, d->format, d->offset, d->range };
    }
    if ((binding < 2 && !d->image_view) || (binding >= 2 && !buffer_view)) return;
    if (binding < 2) {
        images[n] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, d->image_view,
            d->image_layout ? d->image_layout : VK_IMAGE_LAYOUT_GENERAL };
        if (d->image) queue_init(d->image);
    } else {
        views[n] = buffer_view;
    }
    writes[n] = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = mirror->set,
        .dstBinding = binding,
        .dstArrayElement = i,
        .descriptorCount = 1,
        .descriptorType = k_types[binding],
        .pImageInfo = binding < 2 ? &images[n] : NULL,
        .pTexelBufferView = binding >= 2 ? &views[n] : NULL
    };
    *np = n + 1;
}

/* Remembers a TLAS slot; its descriptor is written (and rewritten when the structure at its address changes) by
 * mirror_refresh_as, because a TLAS SRV is usually created before the structure is built. Caller holds mirror->lock. */
static void mirror_track_as(BD12HeapMirror *mirror, uint32_t slot)
{
    for (uint32_t k = 0; k < mirror->as_count; ++k)
        if (mirror->as_slots[k] == slot) { mirror->as_written[k] = VK_NULL_HANDLE; return; }
    if (mirror->as_count == mirror->as_capacity) {
        const uint32_t capacity = mirror->as_capacity ? mirror->as_capacity * 2 : 64;
        uint32_t *slots = realloc(mirror->as_slots, capacity * sizeof(*slots));
        if (!slots) return;
        mirror->as_slots = slots;
        VkAccelerationStructureKHR *written = realloc(mirror->as_written, capacity * sizeof(*written));
        if (!written) return;
        mirror->as_written = written;
        mirror->as_capacity = capacity;
    }
    mirror->as_slots[mirror->as_count] = slot;
    mirror->as_written[mirror->as_count++] = VK_NULL_HANDLE;
}

/* Writes the TLAS descriptors whose structure changed since they were last written (ray tracing binds). */
static void mirror_refresh_as(BD12DescriptorHeap *heap)
{
    BD12HeapMirror *mirror = heap->mirror;
    if (!mirror || !g_as_count) return;
    BD12Device *device = heap->device;
    pthread_mutex_lock(&mirror->lock);
    for (uint32_t k = 0; k < mirror->as_count; ++k) {
        const uint32_t slot = mirror->as_slots[k];
        if (slot >= heap->count) continue;
        const BD12Descriptor *d = &heap->descriptors[slot];
        if (d->kind != BD12_DESC_SRV_AS || !d->offset) continue;
        const VkAccelerationStructureKHR handle = bd12_rt_as_from_va(device, d->offset);
        {   /* BEER_DXR_TLAS_LOG=1: what each tracked TLAS slot resolves to (first binds) */
            static int log = -1;
            static unsigned logged;
            if (log < 0) log = getenv("BEER_DXR_TLAS_LOG") != NULL;
            if (log && logged < 200 && handle != mirror->as_written[k]) {
                ++logged;
                fprintf(stderr, "[DXR TLAS] heap slot %u va 0x%llx -> %s (%u tracked)\n", slot, (unsigned long long)d->offset,
                        handle ? "acceleration structure" : "NOTHING BUILT THERE", mirror->as_count);
            }
        }
        if (!handle || handle == mirror->as_written[k]) continue;
        VkWriteDescriptorSetAccelerationStructureKHR as_info = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
            .accelerationStructureCount = 1,
            .pAccelerationStructures = &handle
        };
        const VkWriteDescriptorSet write = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = &as_info,
            .dstSet = mirror->set,
            .dstBinding = 6,
            .dstArrayElement = slot,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR
        };
        device->vk.UpdateDescriptorSets(device->device, 1, &write, 0, NULL);
        mirror->as_written[k] = handle;
    }
    pthread_mutex_unlock(&mirror->lock);
}

/* Writes descriptors [first, first+count) of `heap` into its mirror. */
static void write_range(BD12DescriptorHeap *heap, uint32_t first, uint32_t count)
{
    BD12HeapMirror *mirror = heap->mirror;
    BD12Device *device = heap->device;
    enum { CHUNK = 128 };
    VkWriteDescriptorSet writes[CHUNK];
    VkDescriptorImageInfo images[CHUNK];
    VkDescriptorBufferInfo buffers[CHUNK];
    VkBufferView views[CHUNK];
    uint32_t n = 0;
    pthread_mutex_lock(&mirror->lock);
    pthread_mutex_lock(&g_lock);
    for (uint32_t i = first; i < first + count && i < heap->count && i < BD12_MIRROR_COUNT; ++i) {
        const BD12Descriptor *d = &heap->descriptors[i];
        /* A slot that gets a new Vulkan descriptor releases the view it pinned before, after the new one is pinned
         * (rewriting the same view never drops it to zero pins). A slot left unwritten (null or dead descriptor)
         * still holds its old view in the set, so that view stays pinned. */
        MirrorPin old = { 0 };
        if (mirror->pins && mirror->pins[i].buffer) {
            old = mirror->pins[i];
            mirror->pins[i].buffer = NULL;
        }
        const uint32_t before = n;
        if (d->kind == BD12_DESC_SRV_AS && g_as_count && i < g_as_count) mirror_track_as(mirror, i);
        write_slot(mirror, d, i, writes, images, buffers, views, &n);
        if (old.buffer) {
            if (n != before) bd12_buffer_view_unpin(device, old.buffer, old.serial, old.format, old.offset, old.range);
            else mirror->pins[i] = old;
        }
        write_ssbo_slot(mirror, d, i, writes, buffers, &n);
        if (n + 2 > CHUNK) {   /* a slot can add two writes (binding 7 and its own) */
            device->vk.UpdateDescriptorSets(device->device, n, writes, 0, NULL);
            n = 0;
        }
    }
    if (n) device->vk.UpdateDescriptorSets(device->device, n, writes, 0, NULL);
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_unlock(&mirror->lock);
}

/* A descriptor write or copy reached heap slots [first, first+count) (bd12_heap_written / bd12_heap_copied). */
void bd12_mirror_write(BD12DescriptorHeap *heap, uint32_t first, uint32_t count)
{
    BD12HeapMirror *mirror = heap->mirror;
    if (!mirror) return;
    if (mirror->dirty) {
        const uint64_t limit = (uint64_t)mirror->dirty_words * 64;
        uint64_t i = first, end = (uint64_t)first + count;
        if (end > limit) end = limit;
        while (i < end) {
            const uint64_t word = i >> 6, bit = i & 63;
            const uint64_t n = end - i < 64 - bit ? end - i : 64 - bit;
            const uint64_t mask = (n == 64 ? ~0ull : ((1ull << n) - 1)) << bit;
            __atomic_or_fetch(&mirror->dirty[word], mask, __ATOMIC_RELAXED);
            i += n;
        }
        __atomic_store_n(&mirror->any_dirty, 1, __ATOMIC_RELEASE);
        return;
    }
    const uint64_t t0 = bd12_prof_now();
    write_range(heap, first, count);
    if (t0) {
        __atomic_add_fetch(&g_bd12_mirror_prof[0], bd12_prof_now() - t0, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_bd12_mirror_prof[1], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_bd12_mirror_prof[2], count, __ATOMIC_RELAXED);
    }
}

static BD12HeapMirror *mirror_ensure(BD12DescriptorHeap *heap)
{
    if (heap->mirror) return heap->mirror;
    BD12Device *device = heap->device;
    VkDescriptorSetLayout layout = bd12_mirror_layout(device);
    if (!layout) return NULL;
    BD12HeapMirror *mirror = calloc(1, sizeof(*mirror));
    if (!mirror) return NULL;
    pthread_mutex_init(&mirror->lock, NULL);
    VkDescriptorPoolSize sizes[MIRROR_BINDINGS];
    for (uint32_t i = 0; i < g_binding_count; ++i)
        sizes[i] = (VkDescriptorPoolSize){ k_types[i], MIRROR_COUNT_OF(i) };
    VkDescriptorPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 1,
        .poolSizeCount = g_binding_count,
        .pPoolSizes = sizes
    };
    VkDescriptorSetAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorSetCount = 1,
        .pSetLayouts = &layout
    };
    if (device->vk.CreateDescriptorPool(device->device, &pool_info, NULL,
                                        &mirror->pool) != VK_SUCCESS)
        goto fail;
    alloc.descriptorPool = mirror->pool;
    if (device->vk.AllocateDescriptorSets(device->device, &alloc, &mirror->set) !=
        VK_SUCCESS) {
        device->vk.DestroyDescriptorPool(device->device, mirror->pool, NULL);
        goto fail;
    }
    /* The first bindless draw usually creates the mirror, after the title has filled much of the heap. Those
     * descriptors are copied in once. Slots routinely keep handles of destroyed resources, which would crash
     * the driver; write_range skips every descriptor whose image or buffer is no longer alive (bd12_live). */
    const uint32_t slots = heap->count < BD12_MIRROR_COUNT ? heap->count : BD12_MIRROR_COUNT;
    if (mirror_lazy()) {
        mirror->dirty_words = (slots + 63) / 64;
        mirror->dirty = calloc(mirror->dirty_words ? mirror->dirty_words : 1, sizeof(uint64_t));
    }
    heap->mirror = mirror;   /* from here writes mark their slots; anything written before is in the full copy below */
    write_range(heap, 0, slots);
    fprintf(stderr, "[BD12] descriptor heap mirror created (%u slots)\n", slots);
    return mirror;
fail:
    fprintf(stderr, "[BD12] descriptor heap mirror creation failed\n");
    pthread_mutex_destroy(&mirror->lock);
    free(mirror);
    return NULL;
}

/* A destroyed image must not stay queued for initialization. */
void bd12_mirror_forget_image(BD12Image *image)
{
    pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < g_pending_count; ) {
        if (g_pending[i] == image) g_pending[i] = g_pending[--g_pending_count];
        else ++i;
    }
    pthread_mutex_unlock(&g_lock);
}

void bd12_mirror_enable(BD12DescriptorHeap *heap)
{
    if (heap && heap->type == 0) mirror_ensure(heap);
}

/* Writes the slots marked since the last flush, in runs. Slots marked while this runs are picked up by the next. */
static void mirror_flush(BD12DescriptorHeap *heap)
{
    BD12HeapMirror *mirror = heap->mirror;
    if (!mirror->dirty || !__atomic_exchange_n(&mirror->any_dirty, 0, __ATOMIC_ACQ_REL)) return;
    const uint64_t t0 = bd12_prof_now();
    uint64_t slots = 0;
    uint32_t run_start = 0, run_len = 0;
    for (uint32_t w = 0; w < mirror->dirty_words; ++w) {
        if (!__atomic_load_n(&mirror->dirty[w], __ATOMIC_RELAXED)) continue;
        uint64_t bits = __atomic_exchange_n(&mirror->dirty[w], 0, __ATOMIC_ACQ_REL);
        while (bits) {
            const uint32_t slot = w * 64u + (uint32_t)__builtin_ctzll(bits);
            bits &= bits - 1;
            if (run_len && slot == run_start + run_len) { ++run_len; continue; }
            if (run_len) { write_range(heap, run_start, run_len); slots += run_len; }
            run_start = slot;
            run_len = 1;
        }
    }
    if (run_len) { write_range(heap, run_start, run_len); slots += run_len; }
    if (t0) {
        __atomic_add_fetch(&g_bd12_mirror_prof[0], bd12_prof_now() - t0, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_bd12_mirror_prof[1], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_bd12_mirror_prof[2], slots, __ATOMIC_RELAXED);
    }
}

int bd12_mirror_prepare(BD12CmdList *list)
{
    BD12DescriptorHeap *heap = list->heaps[0];
    if (!heap) return 0;
    if (!mirror_ensure(heap)) return 0;
    mirror_flush(heap);   /* before the pending images below: writing a slot can queue its image */
    pthread_mutex_lock(&g_lock);
    BD12Image **pending = g_pending;
    size_t count = g_pending_count;
    g_pending = NULL;
    g_pending_count = g_pending_capacity = 0;
    pthread_mutex_unlock(&g_lock);
    for (size_t i = 0; i < count; ++i)
        bd12_image_ensure_initialized(list, pending[i]);
    free(pending);
    return 1;
}

/* SamplerDescriptorHeap[] access indexes this array: it follows the sampler heap the list has bound. */
static void mirror_refresh_samplers(BD12HeapMirror *mirror, BD12Device *device, const BD12DescriptorHeap *samplers)
{
    if (!samplers || samplers->type != 1) return;
    pthread_mutex_lock(&mirror->lock);
    if (mirror->sampler_heap == samplers && mirror->sampler_gen == samplers->sampler_gen) {
        pthread_mutex_unlock(&mirror->lock);
        return;
    }
    enum { CHUNK = 128 };
    VkWriteDescriptorSet writes[CHUNK];
    VkDescriptorImageInfo infos[CHUNK];
    uint32_t n = 0;
    for (uint32_t i = 0; i < samplers->count && i < MIRROR_SAMPLERS; ++i) {
        const BD12Descriptor *d = &samplers->descriptors[i];
        if (d->kind != BD12_DESC_SAMPLER || !d->sampler) continue;
        infos[n] = (VkDescriptorImageInfo){ d->sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
        writes[n] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = mirror->set, .dstBinding = 5, .dstArrayElement = i, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &infos[n]
        };
        if (++n == CHUNK) { device->vk.UpdateDescriptorSets(device->device, n, writes, 0, NULL); n = 0; }
    }
    if (n) device->vk.UpdateDescriptorSets(device->device, n, writes, 0, NULL);
    mirror->sampler_heap = samplers;
    mirror->sampler_gen = samplers->sampler_gen;
    pthread_mutex_unlock(&mirror->lock);
}

int bd12_mirror_bind(BD12CmdList *list, VkPipelineBindPoint point, VkPipelineLayout layout)
{
    BD12DescriptorHeap *heap = list->heaps[0];
    if (!heap || !heap->mirror) return 0;
    mirror_refresh_samplers(heap->mirror, list->device, list->heaps[1]);
    list->device->vk.CmdBindDescriptorSets(list->command_buffer, point, layout, 1, 1, &heap->mirror->set, 0, NULL);
    return 1;
}

int bd12_cmd_bind_bindless(BD12CmdList *list, BD12BindState *state,
                           VkPipelineBindPoint point, VkPipelineLayout layout,
                           VkShaderStageFlags stages,
                           const BD12ShaderBinding *bindless, uint32_t count,
                           uint32_t words)
{
    BD12DescriptorHeap *heap = list->heaps[0];
    if (!heap || !heap->mirror) return 0;
    uint32_t values[32] = { 0 };
    if (words > 32) words = 32;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t index;
        if (bindless[i].push_word < words &&
            bd12_bindless_heap_index(list, state, &bindless[i], &index))
            values[bindless[i].push_word] = index;
    }
    BD12Device *device = list->device;
    mirror_refresh_samplers(heap->mirror, device, list->heaps[1]);
    if (point == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR) mirror_refresh_as(heap);
    device->vk.CmdBindDescriptorSets(list->command_buffer, point, layout, 1, 1,
                                     &heap->mirror->set, 0, NULL);
    if (words) {
        device->vk.CmdPushConstants(list->command_buffer, layout, stages, 0,
                                    words * 4, values);
        bd12_cmd_push_disturbed(list);
    }
    return 1;
}
