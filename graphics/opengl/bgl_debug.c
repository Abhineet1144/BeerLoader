/* Beer OpenGL (BGL): diagnostics. BEER_GL_DUMP_DIR=<dir>: when <dir>/arm exists at a SwapBuffers, every RGBA8
 * texture of at least 64x64 is read back (level 0, layer 0) and written as <dir>/tex<name>-<w>x<h>.ppm (plus an alpha
 * .pgm), then the arm file is removed. Rows are written in upload order (the application's image orientation). */
#include "bgl_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static unsigned g_dump_seq;   /* dump number: file names d<seq>-tex... */

static float half_to_float(uint16_t h)
{
    const int e = (h >> 10) & 31, m = h & 1023;
    const float x = e == 0 ? m / 1024.0f / 16384.0f : e == 31 ? 65504.0f : (1.0f + m / 1024.0f) * (float)(1 << e) / 32768.0f;
    return h & 0x8000 ? -x : x;
}

/* Writes level `level` as <dir>/tex<name>-l<level>-WxH.ppm (+ -alpha.pgm). 8-bit formats are written as they are;
 * 16-bit unorm keeps the high byte; float formats are tone-mapped x/(1+x). Also prints the mean and the mean absolute
 * difference between horizontal neighbours of the luminance (a noise measure). */
static void dump_texture(BglContext *ctx, BglTexture *t, const char *dir, uint32_t level)
{
    const VkFormat vk = t->format->vk;
    const int kind = vk == VK_FORMAT_R8G8B8A8_UNORM || vk == VK_FORMAT_R8G8B8A8_SRGB ? 0
                   : vk == VK_FORMAT_R16G16B16A16_UNORM ? 1 : vk == VK_FORMAT_R16G16B16A16_SFLOAT ? 2
                   : vk == VK_FORMAT_R32G32B32A32_SFLOAT ? 3 : -1;
    if (kind < 0) return;
    const uint32_t texel = t->format->bytes;
    uint32_t w = t->width >> level, h = t->height >> level;
    if (!w) w = 1;
    if (!h) h = 1;
    const VkDeviceSize size = (VkDeviceSize)w * h * texel;
    BglRes *readback = bgl_res_buffer(size);
    if (!readback) return;
    bgl_image_init(ctx, t->image);
    bgl_transfer_begin(ctx);
    const VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 },
        .imageExtent = { w, h, 1 },
    };
    g_bgl.device->vk.CmdCopyImageToBuffer(ctx->cmd->command_buffer, t->image->image->image, VK_IMAGE_LAYOUT_GENERAL,
                                          readback->buffer->buffer, 1, &region);
    bgl_ref(ctx, t->image);
    bgl_ref(ctx, readback);
    bgl_barrier(ctx);
    bgl_flush(ctx, 1);
    bgl_wait_serial(readback->use_serial);
    char path[512];
    snprintf(path, sizeof(path), "%s/d%u-tex%u-l%u-%ux%u.ppm", dir, g_dump_seq, t->name, level, w, h);
    FILE *rgb = fopen(path, "wb");
    snprintf(path, sizeof(path), "%s/d%u-tex%u-l%u-%ux%u-alpha.pgm", dir, g_dump_seq, t->name, level, w, h);
    FILE *alpha = fopen(path, "wb");
    const uint8_t *p = readback->buffer->cpu;
    if (kind >= 2) {   /* float formats: the raw texels too (<name>.raw, row 0 = image row 0) */
        snprintf(path, sizeof(path), "%s/d%u-tex%u-l%u-%ux%u-fmt%d.raw", dir, g_dump_seq, t->name, level, w, h, (int)vk);
        FILE *raw = fopen(path, "wb");
        if (raw) { fwrite(p, 1, (size_t)size, raw); fclose(raw); }
    }
    if (rgb) setvbuf(rgb, NULL, _IOFBF, 1 << 20);
    if (alpha) setvbuf(alpha, NULL, _IOFBF, 1 << 20);
    if (rgb) fprintf(rgb, "P6\n%u %u\n255\n", w, h);
    if (alpha) fprintf(alpha, "P5\n%u %u\n255\n", w, h);
    double sum = 0, diff = 0, prev = 0;
    for (size_t i = 0; i < (size_t)w * h; ++i) {
        float c[4];
        const uint8_t *q = p + i * texel;
        for (int k = 0; k < 4; ++k) {
            if (kind == 0) c[k] = q[k] / 255.0f;
            else if (kind == 1) { uint16_t v; memcpy(&v, q + k * 2, 2); c[k] = v / 65535.0f; }
            else if (kind == 2) { uint16_t v; memcpy(&v, q + k * 2, 2); c[k] = half_to_float(v); }
            else memcpy(&c[k], q + k * 4, 4);
        }
        const double lum = 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2];
        sum += lum;
        if (i % w) diff += lum > prev ? lum - prev : prev - lum;
        prev = lum;
        uint8_t out[4];
        for (int k = 0; k < 4; ++k) {
            float v = c[k] != c[k] ? 0.0f : c[k];
            if (kind >= 2 && k < 3) v = v > 0 ? v / (1.0f + v) : 0.0f;
            out[k] = (uint8_t)(v < 0 ? 0 : v > 1 ? 255 : v * 255.0f + 0.5f);
        }
        if (rgb) fwrite(out, 1, 3, rgb);
        if (alpha) fputc(out[3], alpha);
    }
    if (rgb) fclose(rgb);
    if (alpha) fclose(alpha);
    bgl_res_release(ctx, readback);
    fprintf(stderr, "[GL] dumped texture %u level %u (%ux%u fmt %d): mean luminance %.5f, neighbour difference %.5f\n",
            t->name, level, w, h, (int)vk, sum / ((double)w * h), diff / ((double)(w - 1 ? w - 1 : 1) * h));
}

