#define _GNU_SOURCE
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#include "bd12.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Frame capture of compute-shader buffers (diagnostic).
 *
 * BEER_BD12_CAPTURE_DIR=<dir> and BEER_BD12_CAPTURE_CS=<hash,hash,...> select
 * shaders (hex prefixes of the DXBC hash). While a frame is traced (see
 * bd12_trace_active) every dispatch of a selected shader copies each bound
 * buffer range to host memory before and after it runs; at that frame's present
 * the copies are written to <dir> as cap_<n>_<hash>_<class><reg>_<pre|post>.bin
 * together with an index line in cap_index.txt. Ranges are clipped to 64 MiB. */

#define MAX_NOTES 64
#define MAX_CAPTURES 4096
#define CLIP (16ull << 20)

typedef struct {
    uint32_t cls;                 /* 0 CBV, 1 SRV, 2 UAV */
    uint32_t reg, space;
    VkBuffer buffer;
    VkDeviceSize offset, range;
} Note;

typedef struct {
    uint32_t reg, space, mip;
    BD12Image *image;
} ImageNote;
static _Thread_local ImageNote g_image_notes[8];
static _Thread_local uint32_t g_image_note_count;

typedef struct {
    BD12Buffer *readback;
    VkDeviceSize size;
    char name[160];
    int is_rt, is_depth;
    uint32_t rt_w, rt_h, rt_bpp;
    VkFormat rt_fmt;
    int prescaled;                /* already reduced on the GPU (frame breakdown "every step"): written 1:1 */
    VkImage tmp_image;            /* the reduced copy, freed after the readback */
    VkDeviceMemory tmp_memory;
    BD12Device *device;
} Capture;

static void capture_free_tmp(Capture *c)
{
    if (!c->tmp_image || !c->device) return;
    c->device->vk.DestroyImage(c->device->device, c->tmp_image, NULL);
    c->device->vk.FreeMemory(c->device->device, c->tmp_memory, NULL);
    c->tmp_image = VK_NULL_HANDLE;
    c->tmp_memory = VK_NULL_HANDLE;
}

/* Command lists are recorded on several threads: per-dispatch state is
 * thread-local, the shared capture list is locked. */
static _Thread_local int g_enabled;
static _Thread_local Note g_notes[MAX_NOTES];
static _Thread_local uint32_t g_note_count;
static _Thread_local uint32_t t_sequence;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static Capture g_caps[MAX_CAPTURES];
static uint32_t g_cap_count;
static uint32_t g_sequence;

static void record_images(BD12CmdList *list, uint64_t hash, uint32_t seq, int second);

int bd12_capture_enabled(void) { return g_enabled; }

int bd12_capture_wants(uint64_t hash)
{
    if (!bd12_trace_active()) return 0;
    const char *dir = getenv("BEER_BD12_CAPTURE_DIR");
    const char *list = getenv("BEER_BD12_CAPTURE_CS");
    if (!dir || !list) return 0;
    char text[17];
    snprintf(text, sizeof(text), "%016llx", (unsigned long long)hash);
    for (const char *p = list; *p; ) {
        size_t n = strcspn(p, ",");
        if (n && n <= 16 && strncmp(text, p, n) == 0) return 1;
        p += n + (p[n] == ',');
    }
    return 0;
}

void bd12_capture_begin(void)
{
    g_enabled = 1;
    g_note_count = 0;
    g_image_note_count = 0;
}

void bd12_capture_note_image(uint32_t reg, uint32_t space, BD12Image *image,
                             uint32_t mip)
{
    if (!g_enabled || !image || g_image_note_count == 8) return;
    g_image_notes[g_image_note_count++] = (ImageNote){ reg, space, mip, image };
}

void bd12_capture_note(uint32_t cls, uint32_t space, uint32_t reg, VkBuffer buffer,
                       VkDeviceSize offset, VkDeviceSize range)
{
    if (!g_enabled || !buffer || g_note_count == MAX_NOTES) return;
    g_notes[g_note_count++] = (Note){ cls, reg, space, buffer, offset, range };
}

void bd12_capture_record(BD12CmdList *list, int post, uint64_t hash,
                         uint32_t x, uint32_t y, uint32_t z)
{
    BD12Device *device = list->device;
    static const char cls_name[3] = { 'b', 't', 'u' };
    if (!post) t_sequence = __atomic_add_fetch(&g_sequence, 1, __ATOMIC_RELAXED);
    const int second = post == 2;
    post = post != 0;
    if (post) record_images(list, hash, t_sequence, second);
    const uint32_t seq = t_sequence;
    for (uint32_t i = 0; i < g_note_count; ++i) {
        const Note *n = &g_notes[i];
        if (post && n->cls != 2) continue;
        if (!post && n->cls == 2) continue;      /* outputs: post only */
        if (__atomic_load_n(&g_cap_count, __ATOMIC_RELAXED) == MAX_CAPTURES) break;
        VkDeviceSize size = n->range < CLIP ? n->range : CLIP;
        size &= ~(VkDeviceSize)3;
        if (!size) continue;
        BD12Buffer *rb = bd12_buffer_create_committed(device, BD12_HEAP_READBACK, size);
        if (!rb) continue;
        bd12_cmd_end_rendering(list);
        bd12_cmd_global_barrier(list);
        const VkBufferCopy region = { n->offset, 0, size };
        device->vk.CmdCopyBuffer(list->command_buffer, n->buffer, rb->buffer, 1, &region);
        bd12_cmd_global_barrier(list);
        pthread_mutex_lock(&g_lock);
        if (g_cap_count == MAX_CAPTURES) { pthread_mutex_unlock(&g_lock); bd12_buffer_destroy(rb); break; }
        Capture *c = &g_caps[g_cap_count++];
        pthread_mutex_unlock(&g_lock);
        c->readback = rb;
        c->size = size;
        snprintf(c->name, sizeof(c->name), "cap_%u_%016llx_%c%u_s%u_%s", seq,
                 (unsigned long long)hash, cls_name[n->cls], n->reg, n->space,
                 second ? "post2" : post ? "post" : "pre");
        fprintf(stderr, "[CAPTURE] %s groups=%u,%u,%u bytes=%llu (range %llu)\n",
                c->name, x, y, z, (unsigned long long)size,
                (unsigned long long)n->range);
    }
}

/* Storage-image outputs: copy the written mip level to host memory. */
static void record_images(BD12CmdList *list, uint64_t hash, uint32_t seq, int second)
{
    BD12Device *device = list->device;
    for (uint32_t i = 0; i < g_image_note_count; ++i) {
        const ImageNote *n = &g_image_notes[i];
        const BD12Image *im = n->image;
        uint32_t block = 0;
        bd12_format_block(im->desc.format, VK_IMAGE_ASPECT_COLOR_BIT, NULL, NULL, &block);
        const uint32_t w = im->desc.width >> n->mip ? im->desc.width >> n->mip : 1;
        const uint32_t h = im->desc.height >> n->mip ? im->desc.height >> n->mip : 1;
        const uint32_t d = im->desc.type == VK_IMAGE_TYPE_3D ?
            (im->desc.depth_or_layers >> n->mip ? im->desc.depth_or_layers >> n->mip : 1) :
            im->desc.depth_or_layers;
        const VkDeviceSize size = (VkDeviceSize)w * h * d * block;
        if (!block || !size || size > (64ull << 20)) continue;
        BD12Buffer *rb = bd12_buffer_create_committed(device, BD12_HEAP_READBACK, size);
        if (!rb) continue;
        bd12_cmd_end_rendering(list);
        bd12_cmd_global_barrier(list);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, n->mip, 0,
                                  im->desc.type == VK_IMAGE_TYPE_3D ? 1 : d },
            .imageExtent = { w, h, im->desc.type == VK_IMAGE_TYPE_3D ? d : 1 }
        };
        device->vk.CmdCopyImageToBuffer(list->command_buffer, im->image,
                                        VK_IMAGE_LAYOUT_GENERAL, rb->buffer, 1, &region);
        bd12_cmd_global_barrier(list);
        pthread_mutex_lock(&g_lock);
        if (g_cap_count < MAX_CAPTURES) {
            Capture *c = &g_caps[g_cap_count++];
            c->readback = rb;
            c->size = size;
            snprintf(c->name, sizeof(c->name), "cap_%u_%016llx_img%u_s%u_%ux%ux%u_b%u_%s", seq,
                     (unsigned long long)hash, n->reg, n->space, w, h, d, block,
                     second ? "post2" : "post");
            fprintf(stderr, "[CAPTURE] %s bytes=%llu\n", c->name, (unsigned long long)size);
            rb = NULL;
        }
        pthread_mutex_unlock(&g_lock);
        if (rb) bd12_buffer_destroy(rb);
    }
}

