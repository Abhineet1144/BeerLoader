#define _GNU_SOURCE
#include <stdio.h>
#include "bd12.h"


#include <stdlib.h>
#include <string.h>

/* D3D12_RESOURCE_STATES -> synchronization2 ------------------------------ */

#define BD12_ALL_SHADER_STAGES                                               \
    (VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |                                 \
     VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT |                   \
     VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT |                \
     VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT |                               \
     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |                               \
     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT)
#define BD12_NON_PIXEL_STAGES \
    (BD12_ALL_SHADER_STAGES & ~VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT)
#define BD12_SHADER_READ                                                     \
    (VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |    \
     VK_ACCESS_2_SHADER_STORAGE_READ_BIT)
#define BD12_WRITE_ACCESS                                                    \
    (VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |                                  \
     VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |                                \
     VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |                        \
     VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT |         \
     VK_ACCESS_2_SHADER_WRITE_BIT)

/* Task and mesh shaders read and write resources like the other pre-rasterization stages, so every state a shader
 * accesses covers them too. Their stage bits are valid only when the device enabled mesh shaders. */
static VkPipelineStageFlags2 bd12_mesh_stages(void)
{
    static int cached = -1;
    if (cached < 0) {
        const BeerVulkanModern *m = beer_vulkan_modern();
        cached = m && m->mesh_shader_tier ? 1 : 0;
    }
    return cached ? (VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT) : 0;
}
/* Ray-tracing shaders (DispatchRays) write UAVs too; their stage bit is valid only with VK_KHR_ray_tracing_pipeline. */
static VkPipelineStageFlags2 bd12_rt_stages(void)
{
    static int cached = -1;
    if (cached < 0) cached = beer_vulkan_ray_tracing_enabled() ? 1 : 0;
    return cached ? VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR : 0;
}

/* Every stage this device can run except DRAW_INDIRECT: what ALL_COMMANDS means to a barrier that leaves the
 * indirect-argument read to bd12_cmd_indirect_sync (bd12_device.c). */
VkPipelineStageFlags2 bd12_all_stages_no_indirect(void)
{
    VkPipelineStageFlags2 s = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT |
                              BD12_ALL_SHADER_STAGES | bd12_mesh_stages() | bd12_rt_stages() |
                              VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    if (beer_vulkan_ray_tracing_enabled()) s |= VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    const BeerVulkanModern *m = beer_vulkan_modern();
    if (m && m->vrs_tier >= 2) s |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
    return s;
}

