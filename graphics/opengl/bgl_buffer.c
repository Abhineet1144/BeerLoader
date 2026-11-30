/* Beer OpenGL (BGL): buffer objects.
 *
 * Storage is host-visible (bgl_res_buffer). CPU writes go straight into storage the GPU is not using; otherwise
 * glBufferSubData queues a GPU copy at its place in the command stream, glBufferData and invalidating maps take
 * fresh storage (orphaning), and other maps of busy storage write through a temporary staging buffer copied in on
 * unmap / glFlushMappedBufferRange. A read map of busy storage waits for the GPU. */
#include "bgl_internal.h"

#include <stdlib.h>
#include <string.h>

/* Buffers are reference counted: the name holds one reference, every VAO attachment another, so a deleted buffer
 * still attached to a vertex array stays alive (GL object lifetime rules). */
typedef struct { BglBuffer buffer; uint32_t refs; } BglBufferObject;

static void buffer_unref(BglContext *ctx, BglBuffer *buffer)
{
    if (!buffer) return;
    BglBufferObject *object = (BglBufferObject *)buffer;
    if (--object->refs) return;
    bgl_res_release(ctx, buffer->map_staging);
    bgl_res_release(ctx, buffer->storage);
    free(object);
}

void bgl_buffer_ref(BglBuffer *buffer)
{
    if (buffer) ((BglBufferObject *)buffer)->refs++;
}

void bgl_buffer_unref(BglContext *ctx, BglBuffer *buffer) { buffer_unref(ctx, buffer); }

BglBuffer *bgl_buffer_get(BglContext *ctx, GLuint name)
{
    return bgl_name_get(&ctx->objects->buffers, name);
}

BglBuffer **bgl_buffer_target(BglContext *ctx, GLenum target)
{
    switch (target) {
    case GL_ARRAY_BUFFER: return &ctx->array_buffer;
    case GL_ELEMENT_ARRAY_BUFFER: return &ctx->vao->elements;
    case GL_COPY_READ_BUFFER: return &ctx->copy_read;
    case GL_COPY_WRITE_BUFFER: return &ctx->copy_write;
    case GL_PIXEL_PACK_BUFFER: return &ctx->pixel_pack;
    case GL_PIXEL_UNPACK_BUFFER: return &ctx->pixel_unpack;
    case GL_UNIFORM_BUFFER: return &ctx->uniform_buffer;
    case GL_TEXTURE_BUFFER: return &ctx->texture_buffer;
    case GL_SHADER_STORAGE_BUFFER: return &ctx->shader_storage;
    case GL_DISPATCH_INDIRECT_BUFFER: return &ctx->dispatch_indirect;
    default: return NULL;
    }
}

int bgl_buffer_ensure(BglContext *ctx, BglBuffer *buffer)
{
    (void)ctx;
    if (buffer->storage) return 1;
    const VkDeviceSize size = buffer->size > 0 ? (VkDeviceSize)buffer->size : 1;
    buffer->storage = buffer->vram ? bgl_res_buffer_vram(size) : bgl_res_buffer(size);
    return buffer->storage != NULL;
}

/* ---- VRAM placement ----
 * Storage starts host-visible. A large buffer that only GPU copies fill (Sodium's geometry arenas, filled with
 * glCopyBufferSubData from its staging buffer) moves to device-local memory: the GPU then reads vertices and indices
 * from VRAM instead of over PCIe every frame. CPU writes to it take the staged-copy path; anything that needs a CPU
 * view (maps, reads, client-side index or pixel paths) moves it back to the host for good. */
#define BGL_VRAM_MIN_SIZE (256 * 1024)

static void storage_copy(BglContext *ctx, BglRes *from, BglRes *to, VkDeviceSize size)
{
    bgl_transfer(ctx, from, to, 0, 0);
    const VkBufferCopy region = { 0, 0, size };
    g_bgl.device->vk.CmdCopyBuffer(ctx->cmd->command_buffer, from->buffer->buffer, to->buffer->buffer, 1, &region);
    bgl_ref(ctx, from);
    bgl_ref(ctx, to);
}