void bd12_capture_end(void) { g_enabled = 0; }

/* Indirect draws of the traced frame (BEER_BD12_CAPTURE_DRAWS=1): the GPU count
 * word and up to 128 argument records, taken right before the draw. */
void bd12_capture_indirect(BD12CmdList *list, uint64_t pso, uint32_t type,
                           BD12Buffer *args, VkDeviceSize arg_offset,
                           BD12Buffer *count, VkDeviceSize count_offset,
                           uint32_t max_count, uint32_t stride)
{
    if (!getenv("BEER_BD12_CAPTURE_DIR") || !getenv("BEER_BD12_CAPTURE_DRAWS") ||
        !bd12_trace_active() || !args || (type > 1 && type != 10)) return;   /* draws and DISPATCH_MESH */
    BD12Device *device = list->device;
    static uint32_t ordinal;
    const uint32_t n = __atomic_add_fetch(&ordinal, 1, __ATOMIC_RELAXED);
    const uint32_t records = max_count < 128 ? max_count : 128;
    const VkDeviceSize arg_bytes = (VkDeviceSize)records * (stride ? stride : 20);
    BD12Buffer *rb_args = arg_bytes && arg_offset + arg_bytes <= args->size ?
        bd12_buffer_create_committed(device, BD12_HEAP_READBACK, arg_bytes) : NULL;
    BD12Buffer *rb_count = count && count_offset + 4 <= count->size ?
        bd12_buffer_create_committed(device, BD12_HEAP_READBACK, 4) : NULL;
    bd12_cmd_end_rendering(list);
    bd12_cmd_global_barrier(list);
    if (rb_args) {
        const VkBufferCopy r = { arg_offset, 0, arg_bytes };
        device->vk.CmdCopyBuffer(list->command_buffer, args->buffer, rb_args->buffer, 1, &r);
    }
    if (rb_count) {
        const VkBufferCopy r = { count_offset, 0, 4 };
        device->vk.CmdCopyBuffer(list->command_buffer, count->buffer, rb_count->buffer, 1, &r);
    }
    bd12_cmd_global_barrier(list);
    pthread_mutex_lock(&g_lock);
    for (int k = 0; k < 2; ++k) {
        BD12Buffer *rb = k ? rb_count : rb_args;
        if (!rb || g_cap_count == MAX_CAPTURES) { if (rb) bd12_buffer_destroy(rb); continue; }
        Capture *c = &g_caps[g_cap_count++];
        c->readback = rb;
        c->size = k ? 4 : arg_bytes;
        snprintf(c->name, sizeof(c->name), "ei_%u_pso%016llx_max%u_args%llx_%s", n,
                 (unsigned long long)pso, max_count,
                 (unsigned long long)(args->va + arg_offset), k ? "count" : "args");
    }
    pthread_mutex_unlock(&g_lock);
}

/* Readback destinations written during the traced frame (BEER_BD12_RB_DUMP=1):
 * their host contents are written to disk at the frame's present. */
typedef struct { BD12Buffer *dst; VkDeviceSize offset, size; uint64_t src_va; } RbRef;
static RbRef g_rb[64];
static uint32_t g_rb_count;
void bd12_capture_readback(BD12Buffer *dst, VkDeviceSize offset, VkDeviceSize size, uint64_t src_va)
{
    const char *mode = getenv("BEER_BD12_RB_DUMP");
    if (!mode || (strcmp(mode, "all") && !bd12_trace_active()) || !dst || !dst->cpu) return;
    pthread_mutex_lock(&g_lock);
    if (g_rb_count < 64) g_rb[g_rb_count++] = (RbRef){ dst, offset, size, src_va };
    pthread_mutex_unlock(&g_lock);
}
int bd12_capture_rb_pending(void) { return g_rb_count != 0; }
void bd12_capture_rb_flush(void)
{
    const char *dir = getenv("BEER_BD12_CAPTURE_DIR");
    const char *mode = getenv("BEER_BD12_RB_DUMP");
    if (mode && !strcmp(mode, "all")) {
        static unsigned frame;
        ++frame;
        for (uint32_t i = 0; i < g_rb_count; ++i) {
            const uint32_t *w = (const uint32_t *)((char *)g_rb[i].dst->cpu + g_rb[i].offset);
            uint32_t nz = 0, mx = 0;
            for (VkDeviceSize k = 0; k < g_rb[i].size / 4; ++k) { nz += w[k] != 0; if (w[k] > mx) mx = w[k]; }
            if (frame % 20 == 0)
                fprintf(stderr, "[RBDATA] frame=%u src=%llx size=%llu nonzero=%u max=%u\n", frame,
                        (unsigned long long)g_rb[i].src_va, (unsigned long long)g_rb[i].size, nz, mx);
        }
        g_rb_count = 0;
        return;
    }
    for (uint32_t i = 0; dir && i < g_rb_count; ++i) {
        char path[512];
        snprintf(path, sizeof(path), "%s/rb_%u_src%llx_size%llu.bin", dir, i,
                 (unsigned long long)g_rb[i].src_va, (unsigned long long)g_rb[i].size);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite((char *)g_rb[i].dst->cpu + g_rb[i].offset, 1, g_rb[i].size, f); fclose(f); }
    }
    g_rb_count = 0;
}

/* ---- Render-target dump (BEER_BD12_CAPTURE_RT=1, needs CAPTURE_DIR + a traced frame) ---- */
static uint64_t g_rt_bytes;
/* Frame breakdown requested over the control socket: the folder, and 0 idle / 1 armed / 2 written. */
static char g_frame_dir[512];
static _Atomic int g_frame_state;
/* What one frame breakdown records: 0 render passes (colour targets and depth when a pass ends), 1 also compute
 * dispatches (the images each one wrote), 2 every draw and dispatch (reduced pictures, no depth). */
static _Atomic int g_frame_mode;
static uint32_t g_step_seq;       /* one sequence for passes, draws and dispatches: the pictures sort in recording order */
int bd12_frame_capture_request(const char *dir, int mode)
{
    if (!dir || !*dir || strlen(dir) >= sizeof(g_frame_dir) || (g_frame_state == 1 && g_cap_count)) return 0;
    pthread_mutex_lock(&g_lock);
    snprintf(g_frame_dir, sizeof(g_frame_dir), "%s", dir);
    pthread_mutex_unlock(&g_lock);
    g_frame_mode = mode < 0 ? 0 : mode > 2 ? 2 : mode;
    g_frame_state = 1;
    bd12_trace_request();
    return 1;
}

static int frame_mode_active(int at_least)
{
    return g_frame_state == 1 && g_frame_mode >= at_least && bd12_trace_active();
}

static void image_barrier(BD12CmdList *list, VkImage image, VkImageLayout from, VkImageLayout to,
                          VkAccessFlags2 src, VkAccessFlags2 dst)
{
    const VkImageMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, .srcAccessMask = src,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, .dstAccessMask = dst,
        .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    const VkDependencyInfo dep = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                                   .pImageMemoryBarriers = &b };
    bd12_cmd_pipeline_barrier(list, &dep);
}

/* One colour image (mip, layer) into host memory for the frame breakdown, reduced by `down` on the GPU first (a
 * nearest-neighbour blit into a small image) so thousands of steps fit the readback budget. */