int bgl_trace_texture(const BglTexture *texture)
{
    static long name = -2;
    if (name == -2) { const char *env = getenv("BEER_GL_TRACE_TEXTURE"); name = env ? atol(env) : -1; }
    return texture && name >= 0 && (long)texture->name == name;
}

static void pixel_report(BglContext *ctx);
static void stats_frame(void);
int g_bgl_dbg_nocull, g_bgl_dbg_blend_nodepth, g_bgl_dbg_nodepth, g_bgl_dbg_noblend;

static int flag_file(const char *dir, const char *name)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    return access(path, F_OK) == 0;
}

void bgl_debug_frame(BglContext *ctx)
{
    if (g_bgl_stats_on < 0) { const char *e = getenv("BEER_GL_STATS"); g_bgl_stats_on = e && *e == '1'; }
    if (g_bgl_stats_on) stats_frame();
    static const char *dir;
    static int checked;
    if (!checked) { dir = getenv("BEER_GL_DUMP_DIR"); checked = 1; }
    if (!dir) return;
    const int nocull = flag_file(dir, "nocull"), blend = flag_file(dir, "blendnodepth"), nodepth = flag_file(dir, "nodepth");
    const int noblend = flag_file(dir, "noblend");
    {
        extern int g_bgl_dbg_nobarrier;
        const int nobarrier = flag_file(dir, "nobarrier");
        if (nobarrier != g_bgl_dbg_nobarrier) fprintf(stderr, "[GL] debug switch: nobarrier %d\n", nobarrier);
        g_bgl_dbg_nobarrier = nobarrier;
    }
    if (nocull != g_bgl_dbg_nocull || blend != g_bgl_dbg_blend_nodepth || nodepth != g_bgl_dbg_nodepth ||
        noblend != g_bgl_dbg_noblend)
        fprintf(stderr, "[GL] debug switches: nocull %d blendnodepth %d nodepth %d noblend %d\n", nocull, blend, nodepth,
                noblend);
    g_bgl_dbg_noblend = noblend;
    g_bgl_dbg_nocull = nocull;
    g_bgl_dbg_blend_nodepth = blend;
    g_bgl_dbg_nodepth = nodepth;
    {
        extern int g_bgl_dbg_checkidx;
        char path[512];
        snprintf(path, sizeof(path), "%s/checkidx", dir);
        g_bgl_dbg_checkidx = access(path, F_OK) == 0;
        if (g_bgl_dbg_checkidx) { extern int g_bgl_trace_rearm; g_bgl_trace_rearm = 1; unlink(path); fprintf(stderr, "[GL] checkidx: checking the next frame\n"); }
    }
    pixel_report(ctx);
    {
        char path[512];
        snprintf(path, sizeof(path), "%s/pixel", dir);
        g_bgl_dbg_pixel = access(path, F_OK) == 0;
        if (g_bgl_dbg_pixel) { unlink(path); fprintf(stderr, "[GL] pixel: tracing the next frame\n"); }
    }
    char arm[512];
    snprintf(arm, sizeof(arm), "%s/arm", dir);
    if (access(arm, F_OK)) return;
    unlink(arm);
    ++g_dump_seq;
    BglNames *names = &ctx->objects->textures;
    for (uint32_t n = 1; n < names->capacity; ++n) {
        BglTexture *t = names->items[n];
        if (!t) continue;
        fprintf(stderr, "[GL] texture %u target 0x%04x vk %d %ux%ux%u levels %u defined 0x%x image %p\n", t->name,
                t->target, t->format ? (int)t->format->vk : -1, t->width, t->height, t->depth, t->levels, t->defined,
                (void *)t->image);
        if (!t->image || !t->format || !(t->format->aspect & VK_IMAGE_ASPECT_COLOR_BIT) ||
            t->width < 16 || t->height < 16 || t->target == GL_TEXTURE_3D)
            continue;
        {   /* BEER_GL_DUMP_SIZE=WxH: only textures of that size */
            /* <dir>/size (file contents "WxH") overrides BEER_GL_DUMP_SIZE, so it can change without a restart */
            static char from_file[32];
            const char *only = getenv("BEER_GL_DUMP_SIZE");
            char size_path[512];
            snprintf(size_path, sizeof(size_path), "%s/size", dir);
            FILE *sf = fopen(size_path, "r");
            if (sf) { if (fgets(from_file, sizeof(from_file), sf)) only = from_file; fclose(sf); }
            unsigned ow, oh;
            if (only && sscanf(only, "%ux%u", &ow, &oh) == 2 && (t->width != ow || t->height != oh)) continue;
        }
        const uint32_t levels = t->format->bytes == 4 ? 5 : 1;   /* render targets: level 0 */
        for (uint32_t level = 0; level < t->levels && level < levels; ++level) dump_texture(ctx, t, dir, level);
    }
}