void bd12_state_sync(uint32_t state, int is_source,
                     VkPipelineStageFlags2 *stage, VkAccessFlags2 *access)
{
    VkPipelineStageFlags2 s = 0;
    VkAccessFlags2 a = 0;
    /* Acceleration-structure builds read their inputs (vertices, indices, instance descriptions: shader-resource or
     * generic-read state) and write the structures (unordered access, synchronised with UAV barriers), so with ray
     * tracing on those states include the build stage and acceleration-structure access, as in vkd3d-proton. The
     * application's own barriers then order builds, and independent builds may overlap. */
    static int rt = -1;
    if (rt < 0) rt = beer_vulkan_ray_tracing_enabled() ? 1 : 0;
    if (rt && (state & 0x400000u)) {                       /* RAYTRACING_ACCELERATION_STRUCTURE */
        s |= VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | BD12_ALL_SHADER_STAGES | bd12_rt_stages();
        a |= VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    }
    if (rt && (state & (BD12_STATE_UNORDERED_ACCESS | BD12_STATE_NON_PIXEL_SHADER_RESOURCE |
                        BD12_STATE_VERTEX_AND_CONSTANT_BUFFER | BD12_STATE_INDEX_BUFFER))) {
        s |= VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        a |= VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        if (state & BD12_STATE_UNORDERED_ACCESS) a |= VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    }
    if (state == BD12_STATE_COMMON) {
        s = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        a = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    }
    if (state & BD12_STATE_VERTEX_AND_CONSTANT_BUFFER) {
        /* Root CBVs are read through their GPU address (root push: PhysicalStorageBuffer loads), which is
         * SHADER_READ, not UNIFORM_READ; vkd3d-proton adds it for its raw-VA root CBVs too. Without it a
         * COPY_DEST -> CONSTANT_BUFFER transition did not make the copied constants visible to those loads: RE8's
         * RT compute looped on a stale zero count (`i > count - 1`) until the GPU timed out (Xid 109). */
        s |= VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | BD12_ALL_SHADER_STAGES | bd12_mesh_stages() | bd12_rt_stages();
        a |= VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT |
             VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT;
    }
    if (state & BD12_STATE_INDEX_BUFFER) {
        s |= VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT;
        a |= VK_ACCESS_2_INDEX_READ_BIT;
    }
    if (state & BD12_STATE_RENDER_TARGET) {
        s |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        a |= VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
             VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    }
    if (state & BD12_STATE_UNORDERED_ACCESS) {
        /* ClearUnorderedAccessView* is a UAV write too, recorded as a transfer fill/clear: the state covers it so the
         * application's transitions and UAV barriers order clears (bd12_extra.c) without a drain of their own. */
        s |= BD12_ALL_SHADER_STAGES | bd12_mesh_stages() | bd12_rt_stages() | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        a |= VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
             VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
    }
    if (state & (BD12_STATE_DEPTH_WRITE | BD12_STATE_DEPTH_READ | BD12_STATE_DEPTH_READ_STENCIL_WRITE)) {
        s |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
             VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        a |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        if (state & (BD12_STATE_DEPTH_WRITE | BD12_STATE_DEPTH_READ_STENCIL_WRITE))
            a |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    if (state & BD12_STATE_NON_PIXEL_SHADER_RESOURCE) {
        /* + ray-tracing stages: hit and miss shaders read these resources too (a transition to this state before
         * DispatchRays did not make the pipeline wait for the writer). */
        s |= BD12_NON_PIXEL_STAGES | bd12_mesh_stages() | bd12_rt_stages();
        a |= BD12_SHADER_READ;
    }
    if (state & BD12_STATE_PIXEL_SHADER_RESOURCE) {
        s |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        a |= BD12_SHADER_READ;
    }
    if (state & BD12_STATE_STREAM_OUT) {
        s |= VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        a |= VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    }
    if (state & BD12_STATE_INDIRECT_ARGUMENT) {
        s |= VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
        a |= VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
    }
    if (state & BD12_STATE_COPY_DEST) {
        s |= VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        a |= VK_ACCESS_2_TRANSFER_WRITE_BIT;
    }
    if (state & BD12_STATE_COPY_SOURCE) {
        s |= VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        a |= VK_ACCESS_2_TRANSFER_READ_BIT;
    }
    if (state & BD12_STATE_SHADING_RATE_SOURCE) {
        /* Read by the rasterizer as a fragment shading rate attachment (VRS tier 2). */
        const BeerVulkanModern *m = beer_vulkan_modern();
        if (m && m->vrs_tier >= 2) {
            s |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
            a |= VK_ACCESS_2_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR;
        } else {
            s |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
            a |= BD12_SHADER_READ;
        }
    }
    if (state & (BD12_STATE_RESOLVE_DEST | BD12_STATE_RESOLVE_SOURCE)) {
        s |= VK_PIPELINE_STAGE_2_RESOLVE_BIT;
        a |= VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
    }
    /* A source scope only needs to make writes available; reads need an
     * execution dependency alone. */
    if (is_source) a &= BD12_WRITE_ACCESS;
    *stage = s;
    *access = a;
}

/* Allocators and lists ------------------------------------------------------ */

static uint32_t g_families[3], g_family_count;
static void families_init(void)
{
    const uint32_t all[3] = { beer_vulkan_queue_family(), beer_vulkan_compute_family(), beer_vulkan_copy_family() };
    uint32_t n = 1;
    g_families[0] = all[0];
    for (uint32_t i = 1; i < 3; ++i) if (all[i] != all[0]) g_families[n++] = all[i];
    g_family_count = n;
}
static pthread_once_t g_families_once = PTHREAD_ONCE_INIT;
uint32_t bd12_family_count(void) { pthread_once(&g_families_once, families_init); return g_family_count; }
const uint32_t *bd12_families(void) { pthread_once(&g_families_once, families_init); return g_families; }

/* A compute-only queue has no graphics stages, a copy queue only transfers. A mask left empty waits for (or blocks)
 * everything instead: D3D12 allows only compute (copy) states on these lists, so this is a fallback, not the usual path. */
static void family_sync(int family, VkPipelineStageFlags2 *stage, VkAccessFlags2 *access)
{
    if (!*stage) return;
    if (family == BD12_FAMILY_COPY) {
        const VkPipelineStageFlags2 kept = *stage & (VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT | VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT |
            VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_HOST_BIT |
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
        *stage = kept ? kept : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        *access = kept ? *access & (VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT |
                                    VK_ACCESS_2_HOST_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT)
                       : VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        return;
    }
    const VkPipelineStageFlags2 allowed = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT | VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT |
        VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT |
        VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT | VK_PIPELINE_STAGE_2_HOST_BIT |
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR |
        VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    const VkAccessFlags2 graphics = VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT |
        VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_2_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR;
    const VkPipelineStageFlags2 kept = *stage & allowed;
    if (kept) { *stage = kept; *access &= ~graphics; return; }
    *stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    *access = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
}

void bd12_cmd_pipeline_barrier(BD12CmdList *list, const VkDependencyInfo *dependency)
{
    if (!list->allocator || !list->allocator->family || dependency->memoryBarrierCount > 4 ||
        dependency->bufferMemoryBarrierCount > 4 || dependency->imageMemoryBarrierCount > 32) {
        list->device->vk.CmdPipelineBarrier2(list->command_buffer, dependency);
        return;
    }
    VkMemoryBarrier2 memory[4];
    VkBufferMemoryBarrier2 buffers[4];
    VkImageMemoryBarrier2 images[32];
    VkDependencyInfo d = *dependency;
#define FILTER(array, source, n) \
    for (uint32_t i = 0; i < (n); ++i) { \
        (array)[i] = (source)[i]; \
        family_sync(list->allocator->family, &(array)[i].srcStageMask, &(array)[i].srcAccessMask); \
        family_sync(list->allocator->family, &(array)[i].dstStageMask, &(array)[i].dstAccessMask); \
    }
    FILTER(memory, d.pMemoryBarriers, d.memoryBarrierCount)
    FILTER(buffers, d.pBufferMemoryBarriers, d.bufferMemoryBarrierCount)
    FILTER(images, d.pImageMemoryBarriers, d.imageMemoryBarrierCount)
#undef FILTER
    d.pMemoryBarriers = memory;
    d.pBufferMemoryBarriers = buffers;
    d.pImageMemoryBarriers = images;
    list->device->vk.CmdPipelineBarrier2(list->command_buffer, &d);
}

BD12CmdAllocator *bd12_cmd_allocator_create(BD12Device *device)
{
    return bd12_cmd_allocator_create_for(device, BD12_FAMILY_GRAPHICS);
}
BD12CmdAllocator *bd12_cmd_allocator_create_for(BD12Device *device, int family)
{
    BD12CmdAllocator *allocator = calloc(1, sizeof(*allocator));
    if (!allocator) return NULL;
    allocator->device = device;
    const uint32_t index = family == BD12_FAMILY_COMPUTE ? device->compute_family :
                           family == BD12_FAMILY_COPY ? device->copy_family : device->queue_family;
    allocator->family = index != device->queue_family ? family : BD12_FAMILY_GRAPHICS;
    VkCommandPoolCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = index
    };
    if (device->vk.CreateCommandPool(device->device, &info, NULL,
                                     &allocator->pool) != VK_SUCCESS) {
        free(allocator);
        return NULL;
    }
    return allocator;
}

void bd12_cmd_allocator_destroy(BD12CmdAllocator *allocator)
{
    if (!allocator) return;
    BD12Device *device = allocator->device;
    for (uint32_t i = 0; i < allocator->descriptor_pool_count; ++i)
        device->vk.DestroyDescriptorPool(device->device,
                                         allocator->descriptor_pools[i], NULL);
    free(allocator->descriptor_pools);
    for (uint32_t i = 0; i < allocator->scratch_count; ++i)
        bd12_buffer_destroy(allocator->scratch[i]);
    free(allocator->scratch);
    bd12_set_cache_free(allocator);
    device->vk.DestroyCommandPool(device->device, allocator->pool, NULL);
    free(allocator);
}

int bd12_cmd_allocator_reset(BD12CmdAllocator *allocator)
{
    BD12Device *device = allocator->device;
    for (uint32_t i = 0; i < allocator->descriptor_pool_count; ++i)
        device->vk.ResetDescriptorPool(device->device,
                                       allocator->descriptor_pools[i], 0);
    allocator->descriptor_pool_current = 0;
    bd12_set_cache_clear(allocator);
    allocator->scratch_current = 0;
    allocator->scratch_offset = 0;
    return device->vk.ResetCommandPool(device->device, allocator->pool, 0) ==
           VK_SUCCESS;
}

int bd12_cmd_append_segment(BD12CmdList *list)
{
    /* A new primary command buffer starts with no bound graphics state, but the
     * list-level tracker still believes the previous buffer's pipeline, vertex
     * and index buffers, viewport, scissor and dynamic state are bound. Draws
     * recorded after a segment split would otherwise run with nothing bound,
     * so force a full rebind on the next draw. */
    list->gfx.dirty = BD12_DIRTY_ALL;
    /* A new command buffer has no push constants: push the root arguments again. */
    bd12_cmd_invalidate_bindings(list);
    /* Segments already allocated by a previous recording of this list are
     * reused. The command pool is reset by the owning D3D12 allocator, so
     * reallocating here leaked one primary command buffer per segment per
     * frame and eventually exhausted the pool. */
    if (list->command_buffer_count < list->command_buffer_allocated) {
        list->command_buffer = list->command_buffers[list->command_buffer_count];
        ++list->command_buffer_count;
        return 1;
    }
    if (list->command_buffer_count == list->command_buffer_capacity) {

        uint32_t capacity = list->command_buffer_capacity ?
                            list->command_buffer_capacity * 2 : 4;
        VkCommandBuffer *buffers = realloc(list->command_buffers,
                                           capacity * sizeof(*buffers));
        if (!buffers) return 0;
        list->command_buffers = buffers;
        list->command_buffer_capacity = capacity;
    }
    VkCommandBufferAllocateInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = list->allocator->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1
    };
    VkCommandBuffer command;
    if (list->device->vk.AllocateCommandBuffers(list->device->device, &info,
                                                &command) != VK_SUCCESS)
        return 0;
    list->command_buffers[list->command_buffer_count] = command;
    ++list->command_buffer_count;
    list->command_buffer_allocated = list->command_buffer_count;
    list->command_buffer = command;
    return 1;
}