static void capture_color(BD12CmdList *list, const BD12Image *im, uint32_t mip, uint32_t layer, int down,
                          const char *prefix, uint64_t hash)
{
    BD12Device *device = list->device;
    if (!im || im->desc.samples > 1) return;
    /* 3D images (e.g. froxel fog volumes): `layer` is the depth slice, copied at full size (no blit reduction). */
    const int is_3d = im->desc.type == VK_IMAGE_TYPE_3D;
    if (is_3d) down = 1;
    uint32_t block = 0;
    bd12_format_block(im->desc.format, VK_IMAGE_ASPECT_COLOR_BIT, NULL, NULL, &block);
    const uint32_t w = im->desc.width >> mip ? im->desc.width >> mip : 1;
    const uint32_t h = im->desc.height >> mip ? im->desc.height >> mip : 1;
    if (!block || w < 16 || h < 16) return;                 /* tiny lookup images: not worth a picture */
    if (down > 1 && (w / down < 8 || h / down < 8)) down = 1;
    if (down > 1) {
        /* A blit needs BLIT_SRC/BLIT_DST support for the format (integer and packed storage formats often lack it:
         * the driver crashed blitting one). Without it the image is copied at full size instead. */
        VkFormatProperties props = { 0 };
        if (device->get_format_properties) device->get_format_properties(device->physical_device, im->desc.format, &props);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        if ((props.optimalTilingFeatures & need) != need) down = 1;
    }
    const uint32_t ow = down > 1 ? w / down : w, oh = down > 1 ? h / down : h;
    const VkDeviceSize size = (VkDeviceSize)ow * oh * block;
    if (size > (64ull << 20)) return;
    pthread_mutex_lock(&g_lock);
    const int room = g_rt_bytes + size <= (3ull << 30) && g_cap_count < MAX_CAPTURES;
    if (room) g_rt_bytes += size;
    pthread_mutex_unlock(&g_lock);
    if (!room) return;
    BD12Buffer *rb = bd12_buffer_create_committed(device, BD12_HEAP_READBACK, size);
    if (!rb) return;
    VkImage tmp = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    bd12_cmd_end_rendering(list);
    bd12_cmd_global_barrier(list);
    if (down > 1) {
        const VkImageCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = im->desc.format,
            .extent = { ow, oh, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
        };
        VkMemoryRequirements req;
        if (device->vk.CreateImage(device->device, &info, NULL, &tmp) == VK_SUCCESS) {
            device->vk.GetImageMemoryRequirements(device->device, tmp, &req);
            uint32_t type = (uint32_t)device->memory_type[BD12_HEAP_DEFAULT];
            if (!(req.memoryTypeBits & (1u << type))) type = (uint32_t)__builtin_ctz(req.memoryTypeBits);
            const VkMemoryAllocateInfo alloc = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                                 .allocationSize = req.size, .memoryTypeIndex = type };
            if (device->vk.AllocateMemory(device->device, &alloc, NULL, &memory) != VK_SUCCESS ||
                device->vk.BindImageMemory(device->device, tmp, memory, 0) != VK_SUCCESS) {
                if (memory) device->vk.FreeMemory(device->device, memory, NULL);
                device->vk.DestroyImage(device->device, tmp, NULL);
                tmp = VK_NULL_HANDLE; memory = VK_NULL_HANDLE;
            }
        }
        if (!tmp) { bd12_buffer_destroy(rb); return; }
        image_barrier(list, tmp, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                      VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkImageBlit blit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1 },
            .srcOffsets = { { 0, 0, 0 }, { (int32_t)w, (int32_t)h, 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { { 0, 0, 0 }, { (int32_t)ow, (int32_t)oh, 1 } }
        };
        device->vk.CmdBlitImage(list->command_buffer, im->image, VK_IMAGE_LAYOUT_GENERAL, tmp,
                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        image_barrier(list, tmp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        const VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                           .imageExtent = { ow, oh, 1 } };
        device->vk.CmdCopyImageToBuffer(list->command_buffer, tmp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb->buffer, 1, &region);
    } else {
        const VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, is_3d ? 0 : layer, 1 },
                                           .imageOffset = { 0, 0, is_3d ? (int32_t)layer : 0 },
                                           .imageExtent = { w, h, 1 } };
        device->vk.CmdCopyImageToBuffer(list->command_buffer, im->image, VK_IMAGE_LAYOUT_GENERAL, rb->buffer, 1, &region);
    }
    bd12_cmd_global_barrier(list);
    pthread_mutex_lock(&g_lock);
    if (g_cap_count < MAX_CAPTURES) {
        Capture *c = &g_caps[g_cap_count++];
        memset(c, 0, sizeof(*c));
        c->readback = rb; c->size = size; c->is_rt = 1;
        c->rt_w = ow; c->rt_h = oh; c->rt_bpp = block; c->rt_fmt = im->desc.format;
        c->prescaled = down > 1;
        c->tmp_image = tmp; c->tmp_memory = memory; c->device = device;
        snprintf(c->name, sizeof(c->name), "%s_%ux%u_vk%u_h%llx", prefix, ow, oh, (unsigned)im->desc.format,
                 (unsigned long long)hash);   /* the size actually saved */
        rb = NULL; tmp = VK_NULL_HANDLE; memory = VK_NULL_HANDLE;
    }
    pthread_mutex_unlock(&g_lock);
    if (rb) bd12_buffer_destroy(rb);
    if (tmp) { device->vk.DestroyImage(device->device, tmp, NULL); device->vk.FreeMemory(device->device, memory, NULL); }
}

/* Frame breakdown: whole 3D images, at full precision. A shader that indexes the heap directly (UE5, SM 6.6) leaves no
 * list of what it reads, so every live 3D UAV image of the wanted size is saved. The size is the one whose texel count
 * equals the last W x 1 x 1 DispatchRays (UE5's ray traced fog shadows launch one ray per fog cell). */
#define MAX_VOLUMES 512
static BD12Image *g_volumes[MAX_VOLUMES];
static pthread_mutex_t g_volume_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_volume_texels;
void bd12_capture_volume_live(BD12Image *image, int live)
{
    if (image->desc.type != VK_IMAGE_TYPE_3D || !image->desc.allow_uav) return;
    pthread_mutex_lock(&g_volume_lock);
    for (uint32_t i = 0; i < MAX_VOLUMES; ++i)
        if (g_volumes[i] == (live ? NULL : image)) { g_volumes[i] = live ? image : NULL; break; }
    pthread_mutex_unlock(&g_volume_lock);
}

static uint64_t volume_texels(const BD12Image *im)
{
    return (uint64_t)im->desc.width * im->desc.height * im->desc.depth_or_layers;
}

static void capture_volumes(BD12CmdList *list, const char *tag)
{
    const uint64_t want = __atomic_load_n(&g_volume_texels, __ATOMIC_RELAXED);
    if (!want) return;
    bd12_cmd_end_rendering(list);
    bd12_cmd_global_barrier(list);
    pthread_mutex_lock(&g_volume_lock);
    for (uint32_t i = 0; i < MAX_VOLUMES; ++i) {
        const BD12Image *im = g_volumes[i];
        if (!im || volume_texels(im) != want || !__atomic_load_n(&im->initialized, __ATOMIC_ACQUIRE)) continue;
        uint32_t block = 0;
        bd12_format_block(im->desc.format, VK_IMAGE_ASPECT_COLOR_BIT, NULL, NULL, &block);
        const VkDeviceSize size = want * block;
        if (!size || size > (16ull << 20)) continue;
        BD12Buffer *rb = bd12_buffer_create_committed(list->device, BD12_HEAP_READBACK, size);
        if (!rb) continue;
        const VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { im->desc.width, im->desc.height, im->desc.depth_or_layers } };
        list->device->vk.CmdCopyImageToBuffer(list->command_buffer, im->image, VK_IMAGE_LAYOUT_GENERAL, rb->buffer, 1, &region);
        pthread_mutex_lock(&g_lock);
        if (g_cap_count < MAX_CAPTURES) {
            Capture *c = &g_caps[g_cap_count++];
            memset(c, 0, sizeof(*c));
            c->readback = rb; c->size = size;
            snprintf(c->name, sizeof(c->name), "vol_%s_i%03u_%ux%ux%u_vk%u", tag, i, im->desc.width, im->desc.height,
                     im->desc.depth_or_layers, (unsigned)im->desc.format);
            rb = NULL;
        }
        pthread_mutex_unlock(&g_lock);
        if (rb) bd12_buffer_destroy(rb);
    }
    pthread_mutex_unlock(&g_volume_lock);
    bd12_cmd_global_barrier(list);
}