/* One-frame check of blended indexed draws (flag file <dir>/checkidx, consumed): waits for pending copies, then reads
 * the index and vertex data the draw will use and reports quads whose indices break the quad pattern, point outside the
 * vertex buffer, or whose vertex colour is zero. */
int g_bgl_dbg_checkidx;
int g_bgl_trace_rearm;

void bgl_debug_check_draw(BglContext *ctx, GLsizei count, GLenum type, const void *indices, GLint base_vertex)
{
    static int frame_draws;
    BglBuffer *elements = ctx->vao->elements;
    if (!elements || !elements->storage || !elements->storage->buffer->cpu ||
        (type != GL_UNSIGNED_INT && type != GL_UNSIGNED_SHORT)) return;
    const BglAttrib *color = NULL, *light = NULL;
    for (int a = 0; a < BGL_MAX_ATTRIBS; ++a) {
        const BglAttrib *at = &ctx->vao->attribs[a];
        if (!at->enabled || !at->buffer || !at->buffer->storage) continue;
        if (at->size == 4 && at->type == GL_UNSIGNED_BYTE && !at->integer) color = at;
        if (at->size == 4 && at->type == GL_UNSIGNED_BYTE && at->integer) light = at;
    }
    if (!color || !color->buffer->storage->buffer->cpu) return;
    const BglAttrib *position = NULL, *texcoord = NULL;
    for (int a = 0; a < BGL_MAX_ATTRIBS; ++a) {
        const BglAttrib *at = &ctx->vao->attribs[a];
        if (!at->enabled || !at->buffer || !at->integer) continue;
        if (at->size == 2 && at->type == GL_UNSIGNED_INT) position = at;
        if (at->size == 2 && at->type == GL_UNSIGNED_SHORT) texcoord = at;
    }
    if (bgl_res_busy(ctx, elements->storage) || bgl_res_busy(ctx, color->buffer->storage)) bgl_flush(ctx, 1);
    bgl_wait_serial(elements->storage->use_serial);
    bgl_wait_serial(color->buffer->storage->use_serial);
    const uint32_t isize = type == GL_UNSIGNED_INT ? 4 : 2;
    const uint8_t *ip = (const uint8_t *)elements->storage->buffer->cpu + (uintptr_t)indices;
    const uint8_t *vb = color->buffer->storage->buffer->cpu;
    const VkDeviceSize vsize = color->buffer->storage->buffer->size;
    const GLsizei stride = color->stride ? color->stride : 4;
    uint32_t bad_pattern = 0, oob = 0, alpha0 = 0, black = 0, quads = (uint32_t)count / 6, max_index = 0;
    int shown = 0;
    for (uint32_t q = 0; q < quads; ++q) {
        uint32_t ix[6];
        for (int k = 0; k < 6; ++k)
            ix[k] = isize == 4 ? ((const uint32_t *)ip)[q * 6 + k] : ((const uint16_t *)ip)[q * 6 + k];
        if (ix[2] != ix[3] || ix[5] != ix[0] || ix[1] != ix[0] + 1 || ix[2] != ix[0] + 2 || ix[4] != ix[0] + 3 ||
            ix[0] % 4) ++bad_pattern;
        int z = 0, blk = 0, out = 0;
        for (int k = 0; k < 6; ++k) {
            if (ix[k] > max_index) max_index = ix[k];
            const int64_t v = (int64_t)ix[k] + base_vertex;
            const int64_t at = (int64_t)color->offset + v * stride;
            if (v < 0 || at + 4 > (int64_t)vsize) { out = 1; continue; }
            const uint8_t *c = vb + at;
            if (!c[3]) z = 1;
            if (!c[0] && !c[1] && !c[2]) blk = 1;
        }
        /* Flowing water: quads sampling the water_flow atlas cell (u 384..448, v 0..64 of 2048). */
        static int flow_lines;
        if (!out && position && texcoord && light && flow_lines < 300) {
            int flow = 0;
            for (int k = 0; k < 6; ++k) {
                const uint16_t *t = (const uint16_t *)(vb + texcoord->offset + ((int64_t)ix[k] + base_vertex) * stride);
                const double u = (t[0] & 0x7FFF) / 32768.0 * 2048, v = (t[1] & 0x7FFF) / 32768.0 * 2048;
                if (u >= 384 && u <= 448 && v <= 64) flow = 1;
            }
            /* BEER_GL_QUAD_BOX="x0 y0 z0 x1 y1 z1" (section-local): every quad with all corners inside. */
            static int box_read;
            static double box[6];
            if (!box_read) {
                box_read = 1;
                const char *env = getenv("BEER_GL_QUAD_BOX");
                if (!env || sscanf(env, "%lf %lf %lf %lf %lf %lf", &box[0], &box[1], &box[2], &box[3], &box[4], &box[5]) != 6)
                    box_read = 2;
            }
            if (box_read == 1) {
                int inside = 1;
                for (int k = 0; k < 6 && inside; ++k) {
                    const uint32_t *pp = (const uint32_t *)(vb + position->offset + ((int64_t)ix[k] + base_vertex) * stride);
                    for (int a = 0; a < 3; ++a) {
                        const uint32_t hi = (pp[0] >> (10 * a)) & 0x3FF, lo = (pp[1] >> (10 * a)) & 0x3FF;
                        const double c = ((hi << 10) | lo) * (32.0 / 1048576.0) - 8.0;
                        if (c < box[a] - 0.01 || c > box[a + 3] + 0.01) inside = 0;
                    }
                }
                flow = inside;
            } else flow = 0;
            if (flow) {
                ++flow_lines;
                fprintf(stderr, "[GL] boxquad prog %u draw-first %llu base %d quad %u:", ctx->program ? ctx->program->name : 0,
                        (unsigned long long)((uintptr_t)indices / isize), base_vertex, q);
                const int order[4] = { 0, 1, 2, 4 };
                for (int o = 0; o < 4; ++o) {
                    const int64_t vi = (int64_t)ix[order[o]] + base_vertex;
                    const uint32_t *pp = (const uint32_t *)(vb + position->offset + vi * stride);
                    const uint16_t *t = (const uint16_t *)(vb + texcoord->offset + vi * stride);
                    const uint8_t *c = vb + color->offset + vi * stride, *l = vb + light->offset + vi * stride;
                    double xyz[3];
                    for (int a = 0; a < 3; ++a) {
                        const uint32_t hi = (pp[0] >> (10 * a)) & 0x3FF, lo = (pp[1] >> (10 * a)) & 0x3FF;
                        xyz[a] = ((hi << 10) | lo) * (32.0 / 1048576.0) - 8.0;
                    }
                    fprintf(stderr, " [%.3f %.3f %.3f uv %.2f%s %.2f%s c %u,%u,%u,%u l %u,%u,%u,%u]", xyz[0], xyz[1], xyz[2],
                            (t[0] & 0x7FFF) / 16.0, t[0] & 0x8000 ? "+" : "-", (t[1] & 0x7FFF) / 16.0,
                            t[1] & 0x8000 ? "+" : "-", c[0], c[1], c[2], c[3], l[0], l[1], l[2], l[3]);
                }
                fputc('\n', stderr);
            }
        }
        oob += out;
        alpha0 += z;
        black += blk;
        if ((z || blk || out) && shown < 2 && frame_draws < 400) {
            ++shown;
            fprintf(stderr, "[GL] checkidx   quad %u idx %u %u %u %u %u %u", q, ix[0], ix[1], ix[2], ix[3], ix[4], ix[5]);
            for (int k = 0; k < 6 && !out; k += 1) {
                const uint8_t *c = vb + color->offset + ((int64_t)ix[k] + base_vertex) * stride;
                fprintf(stderr, " | c %u,%u,%u,%u", c[0], c[1], c[2], c[3]);
                if (light) {
                    const uint8_t *l = vb + light->offset + ((int64_t)ix[k] + base_vertex) * stride;
                    fprintf(stderr, " l %u,%u,%u,%u", l[0], l[1], l[2], l[3]);
                }
            }
            fputc('\n', stderr);
        }
    }
    if (frame_draws++ < 400 || bad_pattern || oob || alpha0 || black)
        fprintf(stderr, "[GL] checkidx draw program %u count %d first %llu base %d buf %u vbuf %u vsize %llu stride %d "
                        "quads %u maxidx %u badpattern %u oob %u alpha0 %u black %u\n",
                ctx->program ? ctx->program->name : 0, count, (unsigned long long)((uintptr_t)indices / isize), base_vertex,
                elements->name, color->buffer->name, (unsigned long long)vsize, stride, quads, max_index, bad_pattern,
                oob, alpha0, black);
}

