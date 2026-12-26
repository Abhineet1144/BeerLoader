#define _GNU_SOURCE
#include "bd12.h"
#include "bd12_formats.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* DXR acceleration structures on VK_KHR_acceleration_structure.
 *
 * D3D12 places an acceleration structure at a GPU virtual address inside an
 * ordinary buffer, and TLAS instance descriptors refer to a BLAS by that
 * address. BD12 virtual addresses are real Vulkan buffer device addresses and
 * the 64-byte D3D12 instance descriptor has the same layout as
 * VkAccelerationStructureInstanceKHR, so a VkAccelerationStructureKHR created
 * at (buffer, offset) is addressed by exactly the VA the application uses. */

typedef struct { uint64_t va, stride; } RtVaStride;
typedef struct {
    uint64_t transform;
    uint32_t index_format, vertex_format, index_count, vertex_count;
    uint64_t index_buffer;
    RtVaStride vertex;
} RtTriangles;
typedef struct { uint64_t count; RtVaStride aabbs; } RtAabbs;
typedef struct {
    uint32_t type, flags;
    union { RtTriangles triangles; RtAabbs aabbs; };
} RtGeometry;
typedef struct {
    uint32_t type, flags, num_descs, layout;
    uint64_t descs;               /* GPU VA, or CPU pointer for geometry */
} RtInputs;
typedef struct {
    uint64_t dest;
    RtInputs inputs;
    uint64_t source, scratch;
} RtBuildDesc;

enum { RT_TLAS = 0, RT_BLAS = 1 };

void bd12_rt_load(BD12Device *device)
{
    if (!beer_vulkan_ray_tracing_enabled()) return;
    PFN_vkGetDeviceProcAddr get_device = beer_vulkan_get_device_proc_addr();
#define BD12_VK_RT_FN(name)                                                   \
    device->vk_rt.name =                                                      \
        (PFN_vk##name)get_device(device->device, "vk" #name);                 \
    if (!device->vk_rt.name) {                                                \
        fprintf(stderr, "[BD12] missing vk" #name ", DXR disabled\n");        \
        return;                                                               \
    }
#include "bd12_vk_rt_functions.h"
#undef BD12_VK_RT_FN
    {   /* Ray tracing pipeline limits: shader record handle size and alignments. */
        PFN_vkGetInstanceProcAddr get_instance = beer_vulkan_get_instance_proc_addr();
        PFN_vkGetPhysicalDeviceProperties2 props2 = (PFN_vkGetPhysicalDeviceProperties2)
            get_instance(beer_vulkan_instance(), "vkGetPhysicalDeviceProperties2");
        VkPhysicalDeviceRayTracingPipelinePropertiesKHR rt = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR };
        VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &rt };
        if (props2) props2(beer_vulkan_physical_device(), &p2);
        device->rt_handle_size = rt.shaderGroupHandleSize ? rt.shaderGroupHandleSize : 32;
        device->rt_base_alignment = rt.shaderGroupBaseAlignment ? rt.shaderGroupBaseAlignment : 64;
        device->rt_handle_alignment = rt.shaderGroupHandleAlignment ? rt.shaderGroupHandleAlignment : 32;
        device->rt_max_recursion = rt.maxRayRecursionDepth ? rt.maxRayRecursionDepth : 1;
        device->rt_max_stride = rt.maxShaderGroupStride ? rt.maxShaderGroupStride : 4096;
        {   /* BEER_BD12_RT_HANDLE_REPLAY=1: the feature was enabled on the shared device (vulkan_context.c) */
            extern uint32_t g_bd12_rt_replay_size;
            extern int g_bd12_rt_libraries;
            const BeerVulkanModern *modern = beer_vulkan_modern();
            if (modern) g_bd12_rt_libraries = modern->rt_libraries;
            if (modern && modern->rt_handle_replay && rt.shaderGroupHandleCaptureReplaySize &&
                rt.shaderGroupHandleCaptureReplaySize <= 64) {
                g_bd12_rt_replay_size = rt.shaderGroupHandleCaptureReplaySize;
                fprintf(stderr, "[BD12 RT] stable shader identifiers on (capture/replay handle %u bytes)\n",
                        g_bd12_rt_replay_size);
            }
        }
        fprintf(stderr, "[BD12 RT] shader group handle %u bytes, base alignment %u, handle alignment %u, max recursion %u\n",
                device->rt_handle_size, device->rt_base_alignment, device->rt_handle_alignment, device->rt_max_recursion);
    }
    device->rt_enabled = 1;
}

static VkFormat vertex_format(uint32_t dxgi)
{
    return bd12_dxgi_to_vk(dxgi);
}

/* Translates a D3D12 geometry list into Vulkan geometries. Returns the
 * geometry count; `counts` receives the primitive count of each. */
static uint32_t make_geometries(const RtInputs *in,
                                VkAccelerationStructureGeometryKHR *geoms,
                                uint32_t *counts)
{
    const uint32_t n = in->num_descs;
    if (in->type == RT_TLAS) {
        geoms[0] = (VkAccelerationStructureGeometryKHR){
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
            .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR,
            .geometry.instances = {
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR,
                .arrayOfPointers = in->layout == 1,
                .data.deviceAddress = in->descs
            }
        };
        counts[0] = n;
        return 1;
    }
    for (uint32_t i = 0; i < n; ++i) {
        const RtGeometry *g = in->layout == 1 ?
            ((const RtGeometry *const *)(uintptr_t)in->descs)[i] :
            &((const RtGeometry *)(uintptr_t)in->descs)[i];
        VkAccelerationStructureGeometryKHR *out = &geoms[i];
        *out = (VkAccelerationStructureGeometryKHR){
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
            .flags = g->flags & 3u    /* OPAQUE, NO_DUPLICATE_ANYHIT_INVOCATION */
        };
        if (g->type == 0) {
            const RtTriangles *t = &g->triangles;
            out->geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            out->geometry.triangles = (VkAccelerationStructureGeometryTrianglesDataKHR){
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
                .vertexFormat = vertex_format(t->vertex_format),
                .vertexData.deviceAddress = t->vertex.va,
                .vertexStride = t->vertex.stride,
                .maxVertex = t->vertex_count ? t->vertex_count - 1 : 0,
                .indexType = t->index_format == 57 ? VK_INDEX_TYPE_UINT16 :
                             t->index_format == 42 ? VK_INDEX_TYPE_UINT32 :
                                                     VK_INDEX_TYPE_NONE_KHR,
                .indexData.deviceAddress = t->index_buffer,
                .transformData.deviceAddress = t->transform
            };
            counts[i] = (t->index_format ? t->index_count : t->vertex_count) / 3;
        } else {
            out->geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
            out->geometry.aabbs = (VkAccelerationStructureGeometryAabbsDataKHR){
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR,
                .data.deviceAddress = g->aabbs.aabbs.va,
                .stride = g->aabbs.aabbs.stride
            };
            counts[i] = (uint32_t)g->aabbs.count;
        }
    }
    return n;
}

