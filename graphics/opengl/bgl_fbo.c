/* Beer OpenGL (BGL): framebuffer objects, renderbuffers, clears, blits and pixel reads.
 * Framebuffer 0 is the window surface of the context (ctx->draw / ctx->read). GL window coordinates are image
 * coordinates, so none of these flip. */
#include "bgl_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* One attachment resolved to an image region. */
typedef struct {
    BglRes *res;
    VkFormat format;
    VkImageAspectFlags aspect;
    uint32_t level, layer, width, height;
    const BglFormat *gl;   /* NULL for the window surface */
} BglImageRef;

static uint32_t level_size(uint32_t size, uint32_t level) { size >>= level; return size ? size : 1; }

static int attachment_ref(const BglAttachment *a, BglImageRef *out)
{
    BglTexture *t = a->texture;
    if (!t || !t->image) return 0;
    out->res = t->image;
    out->format = t->format->vk;
    out->aspect = t->format->aspect;
    out->level = (uint32_t)a->level;
    out->layer = a->layer < 0 ? 0 : (uint32_t)a->layer;
    out->width = level_size(t->width, out->level);
    out->height = level_size(t->height, out->level);
    out->gl = t->format;
    return 1;
}

static int surface_ref(BglSurface *surface, int depth, BglImageRef *out)
{
    if (!surface) return 0;
    BglRes *res = depth ? surface->depth : surface->color;
    if (!res) return 0;
    memset(out, 0, sizeof(*out));
    out->res = res;
    out->format = depth ? g_bgl.depth_format : VK_FORMAT_R8G8B8A8_UNORM;
    out->aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    out->width = surface->width;
    out->height = surface->height;
    return 1;
}

/* The read framebuffer's colour (read buffer) or depth/stencil image. */
static int read_ref(BglContext *ctx, int depth, BglImageRef *out)
{
    BglFramebuffer *fb = ctx->read_fbo;
    if (!fb) return surface_ref(ctx->read, depth, out);
    if (depth) return attachment_ref(fb->depth.texture ? &fb->depth : &fb->stencil, out);
    if (fb->read_buffer < GL_COLOR_ATTACHMENT0 || fb->read_buffer >= GL_COLOR_ATTACHMENT0 + BGL_MAX_DRAW_BUFFERS) return 0;
    return attachment_ref(&fb->color[fb->read_buffer - GL_COLOR_ATTACHMENT0], out);
}

int bgl_target_build(BglContext *ctx, BglTarget *target)
{
    memset(target, 0, sizeof(*target));
    BglFramebuffer *fb = ctx->draw_fbo;
    if (!fb) {
        BglSurface *surface = ctx->draw;
        if (!surface || !surface->color) return 0;
        target->width = surface->width;
        target->height = surface->height;
        target->color_count = 1;
        target->color[0] = bd12_image_view(surface->color->image, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
                                           VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1);
        target->color_format[0] = VK_FORMAT_R8G8B8A8_UNORM;
        target->color_res[0] = surface->color;
        if (surface->depth) {
            target->depth_aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
            target->depth = bd12_image_view(surface->depth->image, VK_IMAGE_VIEW_TYPE_2D, g_bgl.depth_format,
                                            target->depth_aspect, 0, 1, 0, 1);
            target->depth_format = g_bgl.depth_format;
            target->depth_res = surface->depth;
        }
        return target->color[0] != VK_NULL_HANDLE;
    }
    uint32_t width = 0, height = 0;
    for (uint32_t i = 0; i < BGL_MAX_DRAW_BUFFERS; ++i) {
        const GLenum buffer = fb->draw_buffers[i];
        if (buffer < GL_COLOR_ATTACHMENT0 || buffer >= GL_COLOR_ATTACHMENT0 + BGL_MAX_DRAW_BUFFERS) continue;
        const BglAttachment *a = &fb->color[buffer - GL_COLOR_ATTACHMENT0];
        BglImageRef ref;
        if (!attachment_ref(a, &ref)) continue;
        target->color[i] = bgl_texture_view(a->texture, 0, ref.level, a->layer);
        target->color_format[i] = ref.format;
        target->color_res[i] = ref.res;
        target->color_count = i + 1;
        if (!width || ref.width < width) width = ref.width;
        if (!height || ref.height < height) height = ref.height;
    }
    const BglAttachment *ds = fb->depth.texture ? &fb->depth : &fb->stencil;
    BglImageRef ref;
    if (attachment_ref(ds, &ref)) {
        target->depth = bgl_texture_view(ds->texture, 0, ref.level, ds->layer);
        target->depth_format = ref.format;
        target->depth_aspect = ref.aspect;
        target->depth_res = ref.res;
        if (!width || ref.width < width) width = ref.width;
        if (!height || ref.height < height) height = ref.height;
    }
    target->width = width;
    target->height = height;
    return width && height;
}

