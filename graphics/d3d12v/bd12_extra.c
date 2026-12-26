#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#define _GNU_SOURCE
#include "bd12.h"


#include <string.h>

/* Clears, resolves and small updates that D3D12 treats as ordinary commands.
 * Each brackets its transfer with a global memory dependency, because a D3D12
 * UAV clear/resolve is ordered against shader accesses by the application's
 * UAV barriers, which carry no Vulkan stage information on their own. */

/* BEER_BD12_FULL_SITES=1 (diagnostic): full barriers counted per calling code address, printed with BEER_BD12_PROF's
 * window as module offsets (addr2line -e loader <offset>). */
#define FULL_SITES 64
extern uint64_t g_bd12_alias_barriers[2];
static struct { void *site; uint64_t count; } g_full_sites[FULL_SITES];
static int full_sites_on(void) { static int on = -1; if (on < 0) on = getenv("BEER_BD12_FULL_SITES") != NULL; return on; }
static void full_site_note(void *site)
{
    for (int i = 0; i < FULL_SITES; ++i) {
        void *cur = __atomic_load_n(&g_full_sites[i].site, __ATOMIC_RELAXED);
        if (!cur) {
            void *expected = NULL;
            if (!__atomic_compare_exchange_n(&g_full_sites[i].site, &expected, site, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) &&
                expected != site) continue;
            cur = site;
        }
        if (cur == site) { __atomic_add_fetch(&g_full_sites[i].count, 1, __ATOMIC_RELAXED); return; }
    }
}
void bd12_full_sites_report(void)
{
    if (!full_sites_on()) return;
    extern char __executable_start;
    fprintf(stderr, "[BD12 FULL]");
    for (int i = 0; i < FULL_SITES && g_full_sites[i].site; ++i) {
        const uint64_t n = __atomic_exchange_n(&g_full_sites[i].count, 0, __ATOMIC_RELAXED);
        if (n) fprintf(stderr, " 0x%lx=%llu", (unsigned long)((char *)g_full_sites[i].site - &__executable_start),
                       (unsigned long long)n);
    }
    fprintf(stderr, " alias-barriers issued=%llu skipped=%llu",
            (unsigned long long)__atomic_exchange_n(&g_bd12_alias_barriers[0], 0, __ATOMIC_RELAXED),
            (unsigned long long)__atomic_exchange_n(&g_bd12_alias_barriers[1], 0, __ATOMIC_RELAXED));
    fputc('\n', stderr);
}

static void __attribute__((noinline)) global_barrier_at(BD12CmdList *list, VkPipelineStageFlags2 src_stage,
                           VkAccessFlags2 src_access,
                           VkPipelineStageFlags2 dst_stage,
                           VkAccessFlags2 dst_access, void *site)
{
    if (src_stage == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT && dst_stage == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT) {
        g_bd12_cmd_counts[3]++;   /* full ALL_COMMANDS -> ALL_COMMANDS dependencies (BEER_BD12_PROF) */
        if (full_sites_on()) full_site_note(site);
    }
    if (list->barrier_batching) {
        bd12_cmd_add_memory_barrier(list, src_stage, src_access, dst_stage, dst_access);
        return;
    }
    bd12_cmd_barrier_flush(list);   /* barriers kept pending (BEER_BD12_BARRIER_DEFER) come first */
    VkMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access
    };
    VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &barrier
    };
    g_bd12_cmd_counts[BD12_COUNT_BARRIER]++;
    bd12_cmd_pipeline_barrier(list, &dependency);
}
#define global_barrier(list, ss, sa, ds, da) global_barrier_at((list), (ss), (sa), (ds), (da), __builtin_return_address(0))

static const VkAccessFlags2 k_all_access =
    VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;

/* Diagnostic: BEER_BD12_SYNC_ALL=1 serializes every draw/dispatch so a missing
 * dependency can be told apart from a logic fault. */
