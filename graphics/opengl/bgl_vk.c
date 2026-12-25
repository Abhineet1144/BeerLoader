/* Beer OpenGL (BGL): Vulkan plumbing. The shared Beer device through the bd12 toolkit (device, queue, memory,
 * images, command lists, timeline fences). BGL records raw Vulkan commands into bd12 command lists; every image is
 * kept in VK_IMAGE_LAYOUT_GENERAL (see bgl_internal.h). */
#include "bgl_internal.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bd12_com.h"
#include "vulkan_context.h"

BglVk g_bgl = { .lock = PTHREAD_MUTEX_INITIALIZER };
BglVkExtra g_bglvk;

#define UPLOAD_CHUNK (4u << 20)

static PFN_vkVoidFunction instance_proc(const char *name)
{
    PFN_vkGetInstanceProcAddr get = beer_vulkan_get_instance_proc_addr();
    return get ? get(beer_vulkan_instance(), name) : NULL;
}

static PFN_vkVoidFunction device_proc(const char *name)
{
    PFN_vkGetDeviceProcAddr get = beer_vulkan_get_device_proc_addr();
    return get ? get(beer_vulkan_device(), name) : NULL;
}

static int format_supports(VkFormat format, VkFormatFeatureFlags features)
{
    PFN_vkGetPhysicalDeviceFormatProperties get =
        (PFN_vkGetPhysicalDeviceFormatProperties)(void *)instance_proc("vkGetPhysicalDeviceFormatProperties");
    if (!get) return 0;
    VkFormatProperties properties;
    memset(&properties, 0, sizeof(properties));
    get(beer_vulkan_physical_device(), format, &properties);
    return (properties.optimalTilingFeatures & features) == features;
}

static int load_extra(void)
{
#define BGL_LOAD(name) if (!(g_bglvk.name = (PFN_vk##name)(void *)device_proc("vk" #name))) { \
        fprintf(stderr, "[GL] vk" #name " unavailable\n"); return 0; }
    BGL_LOAD(CmdSetCullMode) BGL_LOAD(CmdSetFrontFace) BGL_LOAD(CmdSetDepthTestEnable)
    BGL_LOAD(CmdSetDepthWriteEnable) BGL_LOAD(CmdSetDepthCompareOp) BGL_LOAD(CmdSetDepthBiasEnable)
    BGL_LOAD(CmdSetDepthBias) BGL_LOAD(CmdSetStencilTestEnable) BGL_LOAD(CmdSetStencilOp)
    BGL_LOAD(CmdSetStencilCompareMask) BGL_LOAD(CmdSetStencilWriteMask) BGL_LOAD(CmdSetPrimitiveRestartEnable)
    BGL_LOAD(CmdSetRasterizerDiscardEnable)
#undef BGL_LOAD
    return 1;
}

static void create_dummies(void)
{
    g_bgl.dummy_buffer = bgl_res_buffer(65536);
    BD12ImageDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.type = VK_IMAGE_TYPE_2D;
    desc.format = VK_FORMAT_R8G8B8A8_UNORM;
    desc.width = desc.height = desc.depth_or_layers = desc.mip_levels = desc.samples = 1;
    g_bgl.dummy_image = bgl_res_image(&desc);
    const VkSamplerCreateInfo sampler = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT, .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT, .maxLod = VK_LOD_CLAMP_NONE,
    };
    g_bgl.dummy_sampler = bd12_sampler_get(g_bgl.device, &sampler);
}