/* ---- Framebuffer objects ---- */

static void attachment_set(BglContext *ctx, BglAttachment *a, BglTexture *texture, GLint level, GLint layer)
{
    bgl_texture_ref(texture);
    bgl_texture_unref(ctx, a->texture);
    a->texture = texture;
    a->level = level;
    a->layer = layer;
}

static void framebuffer_free(BglContext *ctx, BglFramebuffer *fb)
{
    for (int i = 0; i < BGL_MAX_DRAW_BUFFERS; ++i) attachment_set(ctx, &fb->color[i], NULL, 0, 0);
    attachment_set(ctx, &fb->depth, NULL, 0, 0);
    attachment_set(ctx, &fb->stencil, NULL, 0, 0);
    free(fb);
}

void BGL_MS bgl_glGenFramebuffers(GLsizei n, GLuint *framebuffers)
{
    BGL_CTX(ctx);
    for (GLsizei i = 0; i < n; ++i) {
        BglFramebuffer *fb = calloc(1, sizeof(*fb));
        if (!fb) { framebuffers[i] = 0; continue; }
        fb->draw_buffers[0] = GL_COLOR_ATTACHMENT0;
        fb->read_buffer = GL_COLOR_ATTACHMENT0;
        framebuffers[i] = fb->name = bgl_name_alloc(&ctx->framebuffers, fb);
    }
}

void BGL_MS bgl_glCreateFramebuffers(GLsizei n, GLuint *framebuffers) { bgl_glGenFramebuffers(n, framebuffers); }

void BGL_MS bgl_glDeleteFramebuffers(GLsizei n, const GLuint *framebuffers)
{
    BGL_CTX(ctx);
    for (GLsizei i = 0; i < n; ++i) {
        BglFramebuffer *fb = bgl_name_get(&ctx->framebuffers, framebuffers[i]);
        if (!fb) continue;
        if (ctx->draw_fbo == fb) { bgl_end_rendering(ctx); ctx->draw_fbo = NULL; }
        if (ctx->read_fbo == fb) ctx->read_fbo = NULL;
        bgl_name_free(&ctx->framebuffers, framebuffers[i]);
        framebuffer_free(ctx, fb);
    }
}

GLboolean BGL_MS bgl_glIsFramebuffer(GLuint name)
{
    BGL_CTXV(ctx, GL_FALSE);
    return bgl_name_get(&ctx->framebuffers, name) != NULL;
}

void BGL_MS bgl_glBindFramebuffer(GLenum target, GLuint name)
{
    BGL_CTX(ctx);
    BglFramebuffer *fb = name ? bgl_name_get(&ctx->framebuffers, name) : NULL;
    if (name && !fb) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER) {
        if (ctx->draw_fbo != fb) bgl_end_rendering(ctx);
        ctx->draw_fbo = fb;
    }
    if (target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER) ctx->read_fbo = fb;
    if (target != GL_FRAMEBUFFER && target != GL_DRAW_FRAMEBUFFER && target != GL_READ_FRAMEBUFFER)
        bgl_set_error(ctx, GL_INVALID_ENUM);
}

static BglFramebuffer *bound_fbo(BglContext *ctx, GLenum target)
{
    BglFramebuffer *fb = target == GL_READ_FRAMEBUFFER ? ctx->read_fbo : ctx->draw_fbo;
    if (!fb) bgl_set_error(ctx, GL_INVALID_OPERATION);
    else if (fb == ctx->draw_fbo) bgl_end_rendering(ctx);   /* attachments change */
    return fb;
}

static BglAttachment *attachment_point(BglContext *ctx, BglFramebuffer *fb, GLenum attachment, BglAttachment **second)
{
    *second = NULL;
    if (attachment >= GL_COLOR_ATTACHMENT0 && attachment < GL_COLOR_ATTACHMENT0 + BGL_MAX_DRAW_BUFFERS)
        return &fb->color[attachment - GL_COLOR_ATTACHMENT0];
    if (attachment == GL_DEPTH_ATTACHMENT) return &fb->depth;
    if (attachment == GL_STENCIL_ATTACHMENT) return &fb->stencil;
    if (attachment == GL_DEPTH_STENCIL_ATTACHMENT) { *second = &fb->stencil; return &fb->depth; }
    bgl_set_error(ctx, GL_INVALID_ENUM);
    return NULL;
}

