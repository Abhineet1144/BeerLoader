/* Beer OpenGL (BGL): textures, samplers, pixel transfer.
 *
 * A texture's image is allocated when level 0 (or any level) is first defined, with the full mip chain of its
 * base size (or glTexStorage's level count); a redefinition with another size or format reallocates. Uploads are
 * converted on the CPU into the image's Vulkan format, staged in the upload ring and copied in stream order.
 * Sampling uses the contiguous defined levels (GL completeness), clamped by BASE/MAX_LEVEL. */
#include "bgl_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vulkan_context.h"

/* ---- Formats ---- */

static const BglFormat g_formats[] = {
    { GL_RGBA8, VK_FORMAT_R8G8B8A8_UNORM, 4, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_SRGB8_ALPHA8, VK_FORMAT_R8G8B8A8_SRGB, 4, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_RGBA8_SNORM, VK_FORMAT_R8G8B8A8_SNORM, 4, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_R8, VK_FORMAT_R8_UNORM, 1, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_RG8, VK_FORMAT_R8G8_UNORM, 2, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_R16, VK_FORMAT_R16_UNORM, 2, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_RG16, VK_FORMAT_R16G16_UNORM, 4, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_RGBA16, VK_FORMAT_R16G16B16A16_UNORM, 8, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_R16F, VK_FORMAT_R16_SFLOAT, 2, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_RG16F, VK_FORMAT_R16G16_SFLOAT, 4, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_RGBA16F, VK_FORMAT_R16G16B16A16_SFLOAT, 8, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_R32F, VK_FORMAT_R32_SFLOAT, 4, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_RG32F, VK_FORMAT_R32G32_SFLOAT, 8, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_RGBA32F, VK_FORMAT_R32G32B32A32_SFLOAT, 16, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_R11F_G11F_B10F, VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_RGB10_A2, VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0 },
    { GL_R8UI, VK_FORMAT_R8_UINT, 1, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    { GL_R8I, VK_FORMAT_R8_SINT, 1, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    { GL_R16UI, VK_FORMAT_R16_UINT, 2, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    { GL_R32UI, VK_FORMAT_R32_UINT, 4, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    { GL_R32I, VK_FORMAT_R32_SINT, 4, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    { GL_RG32UI, VK_FORMAT_R32G32_UINT, 8, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    { GL_RGBA8UI, VK_FORMAT_R8G8B8A8_UINT, 4, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    { GL_RGBA16UI, VK_FORMAT_R16G16B16A16_UINT, 8, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    { GL_RGBA32UI, VK_FORMAT_R32G32B32A32_UINT, 16, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    { GL_RGBA32I, VK_FORMAT_R32G32B32A32_SINT, 16, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    { GL_DEPTH_COMPONENT16, VK_FORMAT_D16_UNORM, 2, VK_IMAGE_ASPECT_DEPTH_BIT, 1, 0, 0 },
    { GL_DEPTH_COMPONENT24, VK_FORMAT_X8_D24_UNORM_PACK32, 4, VK_IMAGE_ASPECT_DEPTH_BIT, 1, 0, 0 },
    { GL_DEPTH_COMPONENT32, VK_FORMAT_D32_SFLOAT, 4, VK_IMAGE_ASPECT_DEPTH_BIT, 1, 0, 0 },
    { GL_DEPTH_COMPONENT32F, VK_FORMAT_D32_SFLOAT, 4, VK_IMAGE_ASPECT_DEPTH_BIT, 1, 0, 0 },
    { GL_DEPTH24_STENCIL8, VK_FORMAT_D24_UNORM_S8_UINT, 4, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 1, 1, 0 },
    { GL_DEPTH32F_STENCIL8, VK_FORMAT_D32_SFLOAT_S8_UINT, 8, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 1, 1, 0 },
    { GL_STENCIL_INDEX8, VK_FORMAT_S8_UINT, 1, VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0 },
};

const BglFormat *bgl_format(GLenum internal)
{
    switch (internal) {   /* unsized and 3-component formats map onto a sized, renderable 4-component one */
    case GL_RGBA: case GL_RGB: case GL_RGB8: case 4: case 3: internal = GL_RGBA8; break;
    case GL_SRGB8: case GL_SRGB: case GL_SRGB_ALPHA: internal = GL_SRGB8_ALPHA8; break;
    case GL_RED: case 1: internal = GL_R8; break;
    case GL_RG: case 2: internal = GL_RG8; break;
    case GL_RGB16F: internal = GL_RGBA16F; break;
    case GL_RGB32F: internal = GL_RGBA32F; break;
    case GL_RGB16: internal = GL_RGBA16; break;
    case GL_DEPTH_COMPONENT: internal = GL_DEPTH_COMPONENT32F; break;
    case GL_DEPTH_STENCIL: internal = GL_DEPTH24_STENCIL8; break;
    default: break;
    }
    for (size_t i = 0; i < sizeof(g_formats) / sizeof(*g_formats); ++i)
        if (g_formats[i].internal == internal) {
            if (internal == GL_DEPTH24_STENCIL8 && g_bgl.depth_format != VK_FORMAT_D24_UNORM_S8_UINT)
                return bgl_format(GL_DEPTH32F_STENCIL8);
            return &g_formats[i];
        }
    return NULL;
}

/* ---- Objects ---- */

typedef struct { BglTexture texture; uint32_t refs; } BglTextureObject;

void bgl_texture_ref(BglTexture *texture) { if (texture) ((BglTextureObject *)texture)->refs++; }

void bgl_texture_unref(BglContext *ctx, BglTexture *texture)
{
    if (!texture) return;
    BglTextureObject *object = (BglTextureObject *)texture;
    if (--object->refs) return;
    bgl_res_release(ctx, texture->image);
    bgl_buffer_unref(ctx, texture->texel_buffer);
    free(object);
}

void bgl_sampler_defaults(BglSamplerState *state, GLenum target)
{
    memset(state, 0, sizeof(*state));
    const int rectangle = target == GL_TEXTURE_RECTANGLE;
    state->min_filter = rectangle ? GL_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
    state->mag_filter = GL_LINEAR;
    state->wrap_s = state->wrap_t = state->wrap_r = rectangle ? GL_CLAMP_TO_EDGE : GL_REPEAT;
    state->compare_mode = GL_NONE;
    state->compare_func = GL_LEQUAL;
    state->min_lod = -1000;
    state->max_lod = 1000;
    state->max_anisotropy = 1;
}

BglTexture *bgl_texture_create(GLenum target)
{
    BglTextureObject *object = calloc(1, sizeof(*object));
    if (!object) return NULL;
    object->refs = 1;
    BglTexture *texture = &object->texture;
    texture->target = target;
    texture->max_level = 1000;
    texture->swizzle[0] = GL_RED; texture->swizzle[1] = GL_GREEN;
    texture->swizzle[2] = GL_BLUE; texture->swizzle[3] = GL_ALPHA;
    bgl_sampler_defaults(&texture->sampler, target);
    return texture;
}

BglTexture *bgl_texture_get(BglContext *ctx, GLuint name)
{
    return bgl_name_get(&ctx->objects->textures, name);
}

int bgl_unit_slot(GLenum target)
{
    switch (target) {
    case GL_TEXTURE_2D: case GL_TEXTURE_RECTANGLE: return 0;
    case GL_TEXTURE_2D_ARRAY: return 1;
    case GL_TEXTURE_3D: return 2;
    case GL_TEXTURE_CUBE_MAP: return 3;
    case GL_TEXTURE_2D_MULTISAMPLE: return 4;
    case GL_TEXTURE_1D: return 5;
    case GL_TEXTURE_BUFFER: return 6;
    default: return -1;
    }
}

static GLenum face_target(GLenum target)   /* cube faces belong to the cube map */
{
    return target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z ? GL_TEXTURE_CUBE_MAP
                                                                                                 : target;
}

static BglTexture *bound_texture(BglContext *ctx, GLenum target)
{
    const int slot = bgl_unit_slot(face_target(target));
    if (slot < 0) { bgl_set_error(ctx, GL_INVALID_ENUM); return NULL; }
    BglTexture *texture = ctx->units[ctx->active_unit][slot];
    if (!texture) bgl_unimplemented("texture operation on texture object 0");
    return texture;
}

void BGL_MS bgl_glGenTextures(GLsizei n, GLuint *textures)
{
    BGL_CTX(ctx);
    if (n < 0) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    pthread_mutex_lock(&ctx->objects->lock);
    for (GLsizei i = 0; i < n; ++i) {
        BglTexture *texture = bgl_texture_create(0);
        textures[i] = texture ? (texture->name = bgl_name_alloc(&ctx->objects->textures, texture)) : 0;
    }
    pthread_mutex_unlock(&ctx->objects->lock);
}

void BGL_MS bgl_glDeleteTextures(GLsizei n, const GLuint *textures)
{
    BGL_CTX(ctx);
    for (GLsizei i = 0; i < n; ++i) {
        BglTexture *texture = bgl_texture_get(ctx, textures[i]);
        if (!texture) continue;
        for (int u = 0; u < BGL_MAX_UNITS; ++u)
            for (int s = 0; s < BGL_UNIT_SLOTS; ++s) if (ctx->units[u][s] == texture) ctx->units[u][s] = NULL;
        /* Image units hold a plain pointer too: a deleted texture left bound there was read after its free. */
        for (int u = 0; u < BGL_MAX_IMAGE_UNITS; ++u) if (ctx->images[u].texture == texture) ctx->images[u].texture = NULL;
        pthread_mutex_lock(&ctx->objects->lock);
        bgl_name_free(&ctx->objects->textures, textures[i]);
        pthread_mutex_unlock(&ctx->objects->lock);
        bgl_texture_unref(ctx, texture);
    }
}

GLboolean BGL_MS bgl_glIsTexture(GLuint name)
{
    BGL_CTXV(ctx, GL_FALSE);
    BglTexture *texture = bgl_texture_get(ctx, name);
    return texture && texture->target;
}

void BGL_MS bgl_glActiveTexture(GLenum unit)
{
    BGL_CTX(ctx);
    if (unit < GL_TEXTURE0 || unit >= GL_TEXTURE0 + BGL_MAX_UNITS) { bgl_set_error(ctx, GL_INVALID_ENUM); return; }
    ctx->active_unit = unit - GL_TEXTURE0;
}

void BGL_MS bgl_glBindTexture(GLenum target, GLuint name)
{
    BGL_CTX(ctx);
    const int slot = bgl_unit_slot(target);
    if (slot < 0) { bgl_set_error(ctx, GL_INVALID_ENUM); return; }
    BglTexture *texture = name ? bgl_texture_get(ctx, name) : NULL;
    if (name && !texture) {   /* a name never generated (compatibility) */
        texture = bgl_texture_create(target);
        if (!texture) return;
        texture->name = name;
        pthread_mutex_lock(&ctx->objects->lock);
        bgl_name_set(&ctx->objects->textures, name, texture);
        pthread_mutex_unlock(&ctx->objects->lock);
    }
    if (texture && !texture->target) {
        texture->target = target;
        bgl_sampler_defaults(&texture->sampler, target);
    } else if (texture && texture->target != target) {
        bgl_set_error(ctx, GL_INVALID_OPERATION);
        return;
    }
    ctx->units[ctx->active_unit][slot] = texture;
}

void BGL_MS bgl_glBindTextureUnit(GLuint unit, GLuint name)
{
    BGL_CTX(ctx);
    BglTexture *texture = bgl_texture_get(ctx, name);
    if (unit >= BGL_MAX_UNITS) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    if (!name) { for (int s = 0; s < BGL_UNIT_SLOTS; ++s) ctx->units[unit][s] = NULL; return; }
    if (!texture || !texture->target) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    ctx->units[unit][bgl_unit_slot(texture->target)] = texture;
}

/* ---- Storage ---- */

static uint32_t full_chain(uint32_t width, uint32_t height, uint32_t depth)
{
    uint32_t size = width > height ? width : height;
    if (depth > size) size = depth;                 /* a 3D texture's chain follows its largest dimension */
    uint32_t levels = 1;
    while (size > 1) { size >>= 1; ++levels; }
    return levels;
}

int bgl_texture_alloc(BglContext *ctx, BglTexture *texture, const BglFormat *format, uint32_t width, uint32_t height,
                      uint32_t depth, uint32_t levels, uint32_t samples)
{
    if (texture->image && texture->format == format && texture->width == width && texture->height == height &&
        texture->depth == depth && texture->levels >= levels && texture->samples == samples)
        return 1;
    /* A same-size image that only needs more (or fewer) mip levels keeps the levels already defined: Minecraft
     * defines levels 0..n of its animated-sprite frames, and a level past the allocated chain used to drop the
     * others (the water animation then drew from empty levels and left most of the atlas cell transparent). */
    BglRes *old = texture->image;
    const uint32_t old_levels = texture->levels, old_defined = texture->defined;
    const int keep = old && texture->format == format && texture->width == width && texture->height == height &&
                     texture->depth == depth && texture->samples == samples && old_defined;
    if (!keep) bgl_res_release(ctx, old);
    texture->image = NULL;
    texture->defined = 0;
    BD12ImageDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.type = texture->target == GL_TEXTURE_3D ? VK_IMAGE_TYPE_3D : texture->target == GL_TEXTURE_1D ? VK_IMAGE_TYPE_1D
                                                                                                         : VK_IMAGE_TYPE_2D;
    desc.format = format->vk;
    desc.width = width ? width : 1;
    desc.height = height ? height : 1;
    desc.depth_or_layers = depth ? depth : 1;
    desc.mip_levels = levels ? levels : 1;
    desc.samples = samples ? samples : 1;
    desc.allow_render_target = !(format->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT));
    desc.allow_depth_stencil = !desc.allow_render_target;
    desc.cube_compatible = texture->target == GL_TEXTURE_CUBE_MAP;
    /* Storage usage (glBindImageTexture) where the format supports it: shaderpacks write colortex images from
     * compute and fragment shaders. */
    if (desc.allow_render_target && (samples ? samples : 1) == 1 && g_bgl.device->get_format_properties) {
        VkFormatProperties properties;
        g_bgl.device->get_format_properties(g_bgl.device->physical_device, format->vk, &properties);
        desc.allow_uav = (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
    }
    texture->image = bgl_res_image(&desc);
    if (!texture->image) {
        fprintf(stderr, "[GL] texture %u: %ux%ux%u format %d (%u levels) could not be created\n", texture->name,
                width, height, depth, (int)format->vk, levels);
        if (keep) bgl_res_release(ctx, old);
        return 0;
    }
    if (keep) {
        const uint32_t common = old_levels < desc.mip_levels ? old_levels : desc.mip_levels;
        VkImageCopy regions[16];
        uint32_t count = 0;
        const int is3d = desc.type == VK_IMAGE_TYPE_3D;
        for (uint32_t level = 0; level < common && count < 16; ++level) {
            if (!(old_defined & (1u << level))) continue;
            const uint32_t w = desc.width >> level ? desc.width >> level : 1, h = desc.height >> level ? desc.height >> level : 1;
            const uint32_t d = is3d ? (desc.depth_or_layers >> level ? desc.depth_or_layers >> level : 1) : 1;
            regions[count++] = (VkImageCopy){
                .srcSubresource = { format->aspect, level, 0, is3d ? 1 : desc.depth_or_layers },
                .dstSubresource = { format->aspect, level, 0, is3d ? 1 : desc.depth_or_layers },
                .extent = { w, h, d },
            };
            texture->defined |= 1u << level;
        }
        if (count) {
            bgl_image_init(ctx, old);
            bgl_image_init(ctx, texture->image);
            bgl_transfer(ctx, old, texture->image, 0, 0);
            g_bgl.device->vk.CmdCopyImage(ctx->cmd->command_buffer, old->image->image, VK_IMAGE_LAYOUT_GENERAL,
                                          texture->image->image->image, VK_IMAGE_LAYOUT_GENERAL, count, regions);
            bgl_ref(ctx, old);
            bgl_ref(ctx, texture->image);
        }
        bgl_res_release(ctx, old);
    }
    texture->format = format;
    texture->width = desc.width;
    texture->height = desc.height;
    texture->depth = desc.depth_or_layers;
    texture->levels = desc.mip_levels;
    texture->samples = desc.samples;
    return 1;
}

/* ---- Pixel conversion ---- */

static uint16_t to_half(float value)
{
    union { float f; uint32_t u; } in = { value };
    const uint32_t sign = (in.u >> 16) & 0x8000u;
    int32_t exponent = (int32_t)((in.u >> 23) & 0xff) - 127 + 15;
    uint32_t mantissa = in.u & 0x7fffffu;
    if (((in.u >> 23) & 0xff) == 0xff) return (uint16_t)(sign | 0x7c00u | (mantissa ? 0x200u : 0));
    if (exponent <= 0) {
        if (exponent < -10) return (uint16_t)sign;
        mantissa = (mantissa | 0x800000u) >> (1 - exponent);
        return (uint16_t)(sign | ((mantissa + 0x1000u) >> 13));
    }
    if (exponent >= 31) return (uint16_t)(sign | 0x7c00u);
    return (uint16_t)(sign | ((uint32_t)exponent << 10) | ((mantissa + 0x1000u) >> 13));
}

/* Bytes per pixel of client data, 0 for an unsupported format/type. */
static uint32_t client_pixel_bytes(GLenum format, GLenum type, uint32_t *components)
{
    uint32_t n;
    switch (format) {
    case GL_RED: case GL_RED_INTEGER: case GL_DEPTH_COMPONENT: case GL_STENCIL_INDEX: case GL_ALPHA: n = 1; break;
    case GL_RG: case GL_RG_INTEGER: n = 2; break;
    case GL_RGB: case GL_BGR: case GL_RGB_INTEGER: n = 3; break;
    case GL_RGBA: case GL_BGRA: case GL_RGBA_INTEGER: case GL_BGRA_INTEGER: n = 4; break;
    case GL_DEPTH_STENCIL: n = 1; break;
    default: return 0;
    }
    *components = n;
    switch (type) {
    case GL_UNSIGNED_BYTE: case GL_BYTE: return n;
    case GL_UNSIGNED_SHORT: case GL_SHORT: case GL_HALF_FLOAT: return n * 2;
    case GL_UNSIGNED_INT: case GL_INT: case GL_FLOAT: return n * 4;
    case GL_UNSIGNED_INT_8_8_8_8: case GL_UNSIGNED_INT_8_8_8_8_REV: case GL_UNSIGNED_INT_2_10_10_10_REV:
    case GL_UNSIGNED_INT_10F_11F_11F_REV: case GL_UNSIGNED_INT_24_8: return 4;
    case GL_FLOAT_32_UNSIGNED_INT_24_8_REV: return 8;
    case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1: return 2;
    default: return 0;
    }
}

/* Converts one row of `width` client pixels into the texel format. Returns 0 when the pair is unsupported. */
static int convert_row(const BglFormat *f, GLenum format, GLenum type, const uint8_t *src, uint8_t *dst,
                       uint32_t width, uint32_t src_bytes)
{
    const VkFormat vk = f->vk;
    if (vk == VK_FORMAT_R8G8B8A8_UNORM || vk == VK_FORMAT_R8G8B8A8_SRGB || vk == VK_FORMAT_R8G8B8A8_UINT ||
        vk == VK_FORMAT_R8G8B8A8_SNORM) {
        if (type == GL_UNSIGNED_BYTE || type == GL_UNSIGNED_INT_8_8_8_8_REV || type == GL_BYTE) {
            if (format == GL_RGBA || format == GL_RGBA_INTEGER) { memcpy(dst, src, (size_t)width * 4); return 1; }
            if (format == GL_BGRA || format == GL_BGRA_INTEGER) {
                for (uint32_t x = 0; x < width; ++x) {
                    dst[x * 4 + 0] = src[x * 4 + 2]; dst[x * 4 + 1] = src[x * 4 + 1];
                    dst[x * 4 + 2] = src[x * 4 + 0]; dst[x * 4 + 3] = src[x * 4 + 3];
                }
                return 1;
            }
            if (format == GL_RGB || format == GL_BGR) {
                const int bgr = format == GL_BGR;
                for (uint32_t x = 0; x < width; ++x) {
                    dst[x * 4 + 0] = src[x * 3 + (bgr ? 2 : 0)]; dst[x * 4 + 1] = src[x * 3 + 1];
                    dst[x * 4 + 2] = src[x * 3 + (bgr ? 0 : 2)]; dst[x * 4 + 3] = 255;
                }
                return 1;
            }
            if (format == GL_RED) {
                for (uint32_t x = 0; x < width; ++x) { dst[x * 4] = src[x]; dst[x * 4 + 1] = dst[x * 4 + 2] = 0; dst[x * 4 + 3] = 255; }
                return 1;
            }
        }
        if (type == GL_UNSIGNED_INT_8_8_8_8 && (format == GL_RGBA || format == GL_BGRA)) {
            for (uint32_t x = 0; x < width; ++x) {
                const uint8_t *p = src + x * 4;   /* big-endian packing: R is the high byte */
                const uint8_t r = format == GL_RGBA ? p[3] : p[1], b = format == GL_RGBA ? p[1] : p[3];
                dst[x * 4 + 0] = r; dst[x * 4 + 1] = p[2]; dst[x * 4 + 2] = b; dst[x * 4 + 3] = p[0];
            }
            return 1;
        }
        return 0;
    }
    if ((vk == VK_FORMAT_R16G16B16A16_SFLOAT || vk == VK_FORMAT_R16_SFLOAT || vk == VK_FORMAT_R16G16_SFLOAT) &&
        type == GL_FLOAT) {
        const uint32_t n = f->bytes / 2, have = src_bytes / 4;
        const float *in = (const float *)src;
        uint16_t *out = (uint16_t *)dst;
        for (uint32_t x = 0; x < width; ++x)
            for (uint32_t c = 0; c < n; ++c) out[x * n + c] = to_half(c < have ? in[x * have + c] : (c == 3 ? 1.0f : 0.0f));
        return 1;
    }
    if (vk == VK_FORMAT_R32G32B32A32_SFLOAT && type == GL_FLOAT && src_bytes == 12) {
        const float *in = (const float *)src;
        float *out = (float *)dst;
        for (uint32_t x = 0; x < width; ++x) { memcpy(out + x * 4, in + x * 3, 12); out[x * 4 + 3] = 1.0f; }
        return 1;
    }
    if (vk == VK_FORMAT_X8_D24_UNORM_PACK32 || vk == VK_FORMAT_D24_UNORM_S8_UINT) {
        if (type == GL_UNSIGNED_INT_24_8 || type == GL_UNSIGNED_INT) {   /* depth in the high 24 bits -> low */
            const uint32_t *in = (const uint32_t *)src;
            uint32_t *out = (uint32_t *)dst;
            for (uint32_t x = 0; x < width; ++x) out[x] = type == GL_UNSIGNED_INT_24_8 ? (in[x] >> 8) | (in[x] << 24) : in[x] >> 8;
            return 1;
        }
        if (type == GL_FLOAT) {
            const float *in = (const float *)src;
            uint32_t *out = (uint32_t *)dst;
            for (uint32_t x = 0; x < width; ++x) {
                const float d = in[x] < 0 ? 0 : in[x] > 1 ? 1 : in[x];
                out[x] = (uint32_t)(d * 16777215.0f + 0.5f);
            }
            return 1;
        }
    }
    if (type == GL_HALF_FLOAT && (vk == VK_FORMAT_R16G16B16A16_SFLOAT || vk == VK_FORMAT_R16G16_SFLOAT ||
                                  vk == VK_FORMAT_R16_SFLOAT)) {
        /* Half-float client data with fewer channels (Photon: GL_RGB/GL_HALF_FLOAT into RGBA16F). Missing channels
         * are 0, missing alpha 1.0 (0x3c00). */
        const uint32_t in_n = src_bytes / 2, out_n = f->bytes / 2;
        const uint16_t *in = (const uint16_t *)src;
        uint16_t *out = (uint16_t *)dst;
        for (uint32_t x = 0; x < width; ++x)
            for (uint32_t c = 0; c < out_n; ++c)
                out[x * out_n + c] = c < in_n ? in[x * in_n + c] : c == 3 ? 0x3c00 : 0;
        return 1;
    }
    if (src_bytes == f->bytes) { memcpy(dst, src, (size_t)width * src_bytes); return 1; }   /* same layout */
    return 0;
}

/* Uploads a box of client pixels (possibly from the pixel unpack buffer) into `level`, layers/slices z..z+d. */
static void upload(BglContext *ctx, BglTexture *texture, GLint level, GLint x, GLint y, GLint z, GLsizei w, GLsizei h,
                   GLsizei d, GLenum format, GLenum type, const void *pixels)
{
    if (w <= 0 || h <= 0 || d <= 0 || !texture->image) return;
    if (bgl_trace_texture(texture)) {
        static int traced;
        if (traced++ < 400)
            fprintf(stderr, "[GLTRACE] upload tex %u level %d at %d,%d,%d size %dx%dx%d format 0x%04x type 0x%04x "
                            "row_length %d skip %d,%d align %d unpack_buffer %u pixels %p\n", texture->name, level, x, y, z,
                    w, h, d, format, type, ctx->unpack.row_length, ctx->unpack.skip_pixels, ctx->unpack.skip_rows,
                    ctx->unpack.alignment, ctx->pixel_unpack ? ctx->pixel_unpack->name : 0, pixels);
    }
    const uint8_t *base = pixels;
    if (ctx->pixel_unpack) {   /* `pixels` is an offset into the unpack buffer */
        BglBuffer *buffer = ctx->pixel_unpack;
        if (!buffer->storage) return;
        if (bgl_res_busy(ctx, buffer->storage)) { bgl_flush(ctx, 1); bgl_wait_serial(buffer->storage->use_serial); }
        base = bgl_buffer_cpu(ctx, buffer);
        if (!base) return;
        base += (uintptr_t)pixels;
    }
    if (!base) return;
    uint32_t components = 0;
    const uint32_t src_bytes = client_pixel_bytes(format, type, &components);
    if (!src_bytes) {
        fprintf(stderr, "[GL] texture upload: unsupported format 0x%04x type 0x%04x\n", format, type);
        return;
    }
    const uint32_t row_pixels = ctx->unpack.row_length > 0 ? (uint32_t)ctx->unpack.row_length : (uint32_t)w;
    const uint32_t align = ctx->unpack.alignment > 0 ? (uint32_t)ctx->unpack.alignment : 4;
    const size_t src_row = ((size_t)row_pixels * src_bytes + align - 1) / align * align;
    const uint32_t image_rows = ctx->unpack.image_height > 0 ? (uint32_t)ctx->unpack.image_height : (uint32_t)h;
    base += (size_t)ctx->unpack.skip_images * image_rows * src_row + (size_t)ctx->unpack.skip_rows * src_row +
            (size_t)ctx->unpack.skip_pixels * src_bytes;
    const uint32_t texel = texture->format->bytes;
    const VkDeviceSize size = (VkDeviceSize)w * h * d * texel;
    BglRes *staging;
    VkDeviceSize offset;
    uint8_t *dst = bgl_upload(ctx, size, texel < 4 ? 4 : texel, &staging, &offset);
    if (!dst) return;
    for (GLsizei slice = 0; slice < d; ++slice)
        for (GLsizei row = 0; row < h; ++row) {
            const uint8_t *s = base + (size_t)slice * image_rows * src_row + (size_t)row * src_row;
            uint8_t *t = dst + ((size_t)slice * h + row) * w * texel;
            if (!convert_row(texture->format, format, type, s, t, (uint32_t)w, src_bytes)) {
                static int warned;
                if (warned++ < 8)
                    fprintf(stderr, "[GL] texture upload: no conversion from format 0x%04x type 0x%04x to Vulkan format %d\n",
                            format, type, (int)texture->format->vk);
                memset(t, 0, (size_t)w * texel);
            }
        }
    bgl_image_init(ctx, texture->image);
    bgl_transfer(ctx, NULL, texture->image, 0, 0);   /* the staging slice is host-written */
    const int is3d = texture->target == GL_TEXTURE_3D;
    VkImageAspectFlags aspect = texture->format->aspect;
    if (aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    const VkBufferImageCopy region = {
        .bufferOffset = offset,
        .imageSubresource = { aspect, (uint32_t)level, is3d ? 0 : (uint32_t)z, is3d ? 1 : (uint32_t)d },
        .imageOffset = { x, y, is3d ? z : 0 },
        .imageExtent = { (uint32_t)w, (uint32_t)h, is3d ? (uint32_t)d : 1 },
    };
    g_bgl.device->vk.CmdCopyBufferToImage(ctx->cmd->command_buffer, staging->buffer->buffer,
                                          texture->image->image->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    bgl_ref(ctx, texture->image);
}

static uint32_t level_size(uint32_t size, GLint level) { size >>= level; return size ? size : 1; }

/* glTexImage*: (re)allocates for the base size implied by `level`, then uploads. */
static void tex_image(BglContext *ctx, GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLsizei d,
                      GLenum format, GLenum type, const void *pixels)
{
    BglTexture *texture = bound_texture(ctx, target);
    if (!texture) return;
    if (level < 0 || level > 15 || w < 0 || h < 0 || d < 0) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    const BglFormat *f = bgl_format((GLenum)internal);
    if (!f) {
        fprintf(stderr, "[GL] glTexImage: unsupported internal format 0x%04x\n", internal);
        bgl_set_error(ctx, GL_INVALID_ENUM);
        return;
    }
    if (texture->immutable) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    {
        static long lo = -2, hi;
        if (lo == -2) { const char *e = getenv("BEER_GL_TRACE_TEXIMAGE"); lo = -1; if (e) sscanf(e, "%ld-%ld", &lo, &hi); }
        if (lo >= 0 && texture->name >= lo && texture->name <= hi)
            fprintf(stderr, "[GLTEX] glTexImage tex %u level %d %dx%d internal 0x%04x pixels %p | image %p %ux%u levels %u "
                            "defined 0x%x base %d max %d\n", texture->name, level, w, h, internal, pixels,
                    (void *)texture->image, texture->width, texture->height, texture->levels, texture->defined,
                    texture->base_level, texture->max_level);
    }
    /* An empty image (Minecraft defines its 16x16 sprite frames with levels 0..5, level 5 being 0x0) is past the
     * end of the mip chain and does not take part in completeness. Treating it as 1x1 implied a 32x32 base image,
     * reallocated the texture and dropped levels 0..4 (water's animation then drew from nothing). */
    if (texture->target != GL_TEXTURE_1D && texture->image && (!w || !h)) return;
    const int cube = texture->target == GL_TEXTURE_CUBE_MAP;
    const uint32_t base_w = (uint32_t)(w ? w : 1) << level, base_h = (uint32_t)(h ? h : 1) << level;
    const uint32_t layers = cube ? 6 : texture->target == GL_TEXTURE_3D ? (uint32_t)(d ? d : 1) << level
                                     : (uint32_t)(d ? d : 1);
    /* Reuse the image when this level fits it; otherwise allocate for the implied base size. */
    if (!(texture->image && texture->format == f && level_size(texture->width, level) == (uint32_t)(w ? w : 1) &&
          level_size(texture->height, level) == (uint32_t)(h ? h : 1) && (uint32_t)level < texture->levels &&
          (cube || (texture->target != GL_TEXTURE_2D_ARRAY && texture->target != GL_TEXTURE_3D) ||
           (texture->target == GL_TEXTURE_3D ? level_size(texture->depth, level) == (uint32_t)(d ? d : 1)
                                             : texture->depth == layers)))) {
        uint32_t levels = full_chain(base_w, base_h, texture->target == GL_TEXTURE_3D ? layers : 1);
        if (texture->max_level >= 0 && (uint32_t)texture->max_level + 1 < levels) levels = (uint32_t)texture->max_level + 1;
        if ((uint32_t)level >= levels) levels = (uint32_t)level + 1;
        if (!bgl_texture_alloc(ctx, texture, f, base_w, base_h, layers, levels, 1)) {
            bgl_set_error(ctx, GL_OUT_OF_MEMORY);
            return;
        }
    }
    texture->defined |= 1u << level;
    if (pixels || ctx->pixel_unpack) {
        const GLint face = cube ? (GLint)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
        upload(ctx, texture, level, 0, 0, face, w, h, cube ? 1 : (d ? d : 1), format, type, pixels);
    }
}

void BGL_MS bgl_glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border,
                             GLenum format, GLenum type, const void *pixels)
{
    BGL_CTX(ctx);
    (void)border;
    tex_image(ctx, target, level, internal, w, h, 1, format, type, pixels);
}

void BGL_MS bgl_glTexImage3D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLsizei d, GLint border,
                             GLenum format, GLenum type, const void *pixels)
{
    BGL_CTX(ctx);
    (void)border;
    tex_image(ctx, target, level, internal, w, h, d, format, type, pixels);
}

void BGL_MS bgl_glTexImage1D(GLenum target, GLint level, GLint internal, GLsizei w, GLint border, GLenum format,
                             GLenum type, const void *pixels)
{
    BGL_CTX(ctx);
    (void)border;
    tex_image(ctx, target, level, internal, w, 1, 1, format, type, pixels);
}

void BGL_MS bgl_glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format,
                                GLenum type, const void *pixels)
{
    BGL_CTX(ctx);
    BglTexture *texture = bound_texture(ctx, target);
    if (!texture) return;
    if (!texture->image || level < 0 || (uint32_t)level >= texture->levels) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    const GLint face = texture->target == GL_TEXTURE_CUBE_MAP ? (GLint)(target - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
    upload(ctx, texture, level, x, y, face, w, h, 1, format, type, pixels);
}

void BGL_MS bgl_glTexSubImage3D(GLenum target, GLint level, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d,
                                GLenum format, GLenum type, const void *pixels)
{
    BGL_CTX(ctx);
    BglTexture *texture = bound_texture(ctx, target);
    if (!texture) return;
    {
        static long lo = -2, hi;
        if (lo == -2) { const char *e = getenv("BEER_GL_TRACE_TEXIMAGE"); lo = -1; if (e) sscanf(e, "%ld-%ld", &lo, &hi); }
        if (lo >= 0 && texture->name >= lo && texture->name <= hi)
            fprintf(stderr, "[GLTEX] glTexSubImage tex %u level %d at %d,%d %dx%d | image %p levels %u defined 0x%x\n",
                    texture->name, level, x, y, w, h, (void *)texture->image, texture->levels, texture->defined);
    }
    if (!texture->image || level < 0 || (uint32_t)level >= texture->levels) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    upload(ctx, texture, level, x, y, z, w, h, d, format, type, pixels);
}

static void tex_storage(BglContext *ctx, GLenum target, GLsizei levels, GLenum internal, GLsizei w, GLsizei h,
                        GLsizei d)
{
    BglTexture *texture = bound_texture(ctx, target);
    if (!texture) return;
    const BglFormat *f = bgl_format(internal);
    if (!f || levels < 1) { bgl_set_error(ctx, f ? GL_INVALID_VALUE : GL_INVALID_ENUM); return; }
    const uint32_t layers = texture->target == GL_TEXTURE_CUBE_MAP ? 6 : (uint32_t)d;
    if (!bgl_texture_alloc(ctx, texture, f, (uint32_t)w, (uint32_t)h, layers, (uint32_t)levels, 1)) {
        bgl_set_error(ctx, GL_OUT_OF_MEMORY);
        return;
    }
    texture->defined = (levels >= 32 ? 0xffffffffu : (1u << levels) - 1);
    texture->immutable = 1;
}

void BGL_MS bgl_glTexStorage2D(GLenum target, GLsizei levels, GLenum internal, GLsizei w, GLsizei h)
{
    BGL_CTX(ctx);
    tex_storage(ctx, target, levels, internal, w, h, 1);
}

void BGL_MS bgl_glTexStorage3D(GLenum target, GLsizei levels, GLenum internal, GLsizei w, GLsizei h, GLsizei d)
{
    BGL_CTX(ctx);
    tex_storage(ctx, target, levels, internal, w, h, d);
}

void BGL_MS bgl_glGenerateMipmap(GLenum target)
{
    BGL_CTX(ctx);
    BglTexture *texture = bound_texture(ctx, target);
    static int logged;
    const int log = getenv("BEER_GL_LOG_MIPMAP") && logged++ < 400;
    if (!texture || !texture->image) {
        if (log) fprintf(stderr, "[GL] glGenerateMipmap(0x%04x) unit %u: %s\n", target, ctx->active_unit,
                         texture ? "texture has no image" : "no texture bound");
        return;
    }
    const uint32_t base = texture->base_level > 0 ? (uint32_t)texture->base_level : 0;
    uint32_t top = texture->levels - 1;
    if (texture->max_level >= 0 && (uint32_t)texture->max_level < top) top = (uint32_t)texture->max_level;
    if (log)
        fprintf(stderr, "[GL] glGenerateMipmap tex %u unit %u %ux%u levels %u base %d max %d fmt %d -> levels %u..%u%s\n",
                texture->name, ctx->active_unit, texture->width, texture->height, texture->levels, texture->base_level,
                texture->max_level, (int)texture->format->vk, base + 1, top,
                top <= base || texture->format->integer ? " (skipped)" : "");
    if (top <= base || texture->format->integer) return;
    /* Depth textures mipmap too (GL allows it; SEUS PTGI traces against its shadow map's mip chain): a nearest-filter
     * blit of the depth aspect, where the format supports blits. */
    const int depth = texture->format->depth != 0;
    if (depth) {
        VkFormatProperties properties = { 0 };
        if (g_bgl.device->get_format_properties)
            g_bgl.device->get_format_properties(g_bgl.device->physical_device, texture->format->vk, &properties);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        if ((properties.optimalTilingFeatures & need) != need) {
            static int warned;
            if (warned++ < 4) fprintf(stderr, "[GL] glGenerateMipmap: depth format %d cannot be blitted\n", (int)texture->format->vk);
            return;
        }
    }
    if (!depth && bgl_mipgen_compute(ctx, texture, base, top)) return;   /* one barrier per six levels (bgl_mipgen.c) */
    const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    bgl_image_init(ctx, texture->image);
    bgl_transfer(ctx, texture->image, texture->image, 0, 0);   /* reads what may have just been rendered */
    const int is3d = texture->target == GL_TEXTURE_3D;
    const uint32_t layers = is3d ? 1 : texture->depth;
    for (uint32_t level = base + 1; level <= top; ++level) {
        const VkImageBlit blit = {
            .srcSubresource = { aspect, level - 1, 0, layers },
            .srcOffsets = { { 0, 0, 0 }, { (int32_t)level_size(texture->width, (GLint)level - 1),
                                           (int32_t)level_size(texture->height, (GLint)level - 1),
                                           is3d ? (int32_t)level_size(texture->depth, (GLint)level - 1) : 1 } },
            .dstSubresource = { aspect, level, 0, layers },
            .dstOffsets = { { 0, 0, 0 }, { (int32_t)level_size(texture->width, (GLint)level),
                                           (int32_t)level_size(texture->height, (GLint)level),
                                           is3d ? (int32_t)level_size(texture->depth, (GLint)level) : 1 } },
        };
        if (level > base + 1) bgl_barrier(ctx);   /* the previous level's blit is this one's source */
        g_bgl.device->vk.CmdBlitImage(ctx->cmd->command_buffer, texture->image->image->image, VK_IMAGE_LAYOUT_GENERAL,
                                      texture->image->image->image, VK_IMAGE_LAYOUT_GENERAL, 1, &blit,
                                      depth ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        texture->defined |= 1u << level;
    }
    bgl_wrote(ctx, texture->image);
    bgl_ref(ctx, texture->image);
}

/* ---- Buffer textures ---- */

static void tex_buffer(BglContext *ctx, GLenum target, GLenum internal, GLuint name, GLintptr offset, GLsizeiptr size)
{
    BglTexture *texture = target == GL_TEXTURE_BUFFER ? ctx->units[ctx->active_unit][6] : NULL;
    if (!texture) { bgl_set_error(ctx, target == GL_TEXTURE_BUFFER ? GL_INVALID_OPERATION : GL_INVALID_ENUM); return; }
    BglBuffer *buffer = name ? bgl_buffer_get(ctx, name) : NULL;
    if (name && !buffer) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    const BglFormat *format = bgl_format(internal);
    if (name && (!format || format->depth || format->stencil)) { bgl_set_error(ctx, GL_INVALID_ENUM); return; }
    bgl_buffer_ref(buffer);
    bgl_buffer_unref(ctx, texture->texel_buffer);
    texture->texel_buffer = buffer;
    texture->texel_format = internal;
    texture->texel_offset = offset;
    texture->texel_size = size;
    texture->format = format;
}

void BGL_MS bgl_glTexBuffer(GLenum target, GLenum internal, GLuint buffer)
{
    BGL_CTX(ctx);
    tex_buffer(ctx, target, internal, buffer, 0, 0);
}

void BGL_MS bgl_glTexBufferRange(GLenum target, GLenum internal, GLuint buffer, GLintptr offset, GLsizeiptr size)
{
    BGL_CTX(ctx);
    tex_buffer(ctx, target, internal, buffer, offset, size);
}

/* The texel view a samplerBuffer reads (the buffer's current storage). */
VkBufferView bgl_texture_buffer_view(BglContext *ctx, BglTexture *texture)
{
    BglBuffer *buffer = texture ? texture->texel_buffer : NULL;
    if (!buffer || !texture->format || !bgl_buffer_ensure(ctx, buffer)) return VK_NULL_HANDLE;
    VkDeviceSize offset = (VkDeviceSize)texture->texel_offset, size = buffer->storage->buffer->size;
    if (offset >= size) return VK_NULL_HANDLE;
    VkDeviceSize range = texture->texel_size > 0 ? (VkDeviceSize)texture->texel_size : size - offset;
    if (offset + range > size) range = size - offset;
    range -= range % texture->format->bytes;
    if (!range) return VK_NULL_HANDLE;
    bgl_ref(ctx, buffer->storage);
    return bd12_buffer_view(buffer->storage->buffer, texture->format->vk, offset, range, 0);
}

/* ---- Views and samplers ---- */

static VkComponentSwizzle swizzle_of(GLenum value, VkComponentSwizzle identity)
{
    switch (value) {
    case GL_RED: return VK_COMPONENT_SWIZZLE_R;
    case GL_GREEN: return VK_COMPONENT_SWIZZLE_G;
    case GL_BLUE: return VK_COMPONENT_SWIZZLE_B;
    case GL_ALPHA: return VK_COMPONENT_SWIZZLE_A;
    case GL_ZERO: return VK_COMPONENT_SWIZZLE_ZERO;
    case GL_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    default: return identity;
    }
}

/* A sampling view (contiguous defined levels from BASE_LEVEL) or an attachment view of one level/layer. */
VkImageView bgl_texture_view(BglTexture *texture, int for_sampling, uint32_t level, int32_t layer)
{
    if (!texture->image) return VK_NULL_HANDLE;
    BD12Image *image = texture->image->image;
    if (!for_sampling) {
        VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
        uint32_t first = layer < 0 ? 0 : (uint32_t)layer, count = layer < 0 ? texture->depth : 1;
        if (texture->target == GL_TEXTURE_3D) { type = VK_IMAGE_VIEW_TYPE_2D_ARRAY; first = 0; count = 1; }
        else if (count > 1) type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        return bd12_image_view(image, type, texture->format->vk, texture->format->aspect, level, 1, first, count);
    }
    uint32_t base = texture->base_level > 0 ? (uint32_t)texture->base_level : 0;
    if (base >= texture->levels) base = texture->levels - 1;
    uint32_t count = 0;
    while (base + count < texture->levels && (texture->defined & (1u << (base + count))) &&
           (texture->max_level < 0 || base + count <= (uint32_t)texture->max_level))
        ++count;
    if (!count) count = 1;
    VkImageViewType type;
    switch (texture->target) {
    case GL_TEXTURE_2D_ARRAY: type = VK_IMAGE_VIEW_TYPE_2D_ARRAY; break;
    case GL_TEXTURE_3D: type = VK_IMAGE_VIEW_TYPE_3D; break;
    case GL_TEXTURE_CUBE_MAP: type = VK_IMAGE_VIEW_TYPE_CUBE; break;
    case GL_TEXTURE_1D: type = VK_IMAGE_VIEW_TYPE_1D; break;
    default: type = VK_IMAGE_VIEW_TYPE_2D; break;
    }
    VkImageAspectFlags aspect = texture->format->aspect;
    if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) aspect = VK_IMAGE_ASPECT_DEPTH_BIT;   /* samples depth */
    const uint32_t swizzle = BD12_SWIZZLE(swizzle_of(texture->swizzle[0], VK_COMPONENT_SWIZZLE_R),
                                          swizzle_of(texture->swizzle[1], VK_COMPONENT_SWIZZLE_G),
                                          swizzle_of(texture->swizzle[2], VK_COMPONENT_SWIZZLE_B),
                                          swizzle_of(texture->swizzle[3], VK_COMPONENT_SWIZZLE_A));
    const int identity = texture->swizzle[0] == GL_RED && texture->swizzle[1] == GL_GREEN &&
                         texture->swizzle[2] == GL_BLUE && texture->swizzle[3] == GL_ALPHA;
    return bd12_image_view_swizzled(image, type, texture->format->vk, aspect, base, count, 0,
                                    type == VK_IMAGE_VIEW_TYPE_3D ? 1 : texture->depth, identity ? 0 : swizzle);
}

static VkSamplerAddressMode address_mode(GLenum wrap)
{
    switch (wrap) {
    case GL_CLAMP_TO_EDGE: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case GL_CLAMP_TO_BORDER: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case GL_MIRRORED_REPEAT: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case GL_MIRROR_CLAMP_TO_EDGE: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

static VkCompareOp compare_op(GLenum func)
{
    switch (func) {
    case GL_NEVER: return VK_COMPARE_OP_NEVER;
    case GL_LESS: return VK_COMPARE_OP_LESS;
    case GL_EQUAL: return VK_COMPARE_OP_EQUAL;
    case GL_LEQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case GL_GREATER: return VK_COMPARE_OP_GREATER;
    case GL_NOTEQUAL: return VK_COMPARE_OP_NOT_EQUAL;
    case GL_GEQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

VkSampler bgl_sampler_for(BglContext *ctx, const BglSamplerState *s, const BglTexture *texture)
{
    (void)ctx;
    const int mip = s->min_filter == GL_NEAREST_MIPMAP_NEAREST || s->min_filter == GL_LINEAR_MIPMAP_NEAREST ||
                    s->min_filter == GL_NEAREST_MIPMAP_LINEAR || s->min_filter == GL_LINEAR_MIPMAP_LINEAR;
    const int integer = texture && texture->format && texture->format->integer;
    VkSamplerCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = s->mag_filter == GL_NEAREST || integer ? VK_FILTER_NEAREST : VK_FILTER_LINEAR,
        .minFilter = s->min_filter == GL_NEAREST || s->min_filter == GL_NEAREST_MIPMAP_NEAREST ||
                     s->min_filter == GL_NEAREST_MIPMAP_LINEAR || integer ? VK_FILTER_NEAREST : VK_FILTER_LINEAR,
        .mipmapMode = s->min_filter == GL_NEAREST_MIPMAP_LINEAR || s->min_filter == GL_LINEAR_MIPMAP_LINEAR
                          ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = address_mode(s->wrap_s),
        .addressModeV = address_mode(s->wrap_t),
        .addressModeW = address_mode(s->wrap_r),
        .mipLodBias = s->lod_bias,
        .compareEnable = s->compare_mode == GL_COMPARE_REF_TO_TEXTURE,
        .compareOp = compare_op(s->compare_func),
        .minLod = mip ? (s->min_lod < 0 ? 0 : s->min_lod) : 0,
        .maxLod = mip ? (s->max_lod > 1000 ? VK_LOD_CLAMP_NONE : s->max_lod) : 0.25f,
        .borderColor = s->border[3] > 0.5f ? (s->border[0] > 0.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                                                  : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK)
                                           : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
    };
    const float max_aniso = beer_vulkan_max_sampler_anisotropy();
    if (s->max_anisotropy > 1 && max_aniso > 1) {
        info.anisotropyEnable = VK_TRUE;
        info.maxAnisotropy = s->max_anisotropy < max_aniso ? s->max_anisotropy : max_aniso;
    }
    return bd12_sampler_get(g_bgl.device, &info);
}

/* ---- Parameters ---- */

static void sampler_param(BglContext *ctx, BglSamplerState *s, GLenum pname, const GLfloat *f, const GLint *i)
{
    const GLint iv = i ? i[0] : (GLint)f[0];
    const GLfloat fv = f ? f[0] : (GLfloat)i[0];
    switch (pname) {
    case GL_TEXTURE_MIN_FILTER: s->min_filter = (GLenum)iv; break;
    case GL_TEXTURE_MAG_FILTER: s->mag_filter = (GLenum)iv; break;
    case GL_TEXTURE_WRAP_S: s->wrap_s = (GLenum)iv; break;
    case GL_TEXTURE_WRAP_T: s->wrap_t = (GLenum)iv; break;
    case GL_TEXTURE_WRAP_R: s->wrap_r = (GLenum)iv; break;
    case GL_TEXTURE_COMPARE_MODE: s->compare_mode = (GLenum)iv; break;
    case GL_TEXTURE_COMPARE_FUNC: s->compare_func = (GLenum)iv; break;
    case GL_TEXTURE_MIN_LOD: s->min_lod = fv; break;
    case GL_TEXTURE_MAX_LOD: s->max_lod = fv; break;
    case GL_TEXTURE_LOD_BIAS: s->lod_bias = fv; break;
    case GL_TEXTURE_MAX_ANISOTROPY: s->max_anisotropy = fv; break;
    case GL_TEXTURE_BORDER_COLOR:
        for (int c = 0; c < 4; ++c) s->border[c] = f ? f[c] : (GLfloat)i[c] / 2147483647.0f;
        break;
    default: bgl_set_error(ctx, GL_INVALID_ENUM); break;
    }
}

static void tex_param(BglContext *ctx, BglTexture *texture, GLenum pname, const GLfloat *f, const GLint *i)
{
    const GLint iv = i ? i[0] : (GLint)f[0];
    switch (pname) {
    case GL_TEXTURE_BASE_LEVEL: texture->base_level = iv; break;
    case GL_TEXTURE_MAX_LEVEL: texture->max_level = iv; break;
    case GL_TEXTURE_SWIZZLE_R: texture->swizzle[0] = (GLenum)iv; break;
    case GL_TEXTURE_SWIZZLE_G: texture->swizzle[1] = (GLenum)iv; break;
    case GL_TEXTURE_SWIZZLE_B: texture->swizzle[2] = (GLenum)iv; break;
    case GL_TEXTURE_SWIZZLE_A: texture->swizzle[3] = (GLenum)iv; break;
    case GL_TEXTURE_SWIZZLE_RGBA: for (int c = 0; c < 4; ++c) texture->swizzle[c] = (GLenum)(i ? i[c] : (GLint)f[c]); break;
    case GL_DEPTH_STENCIL_TEXTURE_MODE: break;
    default: sampler_param(ctx, &texture->sampler, pname, f, i); break;
    }
}

void BGL_MS bgl_glTexParameteri(GLenum target, GLenum pname, GLint param)
{
    BGL_CTX(ctx);
    BglTexture *texture = bound_texture(ctx, target);
    if (texture) tex_param(ctx, texture, pname, NULL, &param);
}

void BGL_MS bgl_glTexParameterf(GLenum target, GLenum pname, GLfloat param)
{
    BGL_CTX(ctx);
    BglTexture *texture = bound_texture(ctx, target);
    if (texture) tex_param(ctx, texture, pname, &param, NULL);
}

void BGL_MS bgl_glTexParameteriv(GLenum target, GLenum pname, const GLint *params)
{
    BGL_CTX(ctx);
    BglTexture *texture = bound_texture(ctx, target);
    if (texture && params) tex_param(ctx, texture, pname, NULL, params);
}

void BGL_MS bgl_glTexParameterfv(GLenum target, GLenum pname, const GLfloat *params)
{
    BGL_CTX(ctx);
    BglTexture *texture = bound_texture(ctx, target);
    if (texture && params) tex_param(ctx, texture, pname, params, NULL);
}

void BGL_MS bgl_glGetTexParameteriv(GLenum target, GLenum pname, GLint *params)
{
    BGL_CTX(ctx);
    BglTexture *texture = bound_texture(ctx, target);
    if (!texture || !params) return;
    switch (pname) {
    case GL_TEXTURE_MIN_FILTER: *params = (GLint)texture->sampler.min_filter; break;
    case GL_TEXTURE_MAG_FILTER: *params = (GLint)texture->sampler.mag_filter; break;
    case GL_TEXTURE_WRAP_S: *params = (GLint)texture->sampler.wrap_s; break;
    case GL_TEXTURE_WRAP_T: *params = (GLint)texture->sampler.wrap_t; break;
    case GL_TEXTURE_WRAP_R: *params = (GLint)texture->sampler.wrap_r; break;
    case GL_TEXTURE_BASE_LEVEL: *params = texture->base_level; break;
    case GL_TEXTURE_MAX_LEVEL: *params = texture->max_level; break;
    case GL_TEXTURE_IMMUTABLE_FORMAT: *params = texture->immutable; break;
    case GL_TEXTURE_IMMUTABLE_LEVELS: *params = texture->immutable ? (GLint)texture->levels : 0; break;
    default: *params = 0; break;
    }
}

void BGL_MS bgl_glGetTexLevelParameteriv(GLenum target, GLint level, GLenum pname, GLint *params)
{
    BGL_CTX(ctx);
    BglTexture *texture = bound_texture(ctx, target);
    if (!params) return;
    *params = 0;
    if (!texture || !texture->image || level < 0 || (uint32_t)level >= texture->levels ||
        !(texture->defined & (1u << level)))
        return;
    switch (pname) {
    case GL_TEXTURE_WIDTH: *params = (GLint)level_size(texture->width, level); break;
    case GL_TEXTURE_HEIGHT: *params = (GLint)level_size(texture->height, level); break;
    case GL_TEXTURE_DEPTH:
        *params = texture->target == GL_TEXTURE_3D ? (GLint)level_size(texture->depth, level)
                                                   : texture->target == GL_TEXTURE_CUBE_MAP ? 1 : (GLint)texture->depth;
        break;
    case GL_TEXTURE_INTERNAL_FORMAT: *params = (GLint)texture->format->internal; break;
    case GL_TEXTURE_SAMPLES: *params = (GLint)texture->samples; break;
    default: break;
    }
}

void BGL_MS bgl_glPixelStorei(GLenum pname, GLint param)
{
    BGL_CTX(ctx);
    switch (pname) {
    case GL_UNPACK_ALIGNMENT: ctx->unpack.alignment = param; break;
    case GL_UNPACK_ROW_LENGTH: ctx->unpack.row_length = param; break;
    case GL_UNPACK_IMAGE_HEIGHT: ctx->unpack.image_height = param; break;
    case GL_UNPACK_SKIP_PIXELS: ctx->unpack.skip_pixels = param; break;
    case GL_UNPACK_SKIP_ROWS: ctx->unpack.skip_rows = param; break;
    case GL_UNPACK_SKIP_IMAGES: ctx->unpack.skip_images = param; break;
    case GL_PACK_ALIGNMENT: ctx->pack.alignment = param; break;
    case GL_PACK_ROW_LENGTH: ctx->pack.row_length = param; break;
    case GL_PACK_IMAGE_HEIGHT: ctx->pack.image_height = param; break;
    case GL_PACK_SKIP_PIXELS: ctx->pack.skip_pixels = param; break;
    case GL_PACK_SKIP_ROWS: ctx->pack.skip_rows = param; break;
    case GL_PACK_SKIP_IMAGES: ctx->pack.skip_images = param; break;
    case GL_UNPACK_SWAP_BYTES: case GL_UNPACK_LSB_FIRST: case GL_PACK_SWAP_BYTES: case GL_PACK_LSB_FIRST: break;
    default: bgl_set_error(ctx, GL_INVALID_ENUM); break;
    }
}

void BGL_MS bgl_glPixelStoref(GLenum pname, GLfloat param) { bgl_glPixelStorei(pname, (GLint)param); }

/* ---- Sampler objects ---- */

void BGL_MS bgl_glGenSamplers(GLsizei n, GLuint *samplers)
{
    BGL_CTX(ctx);
    pthread_mutex_lock(&ctx->objects->lock);
    for (GLsizei i = 0; i < n; ++i) {
        BglSampler *sampler = calloc(1, sizeof(*sampler));
        if (!sampler) { samplers[i] = 0; continue; }
        bgl_sampler_defaults(&sampler->state, GL_TEXTURE_2D);
        samplers[i] = sampler->name = bgl_name_alloc(&ctx->objects->samplers, sampler);
    }
    pthread_mutex_unlock(&ctx->objects->lock);
}

void BGL_MS bgl_glCreateSamplers(GLsizei n, GLuint *samplers) { bgl_glGenSamplers(n, samplers); }

void BGL_MS bgl_glDeleteSamplers(GLsizei n, const GLuint *samplers)
{
    BGL_CTX(ctx);
    for (GLsizei i = 0; i < n; ++i) {
        BglSampler *sampler = bgl_name_get(&ctx->objects->samplers, samplers[i]);
        if (!sampler) continue;
        for (int u = 0; u < BGL_MAX_UNITS; ++u) if (ctx->samplers[u] == sampler) ctx->samplers[u] = NULL;
        pthread_mutex_lock(&ctx->objects->lock);
        bgl_name_free(&ctx->objects->samplers, samplers[i]);
        pthread_mutex_unlock(&ctx->objects->lock);
        free(sampler);
    }
}

void BGL_MS bgl_glBindSampler(GLuint unit, GLuint name)
{
    BGL_CTX(ctx);
    if (unit >= BGL_MAX_UNITS) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    ctx->samplers[unit] = name ? bgl_name_get(&ctx->objects->samplers, name) : NULL;
}

static BglSampler *sampler_named(BglContext *ctx, GLuint name)
{
    BglSampler *sampler = bgl_name_get(&ctx->objects->samplers, name);
    if (!sampler) bgl_set_error(ctx, GL_INVALID_OPERATION);
    return sampler;
}

void BGL_MS bgl_glSamplerParameteri(GLuint name, GLenum pname, GLint param)
{
    BGL_CTX(ctx);
    BglSampler *sampler = sampler_named(ctx, name);
    if (sampler) sampler_param(ctx, &sampler->state, pname, NULL, &param);
}

void BGL_MS bgl_glSamplerParameterf(GLuint name, GLenum pname, GLfloat param)
{
    BGL_CTX(ctx);
    BglSampler *sampler = sampler_named(ctx, name);
    if (sampler) sampler_param(ctx, &sampler->state, pname, &param, NULL);
}

void BGL_MS bgl_glSamplerParameteriv(GLuint name, GLenum pname, const GLint *params)
{
    BGL_CTX(ctx);
    BglSampler *sampler = sampler_named(ctx, name);
    if (sampler && params) sampler_param(ctx, &sampler->state, pname, NULL, params);
}

void BGL_MS bgl_glSamplerParameterfv(GLuint name, GLenum pname, const GLfloat *params)
{
    BGL_CTX(ctx);
    BglSampler *sampler = sampler_named(ctx, name);
    if (sampler && params) sampler_param(ctx, &sampler->state, pname, params, NULL);
}

GLboolean BGL_MS bgl_glIsSampler(GLuint name)
{
    BGL_CTXV(ctx, GL_FALSE);
    return bgl_name_get(&ctx->objects->samplers, name) != NULL;
}

/* glCopyTexImage2D: (re)defines the level, then copies the read framebuffer region into it (BSL). */
void BGL_MS bgl_glCopyTexImage2D(GLenum target, GLint level, GLenum internal, GLint x, GLint y, GLsizei width,
                                 GLsizei height, GLint border)
{
    BGL_CTX(ctx);
    if (border) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    BglBuffer *unpack = ctx->pixel_unpack;         /* defines the level only: no upload from a bound unpack buffer */
    ctx->pixel_unpack = NULL;
    tex_image(ctx, target, level, (GLint)internal, width, height, 1, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    ctx->pixel_unpack = unpack;
    bgl_glCopyTexSubImage2D(target, level, 0, 0, x, y, width, height);
}

/* ---- Image load/store ---- */

/* A storage view of one level: all layers when layered (or a 3D texture's whole level), else one layer. */
VkImageView bgl_texture_storage_view(BglTexture *texture, uint32_t level, int layered, int32_t layer)
{
    if (!texture->image || level >= texture->levels || !(texture->image->image->usage & VK_IMAGE_USAGE_STORAGE_BIT))
        return VK_NULL_HANDLE;
    BD12Image *image = texture->image->image;
    VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
    uint32_t first = 0, count = 1;
    switch (texture->target) {
    case GL_TEXTURE_3D: type = VK_IMAGE_VIEW_TYPE_3D; break;
    case GL_TEXTURE_1D: type = VK_IMAGE_VIEW_TYPE_1D; break;
    case GL_TEXTURE_2D_ARRAY:
    case GL_TEXTURE_CUBE_MAP:
        if (layered) { type = texture->target == GL_TEXTURE_CUBE_MAP ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
                       count = texture->depth; }
        else first = layer > 0 ? (uint32_t)layer : 0;
        break;
    default: break;
    }
    return bd12_image_view(image, type, texture->format->vk, VK_IMAGE_ASPECT_COLOR_BIT, level, 1, first, count);
}

void BGL_MS bgl_glBindImageTexture(GLuint unit, GLuint name, GLint level, GLboolean layered, GLint layer, GLenum access,
                                   GLenum format)
{
    BGL_CTX(ctx);
    if (unit >= BGL_MAX_IMAGE_UNITS || level < 0) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    BglTexture *texture = name ? bgl_texture_get(ctx, name) : NULL;
    if (name && !texture) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    ctx->images[unit].texture = texture;
    ctx->images[unit].level = level;
    ctx->images[unit].layered = layered;
    ctx->images[unit].layer = layer;
    ctx->images[unit].access = access;
    ctx->images[unit].format = format;
}

/* glClearTex(Sub)Image: data in the texture's own channel layout is the common case (Iris clears its images to zero
 * or a float colour); anything else clears to zero. */
static void clear_tex(BglContext *ctx, BglTexture *texture, GLint level, GLint x, GLint y, GLint z, GLsizei w, GLsizei h,
                      GLsizei d, GLenum format, GLenum type, const void *data)
{
    if (!texture || !texture->image || level < 0 || (uint32_t)level >= texture->levels) {
        bgl_set_error(ctx, GL_INVALID_OPERATION);
        return;
    }
    VkClearColorValue color;
    memset(&color, 0, sizeof(color));
    if (data) {
        uint32_t components = 0;
        client_pixel_bytes(format, type, &components);
        if (components > 4) components = 4;
        for (uint32_t c = 0; c < components; ++c) {
            if (type == GL_FLOAT) color.float32[c] = ((const float *)data)[c];
            else if (type == GL_UNSIGNED_BYTE) {
                if (texture->format->integer) color.uint32[c] = ((const uint8_t *)data)[c];
                else color.float32[c] = ((const uint8_t *)data)[c] / 255.0f;
            } else if (type == GL_INT || type == GL_UNSIGNED_INT) color.uint32[c] = ((const uint32_t *)data)[c];
        }
    }
    const int is3d = texture->target == GL_TEXTURE_3D;
    const VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)level, 1, 0, is3d ? 1 : texture->depth };
    if (texture->format->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
        bgl_unimplemented("glClearTexImage(depth/stencil texture)");
        return;
    }
    const uint32_t lw = level_size(texture->width, level), lh = level_size(texture->height, level);
    bgl_image_init(ctx, texture->image);
    bgl_transfer(ctx, NULL, texture->image, 0, 0);
    if (x == 0 && y == 0 && z == 0 && (uint32_t)w >= lw && (uint32_t)h >= lh) {
        g_bgl.device->vk.CmdClearColorImage(ctx->cmd->command_buffer, texture->image->image->image,
                                            VK_IMAGE_LAYOUT_GENERAL, &color, 1, &range);
    } else {
        static int warned;   /* a sub-rectangle: Vulkan clears whole subresources only */
        if (warned++ < 4) fprintf(stderr, "[GL] glClearTexSubImage of a sub-rectangle clears the whole level\n");
        g_bgl.device->vk.CmdClearColorImage(ctx->cmd->command_buffer, texture->image->image->image,
                                            VK_IMAGE_LAYOUT_GENERAL, &color, 1, &range);
    }
    (void)d;
    bgl_ref(ctx, texture->image);
}

void BGL_MS bgl_glClearTexImage(GLuint name, GLint level, GLenum format, GLenum type, const void *data)
{
    BGL_CTX(ctx);
    BglTexture *texture = bgl_texture_get(ctx, name);
    if (!texture) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    clear_tex(ctx, texture, level, 0, 0, 0, (GLsizei)level_size(texture->width, level),
              (GLsizei)level_size(texture->height, level), (GLsizei)texture->depth, format, type, data);
}

void BGL_MS bgl_glClearTexSubImage(GLuint name, GLint level, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d,
                                   GLenum format, GLenum type, const void *data)
{
    BGL_CTX(ctx);
    clear_tex(ctx, bgl_texture_get(ctx, name), level, x, y, z, w, h, d, format, type, data);
}

/* glCopyImageSubData between textures and renderbuffers (both are BglTextures). */
void BGL_MS bgl_glCopyImageSubData(GLuint src_name, GLenum src_target, GLint src_level, GLint sx, GLint sy, GLint sz,
                                   GLuint dst_name, GLenum dst_target, GLint dst_level, GLint dx, GLint dy, GLint dz,
                                   GLsizei w, GLsizei h, GLsizei d)
{
    BGL_CTX(ctx);
    BglTexture *src = src_target == GL_RENDERBUFFER ? NULL : bgl_texture_get(ctx, src_name);
    BglTexture *dst = dst_target == GL_RENDERBUFFER ? NULL : bgl_texture_get(ctx, dst_name);
    if (src_target == GL_RENDERBUFFER || dst_target == GL_RENDERBUFFER) {
        bgl_unimplemented("glCopyImageSubData(renderbuffer)");
        return;
    }
    if (!src || !dst || !src->image || !dst->image || w <= 0 || h <= 0 || d <= 0) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    bgl_image_init(ctx, src->image);
    bgl_image_init(ctx, dst->image);
    bgl_transfer(ctx, src->image, dst->image, 0, 0);
    const int s3 = src->target == GL_TEXTURE_3D, d3 = dst->target == GL_TEXTURE_3D;
    const VkImageCopy region = {
        .srcSubresource = { src->format->aspect,
                            (uint32_t)src_level, s3 ? 0 : (uint32_t)sz, s3 ? 1 : (uint32_t)d },
        .srcOffset = { sx, sy, s3 ? sz : 0 },
        .dstSubresource = { dst->format->aspect, (uint32_t)dst_level, d3 ? 0 : (uint32_t)dz, d3 ? 1 : (uint32_t)d },
        .dstOffset = { dx, dy, d3 ? dz : 0 },
        .extent = { (uint32_t)w, (uint32_t)h, s3 || d3 ? (uint32_t)d : 1 },
    };
    g_bgl.device->vk.CmdCopyImage(ctx->cmd->command_buffer, src->image->image->image, VK_IMAGE_LAYOUT_GENERAL,
                                  dst->image->image->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    bgl_ref(ctx, src->image);
    bgl_ref(ctx, dst->image);
}
