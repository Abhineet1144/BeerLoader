#define _GNU_SOURCE
#include "bd12.h"

/* Background free of dedicated heaps (see bd12_heap_destroy). */
unsigned bd12_heap_reaper_pending(void);
void bd12_heap_reaper_drain(void);
#include "d3d12_dxil_translator.h"

#include <pthread.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <stdatomic.h>

static BD12Device *g_pc_device;
static uint64_t pc_now_ms(void);
/* Content hash of a pipeline cache blob (8 bytes at a time; a whole-cache rewrite is skipped when it matches). */
static uint64_t pc_hash(const void *data, size_t size)
{
    const uint8_t *p = data;
    uint64_t h = 0x9E3779B97F4A7C15ull ^ size;
    size_t i = 0;
    for (; i + 8 <= size; i += 8) { uint64_t w; memcpy(&w, p + i, 8); h = (h ^ w) * 0x100000001B3ull; h ^= h >> 29; }
    for (; i < size; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}
static void pc_atexit(void)
{
    if (g_pc_device && g_pc_device->pipeline_cache_new) bd12_pipeline_cache_save(g_pc_device);
}

#define BD12_BUFFER_USAGE                                                    \
    (VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |   \
     VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |                              \
     VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |                              \
     VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |\
     VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |  \
     VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |                                   \
     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT)

/* Ray tracing buffer usages exist only when the extensions are enabled. */
#define BD12_BUFFER_USAGE_RT                                                 \
    (VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |                \
     VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |  \
     VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR)
static VkBufferUsageFlags buffer_usage(void)
{
    return BD12_BUFFER_USAGE |
           (beer_vulkan_ray_tracing_enabled() ? BD12_BUFFER_USAGE_RT : 0);
}

static int32_t pick_memory_type(const VkPhysicalDeviceMemoryProperties *memory,
                                uint32_t type_bits,
                                VkMemoryPropertyFlags required,
                                VkMemoryPropertyFlags preferred,
                                VkMemoryPropertyFlags avoid)
{
    for (int pass = 0; pass < 3; ++pass) {
        for (uint32_t i = 0; i < memory->memoryTypeCount; ++i) {
            const VkMemoryPropertyFlags flags = memory->memoryTypes[i].propertyFlags;
            if (!(type_bits & (1u << i))) continue;
            if ((flags & required) != required) continue;
            if (pass < 2 && (flags & avoid)) continue;
            if (pass < 1 && (flags & preferred) != preferred) continue;
            return (int32_t)i;
        }
    }
    return -1;
}

/* Whether Beer keeps its own whole-cache VkPipelineCache file. Drivers with a reliable shader disk cache of their own
 * (NVIDIA proprietary; Mesa RADV, ANV, Turnip, NVK), given a per-program folder by the loader, serve repeat pipeline
 * builds from it, as they do for vkd3d-proton; the blob only duplicates that in memory (RE9: 1.1 GB file, +1.5 GB RSS,
 * load time unchanged without it). Other drivers keep the blob. BEER_BD12_PIPELINE_CACHE=1|0 forces it;
 * BEER_PIPELINE_CACHE_OFF=1 is the older off switch. */
static BD12Device *g_mem_device;
static int use_pipeline_cache_blob(void)
{
    const char *force = getenv("BEER_BD12_PIPELINE_CACHE");
    if (force && *force) return strcmp(force, "0") != 0;
    if (getenv("BEER_PIPELINE_CACHE_OFF")) return 0;
    const BeerVulkanModern *m = beer_vulkan_modern();
    switch (m ? m->driver_id : 0) {
    case VK_DRIVER_ID_NVIDIA_PROPRIETARY:
    case VK_DRIVER_ID_MESA_RADV:
    case VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA:
    case VK_DRIVER_ID_MESA_TURNIP:
    case VK_DRIVER_ID_MESA_NVK:
        if (getenv("BEER_DRIVER_CACHE") && !strcmp(getenv("BEER_DRIVER_CACHE"), "0")) return 1;  /* no per-game cache */
        fprintf(stderr, "[BD12] pipeline cache: in memory only, repeat builds from the driver's shader disk cache\n");
        return 0;
    default:
        return 1;
    }
}

/* BEER_BD12_BARRIER_TEST: how much GPU time barriers cost. 1: every pure memory and buffer barrier is dropped (the
 * UAV/buffer ordering between dispatches); image barriers (layout transitions) stay as they are. 2: as 1, and image
 * barriers no longer wait for earlier work (srcStage NONE). Measurement only: data races and wrong pictures expected. */
static int g_barrier_test_mode;
static PFN_vkCmdPipelineBarrier2 g_barrier_test_real;
static void VKAPI_CALL barrier_test_cmd(VkCommandBuffer cb, const VkDependencyInfo *dep)
{
    if (g_barrier_test_mode == 4) {   /* 4: everything kept, but image transitions do not wait for earlier work */
        VkImageMemoryBarrier2 im[64];
        const uint32_t ni = dep->imageMemoryBarrierCount < 64 ? dep->imageMemoryBarrierCount : 64;
        memcpy(im, dep->pImageMemoryBarriers, ni * sizeof(*im));
        for (uint32_t i = 0; i < ni; ++i) { im[i].srcStageMask = VK_PIPELINE_STAGE_2_NONE; im[i].srcAccessMask = 0; }
        VkDependencyInfo d = *dep;
        d.imageMemoryBarrierCount = ni;
        d.pImageMemoryBarriers = im;
        g_barrier_test_real(cb, &d);
        return;
    }
    if (!dep->imageMemoryBarrierCount) return;
    VkImageMemoryBarrier2 images[64];
    uint32_t n = dep->imageMemoryBarrierCount < 64 ? dep->imageMemoryBarrierCount : 64;
    memcpy(images, dep->pImageMemoryBarriers, n * sizeof(*images));
    if (g_barrier_test_mode == 2)
        for (uint32_t i = 0; i < n; ++i) { images[i].srcStageMask = VK_PIPELINE_STAGE_2_NONE; images[i].srcAccessMask = 0; }
    const VkDependencyInfo d = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .dependencyFlags = dep->dependencyFlags,
                                 .imageMemoryBarrierCount = n, .pImageMemoryBarriers = images };
    g_barrier_test_real(cb, &d);
}

/* Deferred draw-indirect synchronisation (opt-in BEER_BD12_LAZY_INDIRECT=1). On NVIDIA a barrier whose destination
 * stages include DRAW_INDIRECT (alone, or through ALL_COMMANDS / ALL_GRAPHICS) costs ~4.5 us of GPU time, any other
 * ~1.2 us (barrierbench, 2026-12-13): the driver drains for the indirect-argument read. PBZ makes ~1,180 barrier
 * calls per frame, 188 of them the ALL_COMMANDS barrier a command list starts with. So every barrier goes out
 * without DRAW_INDIRECT in its destination (ALL_COMMANDS becomes the explicit list of the other stages; image
 * barriers never needed it), and a buffer or global barrier that asked for it marks its command buffer: the one
 * barrier ALL_COMMANDS -> DRAW_INDIRECT is then recorded where indirect arguments can next be read, before the
 * next render pass or indirect dispatch (bd12_cmd_indirect_sync). Same ordering, at most one drain per stretch. */
static PFN_vkCmdPipelineBarrier2 g_lazy_real;
static VkPipelineStageFlags2 g_lazy_all;   /* ALL_COMMANDS without DRAW_INDIRECT, as explicit stages */
enum { LAZY_SLOTS = 16384 };
static struct { VkCommandBuffer cb; uint8_t owed; } g_lazy[LAZY_SLOTS];
static uint8_t g_lazy_overflow;            /* table full: always owed */
static uint64_t g_lazy_stats[3];           /* barrier calls changed, of those marking the list, syncs recorded */
static uint8_t *lazy_slot(VkCommandBuffer cb)
{
    size_t i = (size_t)(((uintptr_t)cb * 0x9E3779B97F4A7C15ull) >> 50) & (LAZY_SLOTS - 1);
    for (size_t n = 0; n < LAZY_SLOTS; ++n, i = (i + 1) & (LAZY_SLOTS - 1)) {
        VkCommandBuffer cur = __atomic_load_n(&g_lazy[i].cb, __ATOMIC_ACQUIRE);
        if (cur == cb) return &g_lazy[i].owed;
        if (!cur) {
            if (__atomic_compare_exchange_n(&g_lazy[i].cb, &cur, cb, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || cur == cb)
                return &g_lazy[i].owed;
        }
    }
    g_lazy_overflow = 1;
    return &g_lazy_overflow;
}
/* Destination stages/access without the indirect read; *indirect is set when it was asked for. 0 stages: nothing left. */
static VkPipelineStageFlags2 lazy_dst(VkPipelineStageFlags2 stages, VkAccessFlags2 *access, int *indirect)
{
    const VkPipelineStageFlags2 any = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT |
                                      VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT;
    if (!(stages & any)) return stages;
    *indirect = 1;
    if (stages & (VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT)) stages |= g_lazy_all;
    stages &= ~any;
    *access &= ~VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
    return stages;
}
static void VKAPI_CALL lazy_indirect_barrier(VkCommandBuffer cb, const VkDependencyInfo *dep)
{
    enum { MAX = 96 };
    VkMemoryBarrier2 mem[MAX];
    VkBufferMemoryBarrier2 buf[MAX];
    VkImageMemoryBarrier2 img[MAX];
    if (dep->memoryBarrierCount > MAX || dep->bufferMemoryBarrierCount > MAX || dep->imageMemoryBarrierCount > MAX) {
        g_lazy_real(cb, dep);
        return;
    }
    int owed = 0, changed = 0;
    uint32_t nm = 0, nb = 0;
    for (uint32_t i = 0; i < dep->memoryBarrierCount; ++i) {
        VkMemoryBarrier2 b = dep->pMemoryBarriers[i];
        int ind = 0;
        b.dstStageMask = lazy_dst(b.dstStageMask, &b.dstAccessMask, &ind);
        owed |= ind; changed |= ind;
        if (b.dstStageMask) mem[nm++] = b;   /* only the indirect read: the sync barrier is this barrier */
    }
    for (uint32_t i = 0; i < dep->bufferMemoryBarrierCount; ++i) {
        VkBufferMemoryBarrier2 b = dep->pBufferMemoryBarriers[i];
        int ind = 0;
        b.dstStageMask = lazy_dst(b.dstStageMask, &b.dstAccessMask, &ind);
        owed |= ind; changed |= ind;
        if (b.dstStageMask || b.srcQueueFamilyIndex != b.dstQueueFamilyIndex) buf[nb++] = b;
    }
    for (uint32_t i = 0; i < dep->imageMemoryBarrierCount; ++i) {
        img[i] = dep->pImageMemoryBarriers[i];
        int ind = 0;
        const VkPipelineStageFlags2 s = lazy_dst(img[i].dstStageMask, &img[i].dstAccessMask, &ind);
        if (s) { img[i].dstStageMask = s; changed |= ind; }             /* an image is never an indirect argument */
        else img[i] = dep->pImageMemoryBarriers[i];
    }
    if (!changed) { g_lazy_real(cb, dep); return; }
    __atomic_add_fetch(&g_lazy_stats[0], 1, __ATOMIC_RELAXED);
    if (owed) { *lazy_slot(cb) = 1; __atomic_add_fetch(&g_lazy_stats[1], 1, __ATOMIC_RELAXED); }
    if (!nm && !nb && !dep->imageMemoryBarrierCount) return;
    VkDependencyInfo d = *dep;
    d.memoryBarrierCount = nm; d.pMemoryBarriers = mem;
    d.bufferMemoryBarrierCount = nb; d.pBufferMemoryBarriers = buf;
    d.pImageMemoryBarriers = img;
    g_lazy_real(cb, &d);
}
/* Before a render pass or an indirect dispatch (outside rendering): the draw-indirect synchronisation owed to this
 * command buffer by the barriers recorded since the last one. */
void bd12_cmd_indirect_sync(BD12CmdList *list)
{
    if (!g_lazy_real) return;
    uint8_t *owed = lazy_slot(list->command_buffer);
    if (!*owed) return;
    if (owed != &g_lazy_overflow) *owed = 0;
    const VkMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, .dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT
    };
    const VkDependencyInfo dependency = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                          .pMemoryBarriers = &barrier };
    g_lazy_real(list->command_buffer, &dependency);
    const uint64_t n = __atomic_add_fetch(&g_lazy_stats[2], 1, __ATOMIC_RELAXED);
    if (!(n & 0xffff))
        fprintf(stderr, "[BD12] lazy indirect sync: %llu barrier calls rewritten, %llu of them owed a draw-indirect "
                "sync, %llu syncs recorded\n", (unsigned long long)g_lazy_stats[0], (unsigned long long)g_lazy_stats[1],
                (unsigned long long)n);
}

