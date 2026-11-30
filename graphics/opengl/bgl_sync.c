/* Beer OpenGL (BGL): sync objects. A fence submits the context's recorded work; it is signalled when that
 * submission's serial retires on BGL's timeline. */
#include "bgl_internal.h"

#include <stdlib.h>

typedef struct { uint32_t magic; uint64_t serial; } BglSync;
#define BGL_SYNC_MAGIC 0x53594e43u

static BglSync *sync_of(GLsync sync)
{
    BglSync *s = (BglSync *)sync;
    return s && s->magic == BGL_SYNC_MAGIC ? s : NULL;
}

GLsync BGL_MS bgl_glFenceSync(GLenum condition, GLbitfield flags)
{
    BGL_CTXV(ctx, NULL);
    if (condition != GL_SYNC_GPU_COMMANDS_COMPLETE || flags) { bgl_set_error(ctx, GL_INVALID_ENUM); return NULL; }
    BglSync *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->magic = BGL_SYNC_MAGIC;
    if (ctx->cmd) g_bgl_stats.fence_submits++;
    s->serial = bgl_flush(ctx, 0);
    return (GLsync)s;
}

void BGL_MS bgl_glDeleteSync(GLsync sync)
{
    BglSync *s = sync_of(sync);
    if (s) { s->magic = 0; free(s); }
}

GLboolean BGL_MS bgl_glIsSync(GLsync sync) { return sync_of(sync) != NULL; }

GLenum BGL_MS bgl_glClientWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout)
{
    BGL_CTXV(ctx, GL_WAIT_FAILED);
    BglSync *s = sync_of(sync);
    if (!s) { bgl_set_error(ctx, GL_INVALID_VALUE); return GL_WAIT_FAILED; }
    if (s->serial <= bgl_completed()) return GL_ALREADY_SIGNALED;
    if (flags & GL_SYNC_FLUSH_COMMANDS_BIT) bgl_flush(ctx, 0);
    if (!timeout) return GL_TIMEOUT_EXPIRED;
    return bd12_fence_wait(g_bgl.retire, s->serial, timeout) ? GL_CONDITION_SATISFIED : GL_TIMEOUT_EXPIRED;
}

void BGL_MS bgl_glWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout)
{
    (void)sync; (void)flags; (void)timeout;   /* one queue: GPU work is already ordered */
}

void BGL_MS bgl_glGetSynciv(GLsync sync, GLenum pname, GLsizei count, GLsizei *length, GLint *values)
{
    BGL_CTX(ctx);
    BglSync *s = sync_of(sync);
    if (!s) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    if (count < 1 || !values) return;
    switch (pname) {
    case GL_OBJECT_TYPE: values[0] = GL_SYNC_FENCE; break;
    case GL_SYNC_STATUS: values[0] = s->serial <= bgl_completed() ? GL_SIGNALED : GL_UNSIGNALED; break;
    case GL_SYNC_CONDITION: values[0] = GL_SYNC_GPU_COMMANDS_COMPLETE; break;
    case GL_SYNC_FLAGS: values[0] = 0; break;
    default: bgl_set_error(ctx, GL_INVALID_ENUM); return;
    }
    if (length) *length = 1;
}