static void promote_to_vram(BglContext *ctx, BglBuffer *buffer)
{
    if (buffer->vram || buffer->cpu_access || buffer->mapped || buffer->size < BGL_VRAM_MIN_SIZE || !buffer->storage) return;
    BglRes *vram = bgl_res_buffer_vram(buffer->storage->buffer->size);
    if (!vram) return;
    storage_copy(ctx, buffer->storage, vram, buffer->storage->buffer->size);
    bgl_res_release(ctx, buffer->storage);
    buffer->storage = vram;
    buffer->vram = 1;
    g_bgl_stats.vram_promotions++;
    g_bgl_stats.vram_bytes += vram->buffer->size;
}

/* Back to host-visible storage, contents preserved (waits for the GPU). */
static int demote_to_host(BglContext *ctx, BglBuffer *buffer)
{
    buffer->cpu_access = 1;
    if (!buffer->vram) return 1;
    buffer->vram = 0;
    if (!buffer->storage) return 1;
    g_bgl_stats.vram_demotions++;
    BglRes *host = bgl_res_buffer(buffer->storage->buffer->size);
    if (!host) return 0;
    storage_copy(ctx, buffer->storage, host, buffer->storage->buffer->size);
    bgl_barrier(ctx);
    bgl_flush(ctx, 1);
    bgl_wait_serial(host->use_serial);
    bgl_res_release(ctx, buffer->storage);
    buffer->storage = host;
    return 1;
}

void *bgl_buffer_cpu(BglContext *ctx, BglBuffer *buffer)
{
    if (!buffer || !bgl_buffer_ensure(ctx, buffer) || !demote_to_host(ctx, buffer)) return NULL;
    return buffer->storage->buffer->cpu;
}

static BglBuffer *bound(BglContext *ctx, GLenum target)
{
    BglBuffer **slot = bgl_buffer_target(ctx, target);
    if (!slot) { bgl_set_error(ctx, GL_INVALID_ENUM); return NULL; }
    if (!*slot) bgl_set_error(ctx, GL_INVALID_OPERATION);
    return *slot;
}

void BGL_MS bgl_glGenBuffers(GLsizei n, GLuint *buffers)
{
    BGL_CTX(ctx);
    if (n < 0) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    pthread_mutex_lock(&ctx->objects->lock);
    for (GLsizei i = 0; i < n; ++i) {
        BglBufferObject *object = calloc(1, sizeof(*object));
        if (!object) { buffers[i] = 0; continue; }
        object->refs = 1;
        object->buffer.usage = GL_STATIC_DRAW;
        buffers[i] = object->buffer.name = bgl_name_alloc(&ctx->objects->buffers, object);
    }
    pthread_mutex_unlock(&ctx->objects->lock);
}

void BGL_MS bgl_glCreateBuffers(GLsizei n, GLuint *buffers) { bgl_glGenBuffers(n, buffers); }

void BGL_MS bgl_glDeleteBuffers(GLsizei n, const GLuint *buffers)
{
    BGL_CTX(ctx);
    for (GLsizei i = 0; i < n; ++i) {
        BglBuffer *buffer = bgl_buffer_get(ctx, buffers[i]);
        if (!buffer) continue;
        /* Deleting unbinds it from the current context's binding points and vertex array. */
        BglBuffer **slots[] = { &ctx->array_buffer, &ctx->copy_read, &ctx->copy_write, &ctx->pixel_pack,
                                &ctx->pixel_unpack, &ctx->uniform_buffer, &ctx->texture_buffer, &ctx->shader_storage,
                                &ctx->dispatch_indirect };
        for (size_t s = 0; s < sizeof(slots) / sizeof(*slots); ++s) if (*slots[s] == buffer) *slots[s] = NULL;
        for (int u = 0; u < BGL_MAX_UBO; ++u) if (ctx->ubo[u].buffer == buffer) ctx->ubo[u].buffer = NULL;
        for (int u = 0; u < BGL_MAX_SSBO; ++u) if (ctx->ssbo[u].buffer == buffer) ctx->ssbo[u].buffer = NULL;
        if (ctx->vao->elements == buffer) { ctx->vao->elements = NULL; buffer_unref(ctx, buffer); }
        for (int a = 0; a < BGL_MAX_ATTRIBS; ++a)
            if (ctx->vao->attribs[a].buffer == buffer) { ctx->vao->attribs[a].buffer = NULL; buffer_unref(ctx, buffer); }
        pthread_mutex_lock(&ctx->objects->lock);
        bgl_name_free(&ctx->objects->buffers, buffers[i]);
        pthread_mutex_unlock(&ctx->objects->lock);
        buffer_unref(ctx, buffer);
    }
}