void bd12_capture_rays_step(BD12CmdList *list, const uint32_t dims[3])
{
    if (dims[1] != 1 || dims[2] != 1) return;
    __atomic_store_n(&g_volume_texels, dims[0], __ATOMIC_RELAXED);
    if (!frame_mode_active(1)) return;
    char tag[32];
    snprintf(tag, sizeof(tag), "rays%04u", __atomic_add_fetch(&g_step_seq, 1, __ATOMIC_RELAXED));
    capture_volumes(list, tag);
}

/* Dispatch recorder (control command gfx_dispatch_rec: hash, dir, count): after a dispatch of one compute shader, saves
 * what it read and wrote: root constants, root CBVs/SRVs, and the first slots of every descriptor table (buffers, and
 * mip 0 of images). It takes `count` samples, each from another frame. Nothing is recorded before the dispatch, so a
 * missing dependency ahead of it still shows. */
static char g_rec_dir[512];
static uint64_t g_rec_hash;
static _Atomic int g_rec_left;
static int g_rec_sample;
int bd12_dispatch_rec_request(const char *dir, uint64_t hash, int count)
{
    if (!dir || !*dir || !hash || count < 1 || g_rec_left > 0 || g_frame_state == 1) return 0;
    snprintf(g_rec_dir, sizeof(g_rec_dir), "%s", dir);
    g_rec_hash = hash;
    g_rec_sample = 0;
    g_rec_left = count;
    return 1;
}

static void rec_add(BD12Buffer *rb, VkDeviceSize size, const char *name)
{
    pthread_mutex_lock(&g_lock);
    if (g_cap_count < MAX_CAPTURES) {
        Capture *c = &g_caps[g_cap_count++];
        memset(c, 0, sizeof(*c));
        c->readback = rb; c->size = size;
        snprintf(c->name, sizeof(c->name), "%s", name);
        rb = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    if (rb) bd12_buffer_destroy(rb);
}

static void rec_buffer(BD12CmdList *list, const BD12Buffer *b, VkDeviceSize at, VkDeviceSize size, const char *name)
{
    if (!b || at >= b->size) return;
    if (size > b->size - at) size = b->size - at;
    if (size > (1u << 20)) size = 1u << 20;
    size &= ~(VkDeviceSize)3;
    BD12Buffer *rb = size ? bd12_buffer_create_committed(list->device, BD12_HEAP_READBACK, size) : NULL;
    if (!rb) return;
    const VkBufferCopy region = { at, 0, size };
    list->device->vk.CmdCopyBuffer(list->command_buffer, b->buffer, rb->buffer, 1, &region);
    rec_add(rb, size, name);
}

static void rec_dispatch(BD12CmdList *list, const BD12BindState *state, uint64_t hash)
{
    if (g_rec_left <= 0 || hash != g_rec_hash || g_cap_count || !state || !state->root_signature) return;
    BD12Device *device = list->device;
    const int s = g_rec_sample++;
    const BD12DescriptorHeap *heap = list->heaps[0];
    char name[160];
    bd12_cmd_end_rendering(list);
    bd12_cmd_global_barrier(list);
    for (uint32_t p = 0; p < state->root_signature->parameter_count; ++p) {
        const BD12RootParameter *rp = &state->root_signature->parameters[p];
        const BD12RootArgument *arg = &state->arguments[p];
        if (rp->type == BD12_ROOT_CONSTANTS) {
            BD12Buffer *rb = bd12_buffer_create_committed(device, BD12_HEAP_READBACK, sizeof(arg->constants));
            if (rb && rb->cpu) memcpy(rb->cpu, arg->constants, sizeof(arg->constants));
            snprintf(name, sizeof(name), "rec%02d_p%02u_const_b%u_s%u", s, p, rp->shader_register, rp->space);
            if (rb) rec_add(rb, sizeof(arg->constants), name);
        } else if (rp->type != BD12_ROOT_TABLE) {
            VkDeviceSize at = 0;
            const BD12Buffer *b = arg->value ? bd12_va_resolve(device, arg->value, &at) : NULL;
            snprintf(name, sizeof(name), "rec%02d_p%02u_root%u_r%u_s%u", s, p, (unsigned)rp->type, rp->shader_register, rp->space);
            rec_buffer(list, b, at, 65536, name);
        } else if (heap && arg->value >= heap->gpu_base) {
            const uint64_t first = (arg->value - heap->gpu_base) / BD12_DESCRIPTOR_INCREMENT;
            for (uint32_t k = 0; k < 24 && first + k < heap->count; ++k) {
                const BD12Descriptor *d = &heap->descriptors[first + k];
                if ((d->kind == BD12_DESC_SRV_BUFFER || d->kind == BD12_DESC_UAV_BUFFER) && d->source_buffer) {
                    snprintf(name, sizeof(name), "rec%02d_p%02u_t%02u_buf_k%u_f%u_fmt%u_off%llu_range%llu_va%llx", s, p, k, d->kind,
                             d->flags, (unsigned)d->format, (unsigned long long)d->offset, (unsigned long long)d->range,
                             (unsigned long long)(d->source_buffer->va + d->offset));
                    rec_buffer(list, d->source_buffer, d->offset, d->range, name);
                } else if ((d->kind == BD12_DESC_SRV_IMAGE || d->kind == BD12_DESC_UAV_IMAGE) && d->image) {
                    const BD12Image *im = d->image;
                    const int is_3d = im->desc.type == VK_IMAGE_TYPE_3D;
                    const uint32_t depth = is_3d ? im->desc.depth_or_layers : 1;
                    uint32_t block = 0;
                    bd12_format_block(im->desc.format, VK_IMAGE_ASPECT_COLOR_BIT, NULL, NULL, &block);
                    const VkDeviceSize size = (VkDeviceSize)im->desc.width * im->desc.height * depth * block;
                    if (im->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !block || im->desc.samples > 1 || size > (8u << 20)) continue;
                    BD12Buffer *rb = bd12_buffer_create_committed(device, BD12_HEAP_READBACK, size);
                    if (!rb) continue;
                    const VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                                       .imageExtent = { im->desc.width, im->desc.height, depth } };
                    device->vk.CmdCopyImageToBuffer(list->command_buffer, im->image, VK_IMAGE_LAYOUT_GENERAL, rb->buffer, 1, &region);
                    snprintf(name, sizeof(name), "rec%02d_p%02u_t%02u_img_k%u_vk%u_%ux%ux%u", s, p, k, d->kind,
                             (unsigned)im->desc.format, im->desc.width, im->desc.height, depth);
                    rec_add(rb, size, name);
                }
            }
        }
    }
    bd12_cmd_global_barrier(list);
    --g_rec_left;
}

/* Frame breakdown, compute steps: the images a dispatch writes are the UAV images its root signature's descriptor
 * tables reach in the bound heap (heap-indexed SM 6.6 UAVs and root UAVs, which are buffers, are not seen). */