/* BEER_BD12_TRACE=<n> prints every dispatch and indirect draw of present #n. */
static int g_trace_target = -2;
static int g_trace_frame;
static int g_trace_manual;
static _Atomic int g_trace_requested;
/* Traces the next present, like creating BEER_BD12_TRACE_FILE (used by the manager's frame breakdown). */
void bd12_trace_request(void) { g_trace_requested = 1; }
void bd12_trace_frame_advance(void)
{
    if (g_trace_target == -2) {
        const char *v = getenv("BEER_BD12_TRACE");
        g_trace_target = v ? atoi(v) : -1;
        g_trace_manual = !v;
    }
    ++g_trace_frame;
    bd12_cbt_frame_advance();
    if (g_trace_target >= 0 && g_trace_frame >= g_trace_target - 1 && g_trace_frame <= g_trace_target + 2) fprintf(stderr, "[BD12 TRACE] advance frame=%d target=%d\n", g_trace_frame, g_trace_target);
    /* Manual trigger: creating the BEER_BD12_TRACE_FILE path traces the next
     * present, as often as it is created. */
    if ((g_trace_target == -1 || (g_trace_target >= 0 && g_trace_manual &&
                                  g_trace_frame > g_trace_target)) &&
        getenv("BEER_BD12_TRACE_FILE") &&
        access(getenv("BEER_BD12_TRACE_FILE"), F_OK) == 0) {
        unlink(getenv("BEER_BD12_TRACE_FILE"));
        g_trace_target = g_trace_frame + 1;
    }
    if (g_trace_requested && (g_trace_target < 0 || g_trace_frame > g_trace_target)) {
        g_trace_requested = 0;
        g_trace_target = g_trace_frame + 1;
    }
}
int bd12_trace_active(void)
{
    return g_trace_target >= 0 && g_trace_frame == g_trace_target;
}

int g_bd12_sync_all_live;   /* the same, switched while the game runs (control command gfx_sync_all) */
int bd12_debug_sync_all(void)
{
    static int value = -1;
    if (value < 0) value = getenv("BEER_BD12_SYNC_ALL") != NULL;
    return value || g_bd12_sync_all_live;
}