static VkAccelerationStructureBuildGeometryInfoKHR make_build_info(
    const RtInputs *in, const VkAccelerationStructureGeometryKHR *geoms,
    uint32_t geometry_count)
{
    return (VkAccelerationStructureBuildGeometryInfoKHR){
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = in->type == RT_TLAS ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR :
                                      VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        /* D3D12 and Vulkan share the low five build flag bits. */
        .flags = in->flags & 0x1fu,
        .mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR,
        .geometryCount = geometry_count,
        .pGeometries = geoms
    };
}

static VkDeviceSize align256(VkDeviceSize v) { return (v + 255) & ~(VkDeviceSize)255; }

int bd12_rt_prebuild(BD12Device *device, const void *inputs, uint64_t sizes[3])
{
    const RtInputs *in = inputs;
    if (!device->rt_enabled || !in) return 0;
    const uint32_t cap = in->type == RT_TLAS ? 1 : (in->num_descs ? in->num_descs : 1);
    VkAccelerationStructureGeometryKHR *geoms = calloc(cap, sizeof(*geoms));
    uint32_t *counts = calloc(cap, sizeof(*counts));
    if (!geoms || !counts) { free(geoms); free(counts); return 0; }
    const uint32_t n = in->num_descs || in->type == RT_TLAS ?
                       make_geometries(in, geoms, counts) : 0;
    VkAccelerationStructureBuildGeometryInfoKHR info = make_build_info(in, geoms, n);
    VkAccelerationStructureBuildSizesInfoKHR out = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR
    };
    device->vk_rt.GetAccelerationStructureBuildSizesKHR(
        device->device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info,
        counts, &out);
    free(geoms);
    free(counts);
    sizes[0] = align256(out.accelerationStructureSize);
    sizes[1] = align256(out.buildScratchSize);
    sizes[2] = align256(out.updateScratchSize);
    return 1;
}

/* Acceleration structure objects ------------------------------------------- */

static BD12AccelStruct *find_accel(BD12Buffer *buffer, VkDeviceSize offset)
{
    for (uint32_t i = 0; i < buffer->accel_count; ++i)
        if (buffer->accel[i].offset == offset) return &buffer->accel[i];
    return NULL;
}

uint32_t bd12_va_buffers_containing(BD12Device *device, uint64_t va, BD12Buffer **out, VkDeviceSize *off, uint32_t max);
/* g_as_stats: [0] lookups recovered through an aliasing buffer, [1] copies dropped (no source), [2] copies dropped
 * (no destination), [3] builds dropped (no destination), [4] updates whose source was missing (built from scratch). */
uint64_t g_as_stats[5];
/* Sources of dropped copies (recent), to see whether their build is recorded afterwards. */
#define DROP_RING 256
static struct { uint64_t src, dst, when_ns; } g_drop[DROP_RING];
static uint64_t g_drop_n;
static uint64_t drop_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void drop_note(uint64_t src, uint64_t dst)
{
    const uint64_t n = __atomic_fetch_add(&g_drop_n, 1, __ATOMIC_RELAXED);
    g_drop[n % DROP_RING].src = src;
    g_drop[n % DROP_RING].dst = dst;
    g_drop[n % DROP_RING].when_ns = drop_now_ns();
    if (n < 40) fprintf(stderr, "[BD12 RT] copy %llx -> %llx dropped: no structure at the source (record time)\n",
                        (unsigned long long)src, (unsigned long long)dst);
}
static void drop_match_build(uint64_t dest)
{
    const uint64_t total = __atomic_load_n(&g_drop_n, __ATOMIC_RELAXED);
    for (uint64_t k = 0; k < total && k < DROP_RING; ++k) {
        const uint64_t i = (total - 1 - k) % DROP_RING;
        if (g_drop[i].src == dest) {
            static unsigned printed;
            if (printed++ < 40)
                fprintf(stderr, "[BD12 RT] build at %llx recorded %.2f ms AFTER a copy from it (to %llx) was dropped\n",
                        (unsigned long long)dest, (drop_now_ns() - g_drop[i].when_ns) / 1e6,
                        (unsigned long long)g_drop[i].dst);
            g_drop[i].src = 0;
            return;
        }
    }
}
static void as_stats_report(void)
{
    static uint64_t last[5], calls;
    if (++calls % 64) return;
    int changed = 0;
    for (int i = 0; i < 5; ++i) changed |= g_as_stats[i] != last[i];
    if (!changed) return;
    memcpy(last, g_as_stats, sizeof(last));
    fprintf(stderr, "[BD12 RT] structure lookups recovered via aliasing buffer %llu; dropped: copies (no source) %llu, "
            "copies (no dest) %llu, builds (no dest) %llu; updates with missing source %llu\n",
            (unsigned long long)g_as_stats[0], (unsigned long long)g_as_stats[1], (unsigned long long)g_as_stats[2],
            (unsigned long long)g_as_stats[3], (unsigned long long)g_as_stats[4]);
}

/* A D3D12 acceleration structure is identified by its address alone. Several placed buffers can cover that address
 * (a game re-placing resources in its own heap), and the address lookup returns only one of them; the structure may
 * have been created through another. Finds an existing structure exactly at va on any covering buffer. */
static BD12AccelStruct *find_accel_any(BD12Device *device, uint64_t va, VkAccelerationStructureTypeKHR type,
                                       VkDeviceSize size)
{
    BD12Buffer *bufs[16];
    VkDeviceSize offs[16];
    const uint32_t n = bd12_va_buffers_containing(device, va, bufs, offs, 16);
    BD12AccelStruct *found = NULL;
    pthread_mutex_lock(&device->view_lock);
    for (uint32_t i = n; i-- > 0 && !found;) {           /* newest buffer first among equal starts */
        BD12AccelStruct *e = find_accel(bufs[i], offs[i]);
        if (e && e->handle && (!size || (e->size == size && e->type == type))) found = e;
    }
    pthread_mutex_unlock(&device->view_lock);
    return found;
}