void bd12_capture_dispatch_step(BD12CmdList *list, const BD12BindState *state, uint64_t hash)
{
    if (g_rec_left > 0) rec_dispatch(list, state, hash);
    if (!frame_mode_active(1) || !state || !state->root_signature || !list->heaps[0]) return;
    const BD12RootSignature *rs = state->root_signature;
    const BD12DescriptorHeap *heap = list->heaps[0];
    struct { const BD12Image *image; uint32_t mip, layer, reg; } found[8];
    uint32_t n = 0;
    for (uint32_t p = 0; p < rs->parameter_count && n < 8; ++p) {
        const BD12RootParameter *rp = &rs->parameters[p];
        if (rp->type != BD12_ROOT_TABLE) continue;
        const uint64_t handle = state->arguments[p].value;
        if (handle < heap->gpu_base) continue;
        const uint64_t first = (handle - heap->gpu_base) / BD12_DESCRIPTOR_INCREMENT;
        uint32_t next = 0;
        for (uint32_t r = 0; r < rp->range_count && n < 8; ++r) {
            const BD12DescriptorRange *dr = &rp->ranges[r];
            const uint32_t offset = dr->offset == BD12_RANGE_APPEND ? next : dr->offset;
            next = dr->count == UINT32_MAX ? offset : offset + dr->count;
            if (dr->type != BD12_RANGE_UAV) continue;
            const uint32_t count = dr->count == UINT32_MAX || dr->count > 8 ? 8 : dr->count;
            for (uint32_t i = 0; i < count && n < 8; ++i) {
                const uint64_t k = first + offset + i;
                if (k >= heap->count) break;
                const BD12Descriptor *d = &heap->descriptors[k];
                if (d->kind != BD12_DESC_UAV_IMAGE || !d->image) continue;
                int dup = 0;
                for (uint32_t j = 0; j < n; ++j) dup |= found[j].image == d->image && found[j].mip == d->view_mip;
                if (dup) continue;
                found[n].image = d->image; found[n].mip = d->view_mip; found[n].layer = d->view_base_layer;
                found[n].reg = dr->base_register + i;
                ++n;
            }
        }
    }
    if (!n) return;
    const uint32_t step = __atomic_add_fetch(&g_step_seq, 1, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < n; ++i) {
        const BD12Image *im = found[i].image;
        const uint32_t w = im->desc.width >> found[i].mip ? im->desc.width >> found[i].mip : 1;
        const uint32_t h = im->desc.height >> found[i].mip ? im->desc.height >> found[i].mip : 1;
        (void)w; (void)h;
        char prefix[64];
        if (im->desc.type == VK_IMAGE_TYPE_3D && !i && volume_texels(im) == __atomic_load_n(&g_volume_texels, __ATOMIC_RELAXED)) {
            snprintf(prefix, sizeof(prefix), "cs%04u", step);
            capture_volumes(list, prefix);
        }
        if (im->desc.type == VK_IMAGE_TYPE_3D) {   /* up to 8 evenly spaced depth slices */
            const uint32_t depth = im->desc.depth_or_layers >> found[i].mip ? im->desc.depth_or_layers >> found[i].mip : 1;
            const uint32_t slices = depth < 8 ? depth : 8;
            for (uint32_t z = 0; z < slices; ++z) {
                const uint32_t slice = slices > 1 ? z * (depth - 1) / (slices - 1) : 0;
                snprintf(prefix, sizeof(prefix), "cs%04u_u%u_z%02u", step, found[i].reg, slice);
                capture_color(list, im, found[i].mip, slice, 1, prefix, hash);
            }
            continue;
        }
        snprintf(prefix, sizeof(prefix), "cs%04u_u%u", step, found[i].reg);
        capture_color(list, im, found[i].mip, found[i].layer, g_frame_mode >= 2 ? 4 : 2, prefix, hash);
    }
}

/* Frame breakdown "every step": a draw ends its rendering scope, so the pass capture records its targets now. */
void bd12_capture_draw_step(BD12CmdList *list)
{
    if (frame_mode_active(2)) bd12_cmd_end_rendering(list);
}
int bd12_frame_capture_state(void) { return g_frame_state; }

int bd12_capture_rt_enabled(void)
{
    static int cached = -1;
    if (cached < 0) cached = getenv("BEER_BD12_CAPTURE_RT") && getenv("BEER_BD12_CAPTURE_DIR");
    return (cached || g_frame_state == 1) && bd12_trace_active();
}

static void bd12_capture_depth_pass(BD12CmdList *list, uint32_t rt_pass);
void bd12_capture_rt_pass(BD12CmdList *list)
{
    if (!bd12_capture_rt_enabled()) return;
    if (getenv("BEER_BD12_CAPTURE_DEBUG")) fprintf(stderr, "[CAPTURE] rt pass rtv=%u dsv=%d\n", list->gfx.cap_rtv_count, list->gfx.cap_has_dsv);
    BD12Device *device = list->device;
    const uint32_t pass = __atomic_add_fetch(&g_step_seq, 1, __ATOMIC_RELAXED);
    if (!(g_frame_state == 1 && g_frame_mode >= 2))   /* every-step mode: thousands of lines and depth copies */
        fprintf(stderr, "[TRACE] pass end list=%p rt%03u\n", (void *)list, pass);
    if (g_frame_state == 1 && g_frame_mode >= 2) {
        /* Every step: reduced colour targets only. */
        for (uint32_t i = 0; i < list->gfx.cap_rtv_count; ++i) {
            const BD12Descriptor *d = &list->gfx.cap_rtv[i];
            if (d->kind != BD12_DESC_RTV || !d->image) continue;
            const uint32_t w = d->image->desc.width >> d->view_mip ? d->image->desc.width >> d->view_mip : 1;
            const uint32_t h = d->image->desc.height >> d->view_mip ? d->image->desc.height >> d->view_mip : 1;
            (void)w; (void)h;
            char prefix[64];
            snprintf(prefix, sizeof(prefix), "rt%04u_a%u", pass, i);
            capture_color(list, d->image, d->view_mip, d->view_base_layer, 4, prefix, list->gfx.cap_hash);
        }
        return;
    }
    if (list->gfx.cap_has_dsv) bd12_capture_depth_pass(list, pass);
    if (getenv("BEER_BD12_CAPTURE_RT_DEPTH_ONLY")) return;
    for (uint32_t i = 0; i < list->gfx.cap_rtv_count; ++i) {
        const BD12Descriptor *d = &list->gfx.cap_rtv[i];
        const BD12Image *im = d->image;
        if (d->kind != BD12_DESC_RTV || !im || im->desc.samples > 1) continue;
        uint32_t block = 0;
        bd12_format_block(im->desc.format, VK_IMAGE_ASPECT_COLOR_BIT, NULL, NULL, &block);
        const uint32_t w = im->desc.width >> d->view_mip ? im->desc.width >> d->view_mip : 1;
        const uint32_t h = im->desc.height >> d->view_mip ? im->desc.height >> d->view_mip : 1;
        const VkDeviceSize size = (VkDeviceSize)w * h * block;
        if (!block || !size || size > (64ull << 20)) continue;
        if (g_rt_bytes + size > (3ull << 30) || g_cap_count >= MAX_CAPTURES) continue;
        BD12Buffer *rb = bd12_buffer_create_committed(device, BD12_HEAP_READBACK, size);
        if (!rb) continue;
        bd12_cmd_global_barrier(list);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, d->view_mip, d->view_base_layer, 1 },
            .imageExtent = { w, h, 1 }
        };
        device->vk.CmdCopyImageToBuffer(list->command_buffer, im->image,
                                        VK_IMAGE_LAYOUT_GENERAL, rb->buffer, 1, &region);
        bd12_cmd_global_barrier(list);
        pthread_mutex_lock(&g_lock);
        if (g_cap_count < MAX_CAPTURES) {
            Capture *c = &g_caps[g_cap_count++];
            memset(c, 0, sizeof(*c));
            c->readback = rb; c->size = size; c->is_rt = 1;
            c->rt_w = w; c->rt_h = h; c->rt_bpp = block; c->rt_fmt = im->desc.format;
            snprintf(c->name, sizeof(c->name), "rt%04u_a%u_%ux%u_vk%u_h%llx", pass, i, w, h,
                     (unsigned)im->desc.format, (unsigned long long)list->gfx.cap_hash);
            g_rt_bytes += size;
            rb = NULL;
        }
        pthread_mutex_unlock(&g_lock);
        if (rb) bd12_buffer_destroy(rb);
    }
}

