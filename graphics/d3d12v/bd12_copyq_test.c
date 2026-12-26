/* Queue families test: a copy list on lane 2 (transfer-only family with BEER_BD12_ASYNC_COPY=1) fills buffers, a mipped
 * texture array and a depth image, a compute-type list on lane 1 (BEER_BD12_ASYNC_COMPUTE=1) copies them on, and a
 * graphics list reads them back. Fences order the three. Also timestamps on the copy queue.
 * Passes with any combination of the switches; run it under VK_LAYER_KHRONOS_validation to check stages and sharing. */
#include "bd12.h"
#include "../../renderer/vulkan/vulkan_context.h"
#include <stdio.h>
#include <string.h>

#define CHECK(cond, msg) do { if (!(cond)) { fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); return 1; } } while (0)
#define W 64u
#define PITCH 256u
#define SLICE (PITCH * W)

int main(void)
{
    BD12Device *device = bd12_device_create();
    CHECK(device, "device");
    static const int family[3] = { BD12_FAMILY_COPY, BD12_FAMILY_COMPUTE, BD12_FAMILY_GRAPHICS };
    static const uint32_t lane[3] = { 2, 1, 0 };
    BD12Queue *queue[3];
    BD12CmdAllocator *allocator[3];
    BD12CmdList *list[3];
    BD12Fence *fence = bd12_fence_create(device, 0);
    for (int i = 0; i < 3; ++i) {
        queue[i] = bd12_queue_create_at(device, lane[i]);
        allocator[i] = bd12_cmd_allocator_create_for(device, family[i]);
        list[i] = allocator[i] ? bd12_cmd_list_create(allocator[i]) : NULL;
        CHECK(queue[i] && list[i], "queue, allocator, list");
    }
    printf("copy list on family kind %d, compute list on %d, %u families shared\n", allocator[0]->family, allocator[1]->family,
           bd12_family_count());

    BD12ImageDesc colour = { .type = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .width = W, .height = W,
                             .depth_or_layers = 2, .mip_levels = 2, .samples = 1, .allow_render_target = 1 };
    BD12ImageDesc depth = { .type = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_D32_SFLOAT, .width = W, .height = W,
                            .depth_or_layers = 1, .mip_levels = 1, .samples = 1, .allow_depth_stencil = 1 };
    BD12Buffer *upload = bd12_buffer_create_committed(device, BD12_HEAP_UPLOAD, 4 * SLICE);
    BD12Buffer *middle = bd12_buffer_create_committed(device, BD12_HEAP_DEFAULT, SLICE);
    BD12Buffer *back = bd12_buffer_create_committed(device, BD12_HEAP_READBACK, 4 * SLICE + 64);
    BD12Image *first = bd12_image_create_committed(device, &colour, BD12_STATE_COMMON);
    BD12Image *second = bd12_image_create_committed(device, &colour, BD12_STATE_COMMON);
    BD12Image *z = bd12_image_create_committed(device, &depth, BD12_STATE_COMMON);
    CHECK(upload && middle && back && first && second && z, "resources");
    VkQueryPool times = VK_NULL_HANDLE;
    const VkQueryPoolCreateInfo info = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                         .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 };
    CHECK(device->vk.CreateQueryPool(device->device, &info, NULL, &times) == VK_SUCCESS, "query pool");
    device->vk.ResetQueryPool(device->device, times, 0, 2);

    for (uint32_t round = 0; round < 50; ++round) {
        uint32_t *words = upload->cpu;
        for (uint32_t i = 0; i < 3 * SLICE / 4; ++i) words[i] = i * 2654435761u + round;
        float *zs = (float *)((uint8_t *)upload->cpu + 3 * SLICE);
        for (uint32_t i = 0; i < SLICE / 4; ++i) zs[i] = (float)((i + round) % 1000) / 1000.0f;
        memset(back->cpu, 0xcd, 4 * SLICE + 64);
        for (int i = 0; i < 3; ++i) CHECK(bd12_cmd_allocator_reset(allocator[i]) && bd12_cmd_list_begin(list[i]), "begin");

        BD12CmdList *l = list[0];
        bd12_cmd_write_timestamp(l, times, 0);
        bd12_cmd_transition_image(l, first, BD12_ALL_SUBRESOURCES, BD12_STATE_COMMON, BD12_STATE_COPY_DEST);
        bd12_cmd_transition_image(l, z, BD12_ALL_SUBRESOURCES, BD12_STATE_COMMON, BD12_STATE_COPY_DEST);
        bd12_cmd_copy_buffer(l, middle, 0, upload, 0, SLICE);
        bd12_cmd_copy_buffer_to_image(l, first, (BD12ImagePoint){ .subresource = 2 }, upload, SLICE, PITCH, W, W, 1);
        bd12_cmd_copy_buffer_to_image(l, first, (BD12ImagePoint){ .subresource = 1, .x = 3, .y = 5 }, upload, 2 * SLICE, PITCH, 17, 9, 1);
        bd12_cmd_copy_buffer_to_image(l, z, (BD12ImagePoint){ 0 }, upload, 3 * SLICE, PITCH, W, W, 1);
        bd12_cmd_transition_image(l, first, BD12_ALL_SUBRESOURCES, BD12_STATE_COPY_DEST, BD12_STATE_COMMON);
        bd12_cmd_transition_image(l, z, BD12_ALL_SUBRESOURCES, BD12_STATE_COPY_DEST, BD12_STATE_COMMON);
        bd12_cmd_write_timestamp(l, times, 1);

        l = list[1];
        bd12_cmd_transition_image(l, first, BD12_ALL_SUBRESOURCES, BD12_STATE_COMMON, BD12_STATE_COPY_SOURCE);
        bd12_cmd_transition_image(l, second, BD12_ALL_SUBRESOURCES, BD12_STATE_COMMON, BD12_STATE_COPY_DEST);
        bd12_cmd_copy_image(l, second, (BD12ImagePoint){ .subresource = 2 }, first, (BD12ImagePoint){ .subresource = 2 }, W, W, 1);
        bd12_cmd_copy_image(l, second, (BD12ImagePoint){ .subresource = 1 }, first, (BD12ImagePoint){ .subresource = 1 }, W / 2, W / 2, 1);
        bd12_cmd_copy_buffer(l, back, 0, middle, 0, SLICE);
        bd12_cmd_transition_image(l, first, BD12_ALL_SUBRESOURCES, BD12_STATE_COPY_SOURCE, BD12_STATE_COMMON);
        bd12_cmd_transition_image(l, second, BD12_ALL_SUBRESOURCES, BD12_STATE_COPY_DEST, BD12_STATE_COMMON);

        l = list[2];
        bd12_cmd_transition_image(l, second, BD12_ALL_SUBRESOURCES, BD12_STATE_COMMON, BD12_STATE_COPY_SOURCE);
        bd12_cmd_transition_image(l, z, BD12_ALL_SUBRESOURCES, BD12_STATE_COMMON, BD12_STATE_COPY_SOURCE);
        bd12_cmd_copy_image_to_buffer(l, back, SLICE, PITCH, second, (BD12ImagePoint){ .subresource = 2 }, W, W, 1);
        bd12_cmd_copy_image_to_buffer(l, back, 2 * SLICE, PITCH, second, (BD12ImagePoint){ .subresource = 1, .x = 3, .y = 5 }, 17, 9, 1);
        bd12_cmd_copy_image_to_buffer(l, back, 3 * SLICE, PITCH, z, (BD12ImagePoint){ 0 }, W, W, 1);
        bd12_cmd_transition_image(l, second, BD12_ALL_SUBRESOURCES, BD12_STATE_COPY_SOURCE, BD12_STATE_COMMON);
        bd12_cmd_transition_image(l, z, BD12_ALL_SUBRESOURCES, BD12_STATE_COPY_SOURCE, BD12_STATE_COMMON);

        const uint64_t base = (uint64_t)round * 3;
        for (int i = 0; i < 3; ++i) {
            CHECK(bd12_cmd_list_end(list[i]), "end");
            BD12CmdList *const one[1] = { list[i] };
            const BD12FenceOp wait = { fence, base + (uint64_t)i }, signal = { fence, base + (uint64_t)i + 1 };
            CHECK(bd12_queue_submit(queue[i], one, 1, &wait, 1, &signal, 1) == VK_SUCCESS, "submit");
        }
        CHECK(bd12_fence_wait(fence, base + 3, 10000000000ull), "wait");
        const uint8_t *in = upload->cpu, *out = back->cpu;
        CHECK(!memcmp(in, out, 2 * SLICE), "buffer and full-size layer 1");
        for (uint32_t y = 0; y < 9; ++y) CHECK(!memcmp(in + 2 * SLICE + y * PITCH, out + 2 * SLICE + y * PITCH, 17 * 4), "part of mip 1");
        CHECK(!memcmp(in + 3 * SLICE, out + 3 * SLICE, SLICE), "depth");
        uint64_t t[2];
        CHECK(device->vk.GetQueryPoolResults(device->device, times, 0, 2, sizeof(t), t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
              t[1] > t[0], "timestamps on the copy queue");
    }
    const char *timeline = getenv("BEER_BD12_TIMELINE_FILE");
    if (timeline) CHECK(bd12_timeline_write(timeline) >= 150, "timeline");
    printf("PASS: copy -> compute -> graphics queues, 50 rounds\n");
    return 0;
}