BD12Device *bd12_device_create(void)
{
    if (!beer_vulkan_context_initialize()) return NULL;
    const BeerVulkanModern *modern = beer_vulkan_modern();
    if (!modern->buffer_device_address || !modern->synchronization2 ||
        !beer_vulkan_timeline_enabled()) {
        fprintf(stderr, "[BD12] shared device lacks BDA/sync2/timeline\n");
        return NULL;
    }
    BD12Device *device = calloc(1, sizeof(*device));
    if (!device) return NULL;
    device->instance = beer_vulkan_instance();
    device->physical_device = beer_vulkan_physical_device();
    device->device = beer_vulkan_device();
    device->queue = beer_vulkan_queue();
    device->queue_family = beer_vulkan_queue_family();
    device->compute_family = beer_vulkan_compute_family();
    device->copy_family = beer_vulkan_copy_family();
    device->modern = modern;
    {
        /* BEER_DXIL_SCALAR_LAYOUT=0: dxil-spirv without scalar block layout / SSBO vectorization (diagnostic). */
        const char *scalar_env = getenv("BEER_DXIL_SCALAR_LAYOUT");
        const int scalar = modern->scalar_block_layout && !(scalar_env && !strcmp(scalar_env, "0"));
        const BeerD3D12DxilCaps caps = { scalar, modern->raw_access_chains, modern->vendor_id, modern->barycentrics,
                                          modern->native_16bit };
        beer_d3d12_dxil_set_caps(&caps);
    }
    pthread_rwlock_init(&device->va_lock, NULL);
    pthread_mutex_init(&device->submit_barrier_lock, NULL);
    pthread_mutex_init(&device->view_lock, NULL);
    pthread_mutex_init(&device->zero_lock, NULL);
    if (getenv("BEER_BD12_HITCH_SYSCALL"))
        fprintf(stderr, "[LOCKS] bd12 device: submit_barrier=%p view=%p zero=%p\n", (void *)&device->submit_barrier_lock,
                (void *)&device->view_lock, (void *)&device->zero_lock);

    PFN_vkGetDeviceProcAddr get_device = beer_vulkan_get_device_proc_addr();
    PFN_vkGetInstanceProcAddr get_instance = beer_vulkan_get_instance_proc_addr();
#define BD12_VK_FN(name)                                                      \
    device->vk.name = (PFN_vk##name)get_device(device->device, "vk" #name);   \
    if (!device->vk.name) {                                                   \
        fprintf(stderr, "[BD12] missing vk" #name "\n");                      \
        free(device);                                                         \
        return NULL;                                                          \
    }
#include "bd12_vk_functions.h"
#undef BD12_VK_FN
    {   /* Opt-in BEER_BD12_LAZY_INDIRECT=1: see lazy_indirect_barrier. */
        const char *v = getenv("BEER_BD12_LAZY_INDIRECT");
        if (v && *v && strcmp(v, "0")) {
            g_lazy_all = bd12_all_stages_no_indirect();
            g_lazy_real = device->vk.CmdPipelineBarrier2;
            device->vk.CmdPipelineBarrier2 = lazy_indirect_barrier;
            fprintf(stderr, "[BD12] draw-indirect synchronisation deferred to render passes and indirect dispatches\n");
        }
    }
    {   /* Diagnostic BEER_BD12_BARRIER_TEST=1|2 (measurement only, rendering may break): see barrier_test_cmd. */
        const char *v = getenv("BEER_BD12_BARRIER_TEST");
        if (v && (*v == '1' || *v == '2' || *v == '4')) {
            g_barrier_test_mode = *v - '0';
            g_barrier_test_real = device->vk.CmdPipelineBarrier2;
            device->vk.CmdPipelineBarrier2 = barrier_test_cmd;
            fprintf(stderr, "[BD12] BEER_BD12_BARRIER_TEST=%d: %s (diagnostic, rendering may be wrong)\n", g_barrier_test_mode,
                    g_barrier_test_mode == 1 ? "memory and buffer barriers dropped, image transitions kept" :
                    g_barrier_test_mode == 2 ? "memory and buffer barriers dropped, image transitions do not wait"
                                             : "all barriers kept, image transitions do not wait");
        }
    }
    if (modern->mesh_shader_tier) {
        device->CmdDrawMeshTasksEXT = (PFN_vkCmdDrawMeshTasksEXT)get_device(device->device, "vkCmdDrawMeshTasksEXT");
        device->CmdDrawMeshTasksIndirectEXT = (PFN_vkCmdDrawMeshTasksIndirectEXT)
            get_device(device->device, "vkCmdDrawMeshTasksIndirectEXT");
        device->CmdDrawMeshTasksIndirectCountEXT = (PFN_vkCmdDrawMeshTasksIndirectCountEXT)
            get_device(device->device, "vkCmdDrawMeshTasksIndirectCountEXT");
        if (!device->CmdDrawMeshTasksEXT || !device->CmdDrawMeshTasksIndirectEXT ||
            !device->CmdDrawMeshTasksIndirectCountEXT)
            device->CmdDrawMeshTasksEXT = NULL;
        else
            fprintf(stderr, "[BD12] mesh shaders (tier 1, SV_ShadingRate %d)\n", modern->mesh_shading_rate);
    }
    if (modern->vrs_tier) {
        device->CmdSetFragmentShadingRateKHR = (PFN_vkCmdSetFragmentShadingRateKHR)
            get_device(device->device, "vkCmdSetFragmentShadingRateKHR");
        if (device->CmdSetFragmentShadingRateKHR)
            fprintf(stderr, "[BD12] variable-rate shading tier %d (tile %u, 4x4 rates %d, sum combiner %d)\n",
                    modern->vrs_tier, modern->vrs_tile, modern->vrs_additional_rates, modern->vrs_sum_combiner);
    }

    PFN_vkGetPhysicalDeviceMemoryProperties get_memory =
        (PFN_vkGetPhysicalDeviceMemoryProperties)get_instance(
            device->instance, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkGetPhysicalDeviceProperties get_properties =
        (PFN_vkGetPhysicalDeviceProperties)get_instance(
            device->instance, "vkGetPhysicalDeviceProperties");
    device->get_format_properties = (PFN_vkGetPhysicalDeviceFormatProperties)get_instance(
        device->instance, "vkGetPhysicalDeviceFormatProperties");
    get_memory(device->physical_device, &device->memory);
    VkPhysicalDeviceProperties properties;
    get_properties(device->physical_device, &properties);
    snprintf(device->device_name, sizeof(device->device_name), "%s",
             properties.deviceName);
    {   /* Native wave width: the subgroup size range (Vulkan 1.3 subgroup size control). */
        PFN_vkGetPhysicalDeviceProperties2 get_properties2 =
            (PFN_vkGetPhysicalDeviceProperties2)get_instance(
                device->instance, "vkGetPhysicalDeviceProperties2");
        VkPhysicalDeviceSubgroupSizeControlProperties size_control = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES };
        VkPhysicalDeviceSubgroupProperties subgroup = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES, .pNext = &size_control };
        VkPhysicalDeviceProperties2 properties2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &subgroup };
        if (get_properties2) get_properties2(device->physical_device, &properties2);
        device->wave_lane_min = size_control.minSubgroupSize ? size_control.minSubgroupSize : subgroup.subgroupSize;
        device->wave_lane_max = size_control.maxSubgroupSize ? size_control.maxSubgroupSize : subgroup.subgroupSize;
        /* TotalLaneCount: games size persistent-thread work queues from it (one group per lane batch), so a
         * single wave's width makes them run on one wave. Vulkan has no direct query; derive it like vkd3d-proton:
         * NVIDIA SMs x warps per SM x 2, AMD compute units x 64, otherwise 32 waves. */
        PFN_vkEnumerateDeviceExtensionProperties enumerate =
            (PFN_vkEnumerateDeviceExtensionProperties)get_instance(device->instance,
                                                                   "vkEnumerateDeviceExtensionProperties");
        int nv_sm = 0, amd_core = 0;
        uint32_t count = 0;
        if (enumerate && enumerate(device->physical_device, NULL, &count, NULL) == VK_SUCCESS && count) {
            VkExtensionProperties *extensions = calloc(count, sizeof(*extensions));
            if (extensions && enumerate(device->physical_device, NULL, &count, extensions) == VK_SUCCESS)
                for (uint32_t i = 0; i < count; ++i) {
                    nv_sm |= !strcmp(extensions[i].extensionName, VK_NV_SHADER_SM_BUILTINS_EXTENSION_NAME);
                    amd_core |= !strcmp(extensions[i].extensionName, VK_AMD_SHADER_CORE_PROPERTIES_EXTENSION_NAME);
                }
            free(extensions);
        }
        VkPhysicalDeviceShaderSMBuiltinsPropertiesNV sm = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SM_BUILTINS_PROPERTIES_NV };
        VkPhysicalDeviceShaderCorePropertiesAMD core = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CORE_PROPERTIES_AMD };
        VkPhysicalDeviceProperties2 lanes2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
        if (nv_sm) lanes2.pNext = &sm;
        else if (amd_core) lanes2.pNext = &core;
        if (get_properties2 && lanes2.pNext) get_properties2(device->physical_device, &lanes2);
        const uint32_t amd_units = core.shaderEngineCount * core.shaderArraysPerEngineCount *
                                   core.computeUnitsPerShaderArray;
        if (nv_sm && sm.shaderSMCount && sm.shaderWarpsPerSM)
            device->total_lane_count = sm.shaderSMCount * sm.shaderWarpsPerSM * 2;
        else if (amd_core && amd_units)
            device->total_lane_count = amd_units * 64;
        else
            device->total_lane_count = 32 * (subgroup.subgroupSize ? subgroup.subgroupSize : 32);
        fprintf(stderr, "[BD12] TotalLaneCount %u (%s)\n", device->total_lane_count,
                nv_sm ? "SMs x warps per SM x 2" : amd_units ? "compute units x 64" : "32 waves");
    }
    device->min_uniform_alignment =
        properties.limits.minUniformBufferOffsetAlignment;
    device->max_uniform_range = properties.limits.maxUniformBufferRange;
    device->buffer_image_granularity = properties.limits.bufferImageGranularity;
    { extern float g_bd12_timestamp_period; g_bd12_timestamp_period = properties.limits.timestampPeriod; }
    device->min_uniform_texel_alignment =
        modern->uniform_texel_buffer_offset_alignment ?
        modern->uniform_texel_buffer_offset_alignment :
        properties.limits.minTexelBufferOffsetAlignment;
    device->max_push_constants = properties.limits.maxPushConstantsSize;
    device->max_framebuffer_width = properties.limits.maxFramebufferWidth;
    device->max_framebuffer_height = properties.limits.maxFramebufferHeight;
    device->min_storage_buffer_alignment = properties.limits.minStorageBufferOffsetAlignment ?
        properties.limits.minStorageBufferOffsetAlignment : 1;
    {   /* NVIDIA's proprietary driver advertises 16 bytes, but it only needs that alignment for vectorized SSBO
         * access, which the translator keeps within what the shader itself guarantees on NVIDIA (conservative
         * vectorization): storage buffers can start at any 4-byte boundary, as vkd3d-proton treats them. With 16,
         * every raw/structured view went through dxil-spirv's offset table (a wave-op broadcast and a bounds check
         * per access): slower, and Ghost of Tsushima's cloth solvers (524c7c2e7e8bd58d, a7c5911970ce3c99) hung the
         * GPU there entering gameplay (Xid 109), while vkd3d-proton (4-byte, no offset table) runs them.
         * BEER_BD12_SSBO_ALIGN=<bytes> overrides. */
        const BeerVulkanModern *mm = beer_vulkan_modern();
        const char *forced = getenv("BEER_BD12_SSBO_ALIGN");
        /* Opt-in for now (BEER_BD12_SSBO_ALIGN=4): it did not cure the GoT hang and is not yet validated on
         * RE8/RE9; vkd3d-proton's default on NVIDIA, so the intended default once validated. */
        (void)mm;
        if (forced && *forced && atoi(forced) > 0) device->min_storage_buffer_alignment = (uint32_t)atoi(forced);
    }
    device->min_storage_texel_alignment =
        modern->storage_texel_buffer_offset_alignment ?
        modern->storage_texel_buffer_offset_alignment :
        properties.limits.minTexelBufferOffsetAlignment;
    device->uniform_texel_single_alignment =
        modern->uniform_texel_buffer_offset_single_texel;
    device->storage_texel_single_alignment =
        modern->storage_texel_buffer_offset_single_texel;


    /* Identity of serialised pipeline libraries (ID3D12PipelineLibrary): GPU, driver and pipeline-cache UUID. It must
     * not depend on whether Beer keeps a cache file: a zero identity made RE9 reject its saved library and rebuild
     * every pipeline at the title screen. */
    memcpy(device->pipeline_identity, &properties.vendorID, 4);
    memcpy(device->pipeline_identity + 4, &properties.deviceID, 4);
    memcpy(device->pipeline_identity + 8, &properties.driverVersion, 4);
    memcpy(device->pipeline_identity + 12, properties.pipelineCacheUUID, 16);
    /* Persistent pipeline cache: driver pipeline compiles dominate first-run loading. */
    if (use_pipeline_cache_blob()) {
        /* BEER_CACHE_DIR (set by the manager) holds every shader cache; otherwise $XDG_CACHE_HOME/beer or
         * ~/.cache/beer. */
        const char *root = getenv("BEER_CACHE_DIR"), *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
        char dir[400];
        if (root && *root) snprintf(dir, sizeof(dir), "%s", root);
        else if (xdg && *xdg) snprintf(dir, sizeof(dir), "%s/beer", xdg);
        else snprintf(dir, sizeof(dir), "%s/.cache/beer", home ? home : "/tmp");
        for (size_t i = 1; dir[i]; ++i)                    /* mkdir -p */
            if (dir[i] == '/') { dir[i] = 0; mkdir(dir, 0700); dir[i] = '/'; }
        mkdir(dir, 0700);
        if (access(dir, W_OK) != 0)   /* e.g. NTFS mounted read-only by ntfs-3g after Windows hibernation */
            fprintf(stderr, "[BD12] WARNING: pipeline cache folder %s is not writable (%s): compiled pipelines will "
                            "not be saved, every launch compiles them again\n", dir, strerror(errno));
        /* One file per program (its executable name) and GPU/driver, as vkd3d-proton keeps one per application: a
         * single file shared by every game grew past the old 256 MB read limit, was then skipped at load, and the
         * next save replaced it with that session's few MB (Stellar Blade recompiled everything on every launch). */
        char program[96] = "unknown";
        {
            char exe[512];
            const char *guest = getenv("BEER_GUEST_EXE");
            const char *name = guest && *guest ? guest : NULL;
            if (!name) {
                const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
                if (n > 0) { exe[n] = 0; name = exe; }
            }
            if (name) {
                const char *base = name;
                for (const char *c = name; *c; ++c) if (*c == '/' || *c == '\\') base = c + 1;
                size_t k = 0;
                for (; base[k] && k + 1 < sizeof(program); ++k) {
                    const char ch = base[k];
                    program[k] = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                                 ch == '-' || ch == '_' || ch == '.' ? ch : '_';
                }
                program[k] = 0;
            }
        }
        snprintf(device->pipeline_cache_path, sizeof(device->pipeline_cache_path),
                 "%s/pipelines-%04x-%04x-%08x-%s.bin", dir, properties.vendorID, properties.deviceID,
                 properties.driverVersion, program);
        void *blob = NULL;
        size_t blob_size = 0;
        FILE *f = getenv("BEER_NO_PIPELINE_CACHE") ? NULL : fopen(device->pipeline_cache_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (n > 0 && (blob = malloc((size_t)n)) && fread(blob, 1, (size_t)n, f) == (size_t)n) blob_size = (size_t)n;
            else { free(blob); blob = NULL; }
            fclose(f);
        }
        VkPipelineCacheCreateInfo cache_info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                                                 .initialDataSize = blob_size, .pInitialData = blob };
        if (device->vk.CreatePipelineCache(device->device, &cache_info, NULL, &device->pipeline_cache) != VK_SUCCESS) {
            cache_info.initialDataSize = 0; cache_info.pInitialData = NULL;
            if (device->vk.CreatePipelineCache(device->device, &cache_info, NULL, &device->pipeline_cache) != VK_SUCCESS)
                device->pipeline_cache = VK_NULL_HANDLE;
        }
        if (blob_size) fprintf(stderr, "[BD12] pipeline cache: loaded %zu bytes from %s\n", blob_size, device->pipeline_cache_path);
        device->pipeline_cache_hash = blob_size ? pc_hash(blob, blob_size) : 0;
        free(blob);
        /* With a loaded cache the first background save waits a full interval; a fresh one saves early. */
        device->pipeline_cache_saved_ms = blob_size ? pc_now_ms() : 0;
        g_pc_device = device;
        atexit(pc_atexit);
    } else {
        /* The driver's disk cache supplies repeat builds, but pipelines are still created through an in-memory
         * VkPipelineCache: with VK_NULL_HANDLE, RE9 at the same spot fell from ~70 to ~60 fps (GPU 61% -> 36%).
         * No path: nothing is loaded or saved, so the session cache never becomes a GB-sized file again. */
        const VkPipelineCacheCreateInfo cache_info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
        if (device->vk.CreatePipelineCache(device->device, &cache_info, NULL, &device->pipeline_cache) != VK_SUCCESS)
            device->pipeline_cache = VK_NULL_HANDLE;
    }
    g_mem_device = device;

    /* Probe the memory type bits every D3D12 buffer can use. */
    VkBufferCreateInfo probe_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 65536,
        .usage = buffer_usage(),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    BD12_SHARE(probe_info);
    VkBuffer probe;
    if (device->vk.CreateBuffer(device->device, &probe_info, NULL, &probe) !=
        VK_SUCCESS) {
        free(device);
        return NULL;
    }
    VkMemoryRequirements requirements;
    device->vk.GetBufferMemoryRequirements(device->device, probe,
                                           &requirements);
    device->vk.DestroyBuffer(device->device, probe, NULL);
    device->buffer_memory_bits = requirements.memoryTypeBits;

    device->memory_type[BD12_HEAP_DEFAULT] = pick_memory_type(
        &device->memory, device->buffer_memory_bits,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    device->memory_type[BD12_HEAP_UPLOAD] = pick_memory_type(
        &device->memory, device->buffer_memory_bits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    /* UPLOAD heaps in device-local, host-visible memory when the whole VRAM is CPU-mappable (resizable BAR), as
     * vkd3d-proton does: games read constants, light lists and other data straight out of upload heaps in their
     * shaders, and from system memory every such read crosses PCIe (RE9: GPU "busy" at half power). CPU writes stay
     * write-combined, as Windows upload heaps are. A small (256 MB) BAR window is left alone; BEER_BD12_UPLOAD_SYSMEM=1
     * keeps system memory. */
    device->upload_sysmem_type = device->memory_type[BD12_HEAP_UPLOAD];
    if (!getenv("BEER_BD12_UPLOAD_SYSMEM")) {
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (uint32_t i = 0; i < device->memory.memoryTypeCount; ++i) {
            const VkMemoryType *t = &device->memory.memoryTypes[i];
            if (!(device->buffer_memory_bits & (1u << i)) || (t->propertyFlags & want) != want ||
                (t->propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ||
                device->memory.memoryHeaps[t->heapIndex].size < (4ull << 30))
                continue;
            device->memory_type[BD12_HEAP_UPLOAD] = (int32_t)i;
            fprintf(stderr, "[BD12] upload heaps in device-local host-visible memory (type %u, resizable BAR)\n", i);
            break;
        }
    }
    device->memory_type[BD12_HEAP_READBACK] = pick_memory_type(
        &device->memory, device->buffer_memory_bits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (device->memory_type[BD12_HEAP_DEFAULT] < 0 ||
        device->memory_type[BD12_HEAP_UPLOAD] < 0 ||
        device->memory_type[BD12_HEAP_READBACK] < 0) {
        fprintf(stderr, "[BD12] no suitable memory types\n");
        free(device);
        return NULL;
    }
    device->readback_coherent =
        (device->memory.memoryTypes[device->memory_type[BD12_HEAP_READBACK]]
             .propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    fprintf(stderr,
            "[BD12] device %s: memory types default=%d upload=%d readback=%d "
            "(readback coherent=%d)\n",
            device->device_name, device->memory_type[BD12_HEAP_DEFAULT],
            device->memory_type[BD12_HEAP_UPLOAD],
            device->memory_type[BD12_HEAP_READBACK], device->readback_coherent);
    bd12_rt_load(device);
    fprintf(stderr, "[BD12] ray tracing %s\n", device->rt_enabled ? "available" : "unavailable");
    bd12_canary_arm(device);
    bd12_db_init(device);
    return device;
}

static uint64_t pc_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Diagnostic (BEER_DUMP_MEMORY): how much the session's VkPipelineCache holds. */
void bd12_pipeline_cache_stats(void)
{
    BD12Device *device = g_mem_device;
    size_t size = 0;
    if (device && device->pipeline_cache &&
        device->vk.GetPipelineCacheData(device->device, device->pipeline_cache, &size, NULL) == VK_SUCCESS)
        fprintf(stderr, "[MEM] BD12 VkPipelineCache data: %zu MB\n", size >> 20);
}
void bd12_pipeline_cache_save(BD12Device *device)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    if (!device || !device->pipeline_cache || !device->pipeline_cache_path[0]) return;
    pthread_mutex_lock(&lock);
    size_t size = 0;
    if (device->vk.GetPipelineCacheData(device->device, device->pipeline_cache, &size, NULL) == VK_SUCCESS && size) {
        void *blob = malloc(size);
        const uint64_t hash = blob && device->vk.GetPipelineCacheData(device->device, device->pipeline_cache, &size,
                                                                     blob) == VK_SUCCESS ? pc_hash(blob, size) : 0;
        /* Pipelines found in the cache count as builds too: when the driver's data did not change, keep the file. */
        if (hash && hash != device->pipeline_cache_hash) {
            char tmp[560];
            snprintf(tmp, sizeof(tmp), "%s.tmp", device->pipeline_cache_path);
            FILE *f = fopen(tmp, "wb");
            if (f) {
                const int ok = fwrite(blob, 1, size, f) == size;
                fclose(f);
                if (ok && rename(tmp, device->pipeline_cache_path) == 0) device->pipeline_cache_hash = hash;
                else unlink(tmp);
            }
        }
        free(blob);
    }
    device->pipeline_cache_new = 0;
    device->pipeline_cache_saved_ms = pc_now_ms();
    pthread_mutex_unlock(&lock);
}

/* Periodic saves run on their own thread. A save copies the whole driver cache out (RE9: 1.1 GB) and writes it to
 * disk; done inline it ran on whichever game thread built the triggering pipeline, and the whole game waited for it
 * (RE9: a 3.8-5 s freeze a minute into gameplay, every launch). The final save at exit stays synchronous. */
static pthread_mutex_t g_pc_saver_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pc_saver_cv = PTHREAD_COND_INITIALIZER;
static BD12Device *g_pc_saver_device;
static BD12Device *g_pc_watch_device;   /* device whose compile bursts are saved when they end */
static int g_pc_saver_running;

/* A game closed from outside (window close, manager stop) never runs the exit save, and periodic saves came only
 * every 300 s: a session shorter than that kept nothing (Onimusha: 2 MB file after a session with ~1,800 builds).
 * So the saver also saves when a compile burst has ended: new pipelines, none for 5 s, last save over 20 s ago. */
static void *pc_saver_main(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);   /* background work: below the game's threads */
    pthread_mutex_lock(&g_pc_saver_lock);
    for (;;) {
        while (!g_pc_saver_device) {
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_sec += 2;
            pthread_cond_timedwait(&g_pc_saver_cv, &g_pc_saver_lock, &until);
            BD12Device *w = g_pc_watch_device;
            if (!g_pc_saver_device && w && __atomic_load_n(&w->pipeline_cache_new, __ATOMIC_RELAXED)) {
                const uint64_t now = pc_now_ms();
                if (now - __atomic_load_n(&w->pipeline_cache_last_new_ms, __ATOMIC_RELAXED) >= 5000 &&
                    now - __atomic_load_n(&w->pipeline_cache_saved_ms, __ATOMIC_RELAXED) >= 20000)
                    g_pc_saver_device = w;
            }
        }
        BD12Device *device = g_pc_saver_device;
        g_pc_saver_device = NULL;
        pthread_mutex_unlock(&g_pc_saver_lock);
        bd12_pipeline_cache_save(device);
        pthread_mutex_lock(&g_pc_saver_lock);
    }
    return NULL;
}
static void pc_saver_start_locked(void)
{
    if (g_pc_saver_running) return;
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    g_pc_saver_running = pthread_create(&thread, &attr, pc_saver_main, NULL) == 0;
    pthread_attr_destroy(&attr);
    if (g_pc_saver_running) pthread_setname_np(thread, "beer-pcache");
}

/* Seconds between background saves while new pipelines keep appearing (BEER_BD12_PIPELINE_CACHE_SAVE_S, default 300):
 * each save rewrites the whole file, so frequent saves only cost disk bandwidth and a cache-sized buffer. */
static uint64_t pc_save_interval_ms(void)
{
    static uint64_t ms;
    if (!ms) {
        const char *v = getenv("BEER_BD12_PIPELINE_CACHE_SAVE_S");
        const long s = v ? strtol(v, NULL, 10) : 300;
        ms = (uint64_t)(s > 0 ? s : 300) * 1000u;
    }
    return ms;
}

/* Called after every pipeline build: hands a save to the saver thread now and then, never blocks the caller. */
uint64_t g_bd12_live_pipelines;   /* VRAM diagnostics: VkPipelines alive (graphics + compute) */
uint64_t g_bd12_rebar_bytes;      /* UPLOAD memory placed in resizable-BAR VRAM */
/* The in-memory session cache (no file: NVIDIA and Mesa repeat builds from their own disk caches) keeps a copy of
 * every pipeline built through it and never shrinks: PBZ compiled ~45000 pipelines and the cache held 2.3 GB of host
 * memory. Past BEER_BD12_PIPELINE_CACHE_MB (default 512) it is replaced by an empty one; pipelines already built stay
 * valid, and the write lock waits for creations still using the old cache. */
static pthread_rwlock_t g_pc_rotate_lock = PTHREAD_RWLOCK_INITIALIZER;
VkPipelineCache bd12_pipeline_cache_acquire(BD12Device *device)
{
    pthread_rwlock_rdlock(&g_pc_rotate_lock);
    /* BEER_BD12_PIPELINE_CACHE_NULL=1 (test): no VkPipelineCache object, so creations cannot serialise on its
     * internal lock; NVIDIA's own shader disk cache still applies. */
    static int null_cache = -1;
    if (null_cache < 0) null_cache = getenv("BEER_BD12_PIPELINE_CACHE_NULL") && *getenv("BEER_BD12_PIPELINE_CACHE_NULL") == '1';
    if (null_cache) return VK_NULL_HANDLE;
    return device ? device->pipeline_cache : VK_NULL_HANDLE;
}
void bd12_pipeline_cache_release(void)
{
    pthread_rwlock_unlock(&g_pc_rotate_lock);
}
static void pc_rotate_if_large(BD12Device *device)
{
    static uint32_t built;
    if (__atomic_add_fetch(&built, 1, __ATOMIC_RELAXED) % 1000) return;
    static size_t budget;
    if (!budget) {
        const char *v = getenv("BEER_BD12_PIPELINE_CACHE_MB");
        const long mb = v ? atol(v) : 512;
        budget = (size_t)(mb > 0 ? mb : 512) << 20;
    }
    size_t size = 0;
    if (device->vk.GetPipelineCacheData(device->device, device->pipeline_cache, &size, NULL) != VK_SUCCESS ||
        size <= budget)
        return;
    const VkPipelineCacheCreateInfo cache_info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    VkPipelineCache fresh = VK_NULL_HANDLE;
    if (device->vk.CreatePipelineCache(device->device, &cache_info, NULL, &fresh) != VK_SUCCESS) return;
    pthread_rwlock_wrlock(&g_pc_rotate_lock);
    const VkPipelineCache old = device->pipeline_cache;
    device->pipeline_cache = fresh;
    pthread_rwlock_unlock(&g_pc_rotate_lock);
    device->vk.DestroyPipelineCache(device->device, old, NULL);
    fprintf(stderr, "[BD12] pipeline cache: in-memory cache reached %zu MB, replaced by an empty one\n", size >> 20);
}

void bd12_pipeline_cache_note_new(BD12Device *device)
{
    __atomic_add_fetch(&g_bd12_live_pipelines, 1, __ATOMIC_RELAXED);
    if (device && device->pipeline_cache && !device->pipeline_cache_path[0]) {   /* in-memory only */
        pc_rotate_if_large(device);
        return;
    }
    if (!device || !device->pipeline_cache || !device->pipeline_cache_path[0]) return;
    const uint32_t fresh = __atomic_add_fetch(&device->pipeline_cache_new, 1, __ATOMIC_RELAXED);
    const uint64_t now = pc_now_ms();
    __atomic_store_n(&device->pipeline_cache_last_new_ms, now, __ATOMIC_RELAXED);
    if (fresh == 1 && !__atomic_load_n(&g_pc_watch_device, __ATOMIC_ACQUIRE)) {   /* burst-end saves from now on */
        pthread_mutex_lock(&g_pc_saver_lock);
        g_pc_watch_device = device;
        pc_saver_start_locked();
        pthread_mutex_unlock(&g_pc_saver_lock);
    }
    if (fresh < 25) return;
    uint64_t last = __atomic_load_n(&device->pipeline_cache_saved_ms, __ATOMIC_RELAXED);
    if (now - last <= pc_save_interval_ms()) return;
    /* One caller claims this save; the saver thread sets the real time when it finishes. */
    if (!__atomic_compare_exchange_n(&device->pipeline_cache_saved_ms, &last, now, 0, __ATOMIC_RELAXED,
                                     __ATOMIC_RELAXED))
        return;
    pthread_mutex_lock(&g_pc_saver_lock);
    pc_saver_start_locked();
    if (g_pc_saver_running) {
        g_pc_saver_device = device;
        pthread_cond_signal(&g_pc_saver_cv);
    }
    pthread_mutex_unlock(&g_pc_saver_lock);
}

void bd12_device_destroy(BD12Device *device)
{
    if (!device) return;
    bd12_heap_reaper_drain();      /* queued heap frees use this device */
    if (device->pipeline_cache) {
        if (device->pipeline_cache_new) bd12_pipeline_cache_save(device);
        device->vk.DestroyPipelineCache(device->device, device->pipeline_cache, NULL);
    }
    for (size_t i = 0; i < device->sampler_count; ++i)
        device->vk.DestroySampler(device->device, device->samplers[i].sampler,
                                  NULL);
    free(device->samplers);
    { void bd12_scrub_drain(void); bd12_scrub_drain(); }   /* queued range clears use the device's pools */
    for (size_t i = 0; i < device->va_nchunks; ++i) free(device->va_chunks[i]);
    free(device->va_chunks);
    free(device->va_chunk_max);
    pthread_rwlock_destroy(&device->va_lock);
    pthread_mutex_destroy(&device->view_lock);
    free(device);
}

/* Heaps ----------------------------------------------------------------- */

/* Heap sub-allocation ------------------------------------------------------------------------------------------
 * Engines stream resources by creating and releasing thousands of committed resources and small heaps per second.
 * One Vulkan allocation each made every one a driver call pair (allocate + map, unmap + free), and the driver's
 * per-submit cost grows with the number of live allocations. Like vkd3d-proton and Windows drivers, heaps below
 * SUBALLOC_MAX are carved from large blocks, each allocated and mapped once with one buffer over it for zero
 * fills; bigger heaps keep dedicated memory. Freed ranges are reused once the heap is destroyed, which happens
 * only after the GPU finished with it. BEER_BD12_NO_SUBALLOC=1 gives every heap its own allocation. */
/* 8 MiB: with heaps up to 32 MiB carved from 128 MiB blocks, the leftover space per block that a big heap no longer
 * fits (bin-packing waste) averaged ~33 MiB, ~565 MiB over 17 blocks at Onimusha's title. Bigger heaps get memory of
 * their own (exact size); holes left in blocks stay below a few MiB. */
#define SUBALLOC_MAX ((VkDeviceSize)8 << 20)
#define BLOCK_DEFAULT ((VkDeviceSize)128 << 20)   /* 256 MB blocks left up to ~0.6 GB of tails and spares idle */
#define BLOCK_HOST ((VkDeviceSize)128 << 20)
#define SUBALLOC_MIN_ALIGN ((VkDeviceSize)64 << 10)

typedef struct { VkDeviceSize offset, size; } MemRange;

typedef struct BD12MemBlock {
    VkDeviceMemory memory;
    void *mapped;
    VkBuffer fill_buffer;         /* whole block, TRANSFER_DST: zero fills of DEFAULT heaps */
    VkDeviceSize size, used;
    VkDeviceSize fresh;           /* [fresh, size) never handed out: still as the driver allocated it */
    int rebar;                    /* UPLOAD block in resizable-BAR VRAM (diagnostics) */
    MemRange *free;               /* sorted by offset, coalesced */
    uint32_t free_count, free_capacity;
} BD12MemBlock;

typedef struct BD12MemPool {
    pthread_mutex_t lock;
    BD12MemBlock **blocks;
    size_t count, capacity;
} BD12MemPool;

static int suballoc_enabled(void)
{
    static int value = -1;
    if (value < 0) value = getenv("BEER_BD12_NO_SUBALLOC") == NULL;
    return value;
}

static VkDeviceSize suballoc_alignment(VkDeviceSize size)
{
    /* The largest power of two not above the size (at most 4 MiB, the D3D12 MSAA placement alignment), so a
     * committed resource bound at the heap start meets its own alignment, which never exceeds its size. */
    VkDeviceSize a = SUBALLOC_MIN_ALIGN;
    while (a < ((VkDeviceSize)4 << 20) && a * 2 <= size) a *= 2;
    return a;
}

static int range_insert(BD12MemBlock *b, uint32_t at, MemRange r)
{
    if (b->free_count == b->free_capacity) {
        const uint32_t capacity = b->free_capacity ? b->free_capacity * 2 : 16;
        MemRange *grown = realloc(b->free, capacity * sizeof(*grown));
        if (!grown) return 0;
        b->free = grown;
        b->free_capacity = capacity;
    }
    memmove(b->free + at + 1, b->free + at, (b->free_count - at) * sizeof(*b->free));
    b->free[at] = r;
    ++b->free_count;
    return 1;
}

static void range_remove(BD12MemBlock *b, uint32_t at)
{
    memmove(b->free + at, b->free + at + 1, (b->free_count - at - 1) * sizeof(*b->free));
    --b->free_count;
}

/* First fit in `b`; returns the offset or UINT64_MAX. */
static VkDeviceSize block_take(BD12MemBlock *b, VkDeviceSize size, VkDeviceSize align)
{
    for (uint32_t i = 0; i < b->free_count; ++i) {
        const MemRange r = b->free[i];
        const VkDeviceSize start = (r.offset + align - 1) & ~(align - 1);
        if (start + size > r.offset + r.size) continue;
        const VkDeviceSize head = start - r.offset, tail = r.offset + r.size - (start + size);
        if (head && tail) {
            b->free[i].size = head;
            if (!range_insert(b, i + 1, (MemRange){ start + size, tail })) { b->free[i] = r; return UINT64_MAX; }
        } else if (head) {
            b->free[i].size = head;
        } else if (tail) {
            b->free[i] = (MemRange){ start + size, tail };
        } else {
            range_remove(b, i);
        }
        b->used += size;
        return start;
    }
    return UINT64_MAX;
}

static void block_give(BD12MemBlock *b, VkDeviceSize offset, VkDeviceSize size)
{
    uint32_t at = 0;
    while (at < b->free_count && b->free[at].offset < offset) ++at;
    b->used -= size;
    const int join_prev = at > 0 && b->free[at - 1].offset + b->free[at - 1].size == offset;
    const int join_next = at < b->free_count && offset + size == b->free[at].offset;
    if (join_prev && join_next) {
        b->free[at - 1].size += size + b->free[at].size;
        range_remove(b, at);
    } else if (join_prev) {
        b->free[at - 1].size += size;
    } else if (join_next) {
        b->free[at].offset = offset;
        b->free[at].size += size;
    } else if (!range_insert(b, at, (MemRange){ offset, size })) {
        static int warned;
        if (!warned++) fprintf(stderr, "[BD12] heap sub-allocator: free-list growth failed, range leaked\n");
    }
}

extern uint64_t g_bd12_block_bytes[4], g_bd12_dedicated_bytes[4];   /* defined with the heap counters below */

/* Memory type for new UPLOAD memory: resizable-BAR VRAM (fast GPU reads of constants) while VRAM has room, system
 * memory once the process uses 80% of its budget. Engines fill VRAM to the budget with their texture pools; upload
 * heaps kept in VRAM on top of that (~0.7 GB in Onimusha) pushed it over. */
extern uint64_t g_bd12_rebar_bytes;
/* Less than 10 GiB of video memory for this process, at its start: a small card, or other programs hold the rest.
 * Engines fill what there is, so upload heaps stay out of video memory then (rebar_upload_cap). */
static int vram_is_small(void)
{
    static int small = -1;
    if (small < 0) {
        uint64_t budget = 0, usage = 0;
        if (!beer_vulkan_memory_budget(&budget, &usage) || !budget) return 0;
        small = budget < (10ull << 30);
        fprintf(stderr, "[BD12] %llu MiB of video memory available: %s\n", (unsigned long long)(budget >> 20),
                small ? "upload heaps in system memory" : "normal placement");
    }
    return small;
}
/* Upload memory in resizable-BAR VRAM is capped (BEER_BD12_REBAR_UPLOAD_MB, default 1/16 of the VRAM heap, the
 * heuristic vkd3d-proton uses): without a cap Onimusha kept ~1.2-1.8 GB of upload heaps in VRAM, most of Beer's
 * VRAM overhead over vkd3d-proton. Hot constant data is created early and stays fast; later upload heaps use system
 * memory, which is what upload heaps are on Windows without ReBAR. */
static uint64_t rebar_upload_cap(BD12Device *device)
{
    static uint64_t cap;
    if (!cap) {
        const char *v = getenv("BEER_BD12_REBAR_UPLOAD_MB");
        if (v && *v) cap = (uint64_t)strtoull(v, NULL, 10) << 20;
        else {
            const int32_t t = device->memory_type[BD12_HEAP_UPLOAD];
            cap = t >= 0 ? device->memory.memoryHeaps[device->memory.memoryTypes[t].heapIndex].size / 16 : 0;
            /* A small card gets none: 750 MB of upload heaps pushed out memory the GPU needs every frame (RE9 with
             * 8 GB: 30 fps, 41 without them). System memory is where Windows keeps upload heaps. */
            if (vram_is_small()) cap = 0;
        }
        if (!cap) cap = 1;
        fprintf(stderr, "[BD12] upload heaps in resizable-BAR VRAM capped at %llu MiB\n", (unsigned long long)(cap >> 20));
    }
    return cap;
}

static int32_t upload_memory_type(BD12Device *device, VkDeviceSize size)
{
    const int32_t rebar = device->memory_type[BD12_HEAP_UPLOAD];
    if (rebar == device->upload_sysmem_type || device->upload_sysmem_type < 0) return rebar;
    uint64_t pressure_budget = 0, pressure_usage = 0;
    /* The cap always applies. It used to wait for VRAM pressure (usage above 60% of the budget), but engines create
     * most upload heaps while loading, when VRAM is still empty: Onimusha had 1.77 GB of them in VRAM before the
     * cap engaged, and they stay for the session. RE8 uses ~128 MB, well under the cap, so it is unchanged.
     * BEER_BD12_REBAR_UPLOAD_PRESSURE_ONLY=1 restores the pressure condition (A/B). */
    static int pressure_only = -1;
    if (pressure_only < 0) pressure_only = getenv("BEER_BD12_REBAR_UPLOAD_PRESSURE_ONLY") != NULL;
    if (__atomic_load_n(&g_bd12_rebar_bytes, __ATOMIC_RELAXED) + size > rebar_upload_cap(device) &&
        (!pressure_only ||
         (beer_vulkan_memory_budget(&pressure_budget, &pressure_usage) && pressure_usage > pressure_budget / 10 * 6))) {
        static int noted;
        if (!noted++) fprintf(stderr, "[BD12] resizable-BAR upload cap reached: new upload heaps go to system memory\n");
        return device->upload_sysmem_type;
    }
    uint64_t budget = 0, usage = 0;
    if (beer_vulkan_memory_budget(&budget, &usage) && usage + size > budget / 10 * 8) {
        static int noted;
        if (!noted++) fprintf(stderr, "[BD12] VRAM at %llu of %llu MiB: new upload heaps go to system memory\n",
                              (unsigned long long)(usage >> 20), (unsigned long long)(budget >> 20));
        return device->upload_sysmem_type;
    }
    return rebar;
}
/* Memory priorities (pageable video memory, vulkan_context.c): what the driver keeps in video memory when the card is full. Blocks mix
 * small buffers, acceleration structures and small images, so they rank above large streamed textures. */
int beer_vulkan_pageable_memory(void);
#define BD12_PRIORITY_DEFAULT 0.5f
#define BD12_PRIORITY_BLOCK   0.75f
_Thread_local float t_heap_priority;     /* set by the image code around its own allocation; 0 = default */
static uint64_t g_vram_allocated;         /* bytes ever allocated for DEFAULT heaps in video memory (texture_leaves_vram) */
static BD12MemBlock *block_create(BD12Device *device, BD12HeapType type)
{
    const VkDeviceSize size = type == BD12_HEAP_DEFAULT ? BLOCK_DEFAULT : BLOCK_HOST;
    BD12MemBlock *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    const VkMemoryPriorityAllocateInfoEXT priority = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT, .priority = BD12_PRIORITY_BLOCK
    };
    VkMemoryAllocateFlagsInfo flags = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .pNext = beer_vulkan_pageable_memory() ? &priority : NULL,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT
    };
    VkMemoryAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &flags,
        .allocationSize = size,
        .memoryTypeIndex = (uint32_t)(type == BD12_HEAP_UPLOAD ? upload_memory_type(device, size)
                                                               : device->memory_type[type])
    };
    if (device->vk.AllocateMemory(device->device, &allocate, NULL, &b->memory) != VK_SUCCESS) goto fail;
    if (type == BD12_HEAP_DEFAULT) __atomic_add_fetch(&g_vram_allocated, size, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_bd12_block_bytes[type == BD12_HEAP_DEFAULT ? 1 : 2], size, __ATOMIC_RELAXED);
    if (type == BD12_HEAP_UPLOAD && allocate.memoryTypeIndex == (uint32_t)device->memory_type[BD12_HEAP_UPLOAD] &&
        device->memory_type[BD12_HEAP_UPLOAD] != device->upload_sysmem_type) {
        b->rebar = 1;
        __atomic_add_fetch(&g_bd12_rebar_bytes, size, __ATOMIC_RELAXED);
    }
    if (type != BD12_HEAP_DEFAULT &&
        device->vk.MapMemory(device->device, b->memory, 0, VK_WHOLE_SIZE, 0, &b->mapped) != VK_SUCCESS)
        goto fail_memory;
    if (type == BD12_HEAP_DEFAULT) {
        VkBufferCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = size,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE
        };
        BD12_SHARE(info);
        VkMemoryRequirements req;
        if (device->vk.CreateBuffer(device->device, &info, NULL, &b->fill_buffer) != VK_SUCCESS) goto fail_memory;
        device->vk.GetBufferMemoryRequirements(device->device, b->fill_buffer, &req);
        if (req.size > size || !(req.memoryTypeBits & (1u << device->memory_type[type])) ||
            device->vk.BindBufferMemory(device->device, b->fill_buffer, b->memory, 0) != VK_SUCCESS) {
            device->vk.DestroyBuffer(device->device, b->fill_buffer, NULL);
            goto fail_memory;
        }
    }
    b->size = size;
    b->fresh = 0;
    if (!range_insert(b, 0, (MemRange){ 0, size })) goto fail_buffer;
    return b;