GLboolean BGL_MS bgl_glIsBuffer(GLuint name)
{
    BGL_CTXV(ctx, GL_FALSE);
    return bgl_buffer_get(ctx, name) != NULL;
}

void BGL_MS bgl_glBindBuffer(GLenum target, GLuint name)
{
    BGL_CTX(ctx);
    BglBuffer **slot = bgl_buffer_target(ctx, target);
    if (!slot) { bgl_set_error(ctx, GL_INVALID_ENUM); return; }
    BglBuffer *buffer = name ? bgl_buffer_get(ctx, name) : NULL;
    if (name && !buffer) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    if (target == GL_ELEMENT_ARRAY_BUFFER) {   /* vertex array state: holds a reference */
        if (*slot == buffer) return;
        bgl_buffer_ref(buffer);
        BglBuffer *old = *slot;
        *slot = buffer;
        buffer_unref(ctx, old);
        return;
    }
    *slot = buffer;
}

void BGL_MS bgl_glBindBufferRange(GLenum target, GLuint index, GLuint name, GLintptr offset, GLsizeiptr size)
{
    BGL_CTX(ctx);
    if (target == GL_SHADER_STORAGE_BUFFER) {
        if (index >= BGL_MAX_SSBO) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
        BglBuffer *buffer = name ? bgl_buffer_get(ctx, name) : NULL;
        if (name && !buffer) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
        ctx->ssbo[index].buffer = buffer;
        ctx->ssbo[index].offset = offset;
        ctx->ssbo[index].size = size;
        ctx->shader_storage = buffer;
        return;
    }
    if (target != GL_UNIFORM_BUFFER) { bgl_unimplemented("glBindBufferRange(non-uniform target)"); return; }
    if (index >= BGL_MAX_UBO) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    BglBuffer *buffer = name ? bgl_buffer_get(ctx, name) : NULL;
    if (name && !buffer) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    ctx->ubo[index].buffer = buffer;
    ctx->ubo[index].offset = offset;
    ctx->ubo[index].size = size;
    ctx->uniform_buffer = buffer;
}

void BGL_MS bgl_glBindBufferBase(GLenum target, GLuint index, GLuint name)
{
    bgl_glBindBufferRange(target, index, name, 0, 0);
}

static void storage_write(BglContext *ctx, BglBuffer *buffer, GLintptr offset, GLsizeiptr size, const void *data);
static void buffer_data(BglContext *ctx, BglBuffer *buffer, GLsizeiptr size, const void *data, GLenum usage)
{
    if (size < 0) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    if (buffer->mapped) { buffer->mapped = NULL; bgl_res_release(ctx, buffer->map_staging); buffer->map_staging = NULL; }
    const VkDeviceSize need = size > 0 ? (VkDeviceSize)size : 1;
    if (!buffer->storage || bgl_res_busy(ctx, buffer->storage) || buffer->storage->buffer->size < need ||
        buffer->storage->buffer->size > need * 4 + 65536) {
        bgl_res_release(ctx, buffer->storage);
        buffer->storage = buffer->vram ? bgl_res_buffer_vram(need) : bgl_res_buffer(need);
        if (!buffer->storage) { buffer->size = 0; bgl_set_error(ctx, GL_OUT_OF_MEMORY); return; }
    }
    buffer->size = size;
    buffer->usage = usage;
    if (data) {
        if (buffer->storage->buffer->cpu) memcpy(buffer->storage->buffer->cpu, data, (size_t)size);
        else storage_write(ctx, buffer, 0, size, data);
    }
}