/* Returns the acceleration structure at `va`, creating (or recreating, when
 * type or size changed) it. `size` 0 keeps an existing one. */
static BD12AccelStruct *get_accel(BD12Device *device, uint64_t va,
                                  VkAccelerationStructureTypeKHR type,
                                  VkDeviceSize size)
{
    VkDeviceSize offset;
    BD12Buffer *buffer = bd12_va_resolve(device, va, &offset);
    if (!buffer) return NULL;
    pthread_mutex_lock(&device->view_lock);
    BD12AccelStruct *entry = find_accel(buffer, offset);
    if (entry && (!size || (entry->size == size && entry->type == type))) {
        pthread_mutex_unlock(&device->view_lock);
        return entry;
    }
    if (!entry && !getenv("BEER_BD12_AS_NO_ALIAS_LOOKUP")) {
        pthread_mutex_unlock(&device->view_lock);
        BD12AccelStruct *other = find_accel_any(device, va, type, size);
        if (other) { __atomic_add_fetch(&g_as_stats[0], 1, __ATOMIC_RELAXED); return other; }
        pthread_mutex_lock(&device->view_lock);
        entry = find_accel(buffer, offset);              /* may have appeared meanwhile */
        if (entry && (!size || (entry->size == size && entry->type == type))) {
            pthread_mutex_unlock(&device->view_lock);
            return entry;
        }
    }
    if (!size) { pthread_mutex_unlock(&device->view_lock); return NULL; }
    if (offset + size > buffer->size) size = buffer->size - offset;
    if (entry) {
        device->vk_rt.DestroyAccelerationStructureKHR(device->device,
                                                      entry->handle, NULL);
        entry->handle = VK_NULL_HANDLE;
        free(entry->max_vertex);
    } else {
        if (buffer->accel_count == buffer->accel_capacity) {
            uint32_t capacity = buffer->accel_capacity ? buffer->accel_capacity * 2 : 2;
            BD12AccelStruct *grown = realloc(buffer->accel, capacity * sizeof(*grown));
            if (!grown) { pthread_mutex_unlock(&device->view_lock); return NULL; }
            buffer->accel = grown;
            buffer->accel_capacity = capacity;
        }
        entry = &buffer->accel[buffer->accel_count++];
    }
    VkAccelerationStructureCreateInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
        .buffer = buffer->buffer,
        .offset = offset,
        .size = size,
        .type = type
    };
    *entry = (BD12AccelStruct){ offset, size, type, VK_NULL_HANDLE, NULL, 0 };
    if (buffer->heap) buffer->heap->had_accel = 1;
    if (device->vk_rt.CreateAccelerationStructureKHR(device->device, &info, NULL,
                                                     &entry->handle) != VK_SUCCESS) {
        fprintf(stderr, "[BD12 RT] CreateAccelerationStructure failed va=%llx size=%llu\n",
                (unsigned long long)va, (unsigned long long)size);
        --buffer->accel_count;
        pthread_mutex_unlock(&device->view_lock);
        return NULL;
    }
    {   /* The design relies on AS address == buffer VA + offset. */
        static int checked;
        if (!checked) {
            checked = 1;
            VkAccelerationStructureDeviceAddressInfoKHR address = {
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
                .accelerationStructure = entry->handle
            };
            const uint64_t got =
                device->vk_rt.GetAccelerationStructureDeviceAddressKHR(device->device,
                                                                        &address);
            fprintf(stderr, "[BD12 RT] acceleration structure address %s (as=%llx va=%llx)\n",
                    got == va ? "matches VA" : "DIFFERS FROM VA",
                    (unsigned long long)got, (unsigned long long)va);
        }
    }
    pthread_mutex_unlock(&device->view_lock);
    return entry;
}

/* The acceleration structure object living at `va` (created by a build or copy), or NULL. */
VkAccelerationStructureKHR bd12_rt_as_from_va(BD12Device *device, uint64_t va)
{
    if (!device->rt_enabled) return VK_NULL_HANDLE;
    BD12AccelStruct *entry = get_accel(device, va, 0, 0);
    return entry ? entry->handle : VK_NULL_HANDLE;
}

/* Acceleration structures destroyed recently (BEER_BD12_TLAS_CHECK): a TLAS instance that points into one of these
 * references a BLAS the game already released. */
#define AS_GRAVE 32768
typedef struct { uint64_t va, size, when_ns; uint32_t serial, type; } AsGrave;
static AsGrave g_as_grave[AS_GRAVE];
static uint64_t g_as_grave_n;
static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* A zombie buffer's structures move to the new placed buffer covering its range (`delta` = zombie offset in it). */
void bd12_rt_migrate(BD12Buffer *from, BD12Buffer *to, VkDeviceSize delta)
{
    if (!from->accel_count) return;
    BD12Device *device = to->device;
    pthread_mutex_lock(&device->view_lock);
    for (uint32_t i = 0; i < from->accel_count; ++i) {
        BD12AccelStruct *a = &from->accel[i];
        const VkDeviceSize off = a->offset + delta;
        if (!a->handle || off + a->size > to->size || find_accel(to, off)) continue;
        if (to->accel_count == to->accel_capacity) {
            const uint32_t capacity = to->accel_capacity ? to->accel_capacity * 2 : 2;
            BD12AccelStruct *grown = realloc(to->accel, capacity * sizeof(*grown));
            if (!grown) break;
            to->accel = grown;
            to->accel_capacity = capacity;
        }
        const VkAccelerationStructureCreateInfoKHR info = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
            .buffer = to->buffer, .offset = off, .size = a->size, .type = a->type };
        VkAccelerationStructureKHR handle;
        if (device->vk_rt.CreateAccelerationStructureKHR(device->device, &info, NULL, &handle) != VK_SUCCESS) continue;
        BD12AccelStruct *e = &to->accel[to->accel_count++];
        *e = *a;
        e->offset = off;
        e->handle = handle;
        a->max_vertex = NULL;                         /* moved */
    }
    if (to->heap) to->heap->had_accel = 1;
    pthread_mutex_unlock(&device->view_lock);
}