fail_buffer:
    if (b->fill_buffer) device->vk.DestroyBuffer(device->device, b->fill_buffer, NULL);
fail_memory:
    device->vk.FreeMemory(device->device, b->memory, NULL);
fail:
    free(b);
    return NULL;
}

static void block_destroy(BD12Device *device, BD12MemBlock *b)
{
    if (b->fill_buffer) device->vk.DestroyBuffer(device->device, b->fill_buffer, NULL);
    if (b->mapped) device->vk.UnmapMemory(device->device, b->memory);
    device->vk.FreeMemory(device->device, b->memory, NULL);
    __atomic_sub_fetch(&g_bd12_block_bytes[b->mapped ? 2 : 1], b->size, __ATOMIC_RELAXED);
    if (b->rebar) __atomic_sub_fetch(&g_bd12_rebar_bytes, b->size, __ATOMIC_RELAXED);
    free(b->free);
    free(b);
}

static BD12Device *g_stats_device;   /* for bd12_mem_pool_report (VRAM diagnostics) */

static BD12MemPool *mem_pools(BD12Device *device)
{
    g_stats_device = device;
    BD12MemPool *pools = __atomic_load_n(&device->mem_pools, __ATOMIC_ACQUIRE);
    if (pools) return pools;
    pools = calloc(4, sizeof(*pools));
    if (!pools) return NULL;
    for (int i = 0; i < 4; ++i) pthread_mutex_init(&pools[i].lock, NULL);
    BD12MemPool *expected = NULL;
    if (!__atomic_compare_exchange_n(&device->mem_pools, &expected, pools, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        free(pools);
        return expected;
    }
    return pools;
}

/* Carves `size` bytes for `heap`; 0 when it must get dedicated memory. *reused: the range was handed out before. */
static int suballoc(BD12Heap *heap, int *reused)
{
    BD12Device *device = heap->device;
    BD12MemPool *pool = mem_pools(device);
    if (!pool) return 0;
    pool += heap->type;
    const VkDeviceSize align = heap->align ? heap->align : suballoc_alignment(heap->size);
    pthread_mutex_lock(&pool->lock);
    BD12MemBlock *block = NULL;
    VkDeviceSize offset = UINT64_MAX;
    for (size_t i = 0; i < pool->count && offset == UINT64_MAX; ++i)
        if (pool->blocks[i]->size - pool->blocks[i]->used >= heap->size &&
            (offset = block_take(pool->blocks[i], heap->size, align)) != UINT64_MAX)
            block = pool->blocks[i];
    if (!block) {
        if (pool->count == pool->capacity) {
            const size_t capacity = pool->capacity ? pool->capacity * 2 : 8;
            BD12MemBlock **grown = realloc(pool->blocks, capacity * sizeof(*grown));
            if (!grown) { pthread_mutex_unlock(&pool->lock); return 0; }
            pool->blocks = grown;
            pool->capacity = capacity;
        }
        block = block_create(device, heap->type);
        if (!block || (offset = block_take(block, heap->size, align)) == UINT64_MAX) {
            if (block) block_destroy(device, block);
            pthread_mutex_unlock(&pool->lock);
            return 0;
        }
        pool->blocks[pool->count++] = block;
    }
    *reused = offset < block->fresh;
    if (offset + heap->size > block->fresh) block->fresh = offset + heap->size;
    pthread_mutex_unlock(&pool->lock);
    heap->block = block;
    heap->base = offset;
    heap->memory = block->memory;
    heap->mapped = block->mapped ? (char *)block->mapped + offset : NULL;
    return 1;
}

static void suballoc_give(BD12Device *device, BD12HeapType type, BD12MemBlock *block, VkDeviceSize base,
                          VkDeviceSize size)
{
    BD12MemPool *pool = device->mem_pools + type;
    BD12MemBlock *empty = NULL;
    pthread_mutex_lock(&pool->lock);
    block_give(block, base, size);
    if (!block->used) {
        /* Keep one empty block per type for the next burst; release any other. */
        size_t empties = 0;
        for (size_t i = 0; i < pool->count; ++i) empties += !pool->blocks[i]->used;
        if (empties > 1) {
            for (size_t i = 0; i < pool->count; ++i)
                if (pool->blocks[i] == block) { pool->blocks[i] = pool->blocks[--pool->count]; break; }
            empty = block;
        }
    }
    pthread_mutex_unlock(&pool->lock);
    if (empty) {
        /* Zero fills recorded into its buffer must have run before the buffer goes. */
        bd12_zero_flush(device);
        uint64_t value = __atomic_load_n(&device->zero_submitted, __ATOMIC_ACQUIRE);
        if (value && device->zero_sem) {
            VkSemaphoreWaitInfo wait = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                         .pSemaphores = &device->zero_sem, .pValues = &value };
            device->vk.WaitSemaphores(device->device, &wait, UINT64_C(10000000000));
        }
        block_destroy(device, empty);
    }
}

/* Mapped (upload/readback) ranges are cleared when released, on a background thread, instead of when handed out
 * again: D3D12 heaps start zeroed, and the memset over PCIe into resizable-BAR or write-combined memory cost ~14 us
 * per reused range on the creating thread (Onimusha streaming: ~1300 per 2 s). The heap's release is already
 * GPU-deferred (com_defer), so nothing reads the range any more. A range is back in its block only once it is zero,
 * so suballoc never clears mapped memory. BEER_BD12_SCRUB=0 clears inline at allocation again. */
typedef struct ScrubItem { struct ScrubItem *next; BD12Device *device; BD12MemBlock *block; void *mapped;
                           VkDeviceSize base, size; BD12HeapType type; } ScrubItem;
static pthread_mutex_t g_scrub_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_scrub_work = PTHREAD_COND_INITIALIZER, g_scrub_idle = PTHREAD_COND_INITIALIZER;
static ScrubItem *g_scrub_head, *g_scrub_tail;
static unsigned g_scrub_pending;
static int g_scrub_started, g_scrub_failed;

static int scrub_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("BEER_BD12_SCRUB"); on = !(e && *e == '0'); }
    return on && !__atomic_load_n(&g_scrub_failed, __ATOMIC_RELAXED);
}

static void *scrub_main(void *unused)
{
    (void)unused;
    pthread_setname_np(pthread_self(), "beer-scrub");
    for (;;) {
        pthread_mutex_lock(&g_scrub_mtx);
        while (!g_scrub_head) pthread_cond_wait(&g_scrub_work, &g_scrub_mtx);
        ScrubItem *item = g_scrub_head;
        g_scrub_head = item->next;
        if (!g_scrub_head) g_scrub_tail = NULL;
        pthread_mutex_unlock(&g_scrub_mtx);
        memset(item->mapped, 0, item->size);
        suballoc_give(item->device, item->type, item->block, item->base, item->size);
        free(item);
        pthread_mutex_lock(&g_scrub_mtx);
        if (--g_scrub_pending == 0) pthread_cond_broadcast(&g_scrub_idle);
        pthread_mutex_unlock(&g_scrub_mtx);
    }
    return NULL;
}