void BGL_MS bgl_glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
{
    BGL_CTX(ctx);
    BglBuffer *buffer = bound(ctx, target);
    if (buffer) buffer_data(ctx, buffer, size, data, usage);
}

void BGL_MS bgl_glNamedBufferData(GLuint name, GLsizeiptr size, const void *data, GLenum usage)
{
    BGL_CTX(ctx);
    BglBuffer *buffer = bgl_buffer_get(ctx, name);
    if (!buffer) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    buffer_data(ctx, buffer, size, data, usage);
}

/* Writes `size` bytes at `offset` in the GPU stream order: directly when the storage is idle, else by a GPU copy. */
static void storage_write(BglContext *ctx, BglBuffer *buffer, GLintptr offset, GLsizeiptr size, const void *data)
{
    if (buffer->storage->buffer->cpu && !bgl_res_busy(ctx, buffer->storage)) {
        memcpy((uint8_t *)buffer->storage->buffer->cpu + offset, data, (size_t)size);
        return;
    }
    BglRes *staging;
    VkDeviceSize at;
    void *p = bgl_upload(ctx, (VkDeviceSize)size, 16, &staging, &at);
    if (!p) {
        uint8_t *cpu = bgl_buffer_cpu(ctx, buffer);
        if (!cpu) return;
        bgl_flush(ctx, 1);
        bgl_wait_serial(buffer->storage->use_serial);
        memcpy(cpu + offset, data, (size_t)size);
        return;
    }
    memcpy(p, data, (size_t)size);
    bgl_transfer(ctx, NULL, buffer->storage, (VkDeviceSize)offset, (VkDeviceSize)size);   /* staging: host-written */
    const VkBufferCopy region = { at, (VkDeviceSize)offset, (VkDeviceSize)size };
    g_bgl.device->vk.CmdCopyBuffer(ctx->cmd->command_buffer, staging->buffer->buffer, buffer->storage->buffer->buffer,
                                   1, &region);
    bgl_ref(ctx, buffer->storage);
}

static void buffer_sub_data(BglContext *ctx, BglBuffer *buffer, GLintptr offset, GLsizeiptr size, const void *data)
{
    if (offset < 0 || size < 0 || offset + size > buffer->size) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    if (!size || !data || !bgl_buffer_ensure(ctx, buffer)) return;
    storage_write(ctx, buffer, offset, size, data);
}

void BGL_MS bgl_glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data)
{
    BGL_CTX(ctx);
    BglBuffer *buffer = bound(ctx, target);
    if (buffer) buffer_sub_data(ctx, buffer, offset, size, data);
}

void BGL_MS bgl_glNamedBufferSubData(GLuint name, GLintptr offset, GLsizeiptr size, const void *data)
{
    BGL_CTX(ctx);
    BglBuffer *buffer = bgl_buffer_get(ctx, name);
    if (!buffer) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    buffer_sub_data(ctx, buffer, offset, size, data);
}

void BGL_MS bgl_glGetBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, void *data)
{
    BGL_CTX(ctx);
    BglBuffer *buffer = bound(ctx, target);
    if (!buffer) return;
    if (offset < 0 || size < 0 || offset + size > buffer->size) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    if (!buffer->storage || !data) return;
    if (!bgl_buffer_cpu(ctx, buffer)) return;
    if (bgl_res_busy(ctx, buffer->storage)) bgl_flush(ctx, 1);
    bgl_wait_serial(buffer->storage->use_serial);
    memcpy(data, (uint8_t *)buffer->storage->buffer->cpu + offset, (size_t)size);
}