BD12CmdList *bd12_cmd_list_create(BD12CmdAllocator *allocator)
{
    BD12CmdList *list = calloc(1, sizeof(*list));
    if (!list) return NULL;
    list->device = allocator->device;
    list->allocator = allocator;
    if (!bd12_cmd_append_segment(list)) {
        free(list->command_buffers);
        free(list);
        return NULL;
    }
    return list;
}

void bd12_cmd_list_destroy(BD12CmdList *list, BD12CmdAllocator *allocator)
{
    if (!list) return;
    static int inflight_check = -1;   /* BEER_BD12_INFLIGHT_CHECK=1 (diagnostic): lists freed before the GPU finished */
    if (inflight_check < 0) inflight_check = getenv("BEER_BD12_INFLIGHT_CHECK") != NULL;
    if (inflight_check && list->inflight_fence && bd12_fence_completed(list->inflight_fence) < list->inflight_serial) {
        static unsigned reports;
        if (reports++ < 32)
            fprintf(stderr, "[BD12 MQ] command list %p freed while its submission %llu is not finished (lane timeline at %llu)\n",
                    (void *)list, (unsigned long long)list->inflight_serial,
                    (unsigned long long)bd12_fence_completed(list->inflight_fence));
    }
    bd12_gpuprof_list_destroy(list);
    if (list->command_buffer_allocated)
        list->device->vk.FreeCommandBuffers(list->device->device,
            allocator->pool, list->command_buffer_allocated,
            list->command_buffers);

    free(list->command_buffers);
    free(list);
}