void bd12_rt_buffer_release(BD12Buffer *buffer)
{
    if (!buffer || !buffer->accel) return;
    BD12Device *device = buffer->device;
    {   /* always kept: copy sources are recovered from it (as_resurrect) */
        const uint64_t t = now_ns();
        for (uint32_t i = 0; i < buffer->accel_count; ++i) {
            const uint64_t n = __atomic_fetch_add(&g_as_grave_n, 1, __ATOMIC_RELAXED);
            g_as_grave[n % AS_GRAVE] = (AsGrave){ buffer->va + buffer->accel[i].offset, buffer->accel[i].size, t,
                                                  buffer->serial, (uint32_t)buffer->accel[i].type };
        }
    }
    for (uint32_t i = 0; i < buffer->accel_count; ++i)
    {
        if (buffer->accel[i].handle)
            device->vk_rt.DestroyAccelerationStructureKHR(
                device->device, buffer->accel[i].handle, NULL);
        free(buffer->accel[i].max_vertex);
    }
    free(buffer->accel);
    buffer->accel = NULL;
    buffer->accel_count = buffer->accel_capacity = 0;
}

/* Recording ---------------------------------------------------------------- */

/* BEER_BD12_TLAS_CHECK=1 (diagnostic): when a TLAS build's instance array is CPU-visible (upload heap), check every
 * instance's BLAS address at record time: it must lie in a live buffer that holds a bottom-level structure built at
 * exactly that offset. A TLAS build over a bad reference can spin the GPU's builder forever (compute-lane hang, Xid
 * 109). The game may still write instances after recording, so a hit is a lead, not proof. */
/* GPU-written instance arrays: each TLAS build first copies its instances into a CPU-visible ring slot; the hang
 * dump (bd12_tlas_snapshot_dump) and every 1000th build check a slot. */
#define TLAS_SLOTS 16
#define TLAS_SLOT_BYTES ((VkDeviceSize)4 << 20)
typedef struct { uint64_t dest, seq, build; uint32_t count; } TlasSlot;
static TlasSlot g_tlas_slot[TLAS_SLOTS];
static BD12Buffer *g_tlas_snap;
static BD12Device *g_tlas_device;
static uint64_t g_tlas_builds;

uint64_t bd12_ckpt_last_seq(void);
void bd12_va_for_each_containing(BD12Device *device, uint64_t va, void (*fn)(BD12Buffer *, VkDeviceSize, void *),
                                 void *ctx);
/* For a bad instance: every buffer covering the address, whether it has a structure exactly there, and the nearest
 * structure starting at or below it (an interior pointer shows up as covered=1). Runs without view_lock (hang dump). */
static void alias_report(BD12Buffer *b, VkDeviceSize off, void *ctx)
{
    (void)ctx;
    const BD12AccelStruct *best = NULL;
    for (uint32_t i = 0; i < b->accel_count; ++i)
        if (b->accel[i].offset <= off && (!best || b->accel[i].offset > best->offset)) best = &b->accel[i];
    fprintf(stderr, " | buffer serial %u va %llx size %llu off %llu: %s", b->serial, (unsigned long long)b->va,
            (unsigned long long)b->size, (unsigned long long)off, best && best->offset == off ? "AS HERE" : "no AS here");
    if (best && best->offset != off)
        fprintf(stderr, " (nearest below at off %llu size %llu %s built=%u covered=%d)", (unsigned long long)best->offset,
                (unsigned long long)best->size, best->type == VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR ? "BLAS" : "TLAS",
                best->built, off < best->offset + best->size);
}

static void tlas_scan(BD12Device *device, const uint8_t *inst, uint32_t count, uint64_t dest, const char *what,
                      int verbose)
{
    uint32_t nul = 0, no_buffer = 0, no_as = 0, not_built = 0, not_blas = 0, misaligned = 0, printed = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t blas;
        memcpy(&blas, inst + (size_t)i * 64 + 56, 8);
        if (!blas) { ++nul; continue; }
        const char *why = NULL;
        VkDeviceSize off = 0;
        BD12Buffer *b = NULL;
        if (blas & 255) { ++misaligned; why = "not 256-byte aligned"; }
        else if (!(b = bd12_va_resolve(device, blas, &off))) { ++no_buffer; why = "no live buffer"; }
        else {
            if (pthread_mutex_trylock(&device->view_lock) == 0) {   /* the dump may run while a thread holds it */
                const BD12AccelStruct *a = find_accel(b, off);
                if (!a) { ++no_as; why = "no AS at that offset"; }
                else if (a->type != VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR) { ++not_blas; why = "not a BLAS"; }
                else if (!a->built) { ++not_built; why = "BLAS never built"; }
                pthread_mutex_unlock(&device->view_lock);
            }
        }
        if (why && verbose && (no_buffer || no_as) && why[0] == 'n' && why[1] == 'o' && printed++ < 12) {
            fprintf(stderr, "[TLAS CHECK]   instance %u: BLAS %llx: %s (buffer serial %u, offset %llu, size %llu, "
                    "accels %u)", i, (unsigned long long)blas, why, b ? b->serial : 0u, (unsigned long long)off,
                    b ? (unsigned long long)b->size : 0ull, b ? b->accel_count : 0u);
            /* Was a structure at this address destroyed recently? Newest first. */
            const uint64_t total = __atomic_load_n(&g_as_grave_n, __ATOMIC_RELAXED), t = now_ns();
            int found = 0;
            for (uint64_t k = 0; k < total && k < AS_GRAVE && found < 2; ++k) {
                const AsGrave *g = &g_as_grave[(total - 1 - k) % AS_GRAVE];
                if (blas >= g->va && blas - g->va < g->size) {
                    fprintf(stderr, " | freed %s at %llx (+%llu) %.1f ms ago, old buffer serial %u",
                            g->type == VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR ? "BLAS" : "TLAS",
                            (unsigned long long)g->va, (unsigned long long)(blas - g->va), (t - g->when_ns) / 1e6, g->serial);
                    ++found;
                }
            }
            if (!found) fprintf(stderr, " | no recently freed structure here");
            fprintf(stderr, " || aliases:");
            bd12_va_for_each_containing(device, blas, alias_report, NULL);
            fputc('\n', stderr);
        }
    }
    fprintf(stderr, "[TLAS CHECK] %s TLAS %llx: %u instances, null %u, misaligned %u, no-buffer %u, no-AS %u, "
            "not-BLAS %u, never-built %u\n", what, (unsigned long long)dest, count, nul, misaligned, no_buffer, no_as,
            not_blas, not_built);
}