uint64_t g_bd12_alias_barriers[2];   /* [0] issued, [1] skipped (a committed resource cannot alias): BEER_BD12_FULL_SITES */
void __attribute__((noinline)) bd12_cmd_alias_barrier(BD12CmdList *list, int after_is_image)
{
    bd12_cmd_end_rendering(list);
    global_barrier(list, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                   after_is_image ? 0 : VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
}
void __attribute__((noinline)) bd12_cmd_global_barrier(BD12CmdList *list)
{
    bd12_cmd_end_rendering(list);
    global_barrier(list, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, k_all_access,
                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, k_all_access);   /* site = bd12_cmd_global_barrier's caller */
}

/* A UAV clear is ordered against earlier work by the application's transition or UAV barrier, as on D3D12 (both cover
 * the transfer stage, bd12_cmd.c); vkd3d-proton records no barrier ahead of a clear either. Afterwards every later
 * command waits for the clear (D3D12 drivers treat ClearUAV as implicitly synchronised, so vkd3d-proton does too).
 * BEER_BD12_CLEAR_SYNC=full: the old drain before each clear as well. */
static int clear_sync_full(void)
{
    static int full = -1;
    if (full < 0) { const char *v = getenv("BEER_BD12_CLEAR_SYNC"); full = v && !strcmp(v, "full"); }
    return full;
}

void bd12_cmd_clear_uav_buffer(BD12CmdList *list, BD12Buffer *buffer,
                               VkDeviceSize offset, VkDeviceSize size,
                               uint32_t value)
{
    if (!buffer || offset >= buffer->size) return;
    bd12_cmd_end_rendering(list);
    if (size == VK_WHOLE_SIZE || offset + size > buffer->size)
        size = buffer->size - offset;
    size &= ~(VkDeviceSize)3;
    if (!size) return;
    if (clear_sync_full())
        global_barrier(list, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, k_all_access,
                       VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                       VK_ACCESS_2_TRANSFER_WRITE_BIT);
    bd12_cmd_record_flight_op(list, BD12_FLIGHT_CLEAR, 0, size, 0, 0, 0);
    list->device->vk.CmdFillBuffer(list->command_buffer, buffer->buffer,
                                   offset, size, value);
    global_barrier(list, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                   VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, k_all_access);
}

void bd12_cmd_clear_uav_image(BD12CmdList *list, const BD12Descriptor *uav,
                              const VkClearColorValue *color)
{
    if (!uav || uav->kind != BD12_DESC_UAV_IMAGE || !uav->image) return;
    bd12_cmd_end_rendering(list);
    bd12_image_ensure_initialized(list, uav->image);
    const VkImageSubresourceRange range = {
        VK_IMAGE_ASPECT_COLOR_BIT, uav->view_mip, 1, uav->view_base_layer,
        uav->view_layers ? uav->view_layers : VK_REMAINING_ARRAY_LAYERS
    };
    if (clear_sync_full())
        global_barrier(list, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, k_all_access,
                       VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                       VK_ACCESS_2_TRANSFER_WRITE_BIT);
    bd12_cmd_record_flight_op(list, BD12_FLIGHT_CLEAR, 0,
        (uint64_t)uav->width * uav->height * uav->layer_count,
        uav->width, uav->height, uav->layer_count);
    list->device->vk.CmdClearColorImage(list->command_buffer, uav->image->image,
                                        VK_IMAGE_LAYOUT_GENERAL, color, 1,
                                        &range);
    global_barrier(list, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                   VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, k_all_access);
}

void bd12_cmd_resolve_image(BD12CmdList *list, BD12Image *dst,
                            uint32_t dst_subresource, BD12Image *src,
                            uint32_t src_subresource)
{
    bd12_cmd_end_rendering(list);
    bd12_image_ensure_initialized(list, dst);
    bd12_image_ensure_initialized(list, src);
    const uint32_t dst_mips = dst->desc.mip_levels ? dst->desc.mip_levels : 1;
    const uint32_t src_mips = src->desc.mip_levels ? src->desc.mip_levels : 1;
    bd12_cmd_record_flight_op(list, BD12_FLIGHT_RESOLVE, 0,
        (uint64_t)src->desc.width * src->desc.height,
        src->desc.width, src->desc.height, 1);
    VkImageResolve region = {
        .srcSubresource = { src->aspect & VK_IMAGE_ASPECT_COLOR_BIT ?
                                VK_IMAGE_ASPECT_COLOR_BIT : src->aspect,
                            src_subresource % src_mips,
                            src_subresource / src_mips, 1 },
        .dstSubresource = { dst->aspect & VK_IMAGE_ASPECT_COLOR_BIT ?
                                VK_IMAGE_ASPECT_COLOR_BIT : dst->aspect,
                            dst_subresource % dst_mips,
                            dst_subresource / dst_mips, 1 },
        .extent = { src->desc.width >> (src_subresource % src_mips) ?
                        src->desc.width >> (src_subresource % src_mips) : 1,
                    src->desc.height >> (src_subresource % src_mips) ?
                        src->desc.height >> (src_subresource % src_mips) : 1,
                    1 }
    };
    list->device->vk.CmdResolveImage(list->command_buffer, src->image,
                                     VK_IMAGE_LAYOUT_GENERAL,
                                     dst->image,
                                     VK_IMAGE_LAYOUT_GENERAL, 1,
                                     &region);
}

void bd12_cmd_update_buffer(BD12CmdList *list, BD12Buffer *dst,
                            VkDeviceSize offset, VkDeviceSize size,
                            const void *data)
{
    if (!dst || !size || (size & 3) || (offset & 3) || size > 65536) return;
    bd12_cmd_end_rendering(list);
    global_barrier(list, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, k_all_access,
                   VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                   VK_ACCESS_2_TRANSFER_WRITE_BIT);
    list->device->vk.CmdUpdateBuffer(list->command_buffer, dst->buffer, offset,
                                     size, data);
    global_barrier(list, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                   VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, k_all_access);
}

/* Queries -------------------------------------------------------------------- */

/* Reset, begin and end are recorded outside a rendering scope: Vulkan requires
 * vkCmdResetQueryPool and vkCmdCopyQueryPoolResults outside one, and an
 * occlusion query begun outside may stay active across several scopes. */
void bd12_cmd_begin_query(BD12CmdList *list, VkQueryPool pool, uint32_t index)
{
    if (!pool) return;
    bd12_cmd_end_rendering(list);
    list->device->vk.CmdResetQueryPool(list->command_buffer, pool, index, 1);
    list->device->vk.CmdBeginQuery(list->command_buffer, pool, index, 0);
}

/* BEER_BD12_QUERY_IN_PASS=1 (opt-in): occlusion queries inside render passes. A query slot known to be reset (heap
 * creation resets the pool; a resolve resets the slots it read, bd12_cmd_reset_queries) needs no vkCmdResetQueryPool
 * at BeginQuery, so the open pass stays open: the query starts with the next draw, inside that draw's pass, and
 * EndQuery ends it there. Unreal Engine 4 wraps nearly every draw in a query; ending the pass at each one cost SIFU
 * 7,600 render passes per frame for 16,000 draws, every pass reloading its full-screen attachments. */
int bd12_query_in_pass_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("BEER_BD12_QUERY_IN_PASS");
        on = v && *v && strcmp(v, "0");
        if (on) fprintf(stderr, "[BD12] occlusion queries recorded inside render passes\n");
    }
    return on;
}

int bd12_cmd_begin_query_in_pass(BD12CmdList *list, VkQueryPool pool, uint32_t index)
{
    if (!pool || list->pass_query_count >= sizeof(list->pass_queries) / sizeof(list->pass_queries[0])) return 0;
    list->pass_queries[list->pass_query_count].pool = pool;
    list->pass_queries[list->pass_query_count].index = index;
    list->pass_queries[list->pass_query_count].state = 1;
    list->pass_query_count++;
    return 1;
}