int bgl_vk_init(void)
{
    pthread_mutex_lock(&g_bgl.lock);
    if (!g_bgl.device) {
        BD12Device *device = bd12_device_create();
        BD12Queue *queue = device ? bd12_queue_create(device) : NULL;
        BD12Fence *retire = queue ? bd12_fence_create(device, 0) : NULL;
        if (!retire || !load_extra()) {
            fprintf(stderr, "[GL] Vulkan device unavailable: OpenGL contexts cannot be created\n");
            if (retire) bd12_fence_destroy(retire);
            if (queue) bd12_queue_destroy(queue);
            if (device) bd12_device_destroy(device);
        } else {
            g_bgl.queue = queue;
            g_bgl.retire = retire;
            g_bgl.depth_format = format_supports(VK_FORMAT_D24_UNORM_S8_UINT,
                                                 VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
                                     ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
            PFN_vkGetPhysicalDeviceProperties properties_fn =
                (PFN_vkGetPhysicalDeviceProperties)(void *)instance_proc("vkGetPhysicalDeviceProperties");
            VkPhysicalDeviceProperties properties;
            memset(&properties, 0, sizeof(properties));
            if (properties_fn) properties_fn(beer_vulkan_physical_device(), &properties);
            g_bgl.timestamp_period = properties.limits.timestampPeriod;
            snprintf(g_bgl.renderer, sizeof(g_bgl.renderer), "%s (Beer OpenGL on Vulkan)",
                     properties.deviceName[0] ? properties.deviceName : "Vulkan");
            g_bgl.device = device;
            create_dummies();
            fprintf(stderr, "[GL] Vulkan backend ready: %s, depth format %d\n", g_bgl.renderer, (int)g_bgl.depth_format);
        }
    }
    const int ok = g_bgl.device != NULL;
    pthread_mutex_unlock(&g_bgl.lock);
    return ok;
}

uint64_t bgl_completed(void) { return bd12_fence_completed(g_bgl.retire); }

int bgl_wait_serial(uint64_t serial)
{
    if (!serial || serial <= bgl_completed()) return 1;
    const uint64_t t0 = g_bgl_stats_on > 0 ? bgl_now_ns() : 0;
    const int ok = bd12_fence_wait(g_bgl.retire, serial, 10ull * 1000000000ull);
    if (t0) { g_bgl_stats.waits++; g_bgl_stats.wait_ns += bgl_now_ns() - t0; }
    return ok;
}

/* ---- Resources ---- */

BglRes *bgl_res_buffer(VkDeviceSize size)
{
    BglRes *res = calloc(1, sizeof(*res));
    if (!res) return NULL;
    res->kind = BGL_RES_BUFFER;
    res->buffer = bd12_buffer_create_committed(g_bgl.device, BD12_HEAP_UPLOAD, size ? size : 1);
    if (!res->buffer || !res->buffer->cpu) {
        if (res->buffer) bd12_buffer_destroy(res->buffer);
        free(res);
        fprintf(stderr, "[GL] buffer storage of %llu bytes unavailable\n", (unsigned long long)size);
        return NULL;
    }
    memset(res->buffer->cpu, 0, size ? size : 1);
    return res;
}

BglRes *bgl_res_buffer_vram(VkDeviceSize size)
{
    BglRes *res = calloc(1, sizeof(*res));
    if (!res) return NULL;
    res->kind = BGL_RES_BUFFER;
    res->buffer = bd12_buffer_create_committed(g_bgl.device, BD12_HEAP_DEFAULT, size ? size : 1);
    if (!res->buffer) { free(res); return NULL; }
    return res;
}

BglRes *bgl_res_image(const BD12ImageDesc *desc)
{
    BglRes *res = calloc(1, sizeof(*res));
    if (!res) return NULL;
    res->kind = BGL_RES_IMAGE;
    res->image = bd12_image_create_committed(g_bgl.device, desc, 0);
    if (!res->image) { free(res); return NULL; }
    return res;
}

static void res_destroy(BglRes *res)
{
    if (res->buffer) bd12_buffer_destroy(res->buffer);
    if (res->image) bd12_image_destroy(res->image);
    free(res);
}

/* Released resources waiting for their last submission. */
static struct { BglRes *res; uint64_t serial; } *g_retire;
static uint32_t g_retire_count, g_retire_capacity;

static void retire_push(BglRes *res, uint64_t serial)
{
    pthread_mutex_lock(&g_bgl.lock);
    if (g_retire_count == g_retire_capacity) {
        const uint32_t capacity = g_retire_capacity ? g_retire_capacity * 2 : 64;
        void *grown = realloc(g_retire, capacity * sizeof(*g_retire));
        if (!grown) { pthread_mutex_unlock(&g_bgl.lock); bgl_wait_serial(serial); res_destroy(res); return; }
        g_retire = grown;
        g_retire_capacity = capacity;
    }
    g_retire[g_retire_count].res = res;
    g_retire[g_retire_count].serial = serial;
    ++g_retire_count;
    pthread_mutex_unlock(&g_bgl.lock);
}

static void retire_collect(void)
{
    const uint64_t done = bgl_completed();
    BglRes *dead[64];
    uint32_t dead_count = 0;
    pthread_mutex_lock(&g_bgl.lock);
    for (uint32_t i = 0; i < g_retire_count && dead_count < 64;) {
        if (g_retire[i].serial <= done) {
            dead[dead_count++] = g_retire[i].res;
            g_retire[i] = g_retire[--g_retire_count];
        } else {
            ++i;
        }
    }
    pthread_mutex_unlock(&g_bgl.lock);
    for (uint32_t i = 0; i < dead_count; ++i) res_destroy(dead[i]);
}

static void *grow(void *items, uint32_t *capacity, size_t item)
{
    const uint32_t next = *capacity ? *capacity * 2 : 32;
    void *grown = realloc(items, next * item);
    if (grown) *capacity = next;
    return grown;
}

void bgl_res_release(BglContext *ctx, BglRes *res)
{
    if (!res) return;
    if (ctx && ctx->cmd && res->stamp == ctx->stamp) {   /* referenced by the open list: freed after it retires */
        BglSlot *slot = &ctx->slots[ctx->ring];
        if (slot->dead_count == slot->dead_capacity) {
            void *grown = grow(slot->dead, &slot->dead_capacity, sizeof(*slot->dead));
            if (!grown) { bgl_flush(ctx, 1); res_destroy(res); return; }
            slot->dead = grown;
        }
        slot->dead[slot->dead_count++] = res;
        return;
    }
    if (res->use_serial <= bgl_completed()) res_destroy(res);
    else retire_push(res, res->use_serial);
}

void bgl_ref(BglContext *ctx, BglRes *res)
{
    if (!res || !ctx->cmd || res->stamp == ctx->stamp) return;
    BglSlot *slot = &ctx->slots[ctx->ring];
    if (slot->ref_count == slot->ref_capacity) {
        void *grown = grow(slot->refs, &slot->ref_capacity, sizeof(*slot->refs));
        if (!grown) return;
        slot->refs = grown;
    }
    slot->refs[slot->ref_count++] = res;
    res->stamp = ctx->stamp;
}

int bgl_res_busy(BglContext *ctx, BglRes *res)
{
    if (!res) return 0;
    if (ctx && ctx->cmd && res->stamp == ctx->stamp) return 1;
    return res->use_serial > bgl_completed();
}

/* ---- Command lists ---- */

static uint64_t g_stamp;

static void new_epoch(BglContext *ctx);
/* BEER_GL_STATS: a timestamp of `kind` into the open list's query pool. */
static void stamp(BglContext *ctx, uint8_t kind)
{
    BglSlot *slot = &ctx->slots[ctx->ring];
    if (g_bgl_stats_on <= 0 || !slot->queries || slot->query_count >= 2048 || !ctx->cmd) return;
    slot->query_kind[slot->query_count] = kind;
    if (kind == 1 && slot->pass_count < 512) {   /* a pass begins: remember its target; draws fill in the rest */
        const BglTarget *t = &ctx->target;
        slot->query_pass[slot->query_count] = (uint16_t)slot->pass_count;
        slot->pass_meta[slot->pass_count].width = t->width;
        slot->pass_meta[slot->pass_count].height = t->height;
        slot->pass_meta[slot->pass_count].format = t->color_count ? (uint32_t)t->color_format[0] : (uint32_t)t->depth_format;
        slot->pass_meta[slot->pass_count].program = 0;
        slot->pass_meta[slot->pass_count].draws = 0;
        ++slot->pass_count;
    } else if (kind == 1) {
        slot->query_pass[slot->query_count] = 0xffff;
    }
    g_bgl.device->vk.CmdWriteTimestamp2(ctx->cmd->command_buffer, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, slot->queries,
                                        slot->query_count++);
}

/* A retired list's timestamps: its GPU span and the time inside render passes. */
static void stamps_collect(BglSlot *slot)
{
    if (!slot->query_count || !slot->queries) return;
    uint64_t t[2048];
    const uint32_t n = slot->query_count;
    slot->query_count = 0;
    if (g_bgl.device->vk.GetQueryPoolResults(g_bgl.device->device, slot->queries, 0, n, sizeof(uint64_t) * n, t,
                                             sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;
    uint64_t start = 0, end = 0, pass = 0, open = 0;
    uint32_t open_meta = 0xffff;
    const double tick = g_bgl.timestamp_period > 0 ? g_bgl.timestamp_period : 1.0;
    for (uint32_t i = 0; i < n; ++i) {
        switch (slot->query_kind[i]) {
        case 0: start = t[i]; break;
        case 1: open = t[i]; open_meta = slot->query_pass[i]; break;
        case 2:
            if (open && t[i] > open) {
                pass += t[i] - open;
                if (open_meta < slot->pass_count) {
                    const typeof(slot->pass_meta[0]) *m = &slot->pass_meta[open_meta];
                    bgl_stats_pass_time(m->width, m->height, m->format, m->program, m->draws,
                                        (uint64_t)((t[i] - open) * tick));
                }
            }
            open = 0;
            open_meta = 0xffff;
            break;
        case 3: end = t[i]; break;
        }
    }
    slot->pass_count = 0;
    if (!start || end <= start) return;
    const double period = g_bgl.timestamp_period > 0 ? g_bgl.timestamp_period : 1.0;
    g_bgl_stats.gpu_lists++;
    g_bgl_stats.gpu_span_ns += (uint64_t)((end - start) * period);
    g_bgl_stats.gpu_pass_ns += (uint64_t)(pass * period);
}

static void slot_recycle(BglContext *ctx, BglSlot *slot)
{
    stamps_collect(slot);
    slot->current = 0;
    slot->offset = 0;
    for (uint32_t i = 0; i < slot->pool_count; ++i)
        g_bgl.device->vk.ResetDescriptorPool(g_bgl.device->device, slot->pools[i], 0);
    slot->pool_current = 0;
    slot->ref_count = 0;
    for (uint32_t i = 0; i < slot->dead_count; ++i) {
        BglRes *res = slot->dead[i];
        res->stamp = 0;
        bgl_res_release(NULL, res);
    }
    slot->dead_count = 0;
    (void)ctx;
}

BD12CmdList *bgl_cmd(BglContext *ctx)
{
    if (ctx->cmd) return ctx->cmd;
    const uint32_t index = ctx->ring;
    if (!ctx->allocators[index]) {
        ctx->allocators[index] = bd12_cmd_allocator_create(g_bgl.device);
        ctx->lists[index] = ctx->allocators[index] ? bd12_cmd_list_create(ctx->allocators[index]) : NULL;
        if (!ctx->lists[index]) return NULL;
    } else {
        if (g_bgl_stats_on > 0 && ctx->list_serial[index] > bgl_completed()) {
            const uint64_t t0 = bgl_now_ns();
            bgl_wait_serial(ctx->list_serial[index]);
            g_bgl_stats.ring_waits++;
            g_bgl_stats.ring_wait_ns += bgl_now_ns() - t0;
        } else {
            bgl_wait_serial(ctx->list_serial[index]);
        }
        bd12_cmd_allocator_reset(ctx->allocators[index]);
        slot_recycle(ctx, &ctx->slots[index]);
    }
    if (!bd12_cmd_list_begin(ctx->lists[index])) return NULL;
    ctx->cmd = ctx->lists[index];
    if (g_bgl_stats_on > 0) {
        BglSlot *slot = &ctx->slots[index];
        if (!slot->queries) {
            const VkQueryPoolCreateInfo info = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                                 .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2048 };
            g_bgl.device->vk.CreateQueryPool(g_bgl.device->device, &info, NULL, &slot->queries);
        }
        slot->query_count = 0;
        slot->pass_count = 0;
        if (slot->queries) {
            g_bgl.device->vk.CmdResetQueryPool(ctx->cmd->command_buffer, slot->queries, 0, 2048);
            ctx->ring = index;
            stamp(ctx, 0);
        }
    }
    ctx->stamp = __atomic_add_fetch(&g_stamp, 1, __ATOMIC_RELAXED);
    ctx->bound_pipeline = VK_NULL_HANDLE;
    ctx->barrier_pending = 1;   /* earlier submissions' writes */
    new_epoch(ctx);
    ctx->hazard = 1;            /* the first operation of a list sees earlier submissions' writes */
    return ctx->cmd;
}

uint64_t bgl_flush(BglContext *ctx, int wait)
{
    if (ctx->cmd) {
        bgl_end_rendering(ctx);
        BD12CmdList *cmd = ctx->cmd;
        g_bgl_stats.submits++;
        stamp(ctx, 3);
        bd12_cmd_list_end(cmd);
        BglSlot *slot = &ctx->slots[ctx->ring];
        /* Serials must reach the queue in increasing order: number and submit under one lock. */
        pthread_mutex_lock(&g_bgl.lock);
        const uint64_t serial = ++g_bgl.serial;
        for (uint32_t i = 0; i < slot->ref_count; ++i) slot->refs[i]->use_serial = serial;
        const BD12FenceOp signal = { g_bgl.retire, serial };
        const VkResult result = bd12_queue_submit(g_bgl.queue, &cmd, 1, NULL, 0, &signal, 1);
        pthread_mutex_unlock(&g_bgl.lock);
        if (result != VK_SUCCESS) {
            /* A lost device fails every later submit too (one run logged 26,000 lines): the first few, then a count. */
            static _Atomic uint32_t failures;
            const uint32_t n = atomic_fetch_add(&failures, 1) + 1;
            if (n <= 4 || !(n & (n - 1)))
                fprintf(stderr, "[GL] queue submit failed: %d%s (failure %u)\n", (int)result,
                        result == VK_ERROR_DEVICE_LOST ? " (device lost: the GPU reset, nothing more is drawn)" : "", n);
        }
        for (uint32_t i = 0; i < slot->ref_count; ++i) slot->refs[i]->stamp = 0;
        ctx->list_serial[ctx->ring] = serial;
        ctx->ring = (ctx->ring + 1) % BGL_RING;
        ctx->cmd = NULL;
        ctx->stamp = 0;
        ctx->last_serial = serial;
    }
    retire_collect();
    if (wait) bgl_wait_serial(ctx->last_serial);
    return ctx->last_serial;
}

void bgl_context_release_vk(BglContext *ctx)
{
    bgl_flush(ctx, 1);
    for (int i = 0; i < BGL_RING; ++i) {
        BglSlot *slot = &ctx->slots[i];
        slot_recycle(ctx, slot);
        for (uint32_t c = 0; c < slot->chunk_count; ++c) bgl_res_release(NULL, slot->chunks[c]);
        for (uint32_t p = 0; p < slot->pool_count; ++p)
            g_bgl.device->vk.DestroyDescriptorPool(g_bgl.device->device, slot->pools[p], NULL);
        free(slot->chunks); free(slot->pools); free(slot->refs); free(slot->dead);
        if (ctx->lists[i]) bd12_cmd_list_destroy(ctx->lists[i], ctx->allocators[i]);
        if (ctx->allocators[i]) bd12_cmd_allocator_destroy(ctx->allocators[i]);
    }
}

/* ---- Barriers and images ---- */

int g_bgl_dbg_nobarrier;   /* measurement only: <BEER_GL_DUMP_DIR>/nobarrier skips full barriers (expect glitches) */
int g_bgl_barrier_why;     /* stats: 0 other, 1 render pass, 2 transfer, 3 mip level, 4 dispatch, 5 untracked path */
static uint64_t g_epoch = 1;

static void new_epoch(BglContext *ctx)
{
    ctx->epoch = __atomic_add_fetch(&g_epoch, 1, __ATOMIC_RELAXED);
}

/* ---- Hazard tracking ----
 * Every barrier starts a new interval (epoch). A resource written by the GPU records the interval (and for buffers
 * the byte range). An operation touching a resource written in the current interval needs a barrier first; one
 * touching only resources written before the last barrier does not. A render target the open pass draws into is
 * not a hazard for that pass's own draws (GL leaves such feedback undefined). */
static int is_attachment(BglContext *ctx, const BglRes *res)
{
    if (!ctx->rendering) return 0;
    for (uint32_t i = 0; i < ctx->target.color_count; ++i) if (ctx->target.color_res[i] == res) return 1;
    return ctx->target.depth_res == res;
}

void bgl_check_range(BglContext *ctx, BglRes *res, VkDeviceSize offset, VkDeviceSize size)
{
    if (!res || res->dirty_epoch != ctx->epoch) return;
    const VkDeviceSize end = size ? offset + size : ~(VkDeviceSize)0;
    if (end <= res->dirty_lo || offset >= res->dirty_hi) return;   /* disjoint from what was written */
    if (is_attachment(ctx, res)) return;
    ctx->hazard = 1;
}

void bgl_check(BglContext *ctx, BglRes *res) { bgl_check_range(ctx, res, 0, 0); }

void bgl_wrote_range(BglContext *ctx, BglRes *res, VkDeviceSize offset, VkDeviceSize size)
{
    if (!res) return;
    const VkDeviceSize end = size ? offset + size : ~(VkDeviceSize)0;
    if (res->dirty_epoch != ctx->epoch) { res->dirty_epoch = ctx->epoch; res->dirty_lo = offset; res->dirty_hi = end; }
    else { if (offset < res->dirty_lo) res->dirty_lo = offset; if (end > res->dirty_hi) res->dirty_hi = end; }
    ctx->barrier_pending = 1;
}

void bgl_wrote(BglContext *ctx, BglRes *res) { bgl_wrote_range(ctx, res, 0, 0); }

void bgl_sync(BglContext *ctx)
{
    if (ctx->hazard) bgl_barrier(ctx);
    else g_bgl_barrier_why = 0;
}

void bgl_transfer(BglContext *ctx, BglRes *src, BglRes *dst, VkDeviceSize dst_offset, VkDeviceSize dst_size)
{
    if (!bgl_cmd(ctx)) return;
    bgl_end_rendering(ctx);
    bgl_check(ctx, src);
    bgl_check_range(ctx, dst, dst_offset, dst_size);
    g_bgl_barrier_why = 2;
    bgl_sync(ctx);
    bgl_wrote_range(ctx, dst, dst_offset, dst_size);
    g_bgl_stats.transfers++;
}

void bgl_barrier(BglContext *ctx)
{
    g_bgl_stats.barrier_why[g_bgl_barrier_why < 6 ? g_bgl_barrier_why : 0]++;
    g_bgl_barrier_why = 0;
    new_epoch(ctx);
    ctx->hazard = 0;
    if (g_bgl_dbg_nobarrier) { ctx->barrier_pending = 0; return; }
    const VkMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
    };
    const VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &barrier,
    };
    g_bgl.device->vk.CmdPipelineBarrier2(ctx->cmd->command_buffer, &dependency);
    ctx->barrier_pending = 0;
    g_bgl_stats.barriers++;
}