/* Called from the checkpoint dump (GPU hang / device lost): checks every snapshot slot, newest last. */
void bd12_tlas_snapshot_dump(void)
{
    if (!g_tlas_snap || !g_tlas_device) return;
    fprintf(stderr, "[TLAS CHECK] hang dump: %llu TLAS builds recorded\n", (unsigned long long)g_tlas_builds);
    for (uint32_t k = 0; k < TLAS_SLOTS; ++k) {
        const TlasSlot *t = &g_tlas_slot[k];
        if (!t->count) continue;
        char what[96];
        snprintf(what, sizeof(what), "slot %u build %llu ckpt-seq %llu", k, (unsigned long long)t->build,
                 (unsigned long long)t->seq);
        tlas_scan(g_tlas_device, (const uint8_t *)g_tlas_snap->cpu + k * TLAS_SLOT_BYTES, t->count, t->dest, what, 1);
    }
}

static void tlas_snapshot(BD12CmdList *list, const RtInputs *in, uint64_t dest)
{
    BD12Device *device = list->device;
    VkDeviceSize offset = 0;
    BD12Buffer *src = bd12_va_resolve(device, in->descs, &offset);
    if (!src) return;
    if (!g_tlas_snap) {
        BD12Heap *heap = bd12_heap_create(device, BD12_HEAP_READBACK, TLAS_SLOTS * TLAS_SLOT_BYTES);
        if (heap) g_tlas_snap = bd12_buffer_create_placed(heap, 0, TLAS_SLOTS * TLAS_SLOT_BYTES);
        if (!g_tlas_snap || !g_tlas_snap->cpu) { g_tlas_snap = NULL; return; }
        g_tlas_device = device;
        fprintf(stderr, "[TLAS CHECK] snapshotting GPU-written instance arrays (%u slots)\n", TLAS_SLOTS);
    }
    const uint64_t build = __atomic_add_fetch(&g_tlas_builds, 1, __ATOMIC_RELAXED);
    /* Check an older slot first: its copy ran a few frames ago. */
    if (!(build % 1000)) {
        const TlasSlot *old = &g_tlas_slot[(build + TLAS_SLOTS / 2) % TLAS_SLOTS];
        if (old->count)
            tlas_scan(device, (const uint8_t *)g_tlas_snap->cpu + ((build + TLAS_SLOTS / 2) % TLAS_SLOTS) * TLAS_SLOT_BYTES,
                      old->count, old->dest, "periodic", 1);
    }
    const uint32_t slot = (uint32_t)(build % TLAS_SLOTS);
    VkDeviceSize bytes = (VkDeviceSize)in->num_descs * 64;
    if (bytes > TLAS_SLOT_BYTES) bytes = TLAS_SLOT_BYTES;
    if (offset + bytes > src->size) bytes = src->size > offset ? (src->size - offset) & ~(VkDeviceSize)63 : 0;
    if (!bytes) return;
    bd12_cmd_end_rendering(list);
    bd12_cmd_global_barrier(list);
    const VkBufferCopy region = { offset, slot * TLAS_SLOT_BYTES, bytes };
    device->vk.CmdCopyBuffer(list->command_buffer, src->buffer, g_tlas_snap->buffer, 1, &region);
    bd12_cmd_global_barrier(list);
    g_tlas_slot[slot] = (TlasSlot){ dest, 0, build, (uint32_t)(bytes / 64) };
}

static void tlas_check(BD12Device *device, const RtInputs *in, uint64_t dest)
{
    static int on = -1;
    if (on < 0) on = getenv("BEER_BD12_TLAS_CHECK") != NULL;
    if (!on || !in->num_descs || in->layout != 0) return;
    VkDeviceSize offset = 0;
    BD12Buffer *src = bd12_va_resolve(device, in->descs, &offset);
    static uint64_t builds, unreadable, bad_total;
    ++builds;
    if (!src || !src->cpu || offset + (VkDeviceSize)in->num_descs * 64 > src->size) {
        if (!(unreadable++ % 5000))
            fprintf(stderr, "[TLAS CHECK] instances at %llx not CPU-visible (%llu such builds of %llu)\n",
                    (unsigned long long)in->descs, (unsigned long long)unreadable, (unsigned long long)builds);
        return;
    }
    const uint8_t *inst = (const uint8_t *)src->cpu + offset;
    uint32_t nul = 0, no_buffer = 0, no_as = 0, not_built = 0, not_blas = 0;
    for (uint32_t i = 0; i < in->num_descs; ++i) {
        uint64_t blas;
        memcpy(&blas, inst + (size_t)i * 64 + 56, 8);
        if (!blas) { ++nul; continue; }
        VkDeviceSize off = 0;
        BD12Buffer *b = bd12_va_resolve(device, blas, &off);
        const char *why = NULL;
        if (!b) { ++no_buffer; why = "no live buffer"; }
        else {
            pthread_mutex_lock(&device->view_lock);
            const BD12AccelStruct *a = find_accel(b, off);
            if (!a) { ++no_as; why = "no AS at that offset"; }
            else if (a->type != VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR) { ++not_blas; why = "not a BLAS"; }
            else if (!a->built) { ++not_built; why = "BLAS never built"; }
            pthread_mutex_unlock(&device->view_lock);
        }
        if (why && bad_total++ < 60)
            fprintf(stderr, "[TLAS CHECK] TLAS %llx instance %u/%u: BLAS %llx: %s (buffer serial %llu, offset %llu, "
                    "buffer accel count %u)\n", (unsigned long long)dest, i, in->num_descs, (unsigned long long)blas,
                    why, b ? (unsigned long long)b->serial : 0ull, (unsigned long long)off, b ? b->accel_count : 0u);
    }
    static uint64_t bad_builds;
    const int bad = no_buffer + no_as + not_built + not_blas != 0;
    if ((bad && bad_builds++ < 300) || !(builds % 2000))
        fprintf(stderr, "[TLAS CHECK] build %llu TLAS %llx: %u instances, null %u, no-buffer %u, no-AS %u, not-BLAS %u, "
                "never-built %u\n", (unsigned long long)builds, (unsigned long long)dest, in->num_descs, nul, no_buffer,
                no_as, not_blas, not_built);
}

/* Acceleration-structure build batching. D3D12 builds one structure per call; recorded one by one, the driver
 * serialises them, while vkd3d-proton batches consecutive builds into one vkCmdBuildAccelerationStructuresKHR so they run
 * in parallel. Builds of a command list are queued until any other operation of that list (the application's barriers
 * order dependent builds and arrive as separate calls) or until a build's scratch overlaps a queued one's.
 * BEER_BD12_AS_BATCH=0 records each build at once. */