/* After a draw opened (or kept) its pass: queries waiting for a draw begin inside it. */
void bd12_cmd_pass_queries_start(BD12CmdList *list)
{
    for (uint32_t i = 0; i < list->pass_query_count; ++i)
        if (list->pass_queries[i].state == 1) {
            list->device->vk.CmdBeginQuery(list->command_buffer, list->pass_queries[i].pool,
                                           list->pass_queries[i].index, 0);
            list->pass_queries[i].state = 2;
        }
}

/* Before the pass ends: a Vulkan query begun inside a pass must end inside it. Draws after this point are not
 * counted (D3D12 lets a query span passes); logged, since an undercount could make a title cull visible objects. */
void bd12_cmd_pass_queries_stop(BD12CmdList *list)
{
    for (uint32_t i = 0; i < list->pass_query_count; ++i)
        if (list->pass_queries[i].state == 2) {
            list->device->vk.CmdEndQuery(list->command_buffer, list->pass_queries[i].pool, list->pass_queries[i].index);
            list->pass_queries[i].state = 3;
            static _Atomic unsigned long early;
            const unsigned long n = ++early;
            if (n <= 5 || !(n % 10000))
                fprintf(stderr, "[BD12] occlusion query ended early: its render pass closed before EndQuery (%lu so far)\n", n);
        }
}

/* After a resolve read the slots: reset them for their next BeginQuery (outside a pass, ordered after the copy). */
void bd12_cmd_reset_queries(BD12CmdList *list, VkQueryPool pool, uint32_t first, uint32_t count)
{
    if (!pool || !count) return;
    bd12_cmd_end_rendering(list);
    list->device->vk.CmdResetQueryPool(list->command_buffer, pool, first, count);
}

void bd12_cmd_end_query(BD12CmdList *list, VkQueryPool pool, uint32_t index)
{
    if (!pool) return;
    for (uint32_t i = 0; i < list->pass_query_count; ++i) {
        if (list->pass_queries[i].pool != pool || list->pass_queries[i].index != index) continue;
        const uint32_t state = list->pass_queries[i].state;
        if (state == 1) {   /* no draw since BeginQuery: an empty query, wherever we are */
            list->device->vk.CmdBeginQuery(list->command_buffer, pool, index, 0);
            list->device->vk.CmdEndQuery(list->command_buffer, pool, index);
        } else if (state == 2) {
            list->device->vk.CmdEndQuery(list->command_buffer, pool, index);
        }
        list->pass_queries[i] = list->pass_queries[--list->pass_query_count];
        return;
    }
    bd12_cmd_end_rendering(list);
    list->device->vk.CmdEndQuery(list->command_buffer, pool, index);
}

void bd12_cmd_write_timestamp(BD12CmdList *list, VkQueryPool pool, uint32_t index)
{
    if (!pool) return;
    bd12_cmd_end_rendering(list);
    static int no_reset = -1, writes;   /* BEER_BD12_TS_NORESET=1 (experiment): no per-timestamp pool reset */
    if (no_reset < 0) no_reset = getenv("BEER_BD12_TS_NORESET") != NULL;
    if (getenv("BEER_BD12_TS_COUNT") && !(++writes % 10000)) fprintf(stderr, "[BD12] timestamps written: %d\n", writes);
    if (list->allocator && list->allocator->family == BD12_FAMILY_COPY)   /* no vkCmdResetQueryPool on a copy queue */
        list->device->vk.ResetQueryPool(list->device->device, pool, index, 1);
    else if (!no_reset) list->device->vk.CmdResetQueryPool(list->command_buffer, pool, index, 1);
    list->device->vk.CmdWriteTimestamp2(list->command_buffer,
                                        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        pool, index);
}

BD12Buffer *g_ts_dst; VkDeviceSize g_ts_offset; uint32_t g_ts_count;
void bd12_cmd_copy_query_results(BD12CmdList *list, VkQueryPool pool,
                                 uint32_t first, uint32_t count,
                                 BD12Buffer *dst, VkDeviceSize offset)
{
    if (!pool || !count || !dst) return;
    g_ts_dst = dst; g_ts_offset = offset; g_ts_count = count;
    bd12_cmd_end_rendering(list);
    static int no_wait = -1;   /* BEER_BD12_QUERY_NOWAIT=1 (experiment): copy without waiting for availability */
    if (no_wait < 0) no_wait = getenv("BEER_BD12_QUERY_NOWAIT") != NULL;
    list->device->vk.CmdCopyQueryPoolResults(
        list->command_buffer, pool, first, count, dst->buffer, offset, 8,
        VK_QUERY_RESULT_64_BIT | (no_wait ? 0 : VK_QUERY_RESULT_WAIT_BIT));
}