static void *map_range(BglContext *ctx, BglBuffer *buffer, GLintptr offset, GLsizeiptr length, GLbitfield access)
{
    if (offset < 0 || length < 0 || offset + length > buffer->size ||
        !(access & (GL_MAP_READ_BIT | GL_MAP_WRITE_BIT))) { bgl_set_error(ctx, GL_INVALID_VALUE); return NULL; }
    if (buffer->mapped) { bgl_set_error(ctx, GL_INVALID_OPERATION); return NULL; }
    if (!bgl_buffer_ensure(ctx, buffer) || !bgl_buffer_cpu(ctx, buffer)) { bgl_set_error(ctx, GL_OUT_OF_MEMORY); return NULL; }
    buffer->map_offset = offset;
    buffer->map_length = length;
    buffer->map_access = access;
    buffer->map_staging = NULL;
    uint8_t *pointer = NULL;
    if ((access & GL_MAP_UNSYNCHRONIZED_BIT) || !bgl_res_busy(ctx, buffer->storage)) {
        pointer = (uint8_t *)buffer->storage->buffer->cpu + offset;
    } else if ((access & GL_MAP_INVALIDATE_BUFFER_BIT) && !(access & GL_MAP_READ_BIT)) {
        bgl_res_release(ctx, buffer->storage);          /* orphan: the GPU keeps the old contents */
        buffer->storage = bgl_res_buffer((VkDeviceSize)(buffer->size > 0 ? buffer->size : 1));
        if (!buffer->storage) { bgl_set_error(ctx, GL_OUT_OF_MEMORY); return NULL; }
        pointer = (uint8_t *)buffer->storage->buffer->cpu + offset;
    } else if (!(access & GL_MAP_READ_BIT) && (access & GL_MAP_INVALIDATE_RANGE_BIT)) {
        /* The range's old contents are discarded: write a staging copy, copied in at unmap in stream order. */
        buffer->map_staging = bgl_res_buffer((VkDeviceSize)(length > 0 ? length : 1));
        if (!buffer->map_staging) { bgl_set_error(ctx, GL_OUT_OF_MEMORY); return NULL; }
        pointer = buffer->map_staging->buffer->cpu;
    } else {
        /* Reads, or writes that keep the bytes they do not touch: the contents must be current. The CPU view of
         * busy storage can be stale (sub-data and copies queued as GPU copies land later), so wait for the GPU.
         * Filling a staging copy from that stale view wrote old bytes back over newer ones at unmap (Sodium's
         * translucency index updates: water faces went missing). */
        bgl_flush(ctx, 1);
        bgl_wait_serial(buffer->storage->use_serial);
        pointer = (uint8_t *)buffer->storage->buffer->cpu + offset;
    }
    buffer->mapped = pointer;
    return pointer;
}

/* Copies [offset, offset + length) of the staging mapping into the storage, in stream order. */
static void flush_staging(BglContext *ctx, BglBuffer *buffer, GLintptr offset, GLsizeiptr length)
{
    if (!buffer->map_staging || length <= 0 || !bgl_cmd(ctx)) return;
    bgl_transfer(ctx, NULL, buffer->storage, (VkDeviceSize)(buffer->map_offset + offset), (VkDeviceSize)length);
    const VkBufferCopy region = { (VkDeviceSize)offset, (VkDeviceSize)(buffer->map_offset + offset),
                                  (VkDeviceSize)length };
    g_bgl.device->vk.CmdCopyBuffer(ctx->cmd->command_buffer, buffer->map_staging->buffer->buffer,
                                   buffer->storage->buffer->buffer, 1, &region);
    bgl_ref(ctx, buffer->map_staging);
    bgl_ref(ctx, buffer->storage);
}

void *BGL_MS bgl_glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access)
{
    BGL_CTXV(ctx, NULL);
    BglBuffer *buffer = bound(ctx, target);
    return buffer ? map_range(ctx, buffer, offset, length, access) : NULL;
}

void *BGL_MS bgl_glMapBuffer(GLenum target, GLenum access)
{
    BGL_CTXV(ctx, NULL);
    BglBuffer *buffer = bound(ctx, target);
    if (!buffer) return NULL;
    const GLbitfield bits = access == GL_READ_ONLY ? GL_MAP_READ_BIT : access == GL_WRITE_ONLY ? GL_MAP_WRITE_BIT
                                                                                            : GL_MAP_READ_BIT | GL_MAP_WRITE_BIT;
    return map_range(ctx, buffer, 0, buffer->size, bits);
}