/* Waits until every queued range is cleared and back in its block (device teardown, or a pool out of space). */
void bd12_scrub_drain(void)
{
    pthread_mutex_lock(&g_scrub_mtx);
    while (g_scrub_pending) pthread_cond_wait(&g_scrub_idle, &g_scrub_mtx);
    pthread_mutex_unlock(&g_scrub_mtx);
}

static int scrub_enqueue(BD12Heap *heap)
{
    ScrubItem *item = malloc(sizeof(*item));
    if (!item) return 0;
    *item = (ScrubItem){ NULL, heap->device, heap->block, heap->mapped, heap->base, heap->size, heap->type };
    pthread_mutex_lock(&g_scrub_mtx);
    if (!g_scrub_started) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, scrub_main, NULL) != 0) {
            __atomic_store_n(&g_scrub_failed, 1, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_scrub_mtx);
            free(item);
            return 0;
        }
        pthread_detach(thread);
        g_scrub_started = 1;
    }
    if (g_scrub_tail) g_scrub_tail->next = item; else g_scrub_head = item;
    g_scrub_tail = item;
    ++g_scrub_pending;
    pthread_cond_signal(&g_scrub_work);
    pthread_mutex_unlock(&g_scrub_mtx);
    return 1;
}

static void suballoc_release(BD12Heap *heap)
{
    if (heap->mapped && scrub_enabled() && scrub_enqueue(heap)) return;
    if (heap->mapped && scrub_enabled()) memset(heap->mapped, 0, heap->size);   /* could not queue: clear here */
    suballoc_give(heap->device, heap->type, heap->block, heap->base, heap->size);
}

/* D3D12 heaps are zero-initialised; Vulkan memory is not. Shaders that read
 * counters or loop bounds from never-written buffers would otherwise run on
 * recycled garbage (GPU hang). The fill is queued ahead of every later submit
 * and its resources are released with the heap (already GPU-deferred). */
static void record_zero_fill(BD12Heap *heap, VkBuffer buffer, VkDeviceSize offset);

static void heap_zero_fill(BD12Heap *heap)
{
    BD12Device *device = heap->device;
    if (heap->block) {   /* sub-allocated: fill the range through the block's buffer */
        record_zero_fill(heap, heap->block->fill_buffer, heap->base);
        return;
    }
    VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = heap->size,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    BD12_SHARE(info);
    if (device->vk.CreateBuffer(device->device, &info, NULL,
                                &heap->zero_buffer) != VK_SUCCESS) {
        heap->zero_buffer = VK_NULL_HANDLE;
        return;
    }
    VkMemoryRequirements requirements;
    device->vk.GetBufferMemoryRequirements(device->device, heap->zero_buffer,
                                           &requirements);
    if (requirements.size > heap->size ||
        !(requirements.memoryTypeBits & (1u << device->memory_type[heap->type])) ||
        device->vk.BindBufferMemory(device->device, heap->zero_buffer,
                                    heap->memory, 0) != VK_SUCCESS)
        return;
    record_zero_fill(heap, heap->zero_buffer, 0);
}

/* Records a zero fill of `heap` (at `offset` in `buffer`) into the shared batch; bd12_zero_flush submits it before
 * the next queue submit. */
static void record_zero_fill(BD12Heap *heap, VkBuffer buffer, VkDeviceSize offset)
{
    BD12Device *device = heap->device;
    uint64_t zt0 = bd12_prof_now();
    pthread_mutex_lock(&device->zero_lock);
    BD12_CPROF_ADD(BD12_C_ZERO_LOCK, zt0);
    if (!device->zero_pool) {
        VkCommandPoolCreateInfo pool = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = device->queue_family
        };
        VkSemaphoreTypeCreateInfo type = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE
        };
        VkSemaphoreCreateInfo sem = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type };
        if (device->vk.CreateCommandPool(device->device, &pool, NULL, &device->zero_pool) != VK_SUCCESS ||
            device->vk.CreateSemaphore(device->device, &sem, NULL, &device->zero_sem) != VK_SUCCESS) {
            device->zero_pool = VK_NULL_HANDLE;
            pthread_mutex_unlock(&device->zero_lock);
            return;
        }
    }
    if (!device->zero_cb) {
        zt0 = bd12_prof_now();
        if (device->zero_inflight_count == 16) {          /* wait for the oldest batch to retire */
            VkSemaphoreWaitInfo wait = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                         .pSemaphores = &device->zero_sem, .pValues = &device->zero_inflight_value[0] };
            device->vk.WaitSemaphores(device->device, &wait, UINT64_C(10000000000));
        }
        uint64_t done = 0;
        device->vk.GetSemaphoreCounterValue(device->device, device->zero_sem, &done);
        uint32_t keep = 0;
        for (uint32_t i = 0; i < device->zero_inflight_count; ++i) {
            if (device->zero_inflight_value[i] <= done) {
                device->vk.FreeCommandBuffers(device->device, device->zero_pool, 1, &device->zero_inflight[i]);
            } else {
                device->zero_inflight[keep] = device->zero_inflight[i];
                device->zero_inflight_value[keep++] = device->zero_inflight_value[i];
            }
        }
        device->zero_inflight_count = keep;
        VkCommandBufferAllocateInfo allocate = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = device->zero_pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1
        };
        VkCommandBufferBeginInfo begin = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
        };
        if (device->vk.AllocateCommandBuffers(device->device, &allocate, &device->zero_cb) != VK_SUCCESS) {
            device->zero_cb = VK_NULL_HANDLE;
            pthread_mutex_unlock(&device->zero_lock);
            return;
        }
        device->vk.BeginCommandBuffer(device->zero_cb, &begin);
        device->zero_recorded = device->zero_submitted + 1;
        BD12_CPROF_ADD(BD12_C_ZERO_BEGIN, zt0);
    }
    zt0 = bd12_prof_now();
    device->vk.CmdFillBuffer(device->zero_cb, buffer, offset, heap->size & ~(VkDeviceSize)3, 0);
    BD12_CPROF_ADD(BD12_C_ZERO_CMD, zt0);
    heap->zero_value = device->zero_recorded;
    pthread_mutex_unlock(&device->zero_lock);
}

/* Submits the pending zero-fill batch. Must run before any other submission that could touch the filled memory. */
void bd12_zero_flush(BD12Device *device)
{
    if (!__atomic_load_n(&device->zero_cb, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&device->zero_lock);
    VkCommandBuffer cb = device->zero_cb;
    if (cb) {
        VkMemoryBarrier2 barrier = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT
        };
        VkDependencyInfo dependency = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &barrier };
        device->vk.CmdPipelineBarrier2(cb, &dependency);
        device->vk.EndCommandBuffer(cb);
        VkCommandBufferSubmitInfo cb_info = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb };
        VkSemaphoreSubmitInfo signal = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = device->zero_sem,
                                         .value = device->zero_recorded, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT };
        VkSubmitInfo2 submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &cb_info,
                                 .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signal };
        beer_vulkan_queue_lock();
        beer_vulkan_queue_trace_enter(device->queue, "bd12 zero fill");
    VkResult result = device->vk.QueueSubmit2(device->queue, 1, &submit, VK_NULL_HANDLE);
    beer_vulkan_queue_trace_leave(device->queue);
        beer_vulkan_queue_unlock();
        beer_vulkan_record_result(result, "BD12 heap zero fill");
        device->zero_submitted = device->zero_recorded;
        device->zero_inflight[device->zero_inflight_count] = cb;
        device->zero_inflight_value[device->zero_inflight_count++] = device->zero_recorded;
        __atomic_store_n(&device->zero_cb, VK_NULL_HANDLE, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&device->zero_lock);
}

uint64_t g_bd12_cprof_ns[BD12_C_COUNT], g_bd12_cprof_calls[BD12_C_COUNT];
static uint64_t g_bd12_va_entries;
void bd12_cprof_print(int reset)
{
    static const char *const names[BD12_C_COUNT] = { "vk-alloc", "suballoc", "zero", "map", "img-create",
                                                     "img-check", "img-bind", "buf-create", "buf-bind", "va-insert",
                                                     "va-remove", "alloc-info", "zero-lock", "zero-begin", "zero-cmd" };
    /* reset=1: the 2 s PROF window (clears). reset=0: the change since the previous reset=0 call (hitch lines). */
    static uint64_t seen_ns[BD12_C_COUNT], seen_calls[BD12_C_COUNT];
    if (reset >= 0) fprintf(stderr, " create[");
    for (int i = 0; i < BD12_C_COUNT; ++i) {
        uint64_t n, c;
        if (reset < 0) {
            seen_ns[i] = g_bd12_cprof_ns[i];
            seen_calls[i] = g_bd12_cprof_calls[i];
            continue;
        } else if (reset) {
            n = __atomic_exchange_n(&g_bd12_cprof_ns[i], 0, __ATOMIC_RELAXED);
            c = __atomic_exchange_n(&g_bd12_cprof_calls[i], 0, __ATOMIC_RELAXED);
            seen_ns[i] = seen_calls[i] = 0;
        } else {
            const uint64_t cn = g_bd12_cprof_ns[i], cc = g_bd12_cprof_calls[i];
            n = cn >= seen_ns[i] ? cn - seen_ns[i] : cn;
            c = cc >= seen_calls[i] ? cc - seen_calls[i] : cc;
            seen_ns[i] = cn;
            seen_calls[i] = cc;
        }
        if (c) fprintf(stderr, " %s=%.2fms/%llu", names[i], n / 1e6, (unsigned long long)c);
    }
    if (reset < 0) return;
    fprintf(stderr, " va-entries=%llu ]", (unsigned long long)__atomic_load_n(&g_bd12_va_entries, __ATOMIC_RELAXED));
}
uint64_t g_bd12_heap_live[4], g_bd12_heap_bytes[4];
/* Driver memory behind the heaps (VRAM accounting): sub-allocation blocks per heap type, dedicated heap memory. */
uint64_t g_bd12_block_bytes[4], g_bd12_dedicated_bytes[4];


int bd12_as_quarantine_purge_all(void);   /* releases heaps held for stale BLAS references; 1 if any */
static BD12Heap *heap_create_impl(BD12Device *device, BD12HeapType type,
                                  VkDeviceSize size, int zero, VkDeviceSize align);

BD12Heap *bd12_heap_create_for_image(BD12Device *device, VkDeviceSize size, VkDeviceSize alignment, int zero)
{
    /* Buffers (placed in other heaps of the same block) and optimal images must not share a granularity page: align
     * both ends of the image's range to bufferImageGranularity (1 KiB on NVIDIA) as well. */
    if (alignment < 256) alignment = 256;
    if (device->buffer_image_granularity > alignment &&
        !(device->buffer_image_granularity & (device->buffer_image_granularity - 1)))
        alignment = device->buffer_image_granularity;
    size = (size + alignment - 1) & ~(alignment - 1);
    BD12_PROF_BEGIN();
    BD12Heap *heap = heap_create_impl(device, BD12_HEAP_DEFAULT, size, zero, alignment);
    BD12_PROF_END(BD12_PROF_HEAP_CREATE);
    return heap;
}

BD12Heap *bd12_heap_create(BD12Device *device, BD12HeapType type,
                           VkDeviceSize size)
{
    BD12_PROF_BEGIN();
    BD12Heap *heap = heap_create_impl(device, type, size, 1, 0);
    BD12_PROF_END(BD12_PROF_HEAP_CREATE);
    return heap;
}

/* Image memory is never read before the application writes it, and a buffer
 * fill of optimally tiled image memory has no defined texel meaning, so a
 * committed image skips the per-allocation zero-fill submission. */
BD12Heap *bd12_heap_create_unzeroed(BD12Device *device, BD12HeapType type,
                                    VkDeviceSize size)
{
    BD12_PROF_BEGIN();
    BD12Heap *heap = heap_create_impl(device, type, size, 0, 0);
    BD12_PROF_END(BD12_PROF_HEAP_CREATE);
    return heap;
}

/* System memory the GPU can use (not device-local, not host-visible preferred): where a DEFAULT heap goes when VRAM
 * is full. Windows demotes such allocations to system memory instead of failing, and vkd3d-proton falls back the
 * same way; NVIDIA's Linux driver otherwise returns VK_ERROR_OUT_OF_DEVICE_MEMORY and the game treats the
 * E_OUTOFMEMORY as fatal (Onimusha: "Fatal D3D error (6, E_OUTOFMEMORY)" with VRAM filled to the budget). */
static int32_t sysmem_fallback_type(BD12Device *device)
{
    int32_t best = -1;
    for (uint32_t i = 0; i < device->memory.memoryTypeCount; ++i) {
        const VkMemoryPropertyFlags f = device->memory.memoryTypes[i].propertyFlags;
        if (!(device->buffer_memory_bits & (1u << i)) || (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
        if (!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) return (int32_t)i;     /* plain system memory first */
        if (best < 0) best = (int32_t)i;
    }
    return best;
}

/* Only for drivers without pageable video memory (see below), or when BEER_BD12_VRAM_RESERVE_MB asks for it:
 * once little video memory is left, ordinary textures go straight to system memory, so that images the GPU writes
 * every frame still fit in video memory. First come, first served put those in system memory as well: Pragmata with
 * 8 GB had 82 MiB of them there and wrote 3-5 GB/s over PCIe (45 fps; 52-59 with the reserve). The reserve is 1/16 of
 * the card, 512 MiB at most; BEER_BD12_VRAM_RESERVE_MB sets it, 0 = off. Without memory outside video memory
 * (phones, integrated GPUs) it does nothing. Only image allocations are affected (t_heap_priority: which kind). */
static int texture_leaves_vram(BD12Device *device, BD12HeapType type, VkDeviceSize size)
{
    static int64_t reserve = -1;
    if (reserve < 0) {
        const char *v = getenv("BEER_BD12_VRAM_RESERVE_MB");
        if (v && *v) reserve = (int64_t)(strtoull(v, NULL, 10) << 20);
        else if (beer_vulkan_pageable_memory()) {
            /* The driver moves the least important memory out, and back in when there is room; what Beer puts in system
             * memory stays there. At 8 GB: RE9 61-91 fps with the driver's choice, 49-61 with a reserve; Pragmata
             * 49-67 against 23-41 (2026-12-30). */
            reserve = 0;
        } else {
            const uint32_t t = (uint32_t)device->memory_type[BD12_HEAP_DEFAULT];
            const uint64_t part = device->memory.memoryHeaps[device->memory.memoryTypes[t].heapIndex].size / 16;
            reserve = (int64_t)(part < (512ull << 20) ? part : 512ull << 20);
        }
    }
    if (!reserve || type != BD12_HEAP_DEFAULT || !(t_heap_priority > 0.0f && t_heap_priority < 1.0f)) return 0;
    uint64_t budget = 0, usage = 0;
    if (!beer_vulkan_memory_budget(&budget, &usage)) return 0;
    /* The driver's figure is up to 100 ms old, and a level load allocates hundreds of MiB in that time: add what Beer
     * allocated since it changed. */
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t seen_usage, seen_budget, at_sample;
    pthread_mutex_lock(&lock);
    const uint64_t now = __atomic_load_n(&g_vram_allocated, __ATOMIC_RELAXED);
    if (usage != seen_usage || budget != seen_budget) { seen_usage = usage; seen_budget = budget; at_sample = now; }
    usage += now - at_sample;
    pthread_mutex_unlock(&lock);
    return usage + size + (uint64_t)reserve > budget && sysmem_fallback_type(device) >= 0;
}

static BD12Heap *heap_create_impl(BD12Device *device, BD12HeapType type,
                                  VkDeviceSize size, int zero, VkDeviceSize align)
{
    if (!device || !size || type < BD12_HEAP_DEFAULT || type > BD12_HEAP_READBACK)
        return NULL;
    BD12Heap *heap = calloc(1, sizeof(*heap));
    if (!heap) return NULL;
    heap->device = device;
    heap->size = size;
    heap->type = type;
    heap->align = align;
    int reused = 0;
    uint64_t ct0 = bd12_prof_now();
    const int leaves_vram = texture_leaves_vram(device, type, size);
    if (!leaves_vram && size <= SUBALLOC_MAX && suballoc_enabled() && suballoc(heap, &reused)) {
        BD12_CPROF_ADD(BD12_C_SUBALLOC, ct0);
        ct0 = bd12_prof_now();
        /* D3D12 heaps start zeroed. A range handed out before is cleared again: on the GPU for DEFAULT heaps (as
         * every DEFAULT heap is), on the CPU for mapped ones (fresh driver memory is already zero). */
        if (type == BD12_HEAP_DEFAULT) { if (zero) heap_zero_fill(heap); }
        else if (reused && !scrub_enabled()) memset(heap->mapped, 0, size);   /* else cleared on release */
        BD12_CPROF_ADD(BD12_C_ZERO, ct0);
        __atomic_add_fetch(&g_bd12_heap_live[type], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_bd12_heap_bytes[type], size, __ATOMIC_RELAXED);
        return heap;
    }
    const VkMemoryPriorityAllocateInfoEXT priority = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT, .priority = t_heap_priority > 0.0f ? t_heap_priority : BD12_PRIORITY_DEFAULT
    };
    VkMemoryAllocateFlagsInfo flags = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .pNext = beer_vulkan_pageable_memory() ? &priority : NULL,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT
    };
    VkMemoryAllocateInfo allocate = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &flags,
        .allocationSize = size,
        .memoryTypeIndex = (uint32_t)(type == BD12_HEAP_UPLOAD ? upload_memory_type(device, size)
                                                               : device->memory_type[type])
    };
    ct0 = bd12_prof_now();
    VkResult result = leaves_vram ? VK_ERROR_OUT_OF_DEVICE_MEMORY :
                      device->vk.AllocateMemory(device->device, &allocate, NULL, &heap->memory);
    BD12_CPROF_ADD(BD12_C_DEDICATED, ct0);
    if (!leaves_vram && result == VK_ERROR_OUT_OF_DEVICE_MEMORY && bd12_as_quarantine_purge_all()) {   /* held AS heaps first */
        bd12_heap_reaper_drain();
        result = device->vk.AllocateMemory(device->device, &allocate, NULL, &heap->memory);
    }
    if (!leaves_vram && result == VK_ERROR_OUT_OF_DEVICE_MEMORY && bd12_heap_reaper_pending()) {
        bd12_heap_reaper_drain();      /* memory the game already released may still be queued to be freed */
        result = device->vk.AllocateMemory(device->device, &allocate, NULL, &heap->memory);
    }
    if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY && type == BD12_HEAP_UPLOAD && device->upload_sysmem_type >= 0 &&
        allocate.memoryTypeIndex != (uint32_t)device->upload_sysmem_type) {
        /* resizable-BAR video memory is full: upload heaps work from system memory too */
        allocate.memoryTypeIndex = (uint32_t)device->upload_sysmem_type;
        result = device->vk.AllocateMemory(device->device, &allocate, NULL, &heap->memory);
        static int noted;
        if (!noted++) fprintf(stderr, "[BD12] VRAM full: upload heap of %llu KiB placed in system memory\n",
                              (unsigned long long)(size >> 10));
    }
    if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY && type == BD12_HEAP_DEFAULT) {
        const int32_t fallback = sysmem_fallback_type(device);
        if (fallback >= 0) {
            allocate.memoryTypeIndex = (uint32_t)fallback;
            result = device->vk.AllocateMemory(device->device, &allocate, NULL, &heap->memory);
            static uint64_t demoted, demoted_bytes;
            if (result == VK_SUCCESS) {
                const uint64_t n = __atomic_add_fetch(&demoted, 1, __ATOMIC_RELAXED);
                const uint64_t bytes = __atomic_add_fetch(&demoted_bytes, size, __ATOMIC_RELAXED);
                {   /* BEER_BD12_DEMOTE_LOG=1: what went to system memory. kind = priority the image code asked for */
                    static int log = -1;
                    if (log < 0) log = getenv("BEER_BD12_DEMOTE_LOG") != NULL;
                    if (log) fprintf(stderr, "[DEMOTE] %s %llu KiB\n", t_heap_priority >= 1.0f ? "gpu-written-image" :
                                     t_heap_priority > 0.0f ? "texture" : "heap-or-buffer", (unsigned long long)(size >> 10));
                }
                if (n == 1 || !(n % 100))
                    fprintf(stderr, "[BD12] VRAM full: heap of %llu KiB placed in system memory (type %d; %llu heaps, "
                            "%llu MiB so far)\n", (unsigned long long)(size >> 10), fallback,
                            (unsigned long long)n, (unsigned long long)(bytes >> 20));
            }
        }
    }
    beer_vulkan_record_result(result, "BD12 heap allocation");
    if (result != VK_SUCCESS) {
        free(heap);
        return NULL;
    }
    ct0 = bd12_prof_now();
    if (type != BD12_HEAP_DEFAULT &&
        device->vk.MapMemory(device->device, heap->memory, 0, VK_WHOLE_SIZE, 0,
                             &heap->mapped) != VK_SUCCESS) {
        device->vk.FreeMemory(device->device, heap->memory, NULL);
        free(heap);
        return NULL;
    }
    if (type != BD12_HEAP_DEFAULT) BD12_CPROF_ADD(BD12_C_MAP, ct0);
    if (type == BD12_HEAP_DEFAULT && zero) { ct0 = bd12_prof_now(); heap_zero_fill(heap); BD12_CPROF_ADD(BD12_C_ZERO, ct0); }
    if (type == BD12_HEAP_DEFAULT && allocate.memoryTypeIndex == (uint32_t)device->memory_type[BD12_HEAP_DEFAULT])
        __atomic_add_fetch(&g_vram_allocated, size, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_bd12_dedicated_bytes[type], size, __ATOMIC_RELAXED);
    if (type == BD12_HEAP_UPLOAD && allocate.memoryTypeIndex == (uint32_t)device->memory_type[BD12_HEAP_UPLOAD] &&
        device->memory_type[BD12_HEAP_UPLOAD] != device->upload_sysmem_type) {
        heap->rebar = 1;
        __atomic_add_fetch(&g_bd12_rebar_bytes, size, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&g_bd12_heap_live[type], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_bd12_heap_bytes[type], size, __ATOMIC_RELAXED);
    return heap;
}