void bgl_transfer_begin(BglContext *ctx)
{
    if (!bgl_cmd(ctx)) return;
    bgl_end_rendering(ctx);
    g_bgl_barrier_why = 5;
    if (ctx->barrier_pending) bgl_barrier(ctx);
    ctx->barrier_pending = 1;   /* the transfer's writes */
    ctx->hazard = 1;            /* untracked writes: the next tracked operation barriers */
    g_bgl_stats.transfers++;
}

void bgl_image_init(BglContext *ctx, BglRes *res)
{
    if (!res || res->initialized || !bgl_cmd(ctx)) return;
    bgl_end_rendering(ctx);
    const VkImageMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = res->image->image,
        .subresourceRange = { res->image->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS },
    };
    const VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier,
    };
    g_bgl.device->vk.CmdPipelineBarrier2(ctx->cmd->command_buffer, &dependency);
    res->initialized = 1;
    bgl_ref(ctx, res);
}

/* ---- Upload ring and descriptor pools ---- */

void *bgl_upload(BglContext *ctx, VkDeviceSize size, VkDeviceSize align, BglRes **res, VkDeviceSize *offset)
{
    if (!bgl_cmd(ctx)) return NULL;
    BglSlot *slot = &ctx->slots[ctx->ring];
    if (align < 16) align = 16;
    g_bgl_stats.upload_bytes += size;
    for (;;) {
        if (slot->current < slot->chunk_count) {
            BglRes *chunk = slot->chunks[slot->current];
            const VkDeviceSize at = (slot->offset + align - 1) & ~(align - 1);
            if (at + size <= chunk->buffer->size) {
                slot->offset = at + size;
                *res = chunk;
                *offset = at;
                bgl_ref(ctx, chunk);
                return (uint8_t *)chunk->buffer->cpu + at;
            }
            if (slot->offset || chunk->buffer->size >= size) { ++slot->current; slot->offset = 0; continue; }
        }
        /* A new chunk (a dedicated one for a large upload). */
        if (slot->chunk_count == slot->chunk_capacity) {
            void *grown = grow(slot->chunks, &slot->chunk_capacity, sizeof(*slot->chunks));
            if (!grown) return NULL;
            slot->chunks = grown;
        }
        BglRes *chunk = bgl_res_buffer(size > UPLOAD_CHUNK ? size : UPLOAD_CHUNK);
        if (!chunk) return NULL;
        /* Keep chunks in use order: insert at `current`. */
        memmove(&slot->chunks[slot->current + 1], &slot->chunks[slot->current],
                (slot->chunk_count - slot->current) * sizeof(*slot->chunks));
        slot->chunks[slot->current] = chunk;
        ++slot->chunk_count;
        slot->offset = 0;
    }
}