void BGL_MS bgl_glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length)
{
    BGL_CTX(ctx);
    BglBuffer *buffer = bound(ctx, target);
    if (!buffer || !buffer->mapped || !(buffer->map_access & GL_MAP_FLUSH_EXPLICIT_BIT)) {
        if (buffer) bgl_set_error(ctx, GL_INVALID_OPERATION);
        return;
    }
    flush_staging(ctx, buffer, offset, length);
}

static GLboolean unmap(BglContext *ctx, BglBuffer *buffer)
{
    if (!buffer->mapped) { bgl_set_error(ctx, GL_INVALID_OPERATION); return GL_FALSE; }
    if (buffer->map_staging) {
        if (!(buffer->map_access & GL_MAP_FLUSH_EXPLICIT_BIT)) flush_staging(ctx, buffer, 0, buffer->map_length);
        bgl_res_release(ctx, buffer->map_staging);
        buffer->map_staging = NULL;
    }
    buffer->mapped = NULL;
    return GL_TRUE;
}

GLboolean BGL_MS bgl_glUnmapBuffer(GLenum target)
{
    BGL_CTXV(ctx, GL_FALSE);
    BglBuffer *buffer = bound(ctx, target);
    return buffer ? unmap(ctx, buffer) : GL_FALSE;
}

void BGL_MS bgl_glCopyBufferSubData(GLenum read_target, GLenum write_target, GLintptr read_offset,
                                    GLintptr write_offset, GLsizeiptr size)
{
    BGL_CTX(ctx);
    BglBuffer *src = bound(ctx, read_target), *dst = src ? bound(ctx, write_target) : NULL;
    if (!src || !dst) return;
    if (read_offset < 0 || write_offset < 0 || size < 0 || read_offset + size > src->size ||
        write_offset + size > dst->size) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    if (!size || !bgl_buffer_ensure(ctx, src) || !bgl_buffer_ensure(ctx, dst)) return;
    promote_to_vram(ctx, dst);
    if (!bgl_cmd(ctx)) return;
    bgl_end_rendering(ctx);
    bgl_check_range(ctx, src->storage, (VkDeviceSize)read_offset, (VkDeviceSize)size);
    bgl_transfer(ctx, NULL, dst->storage, (VkDeviceSize)write_offset, (VkDeviceSize)size);
    const VkBufferCopy region = { (VkDeviceSize)read_offset, (VkDeviceSize)write_offset, (VkDeviceSize)size };
    g_bgl.device->vk.CmdCopyBuffer(ctx->cmd->command_buffer, src->storage->buffer->buffer, dst->storage->buffer->buffer,
                                   1, &region);
    bgl_ref(ctx, src->storage);
    bgl_ref(ctx, dst->storage);
}

static void buffer_parameter(BglContext *ctx, BglBuffer *buffer, GLenum pname, GLint64 *value)
{
    switch (pname) {
    case GL_BUFFER_SIZE: *value = buffer->size; break;
    case GL_BUFFER_USAGE: *value = buffer->usage; break;
    case GL_BUFFER_MAPPED: *value = buffer->mapped != NULL; break;
    case GL_BUFFER_ACCESS_FLAGS: *value = buffer->map_access; break;
    case GL_BUFFER_MAP_LENGTH: *value = buffer->map_length; break;
    case GL_BUFFER_MAP_OFFSET: *value = buffer->map_offset; break;
    case GL_BUFFER_ACCESS: *value = GL_READ_WRITE; break;
    case GL_BUFFER_IMMUTABLE_STORAGE: case GL_BUFFER_STORAGE_FLAGS: *value = 0; break;
    default: bgl_set_error(ctx, GL_INVALID_ENUM); break;
    }
}

void BGL_MS bgl_glGetBufferParameteriv(GLenum target, GLenum pname, GLint *params)
{
    BGL_CTX(ctx);
    BglBuffer *buffer = bound(ctx, target);
    GLint64 value = 0;
    if (buffer && params) { buffer_parameter(ctx, buffer, pname, &value); *params = (GLint)value; }
}