/* One-frame pixel trace (flag file <dir>/pixel, consumed): after every draw, the centre pixel of the draw's colour
 * attachment 0 (and its depth) is copied out; the next SwapBuffers prints one line per draw. Shows which draw writes
 * a pixel and which later overwrites it. */
#define BGL_PIXEL_MAX 8192
int g_bgl_dbg_pixel;
static BglRes *g_pixel_buffer;
static uint32_t g_pixel_count;
static struct {
    GLuint program;
    GLsizei count;
    GLenum mode;
    int blend, depth_test, depth_mask, has_depth, cull;
    const void *image;
    uint32_t width, height;
    VkFormat format, depth_format;
} g_pixel_meta[BGL_PIXEL_MAX];

void bgl_debug_pixel_after(BglContext *ctx, GLenum mode, GLsizei count)
{
    if (g_pixel_count >= BGL_PIXEL_MAX || !ctx->rendering) return;
    BglTarget *t = &ctx->target;
    if (!t->color_count || !t->color_res[0]) return;
    const VkFormat f = t->color_format[0];
    uint32_t bw, bh, texel;
    bd12_format_block(f, VK_IMAGE_ASPECT_COLOR_BIT, &bw, &bh, &texel);
    if (bw != 1 || bh != 1 || !texel || texel > 16) return;
    if (!g_pixel_buffer) g_pixel_buffer = bgl_res_buffer(BGL_PIXEL_MAX * 32);
    if (!g_pixel_buffer) return;
    const uint32_t n = g_pixel_count++;
    g_pixel_meta[n].program = ctx->program ? ctx->program->name : 0;
    g_pixel_meta[n].count = count;
    g_pixel_meta[n].mode = mode;
    g_pixel_meta[n].blend = ctx->blend[0].blend;
    g_pixel_meta[n].depth_test = ctx->depth_test;
    g_pixel_meta[n].depth_mask = ctx->depth_mask;
    g_pixel_meta[n].cull = ctx->cull_face;
    g_pixel_meta[n].image = t->color_res[0];
    g_pixel_meta[n].width = t->width;
    g_pixel_meta[n].height = t->height;
    g_pixel_meta[n].format = f;
    const int depth = t->depth_res && (t->depth_aspect & VK_IMAGE_ASPECT_DEPTH_BIT);
    g_pixel_meta[n].has_depth = depth;
    g_pixel_meta[n].depth_format = t->depth_format;
    BglRes *color = t->color_res[0], *depth_res = t->depth_res;
    const uint32_t x = t->width / 2, y = t->height / 2;
    bgl_transfer_begin(ctx);
    VkBufferImageCopy region = {
        .bufferOffset = (VkDeviceSize)n * 32,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { (int32_t)x, (int32_t)y, 0 },
        .imageExtent = { 1, 1, 1 },
    };
    g_bgl.device->vk.CmdCopyImageToBuffer(ctx->cmd->command_buffer, color->image->image, VK_IMAGE_LAYOUT_GENERAL,
                                          g_pixel_buffer->buffer->buffer, 1, &region);
    if (depth) {
        region.bufferOffset += 16;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        g_bgl.device->vk.CmdCopyImageToBuffer(ctx->cmd->command_buffer, depth_res->image->image,
                                              VK_IMAGE_LAYOUT_GENERAL, g_pixel_buffer->buffer->buffer, 1, &region);
        bgl_ref(ctx, depth_res);
    }
    bgl_ref(ctx, color);
    bgl_ref(ctx, g_pixel_buffer);
}