VkDescriptorSet bgl_descriptor_set(BglContext *ctx, VkDescriptorSetLayout layout)
{
    if (!bgl_cmd(ctx)) return VK_NULL_HANDLE;
    BglSlot *slot = &ctx->slots[ctx->ring];
    BD12Device *dev = g_bgl.device;
    for (;;) {
        if (slot->pool_current < slot->pool_count) {
            const VkDescriptorSetAllocateInfo info = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                .descriptorPool = slot->pools[slot->pool_current], .descriptorSetCount = 1, .pSetLayouts = &layout,
            };
            VkDescriptorSet set = VK_NULL_HANDLE;
            const VkResult result = dev->vk.AllocateDescriptorSets(dev->device, &info, &set);
            if (result == VK_SUCCESS) { g_bgl_stats.descriptor_sets++; return set; }
            if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL) return VK_NULL_HANDLE;
            ++slot->pool_current;
            continue;
        }
        if (slot->pool_count == slot->pool_capacity) {
            void *grown = grow(slot->pools, &slot->pool_capacity, sizeof(*slot->pools));
            if (!grown) return VK_NULL_HANDLE;
            slot->pools = grown;
        }
        const VkDescriptorPoolSize sizes[] = {
            { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8192 },
            { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8192 },
            { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1024 },
            { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256 },
            { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1024 },
        };
        const VkDescriptorPoolCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 2048, .poolSizeCount = 5, .pPoolSizes = sizes,
        };
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (dev->vk.CreateDescriptorPool(dev->device, &info, NULL, &pool) != VK_SUCCESS) return VK_NULL_HANDLE;
        slot->pools[slot->pool_count++] = pool;
        slot->pool_current = slot->pool_count - 1;
    }
}