void beer_vulkan_set_memory_priority(VkDeviceMemory memory, float priority);
void bd12_heap_residency(BD12Heap *heap, int evict, uint32_t priority)
{
    if (!heap || heap->block || heap->type != BD12_HEAP_DEFAULT || !heap->memory) return;
    if (evict < 0) {        /* D3D12: MINIMUM 0x28000000, NORMAL 0x78000000, MAXIMUM 0xC8000000 */
        const float p = ((float)priority - (float)0x28000000u) / (float)0xA0000000u;
        heap->game_priority = p < 0.05f ? 0.05f : p > 1.0f ? 1.0f : p;
    } else if (evict) __atomic_store_n(&heap->evicted, 1, __ATOMIC_RELAXED);
    else __atomic_store_n(&heap->evicted, 0, __ATOMIC_RELAXED);
    beer_vulkan_set_memory_priority(heap->memory, heap->evicted ? 0.0f : heap->high_priority ? 1.0f :
                                    heap->game_priority > 0.0f ? heap->game_priority : BD12_PRIORITY_DEFAULT);
}

static void heap_destroy_impl(BD12Heap *heap);
static void heap_free_zombies(BD12Heap *heap);
static void heap_absorb_zombies(BD12Heap *heap, BD12Buffer *buffer);

/* Dedicated heaps are released by a background thread. vkFreeMemory costs about a millisecond, a turn in Onimusha
 * frees dozens of streaming heaps in one frame, and the free used to run inline on the thread submitting the frame
 * (com_reap): 61 frees = a 54 ms hitch. The game-visible accounting (heap_live/heap_bytes, which the DXGI budget
 * reports) is released immediately, so the game sees the memory as free exactly when it released the heap. An
 * allocation that hits out-of-memory while frees are still queued waits for them and retries
 * (bd12_heap_reaper_drain) before it demotes to system memory. BEER_BD12_SYNC_HEAP_FREE=1 frees inline again. */
static pthread_mutex_t g_reap_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_reap_work = PTHREAD_COND_INITIALIZER, g_reap_idle = PTHREAD_COND_INITIALIZER;
static BD12Heap *g_reap_head, *g_reap_tail;
static unsigned g_reap_pending;       /* queued or being freed */
static int g_reap_thread_started, g_reap_failed;

static void *heap_reaper_main(void *unused)
{
    (void)unused;
    pthread_setname_np(pthread_self(), "beer-heapfree");
    for (;;) {
        pthread_mutex_lock(&g_reap_mtx);
        while (!g_reap_head) pthread_cond_wait(&g_reap_work, &g_reap_mtx);
        BD12Heap *heap = g_reap_head;
        g_reap_head = (BD12Heap *)heap->reap_next;
        if (!g_reap_head) g_reap_tail = NULL;
        pthread_mutex_unlock(&g_reap_mtx);
        heap_destroy_impl(heap);
        pthread_mutex_lock(&g_reap_mtx);
        if (--g_reap_pending == 0) pthread_cond_broadcast(&g_reap_idle);
        pthread_mutex_unlock(&g_reap_mtx);
    }
    return NULL;
}

unsigned bd12_heap_reaper_pending(void)
{
    return __atomic_load_n(&g_reap_pending, __ATOMIC_ACQUIRE);
}

void bd12_heap_reaper_drain(void)
{
    pthread_mutex_lock(&g_reap_mtx);
    while (g_reap_pending) pthread_cond_wait(&g_reap_idle, &g_reap_mtx);
    pthread_mutex_unlock(&g_reap_mtx);
}

static int heap_reaper_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) { const char *e = getenv("BEER_BD12_SYNC_HEAP_FREE"); enabled = !(e && *e && *e != '0'); }
    return enabled;
}

static int heap_reaper_enqueue(BD12Heap *heap)
{
    pthread_mutex_lock(&g_reap_mtx);
    if (g_reap_failed) { pthread_mutex_unlock(&g_reap_mtx); return 0; }
    if (!g_reap_thread_started) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, heap_reaper_main, NULL) != 0) {
            g_reap_failed = 1;
            pthread_mutex_unlock(&g_reap_mtx);
            return 0;
        }
        pthread_detach(thread);
        g_reap_thread_started = 1;
    }
    heap->reap_next = NULL;
    if (g_reap_tail) g_reap_tail->reap_next = (struct BD12HeapTag *)heap; else g_reap_head = heap;
    g_reap_tail = heap;
    __atomic_add_fetch(&g_reap_pending, 1, __ATOMIC_RELEASE);
    pthread_cond_signal(&g_reap_work);
    pthread_mutex_unlock(&g_reap_mtx);
    return 1;
}

/* Heaps that held acceleration structures are released only after BEER_BD12_AS_QUARANTINE seconds (default 15; 0 =
 * at once). Onimusha keeps referencing BLASes it already freed in its GPU-written TLAS instance lists for 6+ s. On
 * Windows the memory is not reused that quickly, so the stale reference still reads a valid BLAS; here the range was
 * reused at once (sub-allocator) and the TLAS build walked garbage until the GPU hung (compute lane, Xid 109;
 * BEER_BD12_TLAS_CHECK). Held heaps keep their contents untouched; an allocation that runs out of memory releases
 * them first. */
static pthread_mutex_t g_asq_mtx = PTHREAD_MUTEX_INITIALIZER;
static BD12Heap *g_asq_head, *g_asq_tail;
static uint64_t g_asq_bytes, g_asq_count;
static void heap_destroy_now(BD12Heap *heap);

static uint64_t asq_period_ns(void)
{
    static int64_t ns = -1;
    if (ns < 0) {
        const char *e = getenv("BEER_BD12_AS_QUARANTINE");
        const double s = e && *e ? atof(e) : 0.0;     /* superseded by keeping released AS buffers (BEER_BD12_AS_KEEP) */
        ns = s > 0 ? (int64_t)(s * 1e9) : 0;
    }
    return (uint64_t)ns;
}
static uint64_t asq_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
/* Releases held heaps older than the period (all of them with force). */
static void asq_purge(int force)
{
    if (!__atomic_load_n(&g_asq_head, __ATOMIC_RELAXED)) return;
    const uint64_t now = asq_now(), period = asq_period_ns();
    for (;;) {
        pthread_mutex_lock(&g_asq_mtx);
        BD12Heap *heap = g_asq_head;
        if (!heap || (!force && now - heap->quarantine_ns < period)) { pthread_mutex_unlock(&g_asq_mtx); return; }
        g_asq_head = (BD12Heap *)heap->reap_next;
        if (!g_asq_head) g_asq_tail = NULL;
        g_asq_bytes -= heap->size;
        --g_asq_count;
        pthread_mutex_unlock(&g_asq_mtx);
        heap->reap_next = NULL;
        heap_destroy_now(heap);
    }
}
int bd12_as_quarantine_purge_all(void)
{
    if (!__atomic_load_n(&g_asq_head, __ATOMIC_RELAXED)) return 0;
    asq_purge(1);
    return 1;
}

void bd12_heap_destroy(BD12Heap *heap)
{
    if (heap && heap->had_accel && asq_period_ns()) {
        heap->quarantine_ns = asq_now();
        heap->reap_next = NULL;
        pthread_mutex_lock(&g_asq_mtx);
        if (g_asq_tail) g_asq_tail->reap_next = (struct BD12HeapTag *)heap; else g_asq_head = heap;
        g_asq_tail = heap;
        g_asq_bytes += heap->size;
        const uint64_t n = ++g_asq_count, bytes = g_asq_bytes;
        pthread_mutex_unlock(&g_asq_mtx);
        static uint64_t held;
        if (!(held++ % 200))
            fprintf(stderr, "[BD12] AS quarantine: holding %llu heaps, %llu MiB (heaps with acceleration structures are "
                    "released %.0f s after the game frees them)\n", (unsigned long long)n,
                    (unsigned long long)(bytes >> 20), asq_period_ns() / 1e9);
        asq_purge(0);
        return;
    }
    asq_purge(0);
    heap_destroy_now(heap);
}

static void heap_destroy_now(BD12Heap *heap)
{
    BD12_PROF_BEGIN();
    if (heap && !heap->block && heap_reaper_enabled()) {
        __atomic_sub_fetch(&g_bd12_heap_live[heap->type], 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&g_bd12_heap_bytes[heap->type], heap->size, __ATOMIC_RELAXED);
        heap->accounted = 1;
        if (heap_reaper_enqueue(heap)) { BD12_PROF_END(BD12_PROF_HEAP_DESTROY); return; }
        heap->accounted = 0;                       /* no thread: free inline, counting as usual */
        __atomic_add_fetch(&g_bd12_heap_live[heap->type], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_bd12_heap_bytes[heap->type], heap->size, __ATOMIC_RELAXED);
    }
    heap_destroy_impl(heap);
    BD12_PROF_END(BD12_PROF_HEAP_DESTROY);
}

static void heap_destroy_impl(BD12Heap *heap)
{
    if (!heap) return;
    heap_free_zombies(heap);
    if (heap->block) {   /* the range returns to its block; a later fill of it is ordered after this one's */
        suballoc_release(heap);
        __atomic_sub_fetch(&g_bd12_heap_live[heap->type], 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&g_bd12_heap_bytes[heap->type], heap->size, __ATOMIC_RELAXED);
        free(heap);
        return;
    }
    /* The zero fill runs on its own timeline; it must finish before the buffer and the heap memory are released. */
    if (heap->zero_value) {
        BD12Device *device = heap->device;
        bd12_zero_flush(device);
        VkSemaphoreWaitInfo wait = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                     .pSemaphores = &device->zero_sem, .pValues = &heap->zero_value };
        device->vk.WaitSemaphores(device->device, &wait, UINT64_C(10000000000));
    }
    if (heap->mapped)
        heap->device->vk.UnmapMemory(heap->device->device, heap->memory);
    if (heap->zero_buffer)
        heap->device->vk.DestroyBuffer(heap->device->device,
                                       heap->zero_buffer, NULL);
    heap->device->vk.FreeMemory(heap->device->device, heap->memory, NULL);
    __atomic_sub_fetch(&g_bd12_dedicated_bytes[heap->type], heap->size, __ATOMIC_RELAXED);
    if (heap->rebar) __atomic_sub_fetch(&g_bd12_rebar_bytes, heap->size, __ATOMIC_RELAXED);
    if (!heap->accounted) {
        __atomic_sub_fetch(&g_bd12_heap_live[heap->type], 1, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&g_bd12_heap_bytes[heap->type], heap->size, __ATOMIC_RELAXED);
    }
    free(heap);
}

/* GPU virtual address table ---------------------------------------------- */

/* Entries per chunk: BEER_BD12_VA_CHUNK=<n> (A/B; a value above the entry count behaves like the old flat array). */
typedef struct BD12VaChunk { uint32_t count; BD12VaEntry e[]; } BD12VaChunk;
static uint32_t va_chunk_cap(void)
{
    static uint32_t cap;
    if (!cap) {
        const char *e = getenv("BEER_BD12_VA_CHUNK");
        long v = e ? strtol(e, NULL, 0) : 0;
        cap = v >= 8 && v <= (1 << 22) ? (uint32_t)v : 256u;
        if (e) fprintf(stderr, "[BD12] address table chunks of %u entries\n", cap);
    }
    return cap;
}
static BD12VaChunk *va_chunk_new(void)
{
    return calloc(1, sizeof(BD12VaChunk) + (size_t)va_chunk_cap() * sizeof(BD12VaEntry));
}

/* The global lower bound of va (the first entry with entry.va >= va) as chunk c, index i. Past the end: the last
 * chunk with i == its count (c == 0 when the table is empty). */
static void va_lower_bound(const BD12Device *device, uint64_t va, size_t *c_out, uint32_t *i_out)
{
    size_t lo = 0, hi = device->va_nchunks;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (device->va_chunk_max[mid] < va) lo = mid + 1; else hi = mid;
    }
    if (lo == device->va_nchunks) {
        *c_out = lo ? lo - 1 : 0;
        *i_out = lo ? device->va_chunks[lo - 1]->count : 0;
        return;
    }
    const BD12VaChunk *chunk = device->va_chunks[lo];
    uint32_t l = 0, h = chunk->count;
    while (l < h) {
        const uint32_t mid = l + (h - l) / 2;
        if (chunk->e[mid].va < va) l = mid + 1; else h = mid;
    }
    *c_out = lo;
    *i_out = l;
}

/* Makes room for one more chunk pointer at position `at`. */
static int va_chunk_insert(BD12Device *device, size_t at, BD12VaChunk *chunk)
{
    if (device->va_nchunks == device->va_chunk_cap) {
        const size_t cap = device->va_chunk_cap ? device->va_chunk_cap * 2 : 16;
        BD12VaChunk **chunks = realloc(device->va_chunks, cap * sizeof(*chunks));
        if (!chunks) return 0;
        device->va_chunks = chunks;
        uint64_t *max = realloc(device->va_chunk_max, cap * sizeof(*max));
        if (!max) return 0;
        device->va_chunk_max = max;
        device->va_chunk_cap = cap;
    }
    memmove(&device->va_chunks[at + 1], &device->va_chunks[at], (device->va_nchunks - at) * sizeof(*device->va_chunks));
    memmove(&device->va_chunk_max[at + 1], &device->va_chunk_max[at],
            (device->va_nchunks - at) * sizeof(*device->va_chunk_max));
    device->va_chunks[at] = chunk;
    device->va_chunk_max[at] = chunk->count ? chunk->e[chunk->count - 1].va : 0;
    ++device->va_nchunks;
    return 1;
}

static int va_insert(BD12Device *device, BD12Buffer *buffer)
{
    pthread_rwlock_wrlock(&device->va_lock);
    if (!device->va_nchunks) {
        BD12VaChunk *first = va_chunk_new();
        if (!first || !va_chunk_insert(device, 0, first)) {
            free(first);
            pthread_rwlock_unlock(&device->va_lock);
            return 0;
        }
    }
    size_t c;
    uint32_t i;
    va_lower_bound(device, buffer->va, &c, &i);
    BD12VaChunk *chunk = device->va_chunks[c];
    const uint32_t cap = va_chunk_cap();
    if (chunk->count == cap) {          /* split: the upper half moves to a new chunk after this one */
        BD12VaChunk *upper = va_chunk_new();
        const uint32_t half = cap / 2;
        if (!upper) { pthread_rwlock_unlock(&device->va_lock); return 0; }
        upper->count = cap - half;
        memcpy(upper->e, &chunk->e[half], upper->count * sizeof(*upper->e));
        chunk->count = half;
        if (!va_chunk_insert(device, c + 1, upper)) {
            memcpy(&chunk->e[half], upper->e, upper->count * sizeof(*upper->e));
            chunk->count = cap;
            free(upper);
            pthread_rwlock_unlock(&device->va_lock);
            return 0;
        }
        device->va_chunk_max[c] = chunk->e[half - 1].va;
        if (i > half) { ++c; i -= half; chunk = upper; }
    }
    memmove(&chunk->e[i + 1], &chunk->e[i], (chunk->count - i) * sizeof(*chunk->e));
    chunk->e[i] = (BD12VaEntry){ buffer->va, buffer->size, buffer };
    ++chunk->count;
    device->va_chunk_max[c] = chunk->e[chunk->count - 1].va;
    ++device->va_count;
    __atomic_store_n(&g_bd12_va_entries, device->va_count, __ATOMIC_RELAXED);
    pthread_rwlock_unlock(&device->va_lock);
    return 1;
}

static void va_remove(BD12Device *device, const BD12Buffer *buffer)
{
    pthread_rwlock_wrlock(&device->va_lock);
    /* Placed resources that alias the same heap offset share one device address, so several entries can have this
     * VA (possibly across chunks). Checking only the first left a destroyed buffer in the table when another alias
     * sorted ahead of it, and a later root-descriptor lookup returned freed memory (RE9). */
    size_t c;
    uint32_t i;
    va_lower_bound(device, buffer->va, &c, &i);
    while (c < device->va_nchunks) {
        BD12VaChunk *chunk = device->va_chunks[c];
        if (i >= chunk->count) { ++c; i = 0; continue; }
        if (chunk->e[i].va != buffer->va) break;
        if (chunk->e[i].buffer != buffer) { ++i; continue; }
        memmove(&chunk->e[i], &chunk->e[i + 1], (chunk->count - i - 1) * sizeof(*chunk->e));
        --chunk->count;
        --device->va_count;
        __atomic_store_n(&g_bd12_va_entries, device->va_count, __ATOMIC_RELAXED);
        if (!chunk->count) {
            free(chunk);
            memmove(&device->va_chunks[c], &device->va_chunks[c + 1],
                    (device->va_nchunks - c - 1) * sizeof(*device->va_chunks));
            memmove(&device->va_chunk_max[c], &device->va_chunk_max[c + 1],
                    (device->va_nchunks - c - 1) * sizeof(*device->va_chunk_max));
            --device->va_nchunks;
        } else {
            device->va_chunk_max[c] = chunk->e[chunk->count - 1].va;
        }
        break;
    }
    pthread_rwlock_unlock(&device->va_lock);
}

/* Every live buffer whose range contains va (aliases included), up to max; returns how many. Linear: callers use it
 * only after the normal lookup missed. Offsets go to off[]. */
uint32_t bd12_va_buffers_containing(BD12Device *device, uint64_t va, BD12Buffer **out, VkDeviceSize *off, uint32_t max)
{
    uint32_t n = 0;
    pthread_rwlock_rdlock(&device->va_lock);
    for (size_t c = 0; c < device->va_nchunks && n < max; ++c) {
        const BD12VaChunk *chunk = device->va_chunks[c];
        if (chunk->count && chunk->e[0].va > va) break;            /* sorted: nothing later starts at or below va */
        for (uint32_t i = 0; i < chunk->count && n < max; ++i) {
            const BD12VaEntry *e = &chunk->e[i];
            if (e->va > va) break;
            if (va - e->va < e->size) { off[n] = va - e->va; out[n++] = e->buffer; }
        }
    }
    pthread_rwlock_unlock(&device->va_lock);
    return n;
}

/* Diagnostics: calls fn for every live buffer whose range contains va (aliases included). Linear. */
void bd12_va_for_each_containing(BD12Device *device, uint64_t va, void (*fn)(BD12Buffer *, VkDeviceSize, void *),
                                 void *ctx)
{
    if (pthread_rwlock_tryrdlock(&device->va_lock) != 0) return;
    for (size_t c = 0; c < device->va_nchunks; ++c)
        for (uint32_t i = 0; i < device->va_chunks[c]->count; ++i) {
            const BD12VaEntry *e = &device->va_chunks[c]->e[i];
            if (va >= e->va && va - e->va < e->size) fn(e->buffer, va - e->va, ctx);
        }
    pthread_rwlock_unlock(&device->va_lock);
}

BD12Buffer *bd12_va_resolve(BD12Device *device, uint64_t va,
                            VkDeviceSize *offset)
{
    BD12Buffer *found = NULL;
    pthread_rwlock_rdlock(&device->va_lock);
    if (device->va_nchunks) {
        size_t c;
        uint32_t i;
        va_lower_bound(device, va, &c, &i);
        const BD12VaChunk *chunk = device->va_chunks[c];
        const BD12VaEntry *entry = NULL;
        if (i < chunk->count && chunk->e[i].va == va) entry = &chunk->e[i];      /* exact: the newest alias */
        else if (i > 0) entry = &chunk->e[i - 1];                                /* else the entry before */
        else if (c > 0) entry = &device->va_chunks[c - 1]->e[device->va_chunks[c - 1]->count - 1];
        if (entry && va >= entry->va && va - entry->va < entry->size) {
            found = entry->buffer;
            if (offset) *offset = va - entry->va;
        }
    }
    pthread_rwlock_unlock(&device->va_lock);
    return found;
}

/* Buffers ----------------------------------------------------------------- */