typedef struct BD12AsBatch {
    VkAccelerationStructureBuildGeometryInfoKHR *infos;
    VkAccelerationStructureGeometryKHR **geoms;
    VkAccelerationStructureBuildRangeInfoKHR **ranges;
    uint64_t *scratch_lo, *scratch_hi;
    uint32_t count, capacity;
} BD12AsBatch;
static int as_batch_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("BEER_BD12_AS_BATCH"); on = !(e && *e == '0'); }
    return on;
}
void bd12_as_batch_flush(BD12CmdList *list)
{
    BD12AsBatch *b = list ? list->as_batch : NULL;
    if (!b || !b->count) return;
    BD12Device *device = list->device;
    bd12_cmd_end_rendering(list);   /* also records barriers kept pending (BEER_BD12_BARRIER_DEFER) before the builds */
    {   /* how large batches get (first reports, then every 5000 flushes) */
        static uint64_t flushes, builds, largest;
        const uint64_t f = __atomic_add_fetch(&flushes, 1, __ATOMIC_RELAXED);
        const uint64_t n = __atomic_add_fetch(&builds, b->count, __ATOMIC_RELAXED);
        if (b->count > largest) largest = b->count;
        if (f == 200 || f % 5000 == 0)
            fprintf(stderr, "[BD12 RT] AS build batches: %llu flushes, %llu builds (%.1f per batch, largest %llu)\n",
                    (unsigned long long)f, (unsigned long long)n, (double)n / (double)f, (unsigned long long)largest);
    }
    const VkAccelerationStructureBuildRangeInfoKHR **ptrs = calloc(b->count, sizeof(*ptrs));
    if (ptrs) {
        for (uint32_t i = 0; i < b->count; ++i) ptrs[i] = b->ranges[i];
        device->vk_rt.CmdBuildAccelerationStructuresKHR(list->command_buffer, b->count, b->infos, ptrs);
        free(ptrs);
    } else {
        for (uint32_t i = 0; i < b->count; ++i) {
            const VkAccelerationStructureBuildRangeInfoKHR *one = b->ranges[i];
            device->vk_rt.CmdBuildAccelerationStructuresKHR(list->command_buffer, 1, &b->infos[i], &one);
        }
    }
    for (uint32_t i = 0; i < b->count; ++i) { free(b->geoms[i]); free(b->ranges[i]); }
    b->count = 0;
}
/* Queues one build; takes ownership of geoms and ranges. Returns 0 when it could not (the caller records it itself). */
static int as_batch_add(BD12CmdList *list, const VkAccelerationStructureBuildGeometryInfoKHR *info,
                        VkAccelerationStructureGeometryKHR *geoms, VkAccelerationStructureBuildRangeInfoKHR *ranges,
                        uint64_t scratch_lo, uint64_t scratch_hi)
{
    if (!list->as_batch && !(list->as_batch = calloc(1, sizeof(*list->as_batch)))) return 0;
    BD12AsBatch *b = list->as_batch;
    for (uint32_t i = 0; i < b->count; ++i)
        if (scratch_lo < b->scratch_hi[i] && b->scratch_lo[i] < scratch_hi) { bd12_as_batch_flush(list); break; }
    if (b->count == b->capacity) {
        const uint32_t capacity = b->capacity ? b->capacity * 2 : 64;
        VkAccelerationStructureBuildGeometryInfoKHR *infos = realloc(b->infos, capacity * sizeof(*infos));
        if (infos) b->infos = infos;
        VkAccelerationStructureGeometryKHR **g = realloc(b->geoms, capacity * sizeof(*g));
        if (g) b->geoms = g;
        VkAccelerationStructureBuildRangeInfoKHR **r = realloc(b->ranges, capacity * sizeof(*r));
        if (r) b->ranges = r;
        uint64_t *lo = realloc(b->scratch_lo, capacity * sizeof(*lo));
        if (lo) b->scratch_lo = lo;
        uint64_t *hi = realloc(b->scratch_hi, capacity * sizeof(*hi));
        if (hi) b->scratch_hi = hi;
        if (!infos || !g || !r || !lo || !hi) return 0;
        b->capacity = capacity;
    }
    b->infos[b->count] = *info;
    b->infos[b->count].pGeometries = geoms;
    b->geoms[b->count] = geoms;
    b->ranges[b->count] = ranges;
    b->scratch_lo[b->count] = scratch_lo;
    b->scratch_hi[b->count] = scratch_hi;
    ++b->count;
    return 1;
}