void bd12_cmd_record_flight_op(BD12CmdList *list, BD12FlightOpType type,
                               uint64_t pipeline_hash, uint64_t amount,
                               uint32_t width, uint32_t height, uint32_t depth)
{
    bd12_ckpt_mark(list, (uint32_t)type, amount, pipeline_hash, width, height, depth);
    bd12_gpuprof_mark(list, (uint32_t)type, pipeline_hash);
    BD12FlightOp *entry = &list->op_flight[list->op_count++ % BD12_FLIGHT_OPS];
    *entry = (BD12FlightOp){ pipeline_hash, amount, type, width, height, depth,
                             list->command_buffer_count - 1 };
}

int bd12_list_barrier_mode(void)
{
    static int mode = -1;
    if (mode >= 0) return mode;
    const char *v = getenv("BEER_BD12_LIST_BARRIER");
    if (v && !strcmp(v, "list")) mode = BD12_LIST_BARRIER_LIST;
    else if (v && !strcmp(v, "submit")) mode = BD12_LIST_BARRIER_SUBMIT;
    else if (v && !strcmp(v, "none")) mode = BD12_LIST_BARRIER_NONE;
    else {
        const BeerVulkanModern *m = beer_vulkan_modern();
        switch (m ? m->driver_id : 0) {
        case VK_DRIVER_ID_NVIDIA_PROPRIETARY:
        case VK_DRIVER_ID_AMD_PROPRIETARY:
        case VK_DRIVER_ID_AMD_OPEN_SOURCE:
        case VK_DRIVER_ID_MESA_RADV: mode = BD12_LIST_BARRIER_NONE; break;
        default: mode = BD12_LIST_BARRIER_SUBMIT; break;
        }
    }
    static const char *const names[] = { "none (driver orders submissions)", "one per submission",
                                         "one per command list" };
    fprintf(stderr, "[BD12] submission ordering barrier: %s\n", names[mode]);
    return mode;
}

int bd12_cmd_list_begin(BD12CmdList *list)
{
    list->command_buffer_count = 1;
    list->command_buffer = list->command_buffers[0];
    VkCommandBufferBeginInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = 0  /* D3D12 lists may be executed repeatedly */
    };
    if (list->device->vk.BeginCommandBuffer(list->command_buffer, &info) !=
        VK_SUCCESS)
        return 0;
    bd12_gpuprof_list_begin(list);
    if (bd12_list_barrier_mode() == BD12_LIST_BARRIER_LIST) {   /* D3D12 makes everything earlier work on the queue wrote visible to a command list (state decay and
         * promotion at ExecuteCommandLists boundaries). Every submission goes to one Vulkan queue, and a barrier's
         * first scope covers all earlier submissions on it, so this one barrier gives that ordering on the GPU
         * without chaining submissions through a semaphore wait. */
        const VkMemoryBarrier2 barrier = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT
        };
        const VkDependencyInfo dependency = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                              .pMemoryBarriers = &barrier };
        bd12_cmd_pipeline_barrier(list, &dependency);
    }
    memset(list->heaps, 0, sizeof(list->heaps));
    list->compute_pipeline = NULL;
    memset(&list->compute, 0, sizeof(list->compute));
    memset(&list->graphics, 0, sizeof(list->graphics));
    memset(list->resolve_cache, 0, sizeof(list->resolve_cache));   /* its sets came from the reset allocator */
    memset(list->resolve_cache_next, 0, sizeof(list->resolve_cache_next));
    bd12_cmd_invalidate_bindings(list);
    list->barrier_batching = 0;
    list->pass_query_count = 0;
    list->batch_image_count = 0;
    list->rt_writes = 0;
    memset(&list->batch_memory, 0, sizeof(list->batch_memory));
    memset(&list->gfx, 0, sizeof(list->gfx));
    memset(list->dispatch_flight, 0, sizeof(list->dispatch_flight));
    list->dispatch_count = 0;
    memset(list->op_flight, 0, sizeof(list->op_flight));
    list->op_count = 0;
    list->gfx.dirty = BD12_DIRTY_ALL;
    list->gfx.depth_bounds[1] = 1.0f;
    list->gfx.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    list->gfx.index_type = VK_INDEX_TYPE_UINT16;
    list->recording = 1;
    list->empty = 0;
    return 1;
}

int bd12_cmd_list_end(BD12CmdList *list)
{
    bd12_as_batch_flush(list);
    bd12_cmd_end_rendering(list);
    bd12_srv_dump_list_end(list);   /* BEER_BD12_SRV_DUMP */
    bd12_gpuprof_list_end(list);
    if (list->mon_draws) __atomic_add_fetch(&g_bd12_mon_draws, list->mon_draws, __ATOMIC_RELAXED);
    if (list->mon_dispatches) __atomic_add_fetch(&g_bd12_mon_dispatches, list->mon_dispatches, __ATOMIC_RELAXED);
    list->mon_draws = list->mon_dispatches = 0;
    list->recording = 0;
    return list->device->vk.EndCommandBuffer(list->command_buffer) == VK_SUCCESS;
}

/* Commands ----------------------------------------------------------------- */