/* Depth attachments (shadow maps): up to 6 array layers of maps up to ~2048x2048. */
static void bd12_capture_depth_pass(BD12CmdList *list, uint32_t rt_pass)
{
    BD12Device *device = list->device;
    const BD12Descriptor *d = &list->gfx.cap_dsv;
    const BD12Image *im = d->image;
    if (!im || im->desc.samples > 1 || !(d->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) return;
    const int fmt = (int)im->desc.format;
    if (fmt < 124 || fmt > 130 || fmt == 127) return;
    const uint32_t bpp = (fmt == 124 || fmt == 128) ? 2 : 4;
    const uint32_t w = im->desc.width >> d->view_mip ? im->desc.width >> d->view_mip : 1;
    const uint32_t h = im->desc.height >> d->view_mip ? im->desc.height >> d->view_mip : 1;
    uint64_t max_pix = g_frame_state == 1 ? 17000000 : 4300000;    /* frame breakdown: scene depth up to 4K+ */
    if (getenv("BEER_BD12_CAPTURE_DEPTH_MAXPIX")) max_pix = strtoull(getenv("BEER_BD12_CAPTURE_DEPTH_MAXPIX"), NULL, 10);
    if ((uint64_t)w * h > max_pix) return;
    static uint32_t dpass;
    const uint32_t pass = __atomic_add_fetch(&dpass, 1, __ATOMIC_RELAXED);
    const uint32_t layers = d->view_layers ? d->view_layers : 1;
    fprintf(stderr, "[SHADOWPASS] dp%03u dsv %ux%u vk%d layers=%u..+%u mip=%u clear=%d draws=%u pso=%llx\n",
            pass, w, h, fmt, d->view_base_layer, layers, d->view_mip,
            list->gfx.cap_clear_depth, list->gfx.cap_draws, (unsigned long long)list->gfx.cap_hash);
    for (uint32_t l = 0; l < layers && l < 6; ++l) {
        const VkDeviceSize size = (VkDeviceSize)w * h * bpp;
        if (g_rt_bytes + size > (3ull << 30) || g_cap_count >= MAX_CAPTURES) return;
        BD12Buffer *rb = bd12_buffer_create_committed(device, BD12_HEAP_READBACK, size);
        if (!rb) return;
        bd12_cmd_global_barrier(list);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, d->view_mip, d->view_base_layer + l, 1 },
            .imageExtent = { w, h, 1 }
        };
        device->vk.CmdCopyImageToBuffer(list->command_buffer, im->image,
                                        VK_IMAGE_LAYOUT_GENERAL, rb->buffer, 1, &region);
        bd12_cmd_global_barrier(list);
        pthread_mutex_lock(&g_lock);
        if (g_cap_count < MAX_CAPTURES) {
            Capture *c = &g_caps[g_cap_count++];
            memset(c, 0, sizeof(*c));
            c->readback = rb; c->size = size; c->is_rt = 1; c->is_depth = 1;
            c->rt_w = w; c->rt_h = h; c->rt_bpp = bpp; c->rt_fmt = im->desc.format;
            snprintf(c->name, sizeof(c->name), "rt%04u_dp%03u_l%u_%ux%u_vk%u_h%llx", rt_pass, pass, d->view_base_layer + l, w, h,
                     (unsigned)fmt, (unsigned long long)list->gfx.cap_hash);
            g_rt_bytes += size;
            rb = NULL;
        }
        pthread_mutex_unlock(&g_lock);
        if (rb) bd12_buffer_destroy(rb);
    }
}

/* Depth textures sampled by a traced compute dispatch (BEER_BD12_CAPTURE_SRV_DEPTH). */
static struct { const BD12Image *im; uint32_t layer, mip; } seen[256];
static uint32_t seen_count;
void bd12_capture_srv_depth(BD12CmdList *list, BD12Image *im, uint32_t mip, uint32_t base_layer,
                            uint32_t layers, uint64_t shader, uint32_t reg)
{
    if (!getenv("BEER_BD12_CAPTURE_DIR") || im->desc.samples > 1) return;
    const int fmt = (int)im->desc.format;
    if (fmt < 124 || fmt > 130 || fmt == 127) return;
    static uint32_t seq;
    BD12Device *device = list->device;
    const uint32_t bpp = (fmt == 124 || fmt == 128) ? 2 : 4;
    const uint32_t w = im->desc.width >> mip ? im->desc.width >> mip : 1;
    const uint32_t h = im->desc.height >> mip ? im->desc.height >> mip : 1;
    if ((uint64_t)w * h > 17000000ull) return;
    if (!layers) layers = 1;
    for (uint32_t l = 0; l < layers && l < 6; ++l) {
        const uint32_t layer = base_layer + l;
        int dup = 0;
        pthread_mutex_lock(&g_lock);
        for (uint32_t i = 0; i < seen_count; ++i)
            if (seen[i].im == im && seen[i].layer == layer && seen[i].mip == mip) dup = 1;
        if (!dup && seen_count < 256) { seen[seen_count].im = im; seen[seen_count].layer = layer; seen[seen_count].mip = mip; ++seen_count; }
        pthread_mutex_unlock(&g_lock);
        if (dup) continue;
        const VkDeviceSize size = (VkDeviceSize)w * h * bpp;
        if (g_rt_bytes + size > (3ull << 30) || g_cap_count >= MAX_CAPTURES) return;
        BD12Buffer *rb = bd12_buffer_create_committed(device, BD12_HEAP_READBACK, size);
        if (!rb) return;
        bd12_cmd_end_rendering(list);
        bd12_cmd_global_barrier(list);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, mip, layer, 1 },
            .imageExtent = { w, h, 1 }
        };
        device->vk.CmdCopyImageToBuffer(list->command_buffer, im->image,
                                        VK_IMAGE_LAYOUT_GENERAL, rb->buffer, 1, &region);
        bd12_cmd_global_barrier(list);
        pthread_mutex_lock(&g_lock);
        if (g_cap_count < MAX_CAPTURES) {
            Capture *c = &g_caps[g_cap_count++];
            memset(c, 0, sizeof(*c));
            c->readback = rb; c->size = size; c->is_rt = 1; c->is_depth = 1;
            c->rt_w = w; c->rt_h = h; c->rt_bpp = bpp; c->rt_fmt = im->desc.format;
            snprintf(c->name, sizeof(c->name), "sd%03u_cs%llx_t%u_l%u_%ux%u_vk%d", ++seq,
                     (unsigned long long)shader, reg, layer, w, h, fmt);
            g_rt_bytes += size;
            rb = NULL;
        }
        pthread_mutex_unlock(&g_lock);
        if (rb) bd12_buffer_destroy(rb);
    }
}

void bd12_capture_srv_depth_reset(void) {}

/* One whole image for a diagnostic dump (the inputs and output of a DLSS evaluation): colour formats as the frame
 * breakdown saves them, depth as the sampled-depth capture. Written with the next capture flush. */
void bd12_capture_image(BD12CmdList *list, BD12Image *im, const char *name)
{
    if (!list || !im || !getenv("BEER_BD12_CAPTURE_DIR")) return;
    if (im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) { bd12_capture_srv_depth(list, im, 0, 0, 1, 0, 0); return; }
    capture_color(list, im, 0, 0, 1, name, 0);
}

static float rt_half(uint16_t h)
{
    const uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 31, man = h & 1023;
    float v;
    if (!exp) v = (float)man * (1.0f / 16777216.0f);
    else if (exp == 31) v = man ? 0.0f : 65504.0f;
    else v = (1.0f + man / 1024.0f) * __builtin_powif(2.0f, (int)exp - 15);
    return sign ? -v : v;
}

static float rt_f11(uint32_t bits, int mant_bits)
{
    const uint32_t man = bits & ((1u << mant_bits) - 1), exp = bits >> mant_bits;
    if (!exp) return (float)man / (float)(1u << mant_bits) * __builtin_powif(2.0f, -14);
    if (exp == 31) return 65504.0f;
    return (1.0f + (float)man / (float)(1u << mant_bits)) * __builtin_powif(2.0f, (int)exp - 15);
}

static uint8_t rt_tone(float x, int hdr)
{
    if (x != x || x < 0) x = 0;
    if (hdr) {
        x = x / (1.0f + x);
        float y = x > 1.0f ? x : 1.0f;
        for (int k = 0; k < 24; ++k) y = 0.5f * (y + x / y);
        x = x > 0 ? y : 0;
    }
    if (x > 1) x = 1;
    return (uint8_t)(x * 255.0f + 0.5f);
}