void bd12_cmd_build_as(BD12CmdList *list, const void *desc)
{
    BD12Device *device = list->device;
    const RtBuildDesc *d = desc;
    if (!device->rt_enabled || !d) return;
    const RtInputs *in = &d->inputs;
    uint64_t sizes[3];
    if (!bd12_rt_prebuild(device, in, sizes)) return;
    const VkAccelerationStructureTypeKHR type = in->type == RT_TLAS ?
        VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR :
        VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    const int update = (in->flags & 0x20u) != 0 && d->source;
    BD12AccelStruct *dst = get_accel(device, d->dest, type, update ? 0 : sizes[0]);
    BD12AccelStruct *src = update ? get_accel(device, d->source, type, 0) : NULL;
    if (update && !src) __atomic_add_fetch(&g_as_stats[4], 1, __ATOMIC_RELAXED);
    if (!dst) {
        dst = get_accel(device, d->dest, type, sizes[0]);
        /* creating dst can grow (realloc) the buffer's structure array, which src may point into: look it up again */
        if (src) src = get_accel(device, d->source, type, 0);
    }
    if (!dst) __atomic_add_fetch(&g_as_stats[3], 1, __ATOMIC_RELAXED);
    as_stats_report();
    if (__atomic_load_n(&g_drop_n, __ATOMIC_RELAXED)) drop_match_build(d->dest);
    /* BEER_BD12_AS_FREEZE=1 (diagnostic only, renders animated geometry wrong): every BLAS is built once and then
     * never rebuilt or refitted. Measures the most that faster BLAS work could gain. */
    static int freeze = -1;
    if (freeze < 0) freeze = getenv("BEER_BD12_AS_FREEZE") != NULL;
    if (freeze && dst && in->type != RT_TLAS) {
        if (dst->built) return;
        dst->built = 1;
    }
    if (getenv("BEER_DXR_PROBE")) {
        static unsigned blas, tlas;
        unsigned *counter = in->type == RT_TLAS ? &tlas : &blas;
        ++*counter;
        if (*counter <= 3 || !(*counter % 500))
            fprintf(stderr, "[BD12 RT] build #%u %s: descs=%u flags=0x%x update=%d size=%llu scratch=%llu %s\n", *counter,
                    in->type == RT_TLAS ? "TLAS" : "BLAS", in->num_descs, in->flags, update, (unsigned long long)sizes[0],
                    (unsigned long long)sizes[2], dst ? "ok" : "NO DEST");
    }
    if (in->type == RT_TLAS && getenv("BEER_DXR_TLAS_LOG")) {   /* every TLAS build: where, how many instances */
        static unsigned logged, full;
        ++logged;
        if (logged <= 10 || (in->num_descs && full++ < 200))
            fprintf(stderr, "[DXR TLAS] build #%u dest 0x%llx instances %u update %d flags 0x%x%s\n", logged,
                    (unsigned long long)d->dest, in->num_descs, update, in->flags, dst ? "" : " (NO DESTINATION)");
    }
    if (!dst) return;
    if (in->type != RT_TLAS) dst->built = 1;
    if (in->type == RT_TLAS) tlas_check(device, in, d->dest);
    static int snap_on = -1;
    if (snap_on < 0) snap_on = getenv("BEER_BD12_TLAS_CHECK") != NULL;
    if (snap_on && in->type == RT_TLAS && in->layout == 0 && in->num_descs) tlas_snapshot(list, in, d->dest);

    const uint32_t cap = in->type == RT_TLAS ? 1 : (in->num_descs ? in->num_descs : 1);
    VkAccelerationStructureGeometryKHR *geoms = calloc(cap, sizeof(*geoms));
    uint32_t *counts = calloc(cap, sizeof(*counts));
    VkAccelerationStructureBuildRangeInfoKHR *ranges = calloc(cap, sizeof(*ranges));
    if (!geoms || !counts || !ranges) goto done;
    const uint32_t n = make_geometries(in, geoms, counts);
    VkAccelerationStructureBuildGeometryInfoKHR info = make_build_info(in, geoms, n);
    info.dstAccelerationStructure = dst->handle;
    info.scratchData.deviceAddress = d->scratch;
    if (src) {
        info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
        info.srcAccelerationStructure = src->handle;
    }
    for (uint32_t i = 0; i < n; ++i) ranges[i].primitiveCount = counts[i];
    if (in->type != RT_TLAS && getenv("BEER_DXR_PROBE")) {   /* what the bottom-level builds are: refits in place or not, triangles */
        static uint64_t builds, updates, in_place, prims, bytes;
        uint64_t p = 0;
        for (uint32_t i = 0; i < n; ++i) p += counts[i];
        __atomic_add_fetch(&prims, p, __ATOMIC_RELAXED);
        __atomic_add_fetch(&bytes, sizes[0], __ATOMIC_RELAXED);
        if (src) __atomic_add_fetch(&updates, 1, __ATOMIC_RELAXED);
        if (src && src == dst) __atomic_add_fetch(&in_place, 1, __ATOMIC_RELAXED);
        const uint64_t b = __atomic_add_fetch(&builds, 1, __ATOMIC_RELAXED);
        if (!(b % 20000))
            fprintf(stderr, "[BD12 RT] BLAS builds: %llu, %llu updates (%llu in place), %.0f primitives and %.0f bytes per build\n",
                    (unsigned long long)b, (unsigned long long)updates, (unsigned long long)in_place, (double)prims / (double)b,
                    (double)bytes / (double)b);
    }
    if (in->type != RT_TLAS) {
        if (src && src->max_vertex && src->geometry_count == n) {   /* an update repeats the source build's maxVertex */
            for (uint32_t i = 0; i < n; ++i)
                if (geoms[i].geometryType == VK_GEOMETRY_TYPE_TRIANGLES_KHR)
                    geoms[i].geometry.triangles.maxVertex = src->max_vertex[i];
        }
        if (dst != src || !dst->max_vertex) {                       /* record what this build specified */
            uint32_t *mv = dst->geometry_count == n && dst->max_vertex ? dst->max_vertex : realloc(dst->max_vertex, (n ? n : 1) * sizeof(*mv));
            if (mv) {
                for (uint32_t i = 0; i < n; ++i)
                    mv[i] = geoms[i].geometryType == VK_GEOMETRY_TYPE_TRIANGLES_KHR ? geoms[i].geometry.triangles.maxVertex : 0;
                dst->max_vertex = mv;
                dst->geometry_count = n;
            }
        }
    }
    const VkAccelerationStructureBuildRangeInfoKHR *range_ptr = ranges;
    /* Only the application's barriers order builds (D3D12 semantics: independent builds overlap; its UAV barriers and
     * state transitions include the build stage, bd12_state_sync). A full drain before and after every build used
     * to serialise RE9's ~240 BLAS refits per frame (path tracing 25 -> 27-33 fps, GPU power 123 -> 167 W).
     * BEER_BD12_AS_BARRIERS=full brings the drains back. */
    static int app_barriers = -1;
    if (app_barriers < 0) { const char *v = getenv("BEER_BD12_AS_BARRIERS"); app_barriers = !(v && !strcmp(v, "full")); }
    if (!app_barriers) bd12_cmd_global_barrier(list);
    else bd12_cmd_end_rendering(list);
    /* GPU checkpoint kind 200: AS build (a = destination VA, b = 1 TLAS / 2 BLAS + 4 update, w = descriptor count). */
    bd12_ckpt_mark(list, 200u, d->dest, (in->type == RT_TLAS ? 1u : 2u) | (src ? 4u : 0u), in->num_descs, 0, 0);
    if (snap_on && in->type == RT_TLAS && g_tlas_snap) {
        const uint64_t b = __atomic_load_n(&g_tlas_builds, __ATOMIC_RELAXED);
        if (g_tlas_slot[b % TLAS_SLOTS].build == b) g_tlas_slot[b % TLAS_SLOTS].seq = bd12_ckpt_last_seq();
    }
    /* BEER_BD12_GPU_PROF: AS builds are their own entries (they used to land on the operation before them):
     * tag 0x<1 TLAS / 2 BLAS><1 update><descs, 4 digits, capped>. */
    bd12_gpuprof_mark(list, 200u, (uint64_t)(in->type == RT_TLAS ? 1u : 2u) << 20 | (uint64_t)(src ? 1u : 0u) << 16 |
                                  (in->num_descs > 0xffffu ? 0xffffu : in->num_descs));
    if (app_barriers && as_batch_enabled() && !(getenv("BEER_BD12_GPU_PROF") && strcmp(getenv("BEER_BD12_GPU_PROF"), "lists")) && !getenv("BEER_VK_CHECKPOINTS") &&
        as_batch_add(list, &info, geoms, ranges, d->scratch, d->scratch + (src ? sizes[2] : sizes[1]))) {
        geoms = NULL;                                      /* owned by the batch now */
        ranges = NULL;
        goto done;
    }
    bd12_as_batch_flush(list);
    device->vk_rt.CmdBuildAccelerationStructuresKHR(list->command_buffer, 1, &info,
                                                    &range_ptr);
    if (!app_barriers) bd12_cmd_global_barrier(list);
done:
    free(geoms);
    free(counts);
    free(ranges);
}