void bd12_cmd_copy_buffer(BD12CmdList *list, BD12Buffer *dst,
                          VkDeviceSize dst_offset, BD12Buffer *src,
                          VkDeviceSize src_offset, VkDeviceSize size)
{
    if (dst->heap && dst->heap->type == BD12_HEAP_READBACK && getenv("BEER_BD12_RB_LOG"))
        fprintf(stderr, "[RB] buffer->readback bytes=%llu src_va=%llx+%llu\n",
                (unsigned long long)size, (unsigned long long)src->va,
                (unsigned long long)src_offset);
    if (dst->heap && dst->heap->type == BD12_HEAP_READBACK)
        bd12_capture_readback(dst, dst_offset, size, src->va + src_offset);
    bd12_cmd_end_rendering(list);
    VkBufferCopy region = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = size
    };
    /* The "hash" of a buffer copy says what kind of copy it is (BEER_BD12_GPU_PROF groups by it):
     * 0x<src heap><dst heap><src host-visible><dst host-visible><log2 size, 2 digits>, heap 1 default 2 upload
     * 3 readback 0 committed/other. */
    uint64_t kind_tag = 0;
    {
        uint32_t log2 = 0;
        while (log2 < 63 && (1ull << (log2 + 1)) <= size) ++log2;
        kind_tag = (uint64_t)(src->heap ? src->heap->type & 0xf : 0) << 20 | (uint64_t)(dst->heap ? dst->heap->type & 0xf : 0) << 16 |
                   (uint64_t)(src->cpu != NULL) << 12 | (uint64_t)(dst->cpu != NULL) << 8 | log2;
    }
    bd12_cmd_record_flight_op(list, BD12_FLIGHT_COPY_BUFFER, kind_tag, size, 0, 0, 0);
    list->device->vk.CmdCopyBuffer(list->command_buffer, src->buffer,
                                   dst->buffer, 1, &region);
}

/* Barrier batching ----------------------------------------------------------------------------------------- */

void bd12_cmd_barrier_flush(BD12CmdList *list)
{
    const int memory = list->batch_memory.srcStageMask != 0;
    if (!memory && !list->batch_image_count) return;
    bd12_cmd_end_rendering_only(list);
    VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = memory ? 1u : 0u,
        .pMemoryBarriers = &list->batch_memory,
        .imageMemoryBarrierCount = list->batch_image_count,
        .pImageMemoryBarriers = list->batch_images
    };
    g_bd12_cmd_counts[BD12_COUNT_BARRIER]++;
    bd12_cmd_pipeline_barrier(list, &dependency);
    list->batch_image_count = 0;
    memset(&list->batch_memory, 0, sizeof(list->batch_memory));
}

void bd12_cmd_barrier_batch_begin(BD12CmdList *list)
{
    list->barrier_batching = 1;
}

/* BEER_BD12_BARRIER_DEFER=1 (opt-in): a ResourceBarrier call's batch is not recorded when the call returns but kept
 * pending, so consecutive calls merge into one vkCmdPipelineBarrier2. It is recorded before the next command that
 * does GPU work (bd12_cmd_end_rendering, begin_draw_rendering, global barriers, list end). On NVIDIA every barrier
 * call costs ~1 us of GPU time whatever it holds (barrierbench); RDR2's D3D12 renderer makes ~2,450 calls per frame
 * for ~2,560 image barriers, its Vulkan renderer 316 calls for the same work. A second transition of an image already
 * in the batch still starts a new one (bd12_cmd_add_image_barrier), which keeps D3D12's in-order semantics. */
int g_bd12_defer_live = -1;
static int barrier_defer_enabled(void)
{
    if (g_bd12_defer_live >= 0) return g_bd12_defer_live;
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("BEER_BD12_BARRIER_DEFER");
        on = v && *v && strcmp(v, "0");
        if (on) fprintf(stderr, "[BD12] barriers deferred to the next GPU command (consecutive ResourceBarrier calls merge)\n");
    }
    return on;
}

void bd12_cmd_barrier_batch_end(BD12CmdList *list)
{
    if (!barrier_defer_enabled()) bd12_cmd_barrier_flush(list);
    list->barrier_batching = 0;
}

/* Phantom Blade Zero's fog reads stale ray-traced shadows although the application's image barrier covers them in stages
 * and accesses; a memory barrier right after DispatchRays cures it. Why is not known yet; these modes narrow it down
 * (control command gfx_rt_sync): 4 adds ray tracing writes -> shader reads to the application's own barrier, 5 repeats
 * the image barrier's own masks as a memory barrier. */
static void bd12_cmd_cover_rt_writes(BD12CmdList *list, const VkImageMemoryBarrier2 *b)
{
    const int mode = g_bd12_rt_sync_live;
    if (!list->rt_writes || (mode != 4 && mode != 5)) return;
    if (!(b->srcStageMask & VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR) ||
        !(b->srcAccessMask & VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)) return;
    if (mode == 4) {
        list->rt_writes = 0;
        bd12_cmd_add_memory_barrier(list, VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                    BD12_ALL_SHADER_STAGES | bd12_rt_stages(),
                                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    } else {
        bd12_cmd_add_memory_barrier(list, b->srcStageMask, b->srcAccessMask, b->dstStageMask, b->dstAccessMask);
    }
}

void bd12_cmd_add_image_barrier(BD12CmdList *list, const VkImageMemoryBarrier2 *barrier)
{
    bd12_cmd_cover_rt_writes(list, barrier);
    if (list->barrier_batching) {
        /* Transitions of one image within a dependency are unordered: a second one for the same image starts a
         * new batch, which keeps D3D12's in-order semantics. */
        int split = list->batch_image_count == 32;
        for (uint32_t i = 0; i < list->batch_image_count && !split; ++i)
            split = list->batch_images[i].image == barrier->image;
        if (split) bd12_cmd_barrier_flush(list);
        list->batch_images[list->batch_image_count++] = *barrier;
        return;
    }
    bd12_cmd_end_rendering(list);
    VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = barrier
    };
    g_bd12_cmd_counts[BD12_COUNT_BARRIER]++;
    bd12_cmd_pipeline_barrier(list, &dependency);
}