void BGL_MS bgl_glGetBufferParameteri64v(GLenum target, GLenum pname, GLint64 *params)
{
    BGL_CTX(ctx);
    BglBuffer *buffer = bound(ctx, target);
    if (buffer && params) buffer_parameter(ctx, buffer, pname, params);
}

void BGL_MS bgl_glGetBufferPointerv(GLenum target, GLenum pname, void **params)
{
    BGL_CTX(ctx);
    BglBuffer *buffer = bound(ctx, target);
    if (buffer && params && pname == GL_BUFFER_MAP_POINTER) *params = buffer->mapped;
}

/* glBufferStorage: storage is always host-visible and coherent, so every flag combination (persistent and coherent
 * maps included) is served by the same storage as glBufferData. */
void BGL_MS bgl_glBufferStorage(GLenum target, GLsizeiptr size, const void *data, GLbitfield flags)
{
    BGL_CTX(ctx);
    (void)flags;
    BglBuffer *buffer = bound(ctx, target);
    if (buffer) buffer_data(ctx, buffer, size, data, GL_STATIC_DRAW);
}

void BGL_MS bgl_glNamedBufferStorage(GLuint name, GLsizeiptr size, const void *data, GLbitfield flags)
{
    BGL_CTX(ctx);
    (void)flags;
    BglBuffer *buffer = bgl_buffer_get(ctx, name);
    if (!buffer) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    buffer_data(ctx, buffer, size, data, GL_STATIC_DRAW);
}

/* glClearBuffer(Sub)Data: the element (format/type) repeated over the range; NULL data clears to zero. The pattern
 * goes through storage_write, so it lands in stream order. */
static void clear_buffer(BglContext *ctx, BglBuffer *buffer, GLintptr offset, GLsizeiptr size, GLenum format,
                         GLenum type, const void *data)
{
    if (!buffer) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    if (offset < 0 || size < 0 || offset + size > buffer->size) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    if (!size || !bgl_buffer_ensure(ctx, buffer)) return;
    uint32_t element = 4;
    if (data) {
        uint32_t components = 1;
        switch (format) {
        case GL_RG: case GL_RG_INTEGER: components = 2; break;
        case GL_RGB: case GL_RGB_INTEGER: components = 3; break;
        case GL_RGBA: case GL_RGBA_INTEGER: components = 4; break;
        default: components = 1; break;
        }
        uint32_t bytes = 4;
        if (type == GL_UNSIGNED_BYTE || type == GL_BYTE) bytes = 1;
        else if (type == GL_UNSIGNED_SHORT || type == GL_SHORT || type == GL_HALF_FLOAT) bytes = 2;
        element = components * bytes;
    }
    uint8_t *pattern = malloc((size_t)size);
    if (!pattern) { bgl_set_error(ctx, GL_OUT_OF_MEMORY); return; }
    if (!data) memset(pattern, 0, (size_t)size);
    else for (GLsizeiptr at = 0; at < size; at += element)
        memcpy(pattern + at, data, (size_t)(size - at < element ? size - at : element));
    storage_write(ctx, buffer, offset, size, pattern);
    free(pattern);
}

void BGL_MS bgl_glClearBufferSubData(GLenum target, GLenum internal, GLintptr offset, GLsizeiptr size, GLenum format,
                                     GLenum type, const void *data)
{
    BGL_CTX(ctx);
    (void)internal;
    clear_buffer(ctx, bound(ctx, target), offset, size, format, type, data);
}

void BGL_MS bgl_glClearBufferData(GLenum target, GLenum internal, GLenum format, GLenum type, const void *data)
{
    BGL_CTX(ctx);
    (void)internal;
    BglBuffer *buffer = bound(ctx, target);
    if (buffer) clear_buffer(ctx, buffer, 0, buffer->size, format, type, data);
}

void BGL_MS bgl_glClearNamedBufferSubData(GLuint name, GLenum internal, GLintptr offset, GLsizeiptr size, GLenum format,
                                          GLenum type, const void *data)
{
    BGL_CTX(ctx);
    (void)internal;
    clear_buffer(ctx, bgl_buffer_get(ctx, name), offset, size, format, type, data);
}