static void attach(BglContext *ctx, GLenum target, GLenum attachment, BglTexture *texture, GLint level, GLint layer)
{
    BglFramebuffer *fb = bound_fbo(ctx, target);
    if (!fb) return;
    BglAttachment *second;
    BglAttachment *a = attachment_point(ctx, fb, attachment, &second);
    if (!a) return;
    attachment_set(ctx, a, texture, level, layer);
    if (second) attachment_set(ctx, second, texture, level, layer);
}

void BGL_MS bgl_glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint name, GLint level)
{
    BGL_CTX(ctx);
    BglTexture *texture = name ? bgl_texture_get(ctx, name) : NULL;
    const GLint face = textarget >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && textarget <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z
                           ? (GLint)(textarget - GL_TEXTURE_CUBE_MAP_POSITIVE_X) : 0;
    attach(ctx, target, attachment, texture, level, face);
}

void BGL_MS bgl_glFramebufferTexture(GLenum target, GLenum attachment, GLuint name, GLint level)
{
    BGL_CTX(ctx);
    BglTexture *texture = name ? bgl_texture_get(ctx, name) : NULL;
    const int layered = texture && (texture->target == GL_TEXTURE_2D_ARRAY || texture->target == GL_TEXTURE_CUBE_MAP ||
                                    texture->target == GL_TEXTURE_3D);
    attach(ctx, target, attachment, texture, level, layered ? -1 : 0);
}

void BGL_MS bgl_glFramebufferTextureLayer(GLenum target, GLenum attachment, GLuint name, GLint level, GLint layer)
{
    BGL_CTX(ctx);
    attach(ctx, target, attachment, name ? bgl_texture_get(ctx, name) : NULL, level, layer);
}

void BGL_MS bgl_glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum rbtarget, GLuint name)
{
    BGL_CTX(ctx);
    (void)rbtarget;
    BglTexture *rb = name ? bgl_name_get(&ctx->objects->renderbuffers, name) : NULL;
    attach(ctx, target, attachment, rb, 0, 0);
}

GLenum BGL_MS bgl_glCheckFramebufferStatus(GLenum target)
{
    BGL_CTXV(ctx, 0);
    BglFramebuffer *fb = target == GL_READ_FRAMEBUFFER ? ctx->read_fbo : ctx->draw_fbo;
    if (!fb) return GL_FRAMEBUFFER_COMPLETE;
    int any = fb->depth.texture || fb->stencil.texture;
    for (int i = 0; i < BGL_MAX_DRAW_BUFFERS; ++i) {
        const BglAttachment *a = &fb->color[i];
        if (!a->texture) continue;
        if (!a->texture->image) return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
        any = 1;
    }
    return any ? GL_FRAMEBUFFER_COMPLETE : GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT;
}

void BGL_MS bgl_glDrawBuffers(GLsizei n, const GLenum *buffers)
{
    BGL_CTX(ctx);
    if (n < 0 || n > BGL_MAX_DRAW_BUFFERS) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    bgl_end_rendering(ctx);
    BglFramebuffer *fb = ctx->draw_fbo;
    if (!fb) return;   /* window: GL_BACK / GL_NONE, a single colour buffer */
    for (int i = 0; i < BGL_MAX_DRAW_BUFFERS; ++i) fb->draw_buffers[i] = i < n ? buffers[i] : GL_NONE;
}

void BGL_MS bgl_glDrawBuffer(GLenum buffer)
{
    BGL_CTX(ctx);
    if (ctx->draw_fbo) { bgl_glDrawBuffers(1, &buffer); return; }
}

void BGL_MS bgl_glReadBuffer(GLenum buffer)
{
    BGL_CTX(ctx);
    if (ctx->read_fbo) ctx->read_fbo->read_buffer = buffer;
}