/* Converts one render target to a downscaled binary PPM. Returns 0 if the format is not handled. */
static int rt_write_ppm(const Capture *c, const char *dir)
{
    const uint8_t *src = c->readback->cpu;
    if (!src) return 0;
    int scale = c->prescaled ? 1 : g_frame_state == 1 ? 2 : 4;      /* frame breakdown: larger pictures */
    if (getenv("BEER_BD12_CAPTURE_RT_SCALE")) scale = atoi(getenv("BEER_BD12_CAPTURE_RT_SCALE"));
    if (scale < 1) scale = 1;
    const uint32_t ow = (c->rt_w + scale - 1) / scale, oh = (c->rt_h + scale - 1) / scale;
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.ppm", dir, c->name);
    uint8_t *out = malloc((size_t)ow * oh * 3);
    if (!out) return 0;
    int ok = 1;
    if (c->is_depth) {
        float lo = 1e30f, hi = -1e30f;
        float *vals = malloc((size_t)ow * oh * sizeof(float));
        if (!vals) { free(out); return 0; }
        for (uint32_t oy = 0; oy < oh; ++oy)
            for (uint32_t ox = 0; ox < ow; ++ox) {
                const uint32_t x = ox * scale < c->rt_w ? ox * scale : c->rt_w - 1;
                const uint32_t y = oy * scale < c->rt_h ? oy * scale : c->rt_h - 1;
                const uint8_t *px = src + ((size_t)y * c->rt_w + x) * c->rt_bpp;
                float v;
                uint32_t u;
                if (c->rt_bpp == 2) { uint16_t h16; memcpy(&h16, px, 2); v = h16 / 65535.f; }
                else if ((int)c->rt_fmt == 125 || (int)c->rt_fmt == 129) { memcpy(&u, px, 4); v = (u & 0xffffff) / 16777215.f; }
                else memcpy(&v, px, 4);
                if (v != v) v = 0;
                vals[(size_t)oy * ow + ox] = v;
                if (v < lo) lo = v;
                if (v > hi) hi = v;
            }
        const float span = hi > lo ? hi - lo : 1.0f;
        for (size_t k = 0; k < (size_t)ow * oh; ++k) {
            uint8_t g = (uint8_t)(((vals[k] - lo) / span) * 255.0f + 0.5f);
            out[k * 3] = out[k * 3 + 1] = out[k * 3 + 2] = g;
        }
        fprintf(stderr, "[CAPTURE] depth %s range %.6f..%.6f\n", c->name, lo, hi);
        free(vals);
        FILE *f = fopen(path, "wb");
        if (f) { fprintf(f, "P6\n%u %u\n255\n", ow, oh); fwrite(out, 1, (size_t)ow * oh * 3, f); fclose(f); }
        free(out);
        return 1;
    }
    for (uint32_t oy = 0; oy < oh && ok; ++oy) {
        for (uint32_t ox = 0; ox < ow; ++ox) {
            const uint32_t x = ox * scale < c->rt_w ? ox * scale : c->rt_w - 1;
            const uint32_t y = oy * scale < c->rt_h ? oy * scale : c->rt_h - 1;
            const uint8_t *px = src + ((size_t)y * c->rt_w + x) * c->rt_bpp;
            float r = 0, g = 0, b = 0; int hdr = 0;
            uint32_t u32;
            switch ((int)c->rt_fmt) {
            case 37: case 43: r = px[0] / 255.f; g = px[1] / 255.f; b = px[2] / 255.f; break;
            case 44: case 50: b = px[0] / 255.f; g = px[1] / 255.f; r = px[2] / 255.f; break;
            case 9: r = g = b = px[0] / 255.f; break;
            case 16: r = px[0] / 255.f; g = px[1] / 255.f; break;
            case 64: memcpy(&u32, px, 4);
                r = (u32 & 1023) / 1023.f; g = ((u32 >> 10) & 1023) / 1023.f; b = ((u32 >> 20) & 1023) / 1023.f; break;
            case 122: memcpy(&u32, px, 4); hdr = 1;
                r = rt_f11(u32 & 2047, 6); g = rt_f11((u32 >> 11) & 2047, 6); b = rt_f11((u32 >> 22) & 1023, 5); break;
            case 97: hdr = 1; { const uint16_t *h = (const uint16_t *)px;
                r = rt_half(h[0]); g = rt_half(h[1]); b = rt_half(h[2]); } break;
            case 91: { const uint16_t *h = (const uint16_t *)px; r = h[0] / 65535.f; g = h[1] / 65535.f; b = h[2] / 65535.f; } break;
            case 83: hdr = 1; { const uint16_t *h = (const uint16_t *)px; r = rt_half(h[0]); g = rt_half(h[1]); } break;
            case 76: hdr = 1; { const uint16_t *h = (const uint16_t *)px; r = g = b = rt_half(h[0]); } break;
            case 70: { const uint16_t *h = (const uint16_t *)px; r = g = b = h[0] / 65535.f; } break;
            case 100: hdr = 1; { float f; memcpy(&f, px, 4); r = g = b = f; } break;
            case 103: hdr = 1; { float f[2]; memcpy(f, px, 8); r = f[0]; g = f[1]; } break;
            case 109: hdr = 1; { float f[4]; memcpy(f, px, 16); r = f[0]; g = f[1]; b = f[2]; } break;
            default: ok = 0; break;
            }
            if (!ok) break;
            uint8_t *o = out + ((size_t)oy * ow + ox) * 3;
            o[0] = rt_tone(r, hdr); o[1] = rt_tone(g, hdr); o[2] = rt_tone(b, hdr);
        }
    }
    if (ok) {
        FILE *f = fopen(path, "wb");
        if (f) { fprintf(f, "P6\n%u %u\n255\n", ow, oh); fwrite(out, 1, (size_t)ow * oh * 3, f); fclose(f); }
    }
    free(out);
    return ok;
}

/* Called at the traced frame's present after the GPU has drained. */
void bd12_capture_flush(void)
{
    const int frame = g_frame_state == 1;
    const char *dir = frame ? g_frame_dir : g_rec_dir[0] ? g_rec_dir : getenv("BEER_BD12_CAPTURE_DIR");
    if (!dir) return;
    g_rt_bytes = 0;
    seen_count = 0;
    for (uint32_t i = 0; i < g_cap_count; ++i) {
        Capture *c = &g_caps[i];
        if (c->is_rt) {
            if (getenv("BEER_BD12_CAPTURE_RAW") && c->readback->cpu) {   /* the texels as copied, for offline analysis */
                char raw[600];
                snprintf(raw, sizeof(raw), "%s/%s.raw", dir, c->name);
                FILE *f = fopen(raw, "wb");
                if (f) { fwrite(c->readback->cpu, 1, c->size, f); fclose(f); }
            }
            if (!rt_write_ppm(c, dir))
                fprintf(stderr, "[CAPTURE] unhandled render-target format %u (%s)\n", (unsigned)c->rt_fmt, c->name);
            bd12_buffer_destroy(c->readback);
            capture_free_tmp(c);
            continue;
        }
        char path[512];
        snprintf(path, sizeof(path), "%s/%s.bin", dir, c->name);
        FILE *f = fopen(path, "wb");
        if (f && c->readback->cpu) fwrite(c->readback->cpu, 1, c->size, f);
        if (f) fclose(f);
        bd12_buffer_destroy(c->readback);
    }
    if (g_cap_count)
        fprintf(stderr, "[CAPTURE] wrote %u buffers to %s\n", g_cap_count, dir);
    if (frame) {
        char path[600];
        snprintf(path, sizeof(path), "%s/done", dir);
        FILE *f = fopen(path, "w");
        if (f) { fprintf(f, "%u\n", g_cap_count); fclose(f); }
        g_frame_state = 2;
    }
    g_cap_count = 0;
    g_sequence = 0;
}

int bd12_capture_pending(void) { return g_cap_count != 0; }

/* BEER_BD12_SRV_DUMP=<dir>,<pso hash>[,<pso hash>...] (diagnostic): the images that draws of these graphics pipelines
 * sample through their root tables (any stage) are copied whole (mip 0, every slice or layer) into host memory at the
 * end of the command list that drew them, once per image; kill -USR1 writes them as <dir>/srv_<pso>_t<reg>_<w>x<h>x<d>
 * _vk<format>_l<layout>.raw. Shows the inputs of a draw (volumetric lightmap bricks, lookup volumes) for offline checks
 * such as Inf/NaN scans. */
typedef struct { BD12Image *image; uint32_t serial, reg; uint64_t pso; VkImageLayout layout; BD12Buffer *rb;
                 VkDeviceSize size; int written; } SrvDump;