static void pixel_report(BglContext *ctx)
{
    if (!g_pixel_count) return;
    bgl_flush(ctx, 1);
    bgl_wait_serial(g_pixel_buffer->use_serial);
    const uint8_t *p = g_pixel_buffer->buffer->cpu;
    uint8_t last[16] = { 0 };
    const void *last_image = NULL;
    for (uint32_t i = 0; i < g_pixel_count; ++i) {
        const uint8_t *c = p + i * 32;
        uint32_t d;
        memcpy(&d, c + 16, 4);
        const int changed = g_pixel_meta[i].image != last_image || memcmp(last, c, 16);
        double depth = g_pixel_meta[i].depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
                               g_pixel_meta[i].depth_format == VK_FORMAT_D32_SFLOAT
                           ? (double)*(const float *)(c + 16)
                           : (double)(d & 0xFFFFFFu) / 16777215.0;
        fprintf(stderr, "[GL] pixel %4u %s img %p %ux%u fmt %d prog %u mode 0x%x count %d blend %d dt %d dm %d cull %d "
                        "-> %3u %3u %3u %3u depth %.6f\n",
                i, changed ? "*" : " ", g_pixel_meta[i].image, g_pixel_meta[i].width, g_pixel_meta[i].height,
                (int)g_pixel_meta[i].format, g_pixel_meta[i].program, g_pixel_meta[i].mode, g_pixel_meta[i].count,
                g_pixel_meta[i].blend, g_pixel_meta[i].depth_test, g_pixel_meta[i].depth_mask, g_pixel_meta[i].cull,
                c[0], c[1], c[2], c[3], g_pixel_meta[i].has_depth ? depth : -1.0);
        const VkFormat f = g_pixel_meta[i].format;
        if (changed && (f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_R32G32B32A32_SFLOAT || f == VK_FORMAT_R16G16_SFLOAT ||
                        f == VK_FORMAT_R32_SFLOAT || f == VK_FORMAT_R16_SFLOAT || f == VK_FORMAT_R32G32_SFLOAT)) {
            float v[4] = { 0 };
            const int half = f == VK_FORMAT_R16G16B16A16_SFLOAT || f == VK_FORMAT_R16G16_SFLOAT || f == VK_FORMAT_R16_SFLOAT;
            const int n = f == VK_FORMAT_R16_SFLOAT || f == VK_FORMAT_R32_SFLOAT ? 1 : f == VK_FORMAT_R16G16_SFLOAT || f == VK_FORMAT_R32G32_SFLOAT ? 2 : 4;
            for (int k = 0; k < n; ++k) {
                if (half) {
                    uint16_t h;
                    memcpy(&h, c + k * 2, 2);
                    const int e = (h >> 10) & 31, m = h & 1023;
                    float x = e == 0 ? m / 1024.0f / 16384.0f : e == 31 ? 65504.0f : (1.0f + m / 1024.0f) * (float)(1 << e) / 32768.0f;
                    v[k] = h & 0x8000 ? -x : x;
                } else memcpy(&v[k], c + k * 4, 4);
            }
            fprintf(stderr, "[GL] pixel %4u   float %g %g %g %g\n", i, v[0], v[1], v[2], v[3]);
        }
        memcpy(last, c, 16);
        last_image = g_pixel_meta[i].image;
    }
    /* The whole image of the last traced draw's target, as the frame left it (8-bit RGBA targets only). */
    uint32_t li = g_pixel_count - 1;
    while (li > 0 && g_pixel_meta[li].format != VK_FORMAT_R8G8B8A8_UNORM && g_pixel_meta[li].format != VK_FORMAT_B8G8R8A8_UNORM) --li;
    BglRes *image = (BglRes *)g_pixel_meta[li].image;
    const uint32_t w = g_pixel_meta[li].width, h = g_pixel_meta[li].height;
    const char *dir = getenv("BEER_GL_DUMP_DIR");
    BglRes *readback = dir ? bgl_res_buffer((VkDeviceSize)w * h * 4) : NULL;
    if (readback) {
        bgl_transfer_begin(ctx);
        const VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                           .imageExtent = { w, h, 1 } };
        g_bgl.device->vk.CmdCopyImageToBuffer(ctx->cmd->command_buffer, image->image->image, VK_IMAGE_LAYOUT_GENERAL,
                                              readback->buffer->buffer, 1, &region);
        bgl_ref(ctx, image);
        bgl_ref(ctx, readback);
        bgl_barrier(ctx);
        bgl_flush(ctx, 1);
        bgl_wait_serial(readback->use_serial);
        char path[512];
        snprintf(path, sizeof(path), "%s/frame-%ux%u-fmt%d.ppm", dir, w, h, (int)g_pixel_meta[li].format);
        FILE *f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P6\n%u %u\n255\n", w, h);
            const uint8_t *q = readback->buffer->cpu;
            for (uint32_t y = h; y-- > 0;)                 /* image row 0 is the GL bottom row */
                for (uint32_t x = 0; x < w; ++x) fwrite(q + ((size_t)y * w + x) * 4, 1, 3, f);
            fclose(f);
            fprintf(stderr, "[GL] pixel: frame written to %s\n", path);
        }
        bgl_res_release(ctx, readback);
    }
    g_pixel_count = 0;
}