/* Resource monitor counters (bd12.h). */
uint64_t g_bd12_mon_bytes[BD12_MON_COUNT], g_bd12_mon_count[BD12_MON_COUNT];
uint64_t g_bd12_mon_owned_bytes, g_bd12_mon_placed_bytes, g_bd12_mon_draws, g_bd12_mon_dispatches;
__thread int t_bd12_mon_tag = -1;

static void mon_add_buffer(BD12Buffer *buffer, int category)
{
    buffer->mon_cat = (uint8_t)category;
    __atomic_add_fetch(&g_bd12_mon_bytes[category], buffer->size, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_bd12_mon_count[category], 1, __ATOMIC_RELAXED);
    if (!buffer->sparse) __atomic_add_fetch(&g_bd12_mon_placed_bytes, buffer->size, __ATOMIC_RELAXED);
}

static void mon_remove_buffer(BD12Buffer *buffer)
{
    __atomic_sub_fetch(&g_bd12_mon_bytes[buffer->mon_cat], buffer->size, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&g_bd12_mon_count[buffer->mon_cat], 1, __ATOMIC_RELAXED);
    if (buffer->mon_owned) __atomic_sub_fetch(&g_bd12_mon_owned_bytes, buffer->heap->size, __ATOMIC_RELAXED);
    else if (!buffer->sparse) __atomic_sub_fetch(&g_bd12_mon_placed_bytes, buffer->size, __ATOMIC_RELAXED);
}

void bd12_mon_retag_buffer(BD12Buffer *buffer, int category)
{
    if (!buffer || category < 0 || category >= BD12_MON_COUNT || buffer->mon_cat == category) return;
    __atomic_sub_fetch(&g_bd12_mon_bytes[buffer->mon_cat], buffer->size, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&g_bd12_mon_count[buffer->mon_cat], 1, __ATOMIC_RELAXED);
    buffer->mon_cat = (uint8_t)category;
    __atomic_add_fetch(&g_bd12_mon_bytes[category], buffer->size, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_bd12_mon_count[category], 1, __ATOMIC_RELAXED);
}

BD12Buffer *bd12_buffer_create_placed(BD12Heap *heap, VkDeviceSize offset,
                                      VkDeviceSize size)
{
    if (!heap || !size) return NULL;
    BD12Device *device = heap->device;
    BD12Buffer *buffer = calloc(1, sizeof(*buffer));
    if (!buffer) return NULL;
    buffer->device = device;
    pthread_mutex_init(&buffer->view_lock, NULL);
    buffer->heap = heap;
    buffer->heap_offset = offset;
    buffer->size = size;
    VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = buffer_usage(),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    BD12_SHARE(info);
    uint64_t ct0 = bd12_prof_now();
    if (device->vk.CreateBuffer(device->device, &info, NULL, &buffer->buffer) !=
        VK_SUCCESS)
        goto fail;
    BD12_CPROF_ADD(BD12_C_BUF_CREATE, ct0);
    ct0 = bd12_prof_now();
    VkMemoryRequirements requirements;
    device->vk.GetBufferMemoryRequirements(device->device, buffer->buffer,
                                           &requirements);
    if ((offset % requirements.alignment) ||
        offset + requirements.size > heap->size ||
        !(requirements.memoryTypeBits &
          (1u << device->memory_type[heap->type])))
        goto fail_buffer;
    if (((heap->base + offset) % requirements.alignment) ||
        device->vk.BindBufferMemory(device->device, buffer->buffer,
                                    heap->memory, heap->base + offset) != VK_SUCCESS)
        goto fail_buffer;
    VkBufferDeviceAddressInfo address = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
        .buffer = buffer->buffer
    };
    buffer->va = device->vk.GetBufferDeviceAddress(device->device, &address);
    if (!buffer->va) goto fail_buffer;
    buffer->cpu = heap->mapped ? (char *)heap->mapped + offset : NULL;
    BD12_CPROF_ADD(BD12_C_BUF_BIND, ct0);
    ct0 = bd12_prof_now();
    if (!va_insert(device, buffer)) goto fail_buffer;
    BD12_CPROF_ADD(BD12_C_VA_INSERT, ct0);
    buffer->serial = bd12_live_serial();
    bd12_live_add(buffer);
    heap_absorb_zombies(heap, buffer);
    mon_add_buffer(buffer, t_bd12_mon_tag >= 0 ? t_bd12_mon_tag :
                   heap->type == BD12_HEAP_UPLOAD ? BD12_MON_UPLOAD :
                   heap->type == BD12_HEAP_READBACK ? BD12_MON_READBACK : BD12_MON_BUFFER);
    return buffer;

fail_buffer:
    device->vk.DestroyBuffer(device->device, buffer->buffer, NULL);
fail:
    free(buffer);
    return NULL;
}

/* Reserved buffers: only the 64 KiB tiles a game maps take memory (UpdateTileMappings binds them into its heaps);
 * unmapped ranges read zero. Onimusha reserves buffers of up to 84 MB and maps a few tiles of each. */
BD12Buffer *bd12_buffer_create_sparse(BD12Device *device, VkDeviceSize size)
{
    const VkPhysicalDeviceFeatures *f = beer_vulkan_enabled_features();
    if (!device || !size || !f || !f->sparseBinding || !f->sparseResidencyBuffer || !f->sparseResidencyAliased)
        return NULL;
    BD12Buffer *buffer = calloc(1, sizeof(*buffer));
    if (!buffer) return NULL;
    buffer->device = device;
    pthread_mutex_init(&buffer->view_lock, NULL);
    buffer->size = size;
    buffer->sparse = 1;
    VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT |
                 VK_BUFFER_CREATE_SPARSE_ALIASED_BIT,
        .size = (size + 65535) & ~(VkDeviceSize)65535,
        .usage = buffer_usage(),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE
    };
    BD12_SHARE(info);
    if (device->vk.CreateBuffer(device->device, &info, NULL, &buffer->buffer) != VK_SUCCESS) goto fail;
    VkMemoryRequirements requirements;
    device->vk.GetBufferMemoryRequirements(device->device, buffer->buffer, &requirements);
    if (!(requirements.memoryTypeBits & (1u << device->memory_type[BD12_HEAP_DEFAULT])) ||
        requirements.alignment > 65536 || 65536 % requirements.alignment) {
        static int logged;
        if (!logged++)
            fprintf(stderr, "[BD12] reserved buffers fully resident: sparse alignment %llu, memory types 0x%x\n",
                    (unsigned long long)requirements.alignment, requirements.memoryTypeBits);
        goto fail_buffer;
    }
    const VkBufferDeviceAddressInfo address = { .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
                                                .buffer = buffer->buffer };
    buffer->va = device->vk.GetBufferDeviceAddress(device->device, &address);
    if (!buffer->va || !va_insert(device, buffer)) goto fail_buffer;
    buffer->serial = bd12_live_serial();
    bd12_live_add(buffer);
    mon_add_buffer(buffer, BD12_MON_STREAMED_BUFFER);
    return buffer;
fail_buffer:
    device->vk.DestroyBuffer(device->device, buffer->buffer, NULL);
fail:
    free(buffer);
    return NULL;
}

BD12Buffer *bd12_buffer_create_committed(BD12Device *device, BD12HeapType type,
                                         VkDeviceSize size)
{
    /* Round up to 64 KiB, the D3D12 placement granularity. */
    VkDeviceSize heap_size = (size + 65535) & ~(VkDeviceSize)65535;
    BD12Heap *heap = bd12_heap_create(device, type, heap_size);
    if (!heap) return NULL;
    BD12Buffer *buffer = bd12_buffer_create_placed(heap, 0, size);
    if (!buffer) {
        bd12_heap_destroy(heap);
        return NULL;
    }
    buffer->owns_heap = 1;
    buffer->mon_owned = 1;
    __atomic_add_fetch(&g_bd12_mon_owned_bytes, heap->size, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&g_bd12_mon_placed_bytes, buffer->size, __ATOMIC_RELAXED);   /* counted as placed above */
    return buffer;
}

/* Placed buffers that held acceleration structures outlive the game's release of them, until their heap is freed.
 * D3D12 structures are plain heap memory: Onimusha releases the placed buffer a BLAS was built in and keeps building
 * into, copying from and referencing that memory by address while the heap lives (fine on Windows). Destroying the
 * Vulkan buffer and its structure objects with the resource dropped those builds and copies (no buffer or no
 * structure at the address), left garbage in the game's BLAS pool and hung TLAS builds (compute lane, Xid 109).
 * A zombie stays in the address table with its structures; a later placed buffer covering its whole range takes
 * its structures over and frees it, so zombies do not pile up. BEER_BD12_AS_KEEP=0 disables. */
static pthread_mutex_t g_zombie_mtx = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_zombie_live, g_zombie_made;
static void buffer_destroy_now(BD12Buffer *buffer);
static int zombie_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("BEER_BD12_AS_KEEP"); on = !(e && *e == '0'); }
    return on;
}
/* Frees a heap's zombies (the heap's memory is about to go). */
static void heap_free_zombies(BD12Heap *heap)
{
    if (!__atomic_load_n(&heap->zombies, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&g_zombie_mtx);
    BD12Buffer *z = heap->zombies;
    heap->zombies = NULL;
    pthread_mutex_unlock(&g_zombie_mtx);
    while (z) {
        BD12Buffer *next = z->zombie_next;
        __atomic_sub_fetch(&g_zombie_live, 1, __ATOMIC_RELAXED);
        buffer_destroy_now(z);
        z = next;
    }
}
/* A new placed buffer: zombies whose whole range it covers hand their structures to it and go. */
void bd12_rt_migrate(BD12Buffer *from, BD12Buffer *to, VkDeviceSize delta);   /* bd12_raytracing.c */
static void heap_absorb_zombies(BD12Heap *heap, BD12Buffer *buffer)
{
    if (!__atomic_load_n(&heap->zombies, __ATOMIC_ACQUIRE)) return;
    BD12Buffer *taken = NULL;
    pthread_mutex_lock(&g_zombie_mtx);
    for (BD12Buffer **link = &heap->zombies; *link;) {
        BD12Buffer *z = *link;
        if (z->heap_offset >= buffer->heap_offset &&
            z->heap_offset + z->size <= buffer->heap_offset + buffer->size) {
            *link = z->zombie_next;
            z->zombie_next = taken;
            taken = z;
        } else {
            link = &z->zombie_next;
        }
    }
    pthread_mutex_unlock(&g_zombie_mtx);
    while (taken) {
        BD12Buffer *next = taken->zombie_next;
        bd12_rt_migrate(taken, buffer, taken->heap_offset - buffer->heap_offset);
        __atomic_sub_fetch(&g_zombie_live, 1, __ATOMIC_RELAXED);
        buffer_destroy_now(taken);
        taken = next;
    }
}

void bd12_buffer_destroy(BD12Buffer *buffer)
{
    if (!buffer) return;
    if (zombie_enabled() && !buffer->owns_heap && buffer->heap && !buffer->sparse && buffer->accel_count) {
        pthread_mutex_lock(&g_zombie_mtx);
        buffer->zombie = 1;
        buffer->zombie_next = buffer->heap->zombies;
        buffer->heap->zombies = buffer;
        pthread_mutex_unlock(&g_zombie_mtx);
        const uint64_t live = __atomic_add_fetch(&g_zombie_live, 1, __ATOMIC_RELAXED);
        const uint64_t made = __atomic_add_fetch(&g_zombie_made, 1, __ATOMIC_RELAXED);
        if (made == 1 || !(made % 500))
            fprintf(stderr, "[BD12 RT] released placed buffers kept for their acceleration structures: %llu live, %llu "
                    "so far\n", (unsigned long long)live, (unsigned long long)made);
        return;
    }
    buffer_destroy_now(buffer);
}

static void buffer_destroy_now(BD12Buffer *buffer)
{
    BD12Device *device = buffer->device;
    mon_remove_buffer(buffer);
    bd12_live_remove(buffer);
    const uint64_t ct0 = bd12_prof_now();
    va_remove(device, buffer);
    BD12_CPROF_ADD(BD12_C_VA_REMOVE, ct0);
    bd12_rt_buffer_release(buffer);
    bd12_buffer_views_release(buffer);
    device->vk.DestroyBuffer(device->device, buffer->buffer, NULL);
    if (buffer->owns_heap) bd12_heap_destroy(buffer->heap);
    free(buffer);
}

/* Fences ---------------------------------------------------------------- */

extern uint64_t g_bd12_fences_released, g_bd12_fence_release_calls, g_bd12_fence_completed_calls;
uint64_t g_bd12_fences_live;   /* profiler: D3D12 fences alive (each owns a timeline semaphore) */

BD12Fence *bd12_fence_create(BD12Device *device, uint64_t initial)
{
    BD12Fence *fence = calloc(1, sizeof(*fence));
    if (!fence) return NULL;
    fence->device = device;
    fence->signaled = initial;
    VkSemaphoreTypeCreateInfo type = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = initial
    };
    VkSemaphoreCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &type
    };
    if (device->vk.CreateSemaphore(device->device, &info, NULL,
                                   &fence->semaphore) != VK_SUCCESS) {
        free(fence);
        return NULL;
    }
    __atomic_add_fetch(&g_bd12_fences_live, 1, __ATOMIC_RELAXED);
    return fence;
}

void bd12_fence_destroy(BD12Fence *fence)
{
    if (!fence) return;
    __atomic_sub_fetch(&g_bd12_fences_live, 1, __ATOMIC_RELAXED);
    fence->device->vk.DestroySemaphore(fence->device->device, fence->semaphore,
                                       NULL);
    free(fence);
}

uint64_t bd12_fence_completed(BD12Fence *fence)
{
    uint64_t value = 0;
    VkResult result = fence->device->vk.GetSemaphoreCounterValue(
        fence->device->device, fence->semaphore, &value);
    beer_vulkan_record_result(result, "BD12 fence query");
    return value;
}

/* D3D12 allows Signal with a value the fence already has (RE8 signals 0 on a
 * fresh fence); a Vulkan timeline signal must exceed every earlier one, and
 * Mesa reports a violation as device loss. Returns 0 when the signal cannot
 * advance the timeline and must be dropped. */
int bd12_fence_claim(BD12Fence *fence, uint64_t value)
{
    uint64_t current = __atomic_load_n(&fence->signaled, __ATOMIC_ACQUIRE);
    while (value > current)
        if (__atomic_compare_exchange_n(&fence->signaled, &current, value, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 1;
    return 0;
}

int bd12_fence_signal_cpu(BD12Fence *fence, uint64_t value)
{
    if (!bd12_fence_claim(fence, value)) return 1;
    VkSemaphoreSignalInfo info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
        .semaphore = fence->semaphore,
        .value = value
    };
    return fence->device->vk.SignalSemaphore(fence->device->device, &info) ==
           VK_SUCCESS;
}

int bd12_fence_wait(BD12Fence *fence, uint64_t value, uint64_t timeout_ns)
{
    VkSemaphoreWaitInfo info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1,
        .pSemaphores = &fence->semaphore,
        .pValues = &value
    };
    VkResult result = fence->device->vk.WaitSemaphores(fence->device->device,
                                                       &info, timeout_ns);
    beer_vulkan_record_result(result, "BD12 fence wait");
    return result == VK_SUCCESS;
}

/* Queue ----------------------------------------------------------------- */

BD12Queue *bd12_queue_create_at(BD12Device *device, uint32_t index)
{
    BD12Queue *queue = calloc(1, sizeof(*queue));
    if (!queue) return NULL;
    if (index >= beer_vulkan_queue_count()) index = 0;
    queue->device = device;
    queue->index = index;
    queue->queue = index ? beer_vulkan_queue_at(index) : device->queue;
    return queue;
}

BD12Queue *bd12_queue_create(BD12Device *device) { return bd12_queue_create_at(device, 0); }

/* The prebuilt barrier command buffer for BD12_LIST_BARRIER_SUBMIT (simultaneous use: every queue of the family
 * submits the same one), or VK_NULL_HANDLE in the other modes. */
static VkCommandBuffer submit_barrier(BD12Device *device, uint32_t family)
{
    if (bd12_list_barrier_mode() != BD12_LIST_BARRIER_SUBMIT) return VK_NULL_HANDLE;
    VkCommandBuffer cb = __atomic_load_n(&device->submit_barrier_cb[family], __ATOMIC_ACQUIRE);
    if (cb) return cb;
    pthread_mutex_lock(&device->submit_barrier_lock);
    if (!device->submit_barrier_cb[family]) {
        const VkCommandPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                               .queueFamilyIndex = family == 1 ? device->compute_family :
                                                                   family == 2 ? device->copy_family : device->queue_family };
        if (!device->submit_barrier_pool[family] &&
            device->vk.CreateCommandPool(device->device, &pool, NULL, &device->submit_barrier_pool[family]) != VK_SUCCESS)
            device->submit_barrier_pool[family] = VK_NULL_HANDLE;
        const VkCommandBufferAllocateInfo allocate = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                       .commandPool = device->submit_barrier_pool[family],
                                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                                       .commandBufferCount = 1 };
        VkCommandBuffer made = VK_NULL_HANDLE;
        if (device->submit_barrier_pool[family] &&
            device->vk.AllocateCommandBuffers(device->device, &allocate, &made) == VK_SUCCESS) {
            const VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                     .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT };
            const VkMemoryBarrier2 barrier = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
                .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT |
                                 VK_ACCESS_2_HOST_READ_BIT
            };
            const VkDependencyInfo dependency = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                                  .memoryBarrierCount = 1, .pMemoryBarriers = &barrier };
            device->vk.BeginCommandBuffer(made, &begin);
            device->vk.CmdPipelineBarrier2(made, &dependency);
            if (device->vk.EndCommandBuffer(made) == VK_SUCCESS)
                __atomic_store_n(&device->submit_barrier_cb[family], made, __ATOMIC_RELEASE);
        }
    }
    cb = device->submit_barrier_cb[family];
    pthread_mutex_unlock(&device->submit_barrier_lock);
    return cb;
}

void bd12_queue_destroy(BD12Queue *queue)
{
    if (!queue) return;
    free(queue);
}

VkResult bd12_queue_submit(BD12Queue *queue, BD12CmdList *const *lists,
                           uint32_t list_count, const BD12FenceOp *waits,
                           uint32_t wait_count, const BD12FenceOp *signals,
                           uint32_t signal_count)
{
    bd12_zero_flush(queue->device);
    bd12_canary_check("queue submit");
    if (beer_vulkan_device_lost()) return VK_ERROR_DEVICE_LOST;
    BD12Device *device = queue->device;
    /* A D3D12 list may have been recorded into several primary command buffers
     * (segmented dispatches, isolation boundaries). Every recorded segment must
     * be submitted, in order. Submitting only the list's final segment silently
     * discarded its copies, barriers and dispatches, which left later shaders
     * reading uninitialised memory and could hang the GPU. */
    uint32_t command_count = 0;
    for (uint32_t i = 0; i < list_count; ++i)
        command_count += lists[i]->command_buffer_count ?
                         lists[i]->command_buffer_count : 1u;
    /* Heap zero fills go to the main queue (bd12_zero_flush above). Another queue is not ordered after them, so
     * it waits for the newest submitted batch before touching memory. */
    uint64_t zero_wait = 0;
    if (queue->index) {
        pthread_mutex_lock(&device->zero_lock);
        zero_wait = device->zero_submitted;
        pthread_mutex_unlock(&device->zero_lock);
        if (zero_wait) {
            uint64_t done = 0;
            device->vk.GetSemaphoreCounterValue(device->device, device->zero_sem, &done);
            if (done >= zero_wait) zero_wait = 0;
        }
    }
    const uint32_t extra_waits = zero_wait ? 1u : 0u;
    const VkCommandBuffer order_barrier = submit_barrier(device, queue->index < 3 ? queue->index : 0);
    if (order_barrier) ++command_count;
    VkCommandBuffer time_begin = VK_NULL_HANDLE, time_end = VK_NULL_HANDLE;   /* BEER_BD12_TIMELINE */
    const int timed = command_count && bd12_timeline_wrap(queue, command_count, waits, wait_count, signals, signal_count,
                                                          &time_begin, &time_end);
    if (timed) command_count += 2;
    const uint32_t total = command_count + wait_count + extra_waits + signal_count;
    /* One allocation holds all three info arrays. */
    size_t bytes = command_count * sizeof(VkCommandBufferSubmitInfo) +
                   (wait_count + extra_waits + signal_count) * sizeof(VkSemaphoreSubmitInfo);
    VkCommandBufferSubmitInfo stack_storage[16];
    void *storage = total <= 5 ? (void *)stack_storage :
                    malloc(bytes ? bytes : 1);
    if (!storage) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkCommandBufferSubmitInfo *command_infos = storage;
    VkSemaphoreSubmitInfo *wait_infos = (VkSemaphoreSubmitInfo *)
        (command_infos + command_count);
    VkSemaphoreSubmitInfo *signal_infos = wait_infos + wait_count + extra_waits;
    uint32_t at = 0;
    if (timed) command_infos[at++] = (VkCommandBufferSubmitInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                                                  .commandBuffer = time_begin };
    for (uint32_t i = 0; i < list_count; ++i) {
        const BD12CmdList *list = lists[i];
        if (!list->command_buffer_count) {
            command_infos[at++] = (VkCommandBufferSubmitInfo){
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                .commandBuffer = list->command_buffer
            };
            continue;
        }
        for (uint32_t s = 0; s < list->command_buffer_count; ++s)
            command_infos[at++] = (VkCommandBufferSubmitInfo){
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                .commandBuffer = list->command_buffers[s]
            };
    }

    if (order_barrier)   /* after the lists: their writes are visible to every later submission and the host */
        command_infos[at++] = (VkCommandBufferSubmitInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                                           .commandBuffer = order_barrier };
    if (timed) command_infos[at++] = (VkCommandBufferSubmitInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                                                  .commandBuffer = time_end };
    for (uint32_t i = 0; i < wait_count; ++i)
        wait_infos[i] = (VkSemaphoreSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = waits[i].fence->semaphore,
            .value = waits[i].value,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
        };
    if (zero_wait)
        wait_infos[wait_count] = (VkSemaphoreSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = device->zero_sem,
            .value = zero_wait,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
        };
    for (uint32_t i = 0; i < signal_count; ++i)
        signal_infos[i] = (VkSemaphoreSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = signals[i].fence->semaphore,
            .value = signals[i].value,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
        };
    VkSubmitInfo2 submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = wait_count + extra_waits,
        .pWaitSemaphoreInfos = wait_infos,
        .commandBufferInfoCount = command_count,
        .pCommandBufferInfos = command_infos,

        .signalSemaphoreInfoCount = signal_count,
        .pSignalSemaphoreInfos = signal_infos
    };
    beer_vulkan_queue_lock_at(queue->index);
    beer_vulkan_queue_trace_enter(queue->queue, "bd12 lane submit");
    VkResult result = device->vk.QueueSubmit2(queue->queue, 1, &submit,
                                              VK_NULL_HANDLE);
    beer_vulkan_queue_trace_leave(queue->queue);
    beer_vulkan_queue_unlock_at(queue->index);
    __atomic_add_fetch(&queue->submit_count, 1, __ATOMIC_RELAXED);
    beer_vulkan_record_result(result, "BD12 queue submit");
    if (result == VK_ERROR_DEVICE_LOST) {
        bd12_ckpt_dump();
        fprintf(stderr, "[BD12] lost submit: %u command buffer(s)\n", command_count);
        for (uint32_t i = 0; i < wait_count; ++i)
            fprintf(stderr, "[BD12]   wait sem=%p value=%llu\n", (void *)wait_infos[i].semaphore,
                    (unsigned long long)wait_infos[i].value);
        for (uint32_t i = 0; i < signal_count; ++i)
            fprintf(stderr, "[BD12]   signal sem=%p value=%llu\n", (void *)signal_infos[i].semaphore,
                    (unsigned long long)signal_infos[i].value);
    }
    if (storage != (void *)stack_storage) free(storage);
    return result;
}