#define SRV_DUMP_MAX 64
static SrvDump g_srv_dump[SRV_DUMP_MAX];
static uint32_t g_srv_dump_count;
static pthread_mutex_t g_srv_dump_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local struct { BD12CmdList *list; uint32_t n; uint32_t idx[SRV_DUMP_MAX]; } t_srv_pending;

static const char *srv_dump_dir(uint64_t *want, int *nwant)
{
    static char dir[512];
    static uint64_t hashes[8];
    static int n = -1;
    if (n < 0) {
        n = 0;
        const char *v = getenv("BEER_BD12_SRV_DUMP");
        const char *comma = v ? strchr(v, ',') : NULL;
        if (v && comma) {
            snprintf(dir, sizeof(dir), "%.*s", (int)(comma - v), v);
            for (const char *h = comma; h && n < 8; h = strchr(h + 1, ',')) hashes[n++] = strtoull(h + 1, NULL, 16);
        }
    }
    if (want) memcpy(want, hashes, sizeof(hashes));
    if (nwant) *nwant = n;
    return n ? dir : NULL;
}

void bd12_srv_dump_draw(BD12CmdList *list, uint64_t pso, const BD12BindState *state)
{
    uint64_t want[8];
    int n = 0;
    if (!srv_dump_dir(want, &n)) return;
    int match = 0;
    for (int i = 0; i < n; ++i) match |= want[i] == pso;
    if (!match || !state->root_signature || !list->heaps[0]) return;
    {   /* Armed only once "<dir>/arm" exists (checked at most every 100 ms), so the frame is the one the user is at. */
        static _Atomic int armed;
        static _Atomic long long last_check_ms;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const long long now = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (!atomic_load(&armed) && now - atomic_load(&last_check_ms) >= 100) {
            atomic_store(&last_check_ms, now);
            char arm[600];
            snprintf(arm, sizeof(arm), "%s/arm", srv_dump_dir(NULL, NULL));
            if (access(arm, F_OK) == 0) { atomic_store(&armed, 1); fprintf(stderr, "[SRVDUMP] armed\n"); }
        }
        if (!atomic_load(&armed)) return;
    }
    const BD12RootSignature *rs = state->root_signature;
    const BD12DescriptorHeap *heap = list->heaps[0];
    for (uint32_t p = 0; p < rs->parameter_count; ++p) {
        const BD12RootParameter *rp = &rs->parameters[p];
        const uint64_t v = state->arguments[p].value;
        if (rp->type != BD12_ROOT_TABLE || v < heap->gpu_base) continue;
        const uint64_t first = (v - heap->gpu_base) / BD12_DESCRIPTOR_INCREMENT;
        uint32_t next = 0;
        for (uint32_t r = 0; r < rp->range_count; ++r) {
            const BD12DescriptorRange *dr = &rp->ranges[r];
            const uint32_t off = dr->offset == BD12_RANGE_APPEND ? next : dr->offset;
            next = dr->count == UINT32_MAX ? off : off + dr->count;
            if (dr->type != BD12_RANGE_SRV) continue;
            const uint32_t count = dr->count == UINT32_MAX || dr->count > 32 ? 32 : dr->count;
            for (uint32_t i = 0; i < count; ++i) {
                const uint64_t idx = first + off + i;
                if (idx >= heap->count) break;
                const BD12Descriptor *d = &heap->descriptors[idx];
                if (d->kind != BD12_DESC_SRV_IMAGE) continue;
                BD12Image *im = __atomic_load_n(&d->image, __ATOMIC_ACQUIRE);
                const uint32_t serial = __atomic_load_n(&d->image_serial, __ATOMIC_RELAXED);
                if (!im || !bd12_live_has(im) || im->serial != serial || im->desc.samples > 1 ||
                    !(im->aspect & VK_IMAGE_ASPECT_COLOR_BIT))
                    continue;
                pthread_mutex_lock(&g_srv_dump_lock);
                int seen = 0;
                for (uint32_t k = 0; k < g_srv_dump_count && !seen; ++k)
                    seen = g_srv_dump[k].image == im && g_srv_dump[k].serial == serial;
                if (!seen && g_srv_dump_count < SRV_DUMP_MAX && t_srv_pending.n < SRV_DUMP_MAX &&
                    (!t_srv_pending.list || t_srv_pending.list == list)) {
                    const uint32_t k = g_srv_dump_count++;
                    g_srv_dump[k] = (SrvDump){ im, serial, dr->base_register + i, pso,
                                               d->image_layout ? d->image_layout : VK_IMAGE_LAYOUT_GENERAL, NULL, 0, 0 };
                    t_srv_pending.list = list;
                    t_srv_pending.idx[t_srv_pending.n++] = k;
                }
                pthread_mutex_unlock(&g_srv_dump_lock);
            }
        }
    }
}

/* At the end of a command list that drew a dumped pipeline (outside any render pass): the copies. */
void bd12_srv_dump_list_end(BD12CmdList *list)
{
    if (!t_srv_pending.n || t_srv_pending.list != list) return;
    BD12Device *device = list->device;
    for (uint32_t q = 0; q < t_srv_pending.n; ++q) {
        SrvDump *e = &g_srv_dump[t_srv_pending.idx[q]];
        const BD12Image *im = e->image;
        uint32_t block = 0, bw = 1, bh = 1;
        bd12_format_block(im->desc.format, VK_IMAGE_ASPECT_COLOR_BIT, &bw, &bh, &block);
        if (!block) continue;
        const uint32_t w = im->desc.width, h = im->desc.height;
        const uint32_t depth = im->desc.type == VK_IMAGE_TYPE_3D ? im->desc.depth_or_layers : 1;
        const uint32_t layers = im->desc.type == VK_IMAGE_TYPE_3D ? 1 : im->desc.depth_or_layers;
        const VkDeviceSize size = (VkDeviceSize)((w + bw - 1) / bw) * ((h + bh - 1) / bh) * block * depth * layers;
        if (!size || size > (256u << 20)) continue;
        e->rb = bd12_buffer_create_committed(device, BD12_HEAP_READBACK, size);
        if (!e->rb || !e->rb->cpu) { e->rb = NULL; continue; }
        e->size = size;
        const VkImageMemoryBarrier2 to = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
            .oldLayout = e->layout, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = im->image, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers }
        };
        VkDependencyInfo dep = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                                 .pImageMemoryBarriers = &to };
        bd12_cmd_pipeline_barrier(list, &dep);
        const VkBufferImageCopy region = { 0, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layers }, { 0, 0, 0 },
                                           { w, h, depth } };
        device->vk.CmdCopyImageToBuffer(list->command_buffer, im->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                        e->rb->buffer, 1, &region);
        VkImageMemoryBarrier2 back = to;
        back.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT; back.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        back.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        back.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; back.newLayout = e->layout;
        dep.pImageMemoryBarriers = &back;
        bd12_cmd_pipeline_barrier(list, &dep);
    }
    t_srv_pending.n = 0;
    t_srv_pending.list = NULL;
}

void bd12_srv_dump_write(void)
{
    const char *dir = srv_dump_dir(NULL, NULL);
    if (!dir) return;
    pthread_mutex_lock(&g_srv_dump_lock);
    for (uint32_t k = 0; k < g_srv_dump_count; ++k) {
        SrvDump *e = &g_srv_dump[k];
        if (!e->rb || e->written) continue;
        const BD12ImageDesc *d = &e->image->desc;
        char path[700];
        snprintf(path, sizeof(path), "%s/srv_%016llx_t%u_%ux%ux%u_vk%d_l%d_%s.raw", dir, (unsigned long long)e->pso,
                 e->reg, d->width, d->height, d->depth_or_layers, (int)d->format, (int)e->layout,
                 d->type == VK_IMAGE_TYPE_3D ? "3d" : "2d");
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(e->rb->cpu, 1, e->size, f); fclose(f); e->written = 1; }
        fprintf(stderr, "[SRVDUMP] %s (%llu bytes)\n", path, (unsigned long long)e->size);
    }
    pthread_mutex_unlock(&g_srv_dump_lock);
}