/* ---- BEER_GL_STATS=1: per-second counters ---- */
BglStats g_bgl_stats;
int g_bgl_stats_on = -1;

uint64_t bgl_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void stats_frame(void)
{
    static uint64_t start, frames, cpu_start;
    static double worst_ms;
    static uint64_t last_frame;
    const uint64_t now = bgl_now_ns();
    struct timespec cpu;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu);
    const uint64_t cpu_ns = (uint64_t)cpu.tv_sec * 1000000000ull + (uint64_t)cpu.tv_nsec;
    if (!start) { start = now; cpu_start = cpu_ns; last_frame = now; memset(&g_bgl_stats, 0, sizeof(g_bgl_stats)); return; }
    const double frame_ms = (now - last_frame) / 1e6;
    if (frame_ms > worst_ms) worst_ms = frame_ms;
    last_frame = now;
    ++frames;
    if (now - start < 2000000000ull) return;
    const double seconds = (now - start) / 1e9, f = (double)frames;
    const BglStats *s = &g_bgl_stats;
    fprintf(stderr, "[GLSTATS] %.1f fps (%.2f ms, worst %.1f) | GL thread CPU %.2f ms/frame, draw calls %.2f ms | "
                    "per frame: draws %.0f dispatches %.0f desc-sets %.0f render-passes %.0f barriers %.0f transfers %.0f "
                    "submits %.1f (fence %.1f) upload %.0f KiB | pipelines created %llu (%.1f ms) | GPU waits %.1f/frame "
                    "%.2f ms, ring waits %.1f/frame %.2f ms | VRAM: %llu buffers promoted (%.1f MiB), %llu moved back | GPU per frame: busy %.2f ms, in render passes %.2f ms | barriers: pass %.1f transfer %.1f mip %.1f dispatch %.1f untracked %.1f other %.1f\n",
            f / seconds, seconds * 1000.0 / f, worst_ms, (cpu_ns - cpu_start) / 1e6 / f, s->draw_ns / 1e6 / f,
            s->draws / f, s->dispatches / f, s->descriptor_sets / f, s->render_passes / f, s->barriers / f, s->transfers / f,
            s->submits / f, s->fence_submits / f, s->upload_bytes / 1024.0 / f, (unsigned long long)s->pipelines_created,
            s->pipeline_ns / 1e6, s->waits / f, s->wait_ns / 1e6 / f, s->ring_waits / f, s->ring_wait_ns / 1e6 / f,
            (unsigned long long)s->vram_promotions, s->vram_bytes / 1048576.0, (unsigned long long)s->vram_demotions,
            s->gpu_span_ns / 1e6 / f, s->gpu_pass_ns / 1e6 / f, s->barrier_why[1] / f, s->barrier_why[2] / f,
            s->barrier_why[3] / f, s->barrier_why[4] / f, s->barrier_why[5] / f, s->barrier_why[0] / f);
    bgl_stats_pass_report(f);
    start = now;
    cpu_start = cpu_ns;
    frames = 0;
    worst_ms = 0;
    const uint64_t promotions = g_bgl_stats.vram_promotions, bytes = g_bgl_stats.vram_bytes,
                   demotions = g_bgl_stats.vram_demotions;   /* running totals */
    memset(&g_bgl_stats, 0, sizeof(g_bgl_stats));
    g_bgl_stats.vram_promotions = promotions;
    g_bgl_stats.vram_bytes = bytes;
    g_bgl_stats.vram_demotions = demotions;
}