#define _GNU_SOURCE_PROF
#include <dlfcn.h>
#include <malloc.h>
#include <execinfo.h>
#include <signal.h>
#include <sys/time.h>
#include <ucontext.h>
#include <sys/syscall.h>
#include <unistd.h>

/* BEER_BD12_SAMPLE=1: SIGPROF instruction-pointer histogram, printed with the
 * profile window. Diagnostic only. */
#define SAMPLE_SLOTS 8192
static struct { uint64_t rip; uint64_t tid; uint64_t count; } g_samples[SAMPLE_SLOTS];

#define STACK_SLOTS 512
static struct { void *frames[14]; uint64_t count; } g_stacks[STACK_SLOTS];
uint64_t g_bd12_render_tid;
uint64_t g_bd12_render_tid;

static void sample_handler(int sig, siginfo_t *info, void *ctx)
{
    (void)sig; (void)info;
    if ((uint64_t)syscall(SYS_gettid) == g_bd12_render_tid) {
        void *fr[14]; int n = backtrace(fr, 14);
        uint64_t key = 1469598103934665603ull;
        for (int i = 0; i < n; ++i) { key ^= (uint64_t)fr[i]; key *= 1099511628211ull; }
        uint32_t h = (uint32_t)(key >> 20) % STACK_SLOTS;
        for (int probe = 0; probe < 32; ++probe, h = (h + 1) % STACK_SLOTS) {
            if (!g_stacks[h].count) { memcpy(g_stacks[h].frames, fr, sizeof(void *) * n); if (n < 14) g_stacks[h].frames[n] = NULL; g_stacks[h].count = 1; break; }
            int same = 1;
            for (int i = 0; i < 14; ++i) { void *f = i < n ? fr[i] : NULL; if (g_stacks[h].frames[i] != f) { same = 0; break; } }
            if (same) { ++g_stacks[h].count; break; }
        }
    }
    const uint64_t rip = ((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RIP];
    const uint64_t tid = (uint64_t)syscall(SYS_gettid);
    uint32_t h = (uint32_t)((rip * 0x9E3779B97F4A7C15ull) >> 40) % SAMPLE_SLOTS;
    for (int probe = 0; probe < 64; ++probe, h = (h + 1) % SAMPLE_SLOTS) {
        uint64_t expected = 0;
        if (__atomic_load_n(&g_samples[h].rip, __ATOMIC_RELAXED) == rip &&
            g_samples[h].tid == tid) {
            __atomic_add_fetch(&g_samples[h].count, 1, __ATOMIC_RELAXED);
            return;
        }
        if (__atomic_compare_exchange_n(&g_samples[h].rip, &expected, rip, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            g_samples[h].tid = tid;
            __atomic_add_fetch(&g_samples[h].count, 1, __ATOMIC_RELAXED);
            return;
        }
    }
}

static void sample_start(void)
{
    struct sigaction sa = { .sa_sigaction = sample_handler,
                            .sa_flags = SA_SIGINFO | SA_RESTART };
    sigaction(SIGPROF, &sa, NULL);
    struct itimerval it = { { 0, 2000 }, { 0, 2000 } };
    setitimer(ITIMER_PROF, &it, NULL);
}

static void sample_report(void)
{
    for (int n = 0; n < 6; ++n) {
        int best = -1;
        for (int i = 0; i < STACK_SLOTS; ++i)
            if (g_stacks[i].count && (best < 0 || g_stacks[i].count > g_stacks[best].count)) best = i;
        if (best < 0) break;
        fprintf(stderr, "[BD12 STACK] count=%llu\n", (unsigned long long)g_stacks[best].count);
        for (int i = 0; i < 14 && g_stacks[best].frames[i]; ++i) {
            Dl_info di;
            const int ok = dladdr(g_stacks[best].frames[i], &di);
            fprintf(stderr, "[BD12 STACK]   #%d %p off=%llx %s %s\n", i, g_stacks[best].frames[i],
                    ok ? (unsigned long long)((uintptr_t)g_stacks[best].frames[i] - (uintptr_t)di.dli_fbase) : 0ull,
                    ok && di.dli_fname ? di.dli_fname : "?", ok && di.dli_sname ? di.dli_sname : "?");
        }
        g_stacks[best].count = 0;
    }
    memset(g_stacks, 0, sizeof(g_stacks));
    uint64_t total = 0;
    for (int i = 0; i < SAMPLE_SLOTS; ++i) total += g_samples[i].count;
    fprintf(stderr, "[BD12 SAMPLE] total=%llu\n", (unsigned long long)total);
    for (int n = 0; n < 40; ++n) {
        int best = -1;
        for (int i = 0; i < SAMPLE_SLOTS; ++i)
            if (g_samples[i].count && (best < 0 || g_samples[i].count > g_samples[best].count))
                best = i;
        if (best < 0) break;
        Dl_info di;
        const int ok = dladdr((void *)g_samples[best].rip, &di);
        fprintf(stderr, "[BD12 SAMPLE] %5llu tid=%llu rip=%llx off=%llx %s %s\n",
                (unsigned long long)g_samples[best].count,
                (unsigned long long)g_samples[best].tid,
                (unsigned long long)g_samples[best].rip,
                ok ? (unsigned long long)(g_samples[best].rip - (uint64_t)di.dli_fbase) : 0ull,
                ok && di.dli_fname ? di.dli_fname : "?", ok && di.dli_sname ? di.dli_sname : "?");
        g_samples[best].count = 0;
    }
    memset(g_samples, 0, sizeof(g_samples));
}

uint64_t g_bd12_drops[BD12_DROP_COUNT];
static void bd12_report_drops(void)
{
    static uint64_t last_report, last_total;
    const uint64_t now = bd12_prof_now();
    if (!last_report) last_report = now;
    if (now - last_report < 5000000000ull) return;
    last_report = now;
    static const char *names[BD12_DROP_COUNT] = {
        "draw(no pipeline/root signature)", "draw(descriptor resolve failed)",
        "dispatch(no pipeline/root signature)", "dispatch(descriptor resolve failed)",
        "ExecuteIndirect(multi-argument signature)",
        "ExecuteIndirect dispatch(count buffer ignored)", "PSO(compile failed)",
        "draw(patch list without tessellation)" };
    uint64_t total = 0;
    for (int i = 0; i < BD12_DROP_COUNT; ++i) total += g_bd12_drops[i];
    if (total == last_total) return;
    last_total = total;
    fprintf(stderr, "[BD12 DROP] cumulative:");
    for (int i = 0; i < BD12_DROP_COUNT; ++i)
        if (g_bd12_drops[i])
            fprintf(stderr, " %s=%llu", names[i], (unsigned long long)g_bd12_drops[i]);
    fputc('\n', stderr);
}

uint64_t g_bd12_prof_ns[BD12_PROF_COUNT];
uint64_t g_bd12_prof_calls[BD12_PROF_COUNT];
__thread uint64_t g_bd12_tprof_ns[BD12_PROF_COUNT];
__thread uint64_t g_bd12_tprof_calls[BD12_PROF_COUNT];

uint64_t g_bd12_cmd_counts[4];
uint64_t g_bd12_rt_set_counts[3];   /* bd12_cmd_set_render_targets with a pass open: same / same views / other */

static uint64_t self_read_bytes(void)
{
    FILE *f = fopen("/proc/self/io", "r");
    if (!f) return 0;
    char line[96];
    uint64_t v = 0;
    while (fgets(line, sizeof(line), f))
        if (!strncmp(line, "read_bytes:", 11)) { v = strtoull(line + 11, NULL, 10); break; }
    fclose(f);
    return v;
}

/* This thread's counters: minor/major faults, user/system CPU (clock ticks), voluntary/involuntary switches. */
static void thread_counters(uint64_t out[6])
{
    memset(out, 0, 6 * sizeof(uint64_t));
    char buf[1024];
    FILE *f = fopen("/proc/thread-self/stat", "r");
    if (f) {
        const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = 0;
        const char *p = strrchr(buf, ')');
        unsigned long long v[16] = { 0 };
        /* after ")": state(3) ppid pgrp session tty tpgid flags minflt(10) cminflt majflt(12) cmajflt utime(14) stime(15) */
        if (p && sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %llu %*u %llu %*u %llu %llu", &v[0], &v[1], &v[2], &v[3]) == 4) {
            out[0] = v[0]; out[1] = v[1]; out[2] = v[2]; out[3] = v[3];
        }
    }
    f = fopen("/proc/thread-self/status", "r");
    if (f) {
        while (fgets(buf, sizeof(buf), f)) {
            if (!strncmp(buf, "voluntary_ctxt_switches:", 24)) out[4] = strtoull(buf + 24, NULL, 10);
            else if (!strncmp(buf, "nonvoluntary_ctxt_switches:", 27)) out[5] = strtoull(buf + 27, NULL, 10);
        }
        fclose(f);
    }
}

extern uint64_t beer_thread_wait_stats(uint64_t *max_ns, uint64_t *max_handle, uint64_t *max_caller)
    __attribute__((weak));
extern uint32_t beer_thread_wait_kind(void) __attribute__((weak));
extern unsigned long long beer_futex_handle(unsigned long long addr) __attribute__((weak));
/* " futex@0x..." plus " (handle 0x...)" when the address is a guest wait object's condition variable. */
static void hs_print_futex(const char *label, unsigned long long addr)
{
    const unsigned long long h = beer_futex_handle ? beer_futex_handle(addr) : 0;
    if (h) fprintf(stderr, "%s0x%llx(handle %llx)", label, addr, h);
    else fprintf(stderr, "%s0x%llx", label, addr);
}

/* BEER_BD12_HITCH_SYSCALL=1: a thread reads /proc/self/task/<presenting tid>/syscall every ~0.5 ms (no signals, so
 * no SIGPROF-style crashes) and histograms what the thread was doing: a syscall (ioctl = GPU driver, futex = lock or
 * wait, ...) or "running". A hitch line then lists the top states of its frame, which pins time that is neither CPU
 * nor a counted guest wait. Keys: 0..511 syscall number, 512 running, 513 unreadable, 1024+n ioctl request nr n. */
#define HS_KEYS 1536
static _Atomic uint32_t g_hs_hist[HS_KEYS];
static _Atomic long g_hs_tid;
/* The futex word addresses seen while the thread was in futex (a lock or condvar: native address = a Beer mutex,
 * 0x7fff.../0x14... = a guest object), so a hitch line can name the one it blocked on. */
#define HS_ADDRS 64
static struct { _Atomic uint64_t addr; _Atomic uint32_t count; } g_hs_addr[HS_ADDRS];
static void hs_note_futex(uint64_t addr)
{
    for (int i = 0; i < HS_ADDRS; ++i) {
        uint64_t a = atomic_load_explicit(&g_hs_addr[i].addr, memory_order_relaxed);
        if (!a) { atomic_store_explicit(&g_hs_addr[i].addr, addr, memory_order_relaxed); a = addr; }
        if (a == addr) { atomic_fetch_add_explicit(&g_hs_addr[i].count, 1, memory_order_relaxed); return; }
    }
}
static _Atomic long g_hs_owner;               /* host tid of the critical-section owner being waited for, or 0 */
static _Atomic uint32_t g_hs_owner_hist[HS_KEYS];
static _Atomic unsigned long long g_hs_owner_rip;
static _Atomic long g_hs_owner_last_tid;
static _Atomic unsigned long long g_hs_owner_futex;
void bd12_hitch_owner(long waiter_host_tid, long owner_host_tid, unsigned long long owner_rip)
{
    if (waiter_host_tid != atomic_load(&g_hs_tid)) return;   /* only the presenting thread's waits matter */
    atomic_store(&g_hs_owner, owner_host_tid);
    if (owner_host_tid) atomic_store(&g_hs_owner_last_tid, owner_host_tid);
    if (owner_rip) atomic_store(&g_hs_owner_rip, owner_rip);
}
static unsigned hs_key(const char *buf, ssize_t n, int primary)
{
    unsigned key = 513;
    if (n <= 0) return key;
    if (!strncmp(buf, "running", 7)) return 512;
    char *end;
    const long nr = strtol(buf, &end, 10);
    key = nr >= 0 && nr < 512 ? (unsigned)nr : 513;
    if (nr == 202 && primary) hs_note_futex(strtoull(end, NULL, 16));
    if (nr == 16 && key < 512) {   /* ioctl(fd, request, ...): the second argument */
        char *e2;
        strtoull(end, &e2, 16);
        const unsigned long long req = strtoull(e2, NULL, 16);
        key = 1024 + (unsigned)(req & 0xff);
    }
    return key;
}
static void *hitch_sampler(void *arg)
{
    (void)arg;
    char path[64], buf[160];
    long tid = 0, otid = 0;
    int fd = -1, ofd = -1;
    for (;;) {
        usleep(500);
        const long want_owner = atomic_load(&g_hs_owner);
        if (want_owner != otid) {
            if (ofd >= 0) close(ofd);
            otid = want_owner;
            ofd = -1;
            if (otid) {
                snprintf(path, sizeof(path), "/proc/self/task/%ld/syscall", otid);
                ofd = open(path, O_RDONLY);
            }
        }
        if (ofd >= 0) {
            const ssize_t on = pread(ofd, buf, sizeof(buf) - 1, 0);
            if (on > 0) buf[on] = 0;
            atomic_fetch_add_explicit(&g_hs_owner_hist[hs_key(buf, on, 0)], 1, memory_order_relaxed);
            if (on > 4 && !strncmp(buf, "202 ", 4)) atomic_store(&g_hs_owner_futex, strtoull(buf + 4, NULL, 16));
        }
        const long now_tid = atomic_load(&g_hs_tid);
        if (now_tid != tid) {
            if (fd >= 0) close(fd);
            tid = now_tid;
            snprintf(path, sizeof(path), "/proc/self/task/%ld/syscall", tid);
            fd = open(path, O_RDONLY);
        }
        if (fd < 0) continue;
        const ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
        if (n > 0) buf[n] = 0;
        atomic_fetch_add_explicit(&g_hs_hist[hs_key(buf, n, 1)], 1, memory_order_relaxed);
    }
    return NULL;
}
static const char *hs_name(unsigned key, char *tmp, size_t n)
{
    switch (key) {
    case 0: return "read"; case 1: return "write"; case 7: return "poll"; case 17: return "pread";
    case 35: return "nanosleep"; case 202: return "futex"; case 230: return "clock_nanosleep";
    case 232: return "epoll_wait"; case 271: return "ppoll"; case 9: return "mmap"; case 11: return "munmap";
    case 28: return "madvise"; case 24: return "sched_yield"; case 512: return "running"; case 513: return "?";
    default:
        if (key >= 1024) snprintf(tmp, n, "ioctl:0x%x", key - 1024); else snprintf(tmp, n, "sys%u", key);
        return tmp;
    }
}

void bd12_hitch_present(void)
{
    static int64_t threshold_ns = -1;
    if (threshold_ns < 0) {
        const char *v = getenv("BEER_BD12_HITCH");
        threshold_ns = v && *v ? (int64_t)strtol(v, NULL, 10) * 1000000 : 0;
    }
    if (!threshold_ns) return;
    static int sampler_on = -1;
    static uint32_t hs_last[HS_KEYS], hs_addr_last[HS_ADDRS], hs_owner_last[HS_KEYS];
    if (sampler_on < 0) {
        sampler_on = getenv("BEER_BD12_HITCH_SYSCALL") != NULL;
        pthread_t t;
        if (sampler_on && pthread_create(&t, NULL, hitch_sampler, NULL) == 0) pthread_detach(t); else sampler_on = 0;
    }
    if (sampler_on) atomic_store(&g_hs_tid, (long)syscall(SYS_gettid));
    static uint64_t last, frame, ns[BD12_PROF_COUNT], calls[BD12_PROF_COUNT], read_bytes;
    const uint64_t now = bd12_prof_now();
    const uint64_t io = self_read_bytes();
    uint64_t wait_max = 0, wait_handle = 0, wait_caller = 0;
    const uint64_t waited = beer_thread_wait_stats ? beer_thread_wait_stats(&wait_max, &wait_handle, &wait_caller) : 0;
    static uint64_t counters[6], tns[BD12_PROF_COUNT], tcalls[BD12_PROF_COUNT], tcpu;
    uint64_t now_counters[6];
    thread_counters(now_counters);
    uint64_t cpu_now;
    {   /* this thread's exact CPU time (the /proc tick counters are 10 ms steps) */
        struct timespec cts;
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cts);
        cpu_now = (uint64_t)cts.tv_sec * 1000000000ull + (uint64_t)cts.tv_nsec;
    }
    ++frame;
    if (last && (int64_t)(now - last) > threshold_ns) {
        static const char *names[] = { "execute", "submit", "pso", "resolve", "fence-wait", "finish", "present",
                                       "heap-create", "heap-destroy", "alloc-set", "update-sets", "submit-lock",
                                       "vk-submit", "reap", "list-finish", "resource-create", "view-create", "descriptor-copy", "pso-vk" };
        {   extern uint64_t g_bd12_render_tid;
            fprintf(stderr, "[HITCH] frame %llu took %.1f ms (ends at %.6f s monotonic, render tid %llu):",
                    (unsigned long long)frame, (now - last) / 1e6, now / 1e9, (unsigned long long)g_bd12_render_tid);
        }
        for (int i = 0; i < BD12_PROF_COUNT; ++i) {
            /* BEER_BD12_PROF resets the counters every 2 s: a smaller value means a reset, count from zero. */
            const uint64_t dn = g_bd12_prof_ns[i] >= ns[i] ? g_bd12_prof_ns[i] - ns[i] : g_bd12_prof_ns[i];
            const uint64_t dc = g_bd12_prof_calls[i] >= calls[i] ? g_bd12_prof_calls[i] - calls[i] : g_bd12_prof_calls[i];
            if (dn >= 1000000 || (i == BD12_PROF_PSO && dc) || (i == BD12_PROF_HEAP_CREATE && dc) ||
                (i == BD12_PROF_RESOURCE && dc))
                fprintf(stderr, " %s=%.1fms/%llu", names[i], dn / 1e6, (unsigned long long)dc);
        }
        {   static const char *const kinds[] = { "?", "handle", "multi", "sleep", "cv", "cs", "srw-ex", "srw-sh",
                                                "address", "iocp", "delay" };
            const uint32_t k = beer_thread_wait_kind ? beer_thread_wait_kind() : 0;
            fprintf(stderr, " waited=%.1fms (longest %.1fms %s on %llx from 0x%llx)", waited / 1e6, wait_max / 1e6,
                    kinds[k < sizeof(kinds) / sizeof(*kinds) ? k : 0], (unsigned long long)wait_handle,
                    (unsigned long long)wait_caller);
        }
        fprintf(stderr, " thread: user=%llums sys=%llums minflt=%llu majflt=%llu csw=%llu/%llu",
                (unsigned long long)((now_counters[2] - counters[2]) * 10), (unsigned long long)((now_counters[3] - counters[3]) * 10),
                (unsigned long long)(now_counters[0] - counters[0]), (unsigned long long)(now_counters[1] - counters[1]),
                (unsigned long long)(now_counters[4] - counters[4]), (unsigned long long)(now_counters[5] - counters[5]));
        fprintf(stderr, " heaps-live=%llu/%llu/%llu read=%lluKB",
                (unsigned long long)g_bd12_heap_live[BD12_HEAP_DEFAULT], (unsigned long long)g_bd12_heap_live[BD12_HEAP_UPLOAD],
                (unsigned long long)g_bd12_heap_live[BD12_HEAP_READBACK],
                (unsigned long long)((io >= read_bytes ? io - read_bytes : 0) >> 10));
        bd12_cprof_print(0);
        /* What this thread itself did: CPU time, and the BD12 sections it ran (the lists above cover every thread). */
        fprintf(stderr, " | this thread: cpu=%.1fms", (cpu_now - tcpu) / 1e6);
        for (int i = 0; i < BD12_PROF_COUNT; ++i) {
            const uint64_t dn = g_bd12_tprof_ns[i] - tns[i];
            if (dn >= 500000) fprintf(stderr, " %s=%.1fms/%llu", names[i], dn / 1e6,
                                      (unsigned long long)(g_bd12_tprof_calls[i] - tcalls[i]));
        }
        if (sampler_on) {   /* top sampled states of this frame (0.5 ms per sample) */
            fprintf(stderr, " | sampled:");
            uint32_t d[HS_KEYS];
            for (unsigned k = 0; k < HS_KEYS; ++k) d[k] = atomic_load(&g_hs_hist[k]) - hs_last[k];
            for (int top = 0; top < 4; ++top) {
                unsigned best = 0;
                for (unsigned k = 1; k < HS_KEYS; ++k) if (d[k] > d[best]) best = k;
                if (d[best] < 3) break;
                char tmp[24];
                fprintf(stderr, " %s=%.1fms", hs_name(best, tmp, sizeof(tmp)), d[best] * 0.5);
                d[best] = 0;
            }
            unsigned bi = HS_ADDRS;
            uint32_t bc = 2;
            for (unsigned i = 0; i < HS_ADDRS; ++i) {
                const uint32_t c = atomic_load(&g_hs_addr[i].count) - hs_addr_last[i];
                if (c > bc) { bc = c; bi = i; }
            }
            if (bi < HS_ADDRS) {
                hs_print_futex(" futex@", (unsigned long long)atomic_load(&g_hs_addr[bi].addr));
                fprintf(stderr, "=%.1fms", bc * 0.5);
            }
            uint32_t od[HS_KEYS], osum = 0;
            for (unsigned k = 0; k < HS_KEYS; ++k) { od[k] = atomic_load(&g_hs_owner_hist[k]) - hs_owner_last[k]; osum += od[k]; }
            if (osum >= 3) {   /* what the critical-section owner was doing while this thread waited for it */
                fprintf(stderr, " | cs-owner(tid=%ld rip=0x%llx", atomic_load(&g_hs_owner_last_tid),
                        atomic_load(&g_hs_owner_rip));
                hs_print_futex(" futex=", (unsigned long long)atomic_load(&g_hs_owner_futex));
                fprintf(stderr, "):");
                for (int top = 0; top < 3; ++top) {
                    unsigned best = 0;
                    for (unsigned k = 1; k < HS_KEYS; ++k) if (od[k] > od[best]) best = k;
                    if (od[best] < 2) break;
                    char tmp[24];
                    fprintf(stderr, " %s=%.1fms", hs_name(best, tmp, sizeof(tmp)), od[best] * 0.5);
                    od[best] = 0;
                }
            }
        }
        fputc('\n', stderr);
    }
    if (sampler_on) for (unsigned k = 0; k < HS_KEYS; ++k) hs_last[k] = atomic_load(&g_hs_hist[k]);
    if (sampler_on) for (unsigned k = 0; k < HS_KEYS; ++k) hs_owner_last[k] = atomic_load(&g_hs_owner_hist[k]);
    if (sampler_on) for (unsigned i = 0; i < HS_ADDRS; ++i) hs_addr_last[i] = atomic_load(&g_hs_addr[i].count);
    last = now;
    tcpu = cpu_now;
    memcpy(tns, g_bd12_tprof_ns, sizeof(tns));
    memcpy(tcalls, g_bd12_tprof_calls, sizeof(tcalls));
    memcpy(counters, now_counters, sizeof(counters));
    memcpy(ns, g_bd12_prof_ns, sizeof(ns));
    bd12_cprof_print(-1);
    memcpy(calls, g_bd12_prof_calls, sizeof(calls));
    read_bytes = io;
}

void bd12_prof_report(void)
{
    bd12_report_drops();
    static int enabled = -1;
    static uint64_t last;
    static int sampling;
    if (enabled < 0) {
        enabled = getenv("BEER_BD12_PROF") != NULL;
        sampling = getenv("BEER_BD12_SAMPLE") != NULL;
        if (sampling) sample_start();
    }
    if (!enabled && !sampling) return;
    const uint64_t now = bd12_prof_now();
    if (!last) last = now;
    if (now - last < 2000000000ull) return;
    static const char *names[] = { "execute", "submit", "pso", "resolve",
                                   "fence-wait", "finish", "present", "heap-create", "heap-destroy",
                                   "alloc-set", "update-sets", "submit-lock", "vk-submit", "reap", "list-finish", "resource-create", "view-create", "descriptor-copy", "pso-vk" };
    fprintf(stderr, "[BD12 PROF] %llu ms window:", (unsigned long long)((now - last) / 1000000));
    for (int i = 0; i < BD12_PROF_COUNT; ++i) {
        fprintf(stderr, " %s=%llums/%llu", names[i],
                (unsigned long long)(g_bd12_prof_ns[i] / 1000000),
                (unsigned long long)g_bd12_prof_calls[i]);
        g_bd12_prof_ns[i] = g_bd12_prof_calls[i] = 0;
    }
    fprintf(stderr, " barriers=%llu full=%llu render-passes=%llu",
            (unsigned long long)g_bd12_cmd_counts[BD12_COUNT_BARRIER], (unsigned long long)g_bd12_cmd_counts[3],
            (unsigned long long)g_bd12_cmd_counts[BD12_COUNT_RENDER_PASS]);
    g_bd12_cmd_counts[BD12_COUNT_BARRIER] = g_bd12_cmd_counts[3] = g_bd12_cmd_counts[BD12_COUNT_RENDER_PASS] = 0;
    {
        extern uint64_t g_bd12_mirror_prof[3];
        const uint64_t ns = __atomic_exchange_n(&g_bd12_mirror_prof[0], 0, __ATOMIC_RELAXED);
        const uint64_t calls = __atomic_exchange_n(&g_bd12_mirror_prof[1], 0, __ATOMIC_RELAXED);
        const uint64_t slots = __atomic_exchange_n(&g_bd12_mirror_prof[2], 0, __ATOMIC_RELAXED);
        if (calls) fprintf(stderr, " mirror-write=%llums/%llu (%llu slots)", (unsigned long long)(ns / 1000000),
                           (unsigned long long)calls, (unsigned long long)slots);
    }
    {
        extern uint64_t g_bd12_qop_counts[5];
        uint64_t c[5];
        for (int i = 0; i < 5; ++i) c[i] = __atomic_exchange_n(&g_bd12_qop_counts[i], 0, __ATOMIC_RELAXED);
        fprintf(stderr, " queue-ops(exec=%llu signal=%llu signal-after-exec=%llu wait=%llu present=%llu)",
                (unsigned long long)c[0], (unsigned long long)c[1], (unsigned long long)c[2], (unsigned long long)c[3],
                (unsigned long long)c[4]);
    }
    {
        uint64_t c[3];
        for (int i = 0; i < 3; ++i) c[i] = __atomic_exchange_n(&g_bd12_rt_set_counts[i], 0, __ATOMIC_RELAXED);
        if (c[0] + c[1] + c[2])
            fprintf(stderr, " rt-set-in-pass(same=%llu same-views=%llu other=%llu)", (unsigned long long)c[0],
                    (unsigned long long)c[1], (unsigned long long)c[2]);
    }
    { extern void bd12_full_sites_report(void); bd12_full_sites_report(); }
    bd12_cprof_print(1);
    fprintf(stderr, " heaps(default/upload/readback)=%llu/%llu/%llu live, %llu/%llu/%llu MiB",
            (unsigned long long)g_bd12_heap_live[BD12_HEAP_DEFAULT], (unsigned long long)g_bd12_heap_live[BD12_HEAP_UPLOAD],
            (unsigned long long)g_bd12_heap_live[BD12_HEAP_READBACK],
            (unsigned long long)(g_bd12_heap_bytes[BD12_HEAP_DEFAULT] >> 20),
            (unsigned long long)(g_bd12_heap_bytes[BD12_HEAP_UPLOAD] >> 20),
            (unsigned long long)(g_bd12_heap_bytes[BD12_HEAP_READBACK] >> 20));
    {
        extern uint64_t g_beer_vm_live_bytes;
        struct mallinfo2 mi = mallinfo2();
        fprintf(stderr, " vm-live=%lluMiB malloc-arena=%lluMiB malloc-mmap=%lluMiB",
                (unsigned long long)(g_beer_vm_live_bytes >> 20),
                (unsigned long long)((unsigned long long)mi.arena >> 20),
                (unsigned long long)((unsigned long long)mi.hblkhd >> 20));
    }
    {
        fprintf(stderr, " root-changes gfx(const=%llu va=%llu table=%llu) cs(const=%llu va=%llu table=%llu)",
                (unsigned long long)__atomic_exchange_n(&g_bd12_root_changes[0][0], 0, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_exchange_n(&g_bd12_root_changes[0][1], 0, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_exchange_n(&g_bd12_root_changes[0][2], 0, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_exchange_n(&g_bd12_root_changes[1][0], 0, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_exchange_n(&g_bd12_root_changes[1][1], 0, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_exchange_n(&g_bd12_root_changes[1][2], 0, __ATOMIC_RELAXED));
        extern uint64_t g_bd12_dheap_stats[4];
        fprintf(stderr, " descriptor-heaps(created=%llu visible=%llu destroyed=%llu %llums)",
                (unsigned long long)__atomic_exchange_n(&g_bd12_dheap_stats[0], 0, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_exchange_n(&g_bd12_dheap_stats[1], 0, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_exchange_n(&g_bd12_dheap_stats[2], 0, __ATOMIC_RELAXED),
                (unsigned long long)(__atomic_exchange_n(&g_bd12_dheap_stats[3], 0, __ATOMIC_RELAXED) / 1000000));
        extern uint64_t g_bd12_resolve_cache_stats[4];
        fprintf(stderr, " resolve-cache hit=%llu miss(new=%llu state=%llu descriptors=%llu)",
                (unsigned long long)__atomic_exchange_n(&g_bd12_resolve_cache_stats[0], 0, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_exchange_n(&g_bd12_resolve_cache_stats[1], 0, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_exchange_n(&g_bd12_resolve_cache_stats[2], 0, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_exchange_n(&g_bd12_resolve_cache_stats[3], 0, __ATOMIC_RELAXED));
        uint64_t views, pinned;
        bd12_view_stats(&views, &pinned);
        fprintf(stderr, " buffer-views=%llu pinned=%llu fences-live=%llu released=%llu (release-calls=%llu completed-calls=%llu)",
                (unsigned long long)views, (unsigned long long)pinned,
                (unsigned long long)__atomic_load_n(&g_bd12_fences_live, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_load_n(&g_bd12_fences_released, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_load_n(&g_bd12_fence_release_calls, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_load_n(&g_bd12_fence_completed_calls, __ATOMIC_RELAXED));
    }
    fputc('\n', stderr);
    bd12_gpuprof_report();
    if (sampling) sample_report();
    last = now;
}


/* VRAM diagnostics for the DXGI log: DEFAULT-pool blocks, bytes in use, free bytes split into never-touched tails,
 * gaps between heaps (alignment heads and freed holes) and wholly empty blocks. */
void bd12_mem_pool_report(char *out, size_t size)
{
    out[0] = 0;
    BD12Device *device = g_stats_device;
    if (!device || !device->mem_pools) return;
    BD12MemPool *pool = device->mem_pools + BD12_HEAP_DEFAULT;
    uint64_t total = 0, used = 0, tail = 0, gaps = 0, empty = 0, small_gaps = 0, lost = 0;
    uint32_t blocks = 0, ranges = 0;
    pthread_mutex_lock(&pool->lock);
    for (size_t i = 0; i < pool->count; ++i) {
        const BD12MemBlock *b = pool->blocks[i];
        ++blocks;
        total += b->size;
        used += b->used;
        uint64_t free_total = 0;
        for (uint32_t k = 0; k < b->free_count; ++k) free_total += b->free[k].size;
        if (b->size > b->used + free_total) lost += b->size - b->used - free_total;   /* in no list: leaked */
        if (!b->used) { empty += b->size; continue; }
        tail += b->size - b->fresh;
        gaps += free_total;                       /* all free bytes in this partly used block */
        for (uint32_t k = 0; k < b->free_count && 0; ++k) {
            const MemRange r = b->free[k];
            const VkDeviceSize end = r.offset + r.size;
            const VkDeviceSize in_fresh = end <= b->fresh ? r.size : r.offset < b->fresh ? b->fresh - r.offset : 0;
            gaps += in_fresh;
            if (in_fresh && in_fresh < (1u << 20)) small_gaps += in_fresh;
            ++ranges;
        }
    }
    pthread_mutex_unlock(&pool->lock);
    snprintf(out, size, "default pool: %u blocks %llu MiB, used %llu MiB, gaps %llu MiB (%llu MiB in <1 MiB holes, "
             "%u ranges), untouched tails %llu MiB, empty blocks %llu MiB, LOST (in no free list) %llu MiB", blocks, (unsigned long long)(total >> 20),
             (unsigned long long)(used >> 20), (unsigned long long)(gaps >> 20), (unsigned long long)(small_gaps >> 20),
             ranges, (unsigned long long)(tail >> 20), (unsigned long long)(empty >> 20), (unsigned long long)(lost >> 20));
}


/* The manager's resource monitor ({"cmd":"monitor"}, platform/beer_control.c): a JSON object of everything BD12
 * accounts for. Only reads counters; the DEFAULT-pool walk uses trylock so a game thread allocating is never kept
 * waiting (the previous numbers are reported instead). */
/* Weak: the standalone BD12 tests link the core without the COM layer and the ray tracing pipelines. */
extern uint64_t g_bd12_reserved_stats[4] __attribute__((weak)), g_bd12_qop_counts[5] __attribute__((weak));
extern uint64_t g_bd12_rt_totals[2] __attribute__((weak));
extern uint64_t g_bd12_dheap_stats[4];
static const uint64_t mon_zero[5];
extern uint64_t g_beer_vm_live_bytes __attribute__((weak));
size_t bd12_monitor_json(char *out, size_t size)
{
    static const char *const names[BD12_MON_COUNT] = { "textures", "render_targets", "depth", "storage_images",
                                                      "streamed_textures", "buffers", "upload", "readback",
                                                      "streamed_buffers", "raytracing", "internal" };
#define LD(x) ((unsigned long long)__atomic_load_n(&(x), __ATOMIC_RELAXED))
    size_t n = (size_t)snprintf(out, size, "{\"api\":\"bd12\",\"categories\":{");
    for (int i = 0; i < BD12_MON_COUNT && n < size; ++i)
        n += (size_t)snprintf(out + n, size - n, "%s\"%s\":[%llu,%llu]", i ? "," : "", names[i],
                              LD(g_bd12_mon_bytes[i]), LD(g_bd12_mon_count[i]));
    static uint64_t pool[5];   /* blocks, total, used, free inside used blocks, empty blocks */
    BD12Device *device = g_stats_device;
    if (device && device->mem_pools) {
        BD12MemPool *p = device->mem_pools + BD12_HEAP_DEFAULT;
        if (pthread_mutex_trylock(&p->lock) == 0) {
            uint64_t blocks = 0, total = 0, used = 0, gaps = 0, empty = 0;
            for (size_t i = 0; i < p->count; ++i) {
                const BD12MemBlock *b = p->blocks[i];
                ++blocks;
                total += b->size;
                used += b->used;
                if (!b->used) { empty += b->size; continue; }
                gaps += b->size - b->used;
            }
            pthread_mutex_unlock(&p->lock);
            pool[0] = blocks; pool[1] = total; pool[2] = used; pool[3] = gaps; pool[4] = empty;
        }
    }
    uint64_t views = 0, pinned = 0;
    bd12_view_stats(&views, &pinned);
    const uint64_t *reserved = g_bd12_reserved_stats ? g_bd12_reserved_stats : mon_zero;
    const uint64_t *qop = g_bd12_qop_counts ? g_bd12_qop_counts : mon_zero;
    const uint64_t *rt = g_bd12_rt_totals ? g_bd12_rt_totals : mon_zero;
    uint64_t budget = 0, usage = 0, shared_budget = 0, shared_usage = 0;
    beer_vulkan_memory_budget_shared(&budget, &usage, &shared_budget, &shared_usage);
    if (n < size)
        n += (size_t)snprintf(out + n, size - n,
            "},\"heaps\":{\"bytes\":[%llu,%llu,%llu],\"live\":[%llu,%llu,%llu]},"
            "\"driver\":{\"blocks\":[%llu,%llu],\"dedicated\":[%llu,%llu,%llu],\"rebar\":%llu},"
            "\"owned\":%llu,\"placed\":%llu,"
            "\"pool\":{\"blocks\":%llu,\"total\":%llu,\"used\":%llu,\"free\":%llu,\"empty\":%llu},"
            "\"reserved\":{\"resources\":%llu,\"bytes\":%llu,\"tile_heaps\":%llu,\"tile_bytes\":%llu},"
            "\"budget\":{\"local\":%llu,\"local_used\":%llu,\"shared\":%llu,\"shared_used\":%llu},"
            "\"pipelines\":%llu,\"fences\":%llu,\"views\":%llu,\"pinned_views\":%llu,"
            "\"descriptor_heaps\":[%llu,%llu,%llu],"
            "\"totals\":{\"draws\":%llu,\"dispatches\":%llu,\"barriers\":%llu,\"render_passes\":%llu,"
            "\"executes\":%llu,\"signals\":%llu,\"waits\":%llu,\"presents\":%llu,\"rays\":%llu,\"ray_dispatches\":%llu},"
            "\"as_quarantine\":[%llu,%llu],\"as_zombies\":%llu,\"guest_vm\":%llu}",
            LD(g_bd12_heap_bytes[BD12_HEAP_DEFAULT]), LD(g_bd12_heap_bytes[BD12_HEAP_UPLOAD]),
            LD(g_bd12_heap_bytes[BD12_HEAP_READBACK]), LD(g_bd12_heap_live[BD12_HEAP_DEFAULT]),
            LD(g_bd12_heap_live[BD12_HEAP_UPLOAD]), LD(g_bd12_heap_live[BD12_HEAP_READBACK]),
            LD(g_bd12_block_bytes[1]), LD(g_bd12_block_bytes[2]),
            LD(g_bd12_dedicated_bytes[BD12_HEAP_DEFAULT]), LD(g_bd12_dedicated_bytes[BD12_HEAP_UPLOAD]),
            LD(g_bd12_dedicated_bytes[BD12_HEAP_READBACK]), LD(g_bd12_rebar_bytes),
            LD(g_bd12_mon_owned_bytes), LD(g_bd12_mon_placed_bytes),
            (unsigned long long)pool[0], (unsigned long long)pool[1], (unsigned long long)pool[2],
            (unsigned long long)pool[3], (unsigned long long)pool[4],
            LD(reserved[0]), LD(reserved[1]), LD(reserved[2]), LD(reserved[3]),
            (unsigned long long)budget, (unsigned long long)usage, (unsigned long long)shared_budget,
            (unsigned long long)shared_usage,
            LD(g_bd12_live_pipelines), LD(g_bd12_fences_live), (unsigned long long)views, (unsigned long long)pinned,
            LD(g_bd12_dheap_stats[0]), LD(g_bd12_dheap_stats[1]), LD(g_bd12_dheap_stats[2]),
            LD(g_bd12_mon_draws), LD(g_bd12_mon_dispatches), LD(g_bd12_cmd_counts[BD12_COUNT_BARRIER]),
            LD(g_bd12_cmd_counts[BD12_COUNT_RENDER_PASS]), LD(qop[0]), LD(qop[1]),
            LD(qop[3]), LD(qop[4]), LD(rt[1]), LD(rt[0]),
            LD(g_asq_bytes), LD(g_asq_count), LD(g_zombie_live),
            &g_beer_vm_live_bytes ? LD(g_beer_vm_live_bytes) : 0ull);
#undef LD
    return n < size ? n : size - 1;
}