/* ---- Rendering ---- */

int bgl_begin_rendering(BglContext *ctx)
{
    if (ctx->rendering) return 1;
    if (!bgl_cmd(ctx)) return 0;
    BglTarget *target = &ctx->target;
    if (!bgl_target_build(ctx, target)) return 0;
    for (uint32_t i = 0; i < target->color_count; ++i) bgl_image_init(ctx, target->color_res[i]);
    bgl_image_init(ctx, target->depth_res);
    /* Barrier only when the pass's targets, or what its first draw reads (checked by the caller), were written in
     * this interval. */
    for (uint32_t i = 0; i < target->color_count; ++i) bgl_check(ctx, target->color_res[i]);
    bgl_check(ctx, target->depth_res);
    g_bgl_barrier_why = 1;
    bgl_sync(ctx);
    for (uint32_t i = 0; i < target->color_count; ++i) bgl_wrote(ctx, target->color_res[i]);
    bgl_wrote(ctx, target->depth_res);
    VkRenderingAttachmentInfo colors[BGL_MAX_DRAW_BUFFERS];
    for (uint32_t i = 0; i < target->color_count; ++i) {
        memset(&colors[i], 0, sizeof(colors[i]));
        colors[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        colors[i].imageView = target->color[i];
        colors[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        colors[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        colors[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        bgl_ref(ctx, target->color_res[i]);
    }
    VkRenderingAttachmentInfo depth = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = target->depth,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    bgl_ref(ctx, target->depth_res);
    const VkRenderingInfo info = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { { 0, 0 }, { target->width, target->height } },
        .layerCount = 1,
        .colorAttachmentCount = target->color_count,
        .pColorAttachments = colors,
        .pDepthAttachment = target->depth && (target->depth_aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? &depth : NULL,
        .pStencilAttachment = target->depth && (target->depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? &depth : NULL,
    };
    stamp(ctx, 1);
    g_bgl.device->vk.CmdBeginRendering(ctx->cmd->command_buffer, &info);
    g_bgl_stats.render_passes++;
    ctx->rendering = 1;
    ctx->bound_pipeline = VK_NULL_HANDLE;
    return 1;
}

void bgl_end_rendering(BglContext *ctx)
{
    if (!ctx->rendering) return;
    g_bgl.device->vk.CmdEndRendering(ctx->cmd->command_buffer);
    stamp(ctx, 2);
    ctx->rendering = 0;
    ctx->barrier_pending = 1;
}

/* ---- Window surfaces ---- */

static BglRes *surface_image(VkFormat format, uint32_t width, uint32_t height, int depth)
{
    BD12ImageDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.type = VK_IMAGE_TYPE_2D;
    desc.format = format;
    desc.width = width;
    desc.height = height;
    desc.depth_or_layers = desc.mip_levels = desc.samples = 1;
    desc.allow_render_target = !depth;
    desc.allow_depth_stencil = depth;
    return bgl_res_image(&desc);
}

int bgl_surface_resize(BglSurface *surface, uint32_t width, uint32_t height)
{
    if (!width) width = 1;
    if (!height) height = 1;
    if (surface->color && surface->width == width && surface->height == height) return 1;
    /* The presenter's copy of the last frame is queued after BGL's submission and is not on BGL's timeline:
     * let the queue drain before the images go (a resize is rare). */
    if (surface->color) beer_vulkan_device_wait_idle(g_bgl.device->device, g_bgl.device->vk.DeviceWaitIdle);
    bgl_res_release(NULL, surface->color);
    bgl_res_release(NULL, surface->depth);
    bgl_res_release(NULL, surface->present);
    surface->color = surface_image(VK_FORMAT_R8G8B8A8_UNORM, width, height, 0);
    surface->present = surface_image(VK_FORMAT_R8G8B8A8_UNORM, width, height, 0);
    surface->depth = surface->pixel_format == 3 ? NULL : surface_image(g_bgl.depth_format, width, height, 1);
    surface->width = width;
    surface->height = height;
    const int ok = surface->color && surface->present && (surface->depth || surface->pixel_format == 3);
    if (!ok) fprintf(stderr, "[GL] window images %ux%u could not be created\n", width, height);
    return ok;
}

/* SwapBuffers: flips the GL-oriented colour image into the upright present image, submits the context's work and
 * hands the present image to Beer's presenter (frame limiter, overlay, the native window's swapchain). */
int bgl_present(BglContext *ctx, BglSurface *surface)
{
    if (!surface->color || !surface->present || !bgl_cmd(ctx)) return 0;
    bgl_image_init(ctx, surface->color);
    bgl_image_init(ctx, surface->present);
    bgl_transfer_begin(ctx);
    const int32_t w = (int32_t)surface->width, h = (int32_t)surface->height;
    const VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { w, h, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { 0, h, 0 }, { w, 0, 1 } },   /* GL row 0 is the bottom row */
    };
    g_bgl.device->vk.CmdBlitImage(ctx->cmd->command_buffer, surface->color->image->image, VK_IMAGE_LAYOUT_GENERAL,
                                  surface->present->image->image, VK_IMAGE_LAYOUT_GENERAL, 1, &blit,
                                  VK_FILTER_NEAREST);
    bgl_ref(ctx, surface->color);
    bgl_ref(ctx, surface->present);
    bgl_barrier(ctx);
    bgl_flush(ctx, 0);
    if (g_bgl_host.note_render_window) g_bgl_host.note_render_window(surface->hwnd);
    Bd12ImagePresenter presenter = bd12_com_get_image_presenter();
    if (!presenter) return 0;
    /* The presenter's copy is queued behind this submission on the same queue. */
    return presenter(surface->present->image->image, VK_IMAGE_LAYOUT_GENERAL, surface->width, surface->height,
                     28 /* DXGI_FORMAT_R8G8B8A8_UNORM */);
}

/* Pipelines take GL's [-1, 1] clip depth (VK_EXT_depth_clip_control on the shared device). BEER_GL_CLIP_REWRITE=1
 * forces the old vertex-shader rewrite instead. */
int bgl_gl_clip_depth(void)
{
    static int state = -1;
    if (state < 0) {
        const BeerVulkanModern *m = beer_vulkan_modern();
        const char *env = getenv("BEER_GL_CLIP_REWRITE");
        state = m && m->depth_clip_control && !(env && *env == '1');
        fprintf(stderr, "[GL] clip depth: %s\n", state ? "GL range (VK_EXT_depth_clip_control)" : "vertex shader rewrite");
    }
    return state;
}

void bgl_stats_pass_draw(BglContext *ctx, uint32_t program, uint32_t draws)
{
    BglSlot *slot = &ctx->slots[ctx->ring];
    if (g_bgl_stats_on <= 0 || !ctx->rendering || !slot->pass_count) return;
    typeof(slot->pass_meta[0]) *m = &slot->pass_meta[slot->pass_count - 1];
    if (!m->program) m->program = program;
    m->draws += draws;
}