/* A copy whose source has no structure object: the game built it, then destroyed the placed buffer it was created
 * through while its heap (and so the structure's bytes) stayed alive, and still copies from the address (D3D12
 * structures are plain memory, so this works on Windows). Beer destroyed the object with the buffer, so the copy
 * used to be dropped and its destination, a slot in the game's BLAS pool, kept garbage that later TLAS builds
 * walked until the GPU hung (Onimusha, compute lane). Re-creates the object at the same address with the old type
 * and size on the memory now covering it. BEER_BD12_AS_RESURRECT=0 disables it. */
static BD12AccelStruct *as_resurrect(BD12Device *device, uint64_t va, double *age_ms, uint32_t *old_serial)
{
    static int off = -1;
    if (off < 0) { const char *e = getenv("BEER_BD12_AS_RESURRECT"); off = e && *e == '0'; }
    if (off) return NULL;
    const uint64_t total = __atomic_load_n(&g_as_grave_n, __ATOMIC_RELAXED), t = now_ns();
    for (uint64_t k = 0; k < total && k < AS_GRAVE; ++k) {
        const AsGrave *g = &g_as_grave[(total - 1 - k) % AS_GRAVE];
        if (g->va != va) continue;
        VkDeviceSize offset = 0;
        BD12Buffer *b = bd12_va_resolve(device, va, &offset);
        if (!b || offset + g->size > b->size) return NULL;   /* the memory is gone or no longer covered */
        *age_ms = (t - g->when_ns) / 1e6;
        *old_serial = g->serial;
        BD12AccelStruct *a = get_accel(device, va, (VkAccelerationStructureTypeKHR)g->type, g->size);
        if (a) a->built = 1;
        return a;
    }
    return NULL;
}

void bd12_cmd_copy_as(BD12CmdList *list, uint64_t dst_va, uint64_t src_va,
                      uint32_t mode)
{
    BD12Device *device = list->device;
    if (!device->rt_enabled) return;
    as_stats_report();
    BD12AccelStruct *src = get_accel(device, src_va, 0, 0);
    if (!src) {
        double age = 0;
        uint32_t old_serial = 0;
        src = as_resurrect(device, src_va, &age, &old_serial);
        static uint64_t recovered;
        if (src && recovered++ < 40)
            fprintf(stderr, "[BD12 RT] copy %llx -> %llx: source structure re-created (its buffer serial %u was destroyed "
                    "%.1f ms ago; the memory is still live)\n", (unsigned long long)src_va, (unsigned long long)dst_va,
                    old_serial, age);
    }
    if (!src) { __atomic_add_fetch(&g_as_stats[1], 1, __ATOMIC_RELAXED); drop_note(src_va, dst_va); return; }
    /* COMPACT is executed as a clone: the compacted size reported to the
     * application is the full size, so its destination is large enough. */
    BD12AccelStruct *dst = get_accel(device, dst_va, src->type, src->size);
    if (!dst) { __atomic_add_fetch(&g_as_stats[2], 1, __ATOMIC_RELAXED); return; }
    if (dst_va != src_va) {   /* creating dst can grow (realloc) the structure array src points into: look it up again */
        src = get_accel(device, src_va, 0, 0);
        if (!src) { __atomic_add_fetch(&g_as_stats[1], 1, __ATOMIC_RELAXED); return; }
    }
    dst->built = 1;
    if (dst != src && src->max_vertex) {   /* a clone keeps the source's geometry description for later updates */
        uint32_t *mv = realloc(dst->max_vertex, src->geometry_count * sizeof(*mv));
        if (mv) {
            memcpy(mv, src->max_vertex, src->geometry_count * sizeof(*mv));
            dst->max_vertex = mv;
            dst->geometry_count = src->geometry_count;
        }
    }
    (void)mode;
    VkCopyAccelerationStructureInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR,
        .src = src->handle,
        .dst = dst->handle,
        .mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR
    };
    bd12_cmd_global_barrier(list);
    bd12_ckpt_mark(list, 201u, dst_va, src_va, mode, 0, 0);   /* GPU checkpoint kind 201: AS copy */
    bd12_gpuprof_mark(list, 201u, mode);
    device->vk_rt.CmdCopyAccelerationStructureKHR(list->command_buffer, &info);
    bd12_cmd_global_barrier(list);
}

void bd12_cmd_emit_as_info(BD12CmdList *list, uint64_t dest, uint32_t type,
                           uint32_t source_count, const uint64_t *sources)
{
    BD12Device *device = list->device;
    VkDeviceSize offset;
    BD12Buffer *buffer = bd12_va_resolve(device, dest, &offset);
    if (getenv("BEER_DXR_PROBE")) {
        static unsigned emits;
        if (++emits <= 5 || !(emits % 500))
            fprintf(stderr, "[BD12 RT] postbuild info #%u type=%u sources=%u dest=%s\n", emits, type, source_count, buffer ? "ok" : "UNRESOLVED");
    }
    if (!buffer) return;
    /* COMPACTED_SIZE(0), VISUALIZATION(1), CURRENT_SIZE(3): one u64 each;
     * SERIALIZATION(2): serialized size plus BLAS pointer count. */
    const uint32_t words = type == 2 ? 2 : 1;
    for (uint32_t i = 0; i < source_count; ++i) {
        BD12AccelStruct *src = get_accel(device, sources[i], 0, 0);
        uint64_t data[2] = { src ? src->size : 0, 0 };
        bd12_cmd_update_buffer(list, buffer, offset + (uint64_t)i * words * 8,
                               words * 8, data);
    }
}