/* Per-pass GPU time, keyed by target size/format, first program and draw count (BEER_GL_STATS). */
static struct { uint32_t width, height, format, program, draws; uint64_t ns, count; } g_pass_table[256];
static uint32_t g_pass_entries;

void bgl_stats_pass_time(uint32_t width, uint32_t height, uint32_t format, uint32_t program, uint32_t draws, uint64_t ns)
{
    uint32_t i = 0;
    for (; i < g_pass_entries; ++i)
        if (g_pass_table[i].width == width && g_pass_table[i].height == height && g_pass_table[i].format == format &&
            g_pass_table[i].program == program)
            break;
    if (i == g_pass_entries) {
        if (g_pass_entries == 256) return;
        memset(&g_pass_table[i], 0, sizeof(g_pass_table[i]));
        g_pass_table[i].width = width; g_pass_table[i].height = height; g_pass_table[i].format = format;
        g_pass_table[i].program = program;
        ++g_pass_entries;
    }
    g_pass_table[i].ns += ns;
    g_pass_table[i].draws += draws;
    g_pass_table[i].count++;
}

void bgl_stats_pass_report(double frames)
{
    if (!g_pass_entries || frames <= 0) return;
    for (int shown = 0; shown < 12; ++shown) {   /* the most expensive passes */
        uint32_t best = 0;
        for (uint32_t i = 1; i < g_pass_entries; ++i) if (g_pass_table[i].ns > g_pass_table[best].ns) best = i;
        if (!g_pass_table[best].ns) break;
        fprintf(stderr, "[GLPASS] %6.3f ms/frame  %4.1f passes  %5.0f draws  target %ux%u fmt %u  program %u\n",
                g_pass_table[best].ns / 1e6 / frames, g_pass_table[best].count / frames, g_pass_table[best].draws / frames,
                g_pass_table[best].width, g_pass_table[best].height, g_pass_table[best].format, g_pass_table[best].program);
        g_pass_table[best].ns = 0;
    }
    g_pass_entries = 0;
}