void bd12_cmd_add_memory_barrier(BD12CmdList *list, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                                 VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access)
{
    if (!src_stage) src_stage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
    VkMemoryBarrier2 *m = &list->batch_memory;
    if (!m->srcStageMask) m->sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    m->srcStageMask |= src_stage;
    m->srcAccessMask |= src_access;
    m->dstStageMask |= dst_stage;
    m->dstAccessMask |= dst_access;
    if (!list->barrier_batching) bd12_cmd_barrier_flush(list);
}

static void buffer_barrier(BD12CmdList *list, BD12Buffer *buffer,
                           VkPipelineStageFlags2 src_stage,
                           VkAccessFlags2 src_access,
                           VkPipelineStageFlags2 dst_stage,
                           VkAccessFlags2 dst_access)
{
    if (list->barrier_batching) {   /* buffers have no layout: one merged memory barrier covers them all */
        bd12_cmd_add_memory_barrier(list, src_stage, src_access, dst_stage, dst_access);
        return;
    }
    bd12_cmd_end_rendering(list);
    VkBufferMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buffer->buffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE
    };
    VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .bufferMemoryBarrierCount = 1,
        .pBufferMemoryBarriers = &barrier
    };
    g_bd12_cmd_counts[BD12_COUNT_BARRIER]++;
    bd12_cmd_pipeline_barrier(list, &dependency);
}

void bd12_cmd_transition_buffer(BD12CmdList *list, BD12Buffer *buffer,
                                uint32_t before, uint32_t after)
{
    if (before == after) return;
    VkPipelineStageFlags2 src_stage, dst_stage;
    VkAccessFlags2 src_access, dst_access;
    bd12_state_sync(before, 1, &src_stage, &src_access);
    bd12_state_sync(after, 0, &dst_stage, &dst_access);
    buffer_barrier(list, buffer, src_stage, src_access, dst_stage, dst_access);
}

void bd12_cmd_uav_barrier_buffer(BD12CmdList *list, BD12Buffer *buffer)
{
    VkPipelineStageFlags2 stage;
    VkAccessFlags2 access;
    bd12_state_sync(BD12_STATE_UNORDERED_ACCESS, 0, &stage, &access);
    /* A UAV barrier on an acceleration structure's buffer orders the builds that wrote it. */
    const VkAccessFlags2 written = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT |
        (beer_vulkan_ray_tracing_enabled() ? VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR : 0);
    buffer_barrier(list, buffer, stage, written, stage, access);
}

/* A UAV barrier without a resource, mapped as vkd3d-proton maps it: one memory barrier over the UNORDERED_ACCESS state,
 * i.e. every shader stage with generic SHADER_READ | SHADER_WRITE (which also covers a UAV write read back through an
 * SRV, texel or uniform path), plus acceleration-structure builds when ray tracing is on (scratch buffers and RTAS are
 * synchronised with UAV barriers). It used to be a full ALL_COMMANDS / MEMORY_READ|WRITE drain, ~370 per frame in RE9.
 * (A first attempt with only SHADER_STORAGE_READ/WRITE hung RE9, 2026-11-11.) BEER_BD12_UAV_BARRIER=full: the old drain. */
void bd12_cmd_uav_barrier_all(BD12CmdList *list)
{
    static int full = -1;
    if (full < 0) { const char *v = getenv("BEER_BD12_UAV_BARRIER"); full = v && !strcmp(v, "full"); }
    if (full) { bd12_cmd_global_barrier(list); return; }
    /* + transfer: UAV clears are transfer fills/clears (bd12_extra.c). */
    VkPipelineStageFlags2 stage = BD12_ALL_SHADER_STAGES | bd12_mesh_stages() | bd12_rt_stages() |
                                  VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    VkAccessFlags2 src = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   dst = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
    if (beer_vulkan_ray_tracing_enabled()) {
        stage |= VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        src |= VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        dst |= VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    }
    bd12_cmd_end_rendering(list);
    bd12_cmd_add_memory_barrier(list, stage, src, stage, dst);
}