void BGL_MS bgl_glGetFramebufferAttachmentParameteriv(GLenum target, GLenum attachment, GLenum pname, GLint *params)
{
    BGL_CTX(ctx);
    if (!params) return;
    *params = 0;
    BglFramebuffer *fb = target == GL_READ_FRAMEBUFFER ? ctx->read_fbo : ctx->draw_fbo;
    if (!fb) {
        if (pname == GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE) *params = GL_FRAMEBUFFER_DEFAULT;
        else if (pname == GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE || pname == GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE ||
                 pname == GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE || pname == GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE ||
                 pname == GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE) *params = 8;
        else if (pname == GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE) *params = 24;
        return;
    }
    BglAttachment *second;
    BglAttachment *a = attachment_point(ctx, fb, attachment, &second);
    if (!a) return;
    switch (pname) {
    case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE:
        *params = !a->texture ? GL_NONE : a->texture->target == GL_RENDERBUFFER ? GL_RENDERBUFFER : GL_TEXTURE;
        break;
    case GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME: *params = a->texture ? (GLint)a->texture->name : 0; break;
    case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL: *params = a->level; break;
    case GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER: *params = a->layer; break;
    default: break;
    }
}

/* ---- Renderbuffers (BglTexture objects with target GL_RENDERBUFFER) ---- */

void BGL_MS bgl_glGenRenderbuffers(GLsizei n, GLuint *renderbuffers)
{
    BGL_CTX(ctx);
    pthread_mutex_lock(&ctx->objects->lock);
    for (GLsizei i = 0; i < n; ++i) {
        BglTexture *rb = bgl_texture_create(GL_RENDERBUFFER);
        renderbuffers[i] = rb ? (rb->name = bgl_name_alloc(&ctx->objects->renderbuffers, rb)) : 0;
    }
    pthread_mutex_unlock(&ctx->objects->lock);
}

void BGL_MS bgl_glCreateRenderbuffers(GLsizei n, GLuint *renderbuffers) { bgl_glGenRenderbuffers(n, renderbuffers); }

void BGL_MS bgl_glDeleteRenderbuffers(GLsizei n, const GLuint *renderbuffers)
{
    BGL_CTX(ctx);
    for (GLsizei i = 0; i < n; ++i) {
        BglTexture *rb = bgl_name_get(&ctx->objects->renderbuffers, renderbuffers[i]);
        if (!rb) continue;
        if (ctx->renderbuffer == rb) ctx->renderbuffer = NULL;
        pthread_mutex_lock(&ctx->objects->lock);
        bgl_name_free(&ctx->objects->renderbuffers, renderbuffers[i]);
        pthread_mutex_unlock(&ctx->objects->lock);
        bgl_texture_unref(ctx, rb);
    }
}

void BGL_MS bgl_glBindRenderbuffer(GLenum target, GLuint name)
{
    BGL_CTX(ctx);
    (void)target;
    ctx->renderbuffer = name ? bgl_name_get(&ctx->objects->renderbuffers, name) : NULL;
}

GLboolean BGL_MS bgl_glIsRenderbuffer(GLuint name)
{
    BGL_CTXV(ctx, GL_FALSE);
    return bgl_name_get(&ctx->objects->renderbuffers, name) != NULL;
}

void BGL_MS bgl_glRenderbufferStorageMultisample(GLenum target, GLsizei samples, GLenum internal, GLsizei w, GLsizei h)
{
    BGL_CTX(ctx);
    (void)target;
    BglTexture *rb = ctx->renderbuffer;
    const BglFormat *format = bgl_format(internal);
    if (!rb || !format) { bgl_set_error(ctx, rb ? GL_INVALID_ENUM : GL_INVALID_OPERATION); return; }
    if (!bgl_texture_alloc(ctx, rb, format, (uint32_t)w, (uint32_t)h, 1, 1, samples > 1 ? (uint32_t)samples : 1))
        bgl_set_error(ctx, GL_OUT_OF_MEMORY);
    rb->defined = 1;
}

void BGL_MS bgl_glRenderbufferStorage(GLenum target, GLenum internal, GLsizei w, GLsizei h)
{
    bgl_glRenderbufferStorageMultisample(target, 0, internal, w, h);
}

void BGL_MS bgl_glGetRenderbufferParameteriv(GLenum target, GLenum pname, GLint *params)
{
    BGL_CTX(ctx);
    (void)target;
    BglTexture *rb = ctx->renderbuffer;
    if (!params) return;
    *params = 0;
    if (!rb) return;
    if (pname == GL_RENDERBUFFER_WIDTH) *params = (GLint)rb->width;
    else if (pname == GL_RENDERBUFFER_HEIGHT) *params = (GLint)rb->height;
    else if (pname == GL_RENDERBUFFER_INTERNAL_FORMAT && rb->format) *params = (GLint)rb->format->internal;
    else if (pname == GL_RENDERBUFFER_SAMPLES) *params = rb->samples > 1 ? (GLint)rb->samples : 0;
}