void bd12_cmd_host_visibility(BD12CmdList *list, BD12Buffer *buffer)
{
    buffer_barrier(list, buffer,
                   VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT |
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                   VK_ACCESS_2_TRANSFER_WRITE_BIT |
                       VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
}

/* Compute pipelines ----------------------------------------------------------- */

BD12ComputePipeline *bd12_compute_pipeline_build(
    BD12Device *device, const uint32_t *spirv, size_t spirv_bytes,
    uint32_t push_bytes, VkDescriptorSetLayout set_layout,
    uint32_t bindless_words)
{
    BD12ComputePipeline *pipeline = calloc(1, sizeof(*pipeline));
    if (!pipeline) return NULL;
    pipeline->device = device;
    pipeline->push_bytes = push_bytes;
    pipeline->bindless_words = bindless_words;
    VkDescriptorSetLayout set_layouts[2] = { set_layout, VK_NULL_HANDLE };
    uint32_t set_layout_count = set_layout ? 1u : 0u;
    extern __thread uint32_t g_bd12_compute_root_push_bytes;   /* bd12_translate.c, root-signature pipelines */
    if (g_bd12_compute_root_push_bytes && set_layout) {
        pipeline->root_push_bytes = g_bd12_compute_root_push_bytes;
        set_layouts[1] = bd12_mirror_layout(device);
        if (!set_layouts[1]) goto fail;
        set_layout_count = 2;
        push_bytes = pipeline->root_push_bytes;
    } else if (bindless_words) {
        set_layouts[1] = bd12_mirror_layout(device);
        if (!set_layouts[1] || !set_layout) goto fail;
        set_layout_count = 2;
        push_bytes = bindless_words * 4;
    }
    pipeline->set_layout = set_layout;
    VkShaderModule module;
    const VkResult module_result = bd12_create_shader_module(device, spirv, spirv_bytes, &module);
    if (module_result != VK_SUCCESS)
        goto fail;
    VkPushConstantRange range = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .size = push_bytes
    };
    VkPipelineLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = push_bytes ? 1u : 0u,
        .pPushConstantRanges = &range,
        .setLayoutCount = set_layout_count,
        .pSetLayouts = set_layouts
    };
    if (!(pipeline->layout = bd12_shared_pipeline_layout(device, &layout_info)))   /* shared: never destroyed */
        goto fail_module;
    VkComputePipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        /* Watchdog-sensitive dispatches are split with vkCmdDispatchBase so
         * every tile preserves D3D12 SV_GroupID. Vulkan requires this flag on
         * any pipeline used by that command; omitting it is invalid and caused
         * undefined NVIDIA execution at the first nonzero-base tile. */
        .flags = VK_PIPELINE_CREATE_DISPATCH_BASE_BIT | bd12_pipe_stats_flags(g_bd12_stats_hash),
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = module,
            .pName = "main"
        },
        .layout = pipeline->layout
    };
    const uint64_t spv_hash_start = bd12_spv_hash_now_ns();
    VkResult result = device->vk.CreateComputePipelines(
        device->device, bd12_pipeline_cache_acquire(device), 1, &info, NULL, &pipeline->pipeline);
    bd12_pipeline_cache_release();
    bd12_spv_hash_pipeline("cs", spv_hash_start);
    if (result == VK_SUCCESS) {
        bd12_pipeline_cache_note_new(device);
        bd12_pipe_stats_log(device, pipeline->pipeline, g_bd12_stats_hash, "cs");
    }
    device->vk.DestroyShaderModule(device->device, module, NULL);
    if (result != VK_SUCCESS) goto fail;
    return pipeline;

fail_module:
    device->vk.DestroyShaderModule(device->device, module, NULL);
fail:
    free(pipeline);
    return NULL;
}

/* Pipeline statistics (BEER_BD12_PIPE_STATS, see bd12.h) ------------------------------------------------------ */

__thread uint64_t g_bd12_stats_hash;

static int pipe_stats_wanted(uint64_t hash)
{
    static uint64_t list[64];
    static int n = -2;   /* -2 unread, -1 all, >= 0 entries */
    if (n == -2) {
        const char *v = getenv("BEER_BD12_PIPE_STATS");
        n = 0;
        if (v && !strcmp(v, "all")) n = -1;
        while (n >= 0 && v && *v && n < 64) {
            char *end;
            const uint64_t h = strtoull(v, &end, 16);
            if (end == v) break;
            list[n++] = h;
            v = *end == ',' ? end + 1 : end;
        }
    }
    if (!hash || !n) return 0;
    if (n < 0) return 1;
    /* Low 56 bits, as BEER_BD12_GPU_PROF prints them (its tags keep the kind in the top byte). */
    for (int i = 0; i < n; ++i)
        if (((list[i] ^ hash) & 0x00ffffffffffffffull) == 0) return 1;
    return 0;
}

VkPipelineCreateFlags bd12_pipe_stats_flags(uint64_t hash)
{
    const BeerVulkanModern *m = beer_vulkan_modern();
    return m && m->pipeline_exec_stats && pipe_stats_wanted(hash) ? VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR : 0;
}

void bd12_pipe_stats_log(BD12Device *device, VkPipeline pipeline, uint64_t hash, const char *kind)
{
    if (!pipeline || !bd12_pipe_stats_flags(hash)) return;
    static PFN_vkGetPipelineExecutablePropertiesKHR get_props;
    static PFN_vkGetPipelineExecutableStatisticsKHR get_stats;
    if (!get_props) {
        PFN_vkGetDeviceProcAddr gdpa = beer_vulkan_get_device_proc_addr();
        get_props = (PFN_vkGetPipelineExecutablePropertiesKHR)gdpa(device->device, "vkGetPipelineExecutablePropertiesKHR");
        get_stats = (PFN_vkGetPipelineExecutableStatisticsKHR)gdpa(device->device, "vkGetPipelineExecutableStatisticsKHR");
        if (!get_props || !get_stats) return;
    }
    const VkPipelineInfoKHR info = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = pipeline };
    VkPipelineExecutablePropertiesKHR props[8];
    uint32_t count = 8;
    for (uint32_t i = 0; i < 8; ++i) props[i] = (VkPipelineExecutablePropertiesKHR){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR };
    if (get_props(device->device, &info, &count, props) < 0) return;
    const char *scope = getenv("BEER_DXIL_UAV_SCOPE");
    for (uint32_t e = 0; e < count; ++e) {
        VkPipelineExecutableStatisticKHR stats[32];
        uint32_t n = 32;
        for (uint32_t i = 0; i < 32; ++i) stats[i] = (VkPipelineExecutableStatisticKHR){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR };
        const VkPipelineExecutableInfoKHR exe = { .sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR,
                                                  .pipeline = pipeline, .executableIndex = e };
        if (get_stats(device->device, &exe, &n, stats) < 0) continue;
        char line[2048];
        int at = snprintf(line, sizeof(line), "[PIPESTATS] %s %016llx uav-scope=%s exe%u \"%s\" subgroup=%u:", kind,
                          (unsigned long long)hash, scope && *scope ? scope : "device", e, props[e].name,
                          props[e].subgroupSize);
        for (uint32_t i = 0; i < n && at < (int)sizeof(line) - 64; ++i) {
            const VkPipelineExecutableStatisticKHR *st = &stats[i];
            switch (st->format) {
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR:
                at += snprintf(line + at, sizeof(line) - at, " %s=%u", st->name, st->value.b32); break;
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR:
                at += snprintf(line + at, sizeof(line) - at, " %s=%lld", st->name, (long long)st->value.i64); break;
            case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR:
                at += snprintf(line + at, sizeof(line) - at, " %s=%llu", st->name, (unsigned long long)st->value.u64); break;
            default:
                at += snprintf(line + at, sizeof(line) - at, " %s=%.3f", st->name, st->value.f64); break;
            }
        }
        fprintf(stderr, "%s\n", line);
    }
}

/* A root-signature compute pipeline on the device's descriptor-buffer layout (bd12_heapdb.c). */
BD12ComputePipeline *bd12_compute_pipeline_build_db(BD12Device *device, const uint32_t *spirv, size_t spirv_bytes,
                                                    const BD12DbLayout *db_layout, uint32_t root_push_bytes,
                                                    uint64_t root_layout_hash)
{
    BD12ComputePipeline *pipeline = calloc(1, sizeof(*pipeline));
    if (!pipeline) return NULL;
    pipeline->device = device;
    pipeline->db_layout = db_layout;
    pipeline->layout = bd12_db_pipeline_layout(db_layout);
    pipeline->root_push_bytes = root_push_bytes;
    pipeline->root_layout_hash = root_layout_hash;
    extern uint32_t *bd12_spv_loopcount(BD12Device *, uint64_t, const uint32_t *, size_t, size_t *);   /* bd12_ckpt.c */
    size_t patched_bytes = 0;
    uint32_t *patched = bd12_spv_loopcount(device, g_bd12_stats_hash, spirv, spirv_bytes, &patched_bytes);
    VkShaderModule module = VK_NULL_HANDLE;
    VkResult module_result;
    if (!patched) {   /* the usual case: only the bindless index clamp (bd12_translate.c) */
        module_result = bd12_create_shader_module(device, spirv, spirv_bytes, &module);
    } else {          /* BEER_SPV_LOOPCOUNT diagnostic */
        VkShaderModuleCreateInfo module_info = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                                 .codeSize = patched_bytes, .pCode = patched };
        module_result = device->vk.CreateShaderModule(device->device, &module_info, NULL, &module);
        if (module_result != VK_SUCCESS) {
            fprintf(stderr, "[SPVLC] patched module rejected (%d); using the original\n", (int)module_result);
            module_result = bd12_create_shader_module(device, spirv, spirv_bytes, &module);
        }
        free(patched);
    }
    if (module_result != VK_SUCCESS) {
        free(pipeline);
        return NULL;
    }
    VkComputePipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        /* DISPATCH_BASE: see bd12_compute_pipeline_build. */
        .flags = VK_PIPELINE_CREATE_DISPATCH_BASE_BIT | VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT |
                 bd12_pipe_stats_flags(g_bd12_stats_hash),
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = module,
            .pName = "main"
        },
        .layout = pipeline->layout
    };
    const uint64_t spv_hash_start = bd12_spv_hash_now_ns();
    VkResult result = device->vk.CreateComputePipelines(
        device->device, bd12_pipeline_cache_acquire(device), 1, &info, NULL, &pipeline->pipeline);
    bd12_pipeline_cache_release();
    bd12_spv_hash_pipeline("cs", spv_hash_start);
    if (result == VK_SUCCESS) {
        bd12_pipeline_cache_note_new(device);
        bd12_pipe_stats_log(device, pipeline->pipeline, g_bd12_stats_hash, "cs");
    }
    device->vk.DestroyShaderModule(device->device, module, NULL);
    if (result != VK_SUCCESS) {
        free(pipeline);
        return NULL;
    }
    return pipeline;
}

void bd12_compute_pipeline_destroy(BD12ComputePipeline *pipeline)
{
    if (!pipeline) return;
    if (pipeline->pipeline) {
        extern uint64_t g_bd12_live_pipelines;
        __atomic_sub_fetch(&g_bd12_live_pipelines, 1, __ATOMIC_RELAXED);
    }
    pipeline->device->vk.DestroyPipeline(pipeline->device->device,
                                         pipeline->pipeline, NULL);
    /* layout and set_layout are shared (bd12_shared_*_layout) or owned by the descriptor-buffer layout. */
    free(pipeline->bindings);
    free(pipeline->bindless);
    free(pipeline->binding_types);
    free(pipeline);
}

void bd12_cmd_dispatch(BD12CmdList *list, BD12ComputePipeline *pipeline,
                       const void *push, uint32_t x, uint32_t y, uint32_t z)
{
    BD12Device *device = list->device;
    bd12_cmd_end_rendering(list);         /* and barriers kept pending (BEER_BD12_BARRIER_DEFER) */
    bd12_cmd_invalidate_point(list, 1);   /* an internal pipeline replaces the title's compute bindings */
    bd12_cmd_push_disturbed(list);        /* and its push constants replace every bind point's */
    device->vk.CmdBindPipeline(list->command_buffer,
                               VK_PIPELINE_BIND_POINT_COMPUTE,
                               pipeline->pipeline);
    if (pipeline->push_bytes && push)
        device->vk.CmdPushConstants(list->command_buffer, pipeline->layout,
                                    VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                    pipeline->push_bytes, push);
    device->vk.CmdDispatch(list->command_buffer, x, y, z);
}