/* ---- Clears ---- */

static void clear_rect(BglContext *ctx, VkClearRect *rect)
{
    int32_t x0 = 0, y0 = 0, x1 = (int32_t)ctx->target.width, y1 = (int32_t)ctx->target.height;
    if (ctx->scissor_test) {   /* GL window coordinates are image coordinates */
        if (ctx->scissor[0] > x0) x0 = ctx->scissor[0];
        if (ctx->scissor[1] > y0) y0 = ctx->scissor[1];
        if (ctx->scissor[0] + ctx->scissor[2] < x1) x1 = ctx->scissor[0] + ctx->scissor[2];
        if (ctx->scissor[1] + ctx->scissor[3] < y1) y1 = ctx->scissor[1] + ctx->scissor[3];
    }
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    rect->rect.offset.x = x0;
    rect->rect.offset.y = y0;
    rect->rect.extent.width = (uint32_t)(x1 - x0);
    rect->rect.extent.height = (uint32_t)(y1 - y0);
    rect->baseArrayLayer = 0;
    rect->layerCount = 1;
}

/* Clears colour attachment `index` (-1 = every draw buffer) and/or depth/stencil with the given values. */
static void clear(BglContext *ctx, int color, int index, const VkClearColorValue *value, int depth, float d, int stencil,
                  uint32_t s)
{
    if (!bgl_begin_rendering(ctx)) return;
    VkClearAttachment attachments[BGL_MAX_DRAW_BUFFERS + 1];
    uint32_t count = 0;
    if (color)
        for (uint32_t i = 0; i < ctx->target.color_count; ++i) {
            if (!ctx->target.color[i] || (index >= 0 && (uint32_t)index != i)) continue;
            /* glColorMask applies to clears: a fully masked buffer keeps its contents (shaderpack history buffers).
             * vkCmdClearAttachments cannot mask single channels; a partial mask clears all four (logged). */
            const GLboolean *m = ctx->blend[i].color_mask;
            if (!m[0] && !m[1] && !m[2] && !m[3]) continue;
            if (!(m[0] && m[1] && m[2] && m[3])) {
                static int warned;
                if (warned++ < 4) fprintf(stderr, "[GL] glClear with a partial colour mask clears all channels\n");
            }
            attachments[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            attachments[count].colorAttachment = i;
            attachments[count].clearValue.color = *value;
            ++count;
        }
    VkImageAspectFlags ds = 0;
    if (depth && ctx->depth_mask && (ctx->target.depth_aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) ds |= VK_IMAGE_ASPECT_DEPTH_BIT;
    /* glStencilMask(0) protects the stencil buffer from glClear as the depth mask protects depth (a partial mask
     * still clears every bit: Vulkan's clear has no mask). */
    if (stencil && ctx->stencil[0].write_mask && (ctx->target.depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT))
        ds |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (ds) {
        attachments[count].aspectMask = ds;
        attachments[count].colorAttachment = 0;
        attachments[count].clearValue.depthStencil.depth = d;
        attachments[count].clearValue.depthStencil.stencil = s;
        ++count;
    }
    VkClearRect rect;
    clear_rect(ctx, &rect);
    if (!count || !rect.rect.extent.width || !rect.rect.extent.height) return;
    g_bgl.device->vk.CmdClearAttachments(ctx->cmd->command_buffer, count, attachments, 1, &rect);
}

void BGL_MS bgl_glClear(GLbitfield mask)
{
    BGL_CTX(ctx);
    if (mask & ~(GLbitfield)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) {
        bgl_set_error(ctx, GL_INVALID_VALUE);
        return;
    }
    VkClearColorValue color;
    memcpy(color.float32, ctx->clear_color, sizeof(ctx->clear_color));
    clear(ctx, (mask & GL_COLOR_BUFFER_BIT) != 0, -1, &color, (mask & GL_DEPTH_BUFFER_BIT) != 0, (float)ctx->clear_depth,
          (mask & GL_STENCIL_BUFFER_BIT) != 0, (uint32_t)ctx->clear_stencil);
}

void BGL_MS bgl_glClearBufferfv(GLenum buffer, GLint drawbuffer, const GLfloat *value)
{
    BGL_CTX(ctx);
    if (!value) return;
    if (buffer == GL_COLOR) {
        VkClearColorValue color;
        memcpy(color.float32, value, 16);
        clear(ctx, 1, drawbuffer, &color, 0, 0, 0, 0);
    } else if (buffer == GL_DEPTH) {
        clear(ctx, 0, 0, NULL, 1, value[0], 0, 0);
    }
}

void BGL_MS bgl_glClearBufferiv(GLenum buffer, GLint drawbuffer, const GLint *value)
{
    BGL_CTX(ctx);
    if (!value) return;
    if (buffer == GL_COLOR) {
        VkClearColorValue color;
        memcpy(color.int32, value, 16);
        clear(ctx, 1, drawbuffer, &color, 0, 0, 0, 0);
    } else if (buffer == GL_STENCIL) {
        clear(ctx, 0, 0, NULL, 0, 0, 1, (uint32_t)value[0]);
    }
}

void BGL_MS bgl_glClearBufferuiv(GLenum buffer, GLint drawbuffer, const GLuint *value)
{
    BGL_CTX(ctx);
    if (!value || buffer != GL_COLOR) return;
    VkClearColorValue color;
    memcpy(color.uint32, value, 16);
    clear(ctx, 1, drawbuffer, &color, 0, 0, 0, 0);
}

void BGL_MS bgl_glClearBufferfi(GLenum buffer, GLint drawbuffer, GLfloat depth, GLint stencil)
{
    BGL_CTX(ctx);
    (void)buffer; (void)drawbuffer;
    clear(ctx, 0, 0, NULL, 1, depth, 1, (uint32_t)stencil);
}

/* ---- Blits, copies and reads ---- */

void BGL_MS bgl_glBlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1,
                                  GLint dy1, GLbitfield mask, GLenum filter)
{
    BGL_CTX(ctx);
    BglTarget dst;
    if (!bgl_target_build(ctx, &dst)) return;
    for (int pass = 0; pass < 2; ++pass) {
        const int depth = pass == 1;
        if (!(mask & (depth ? (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT) : GL_COLOR_BUFFER_BIT))) continue;
        BglImageRef src;
        if (!read_ref(ctx, depth, &src)) continue;
        bgl_image_init(ctx, src.res);
        for (uint32_t i = 0; i < (depth ? 1u : dst.color_count); ++i) {
            BglRes *res = depth ? dst.depth_res : dst.color_res[i];
            if (!res) continue;
            bgl_image_init(ctx, res);
        }
        if (!bgl_cmd(ctx)) return;
        bgl_end_rendering(ctx);
        /* Check what the blit reads and writes, barrier if any of it was written in this interval, mark writes. */
        bgl_check(ctx, src.res);
        for (uint32_t i = 0; i < (depth ? 1u : dst.color_count); ++i) bgl_check(ctx, depth ? dst.depth_res : dst.color_res[i]);
        bgl_sync(ctx);
        for (uint32_t i = 0; i < (depth ? 1u : dst.color_count); ++i) bgl_wrote(ctx, depth ? dst.depth_res : dst.color_res[i]);
        g_bgl_stats.transfers++;
        for (uint32_t i = 0; i < (depth ? 1u : dst.color_count); ++i) {
            BglRes *res = depth ? dst.depth_res : dst.color_res[i];
            if (!res) continue;
            VkImageAspectFlags aspect = depth ? (src.aspect & dst.depth_aspect) : VK_IMAGE_ASPECT_COLOR_BIT;
            if (depth && !(mask & GL_STENCIL_BUFFER_BIT)) aspect &= ~VK_IMAGE_ASPECT_STENCIL_BIT;
            if (depth && !(mask & GL_DEPTH_BUFFER_BIT)) aspect &= ~VK_IMAGE_ASPECT_DEPTH_BIT;
            if (!aspect) continue;
            uint32_t dst_level = 0, dst_layer = 0;
            if (ctx->draw_fbo) {
                const BglAttachment *a = depth ? (ctx->draw_fbo->depth.texture ? &ctx->draw_fbo->depth
                                                                                : &ctx->draw_fbo->stencil)
                                               : &ctx->draw_fbo->color[ctx->draw_fbo->draw_buffers[i] - GL_COLOR_ATTACHMENT0];
                dst_level = (uint32_t)a->level;
                dst_layer = a->layer < 0 ? 0 : (uint32_t)a->layer;
            }
            const int same_size = sx1 - sx0 == dx1 - dx0 && sy1 - sy0 == dy1 - dy0 && sx1 > sx0 && sy1 > sy0;
            const VkFormat dst_format = depth ? dst.depth_format : dst.color_format[i];
            if (same_size && (depth || src.format == dst_format)) {
                /* Clip the copy to both images (GL clips blits at the framebuffer bounds). */
                int32_t ax = sx0, ay = sy0, bx = dx0, by = dy0, w = sx1 - sx0, h = sy1 - sy0;
                if (ax < 0) { bx -= ax; w += ax; ax = 0; }
                if (ay < 0) { by -= ay; h += ay; ay = 0; }
                if (bx < 0) { ax -= bx; w += bx; bx = 0; }
                if (by < 0) { ay -= by; h += by; by = 0; }
                if (ax + w > (int32_t)src.width) w = (int32_t)src.width - ax;
                if (ay + h > (int32_t)src.height) h = (int32_t)src.height - ay;
                if (bx + w > (int32_t)dst.width) w = (int32_t)dst.width - bx;
                if (by + h > (int32_t)dst.height) h = (int32_t)dst.height - by;
                if (w <= 0 || h <= 0) continue;
                const VkImageCopy region = {
                    .srcSubresource = { aspect, src.level, src.layer, 1 },
                    .srcOffset = { ax, ay, 0 },
                    .dstSubresource = { aspect, dst_level, dst_layer, 1 },
                    .dstOffset = { bx, by, 0 },
                    .extent = { (uint32_t)w, (uint32_t)h, 1 },
                };
                g_bgl.device->vk.CmdCopyImage(ctx->cmd->command_buffer, src.res->image->image, VK_IMAGE_LAYOUT_GENERAL,
                                              res->image->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
            } else {
#define CLAMP(v, hi) ((v) < 0 ? 0 : (v) > (int32_t)(hi) ? (int32_t)(hi) : (v))
                const VkImageBlit blit = {
                    .srcSubresource = { aspect, src.level, src.layer, 1 },
                    .srcOffsets = { { CLAMP(sx0, src.width), CLAMP(sy0, src.height), 0 },
                                    { CLAMP(sx1, src.width), CLAMP(sy1, src.height), 1 } },
                    .dstSubresource = { aspect, dst_level, dst_layer, 1 },
                    .dstOffsets = { { CLAMP(dx0, dst.width), CLAMP(dy0, dst.height), 0 },
                                    { CLAMP(dx1, dst.width), CLAMP(dy1, dst.height), 1 } },
                };
#undef CLAMP
                g_bgl.device->vk.CmdBlitImage(ctx->cmd->command_buffer, src.res->image->image, VK_IMAGE_LAYOUT_GENERAL,
                                              res->image->image, VK_IMAGE_LAYOUT_GENERAL, 1, &blit,
                                              depth || filter == GL_NEAREST ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
            }
            bgl_ref(ctx, res);
        }
        bgl_ref(ctx, src.res);
    }
}

void BGL_MS bgl_glCopyTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y,
                                    GLsizei width, GLsizei height)
{
    BGL_CTX(ctx);
    const int slot = bgl_unit_slot(target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z
                                       ? GL_TEXTURE_CUBE_MAP : target);
    BglTexture *texture = slot >= 0 ? ctx->units[ctx->active_unit][slot] : NULL;
    if (!texture || !texture->image || width <= 0 || height <= 0) return;
    BglImageRef src;
    if (!read_ref(ctx, texture->format->depth, &src)) return;
    bgl_image_init(ctx, src.res);
    bgl_image_init(ctx, texture->image);
    bgl_transfer(ctx, src.res, texture->image, 0, 0);
    const uint32_t layer = texture->target == GL_TEXTURE_CUBE_MAP ? target - GL_TEXTURE_CUBE_MAP_POSITIVE_X : 0;
    const VkImageAspectFlags aspect = texture->format->depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageBlit blit = {
        .srcSubresource = { aspect, src.level, src.layer, 1 },
        .srcOffsets = { { x, y, 0 }, { x + width, y + height, 1 } },
        .dstSubresource = { aspect, (uint32_t)level, layer, 1 },
        .dstOffsets = { { xoffset, yoffset, 0 }, { xoffset + width, yoffset + height, 1 } },
    };
    g_bgl.device->vk.CmdBlitImage(ctx->cmd->command_buffer, src.res->image->image, VK_IMAGE_LAYOUT_GENERAL,
                                  texture->image->image->image, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_NEAREST);
    bgl_ref(ctx, src.res);
    bgl_ref(ctx, texture->image);
}

void BGL_MS bgl_glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels)
{
    BGL_CTX(ctx);
    if (width <= 0 || height <= 0) return;
    const int depth = format == GL_DEPTH_COMPONENT || format == GL_DEPTH_STENCIL;
    BglImageRef src;
    if (!read_ref(ctx, depth, &src)) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    uint32_t block_w, block_h, texel;
    const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    bd12_format_block(src.format, aspect, &block_w, &block_h, &texel);
    const VkDeviceSize size = (VkDeviceSize)width * height * texel;
    BglRes *readback = bgl_res_buffer(size);
    if (!readback) { bgl_set_error(ctx, GL_OUT_OF_MEMORY); return; }
    bgl_image_init(ctx, src.res);
    bgl_transfer_begin(ctx);
    const VkBufferImageCopy region = {
        .imageSubresource = { aspect, src.level, src.layer, 1 },
        .imageOffset = { x, y, 0 },
        .imageExtent = { (uint32_t)width, (uint32_t)height, 1 },
    };
    g_bgl.device->vk.CmdCopyImageToBuffer(ctx->cmd->command_buffer, src.res->image->image, VK_IMAGE_LAYOUT_GENERAL,
                                          readback->buffer->buffer, 1, &region);
    bgl_ref(ctx, src.res);
    bgl_ref(ctx, readback);
    bgl_barrier(ctx);
    bgl_flush(ctx, 1);
    uint8_t *out = pixels;
    if (ctx->pixel_pack) {
        if (!bgl_buffer_ensure(ctx, ctx->pixel_pack)) { bgl_res_release(ctx, readback); return; }
        bgl_wait_serial(ctx->pixel_pack->storage->use_serial);
        out = bgl_buffer_cpu(ctx, ctx->pixel_pack);
        if (!out) { bgl_res_release(ctx, readback); return; }
        out += (uintptr_t)pixels;
    }
    const uint8_t *in = readback->buffer->cpu;
    const uint32_t align = ctx->pack.alignment > 0 ? (uint32_t)ctx->pack.alignment : 4;
    const uint32_t out_components = format == GL_RGBA || format == GL_BGRA ? 4 : format == GL_RGB ? 3
                                  : format == GL_RG ? 2 : 1;
    const uint32_t out_bytes = (type == GL_FLOAT || type == GL_UNSIGNED_INT) ? 4 * out_components
                             : depth && type == GL_UNSIGNED_SHORT ? 2 : out_components;
    const uint32_t row_pixels = ctx->pack.row_length > 0 ? (uint32_t)ctx->pack.row_length : (uint32_t)width;
    const size_t out_row = ((size_t)row_pixels * out_bytes + align - 1) / align * align;
    for (GLsizei row = 0; out && row < height; ++row) {
        uint8_t *o = out + (size_t)(row + ctx->pack.skip_rows) * out_row + (size_t)ctx->pack.skip_pixels * out_bytes;
        const uint8_t *s = in + (size_t)row * width * texel;
        for (GLsizei px = 0; px < width; ++px, s += texel, o += out_bytes) {
            if (depth) {
                float d = src.format == VK_FORMAT_D32_SFLOAT || src.format == VK_FORMAT_D32_SFLOAT_S8_UINT
                              ? *(const float *)s
                              : src.format == VK_FORMAT_D16_UNORM ? *(const uint16_t *)s / 65535.0f
                                                                  : (*(const uint32_t *)s & 0xffffff) / 16777215.0f;
                if (type == GL_FLOAT) memcpy(o, &d, 4);
                else if (type == GL_UNSIGNED_INT) { const uint32_t u = (uint32_t)(d * 4294967295.0); memcpy(o, &u, 4); }
                else if (type == GL_UNSIGNED_SHORT) { const uint16_t u = (uint16_t)(d * 65535.0f + 0.5f); memcpy(o, &u, 2); }
                else *o = (uint8_t)(d * 255.0f + 0.5f);   /* one byte per pixel: four were written, past the buffer's end */
                continue;
            }
            uint8_t rgba[4] = { s[0], texel > 1 ? s[1] : 0, texel > 2 ? s[2] : 0, texel > 3 ? s[3] : 255 };
            if (format == GL_BGRA) { const uint8_t t = rgba[0]; rgba[0] = rgba[2]; rgba[2] = t; }
            if (type == GL_FLOAT) {
                float f[4];
                for (uint32_t c = 0; c < out_components; ++c) f[c] = rgba[c] / 255.0f;
                memcpy(o, f, out_bytes);
            } else {
                memcpy(o, rgba, out_components);
            }
        }
    }
    bgl_res_release(ctx, readback);
}
