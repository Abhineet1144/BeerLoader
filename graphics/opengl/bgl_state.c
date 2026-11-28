/* Beer OpenGL (BGL): context identification and queries, errors, viewport/scissor, clear values, flush/finish. */
#include "bgl_internal.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The advertised version: 3.3 core by default (Minecraft 1.21's minimum; it keeps Minecraft and Sodium on their
 * simplest paths while the translator grows). BEER_GL_VERSION=4.5 etc. raises it. */
static void advertised_version(int *major, int *minor)
{
    static int cached_major, cached_minor;
    if (!cached_major) {
        int a = 3, b = 3;
        const char *env = getenv("BEER_GL_VERSION");
        if (env && sscanf(env, "%d.%d", &a, &b) == 2 && a >= 3 && a * 10 + b <= 46) { cached_major = a; cached_minor = b; }
        else { cached_major = 3; cached_minor = 3; }
    }
    *major = cached_major;
    *minor = cached_minor;
}

/* Extensions BGL implements (grows with the translator). */
static const char *const g_extensions[] = {
    "GL_ARB_explicit_attrib_location",
    "GL_ARB_texture_rg",
    "GL_ARB_vertex_array_object",
    "GL_ARB_texture_swizzle",
    "GL_ARB_sampler_objects",
    "GL_ARB_sync",
    "GL_ARB_copy_buffer",
    "GL_ARB_map_buffer_range",
    "GL_ARB_uniform_buffer_object",
    "GL_ARB_framebuffer_object",
    "GL_ARB_depth_clamp",
    "GL_ARB_draw_elements_base_vertex",
    "GL_ARB_instanced_arrays",
    "GL_EXT_texture_filter_anisotropic",
    "GL_KHR_debug",
    "GL_ARB_draw_buffers_blend",
    /* Iris shaderpacks: compute (glDispatchCompute), SSBOs (needs buffer storage too), image load/store. */
    "GL_ARB_compute_shader",
    "GL_ARB_shader_storage_buffer_object",
    "GL_ARB_buffer_storage",
    "GL_ARB_shader_image_load_store",
    "GL_ARB_clear_buffer_object",
    "GL_ARB_clear_texture",
    "GL_ARB_copy_image",
    "GL_ARB_tessellation_shader",
};
#define BGL_EXTENSION_COUNT ((GLint)(sizeof(g_extensions) / sizeof(g_extensions[0])))

const GLubyte *BGL_MS bgl_glGetString(GLenum name)
{
    BglContext *ctx = bgl_current();
    static char version[64], glsl[16], all[1024];
    int major, minor;
    advertised_version(&major, &minor);
    switch (name) {
    case GL_VENDOR: return (const GLubyte *)"Beer";
    case GL_RENDERER: return (const GLubyte *)g_bgl.renderer;
    case GL_VERSION:
        snprintf(version, sizeof(version), "%d.%d.0 Beer", major, minor);
        return (const GLubyte *)version;
    case GL_SHADING_LANGUAGE_VERSION:
        snprintf(glsl, sizeof(glsl), "%d.%d0", major, minor);
        return (const GLubyte *)glsl;
    case GL_EXTENSIONS:
        if (!all[0])
            for (GLint i = 0; i < BGL_EXTENSION_COUNT; ++i) {
                strncat(all, g_extensions[i], sizeof(all) - strlen(all) - 2);
                strcat(all, " ");
            }
        return (const GLubyte *)all;
    default:
        bgl_set_error(ctx, GL_INVALID_ENUM);
        return NULL;
    }
}

const GLubyte *BGL_MS bgl_glGetStringi(GLenum name, GLuint index)
{
    if (name == GL_EXTENSIONS && index < (GLuint)BGL_EXTENSION_COUNT) return (const GLubyte *)g_extensions[index];
    if (name == GL_SHADING_LANGUAGE_VERSION && index == 0) return bgl_glGetString(GL_SHADING_LANGUAGE_VERSION);
    bgl_set_error(bgl_current(), name == GL_EXTENSIONS ? GL_INVALID_VALUE : GL_INVALID_ENUM);
    return NULL;
}

GLenum BGL_MS bgl_glGetError(void)
{
    BglContext *ctx = bgl_current();
    if (!ctx) return GL_NO_ERROR;
    const GLenum error = ctx->error;
    ctx->error = GL_NO_ERROR;
    return error;
}

static GLint64 name_of(const void *object, size_t name_offset)
{
    return object ? *(const GLuint *)((const uint8_t *)object + name_offset) : 0;
}
#define NAME(object, type) name_of(object, offsetof(type, name))

/* Integer state: writes up to 4 values, returns the count (0 = unknown pname). */
static int integer_state(BglContext *ctx, GLenum pname, GLint64 *v)
{
    int major, minor;
    advertised_version(&major, &minor);
    switch (pname) {
    case GL_MAJOR_VERSION: v[0] = major; return 1;
    case GL_MINOR_VERSION: v[0] = minor; return 1;
    case GL_NUM_EXTENSIONS: v[0] = BGL_EXTENSION_COUNT; return 1;
    case GL_CONTEXT_PROFILE_MASK: v[0] = ctx->profile == 1 ? GL_CONTEXT_CORE_PROFILE_BIT : GL_CONTEXT_COMPATIBILITY_PROFILE_BIT; return 1;
    case GL_CONTEXT_FLAGS:
        v[0] = (ctx->flags & 2 ? GL_CONTEXT_FLAG_FORWARD_COMPATIBLE_BIT : 0) | (ctx->flags & 1 ? GL_CONTEXT_FLAG_DEBUG_BIT : 0);
        return 1;
    case GL_VIEWPORT: for (int i = 0; i < 4; ++i) v[i] = ctx->viewport[i]; return 4;
    case GL_SCISSOR_BOX: for (int i = 0; i < 4; ++i) v[i] = ctx->scissor[i]; return 4;
    case GL_MAX_VIEWPORT_DIMS: v[0] = v[1] = 16384; return 2;
    case GL_MAX_TEXTURE_SIZE: case GL_MAX_RENDERBUFFER_SIZE: case GL_MAX_CUBE_MAP_TEXTURE_SIZE:
    case GL_MAX_FRAMEBUFFER_WIDTH: case GL_MAX_FRAMEBUFFER_HEIGHT: v[0] = 16384; return 1;
    case GL_MAX_3D_TEXTURE_SIZE: case GL_MAX_ARRAY_TEXTURE_LAYERS: v[0] = 2048; return 1;
    case GL_MAX_TEXTURE_BUFFER_SIZE: v[0] = 134217728; return 1;
    case GL_MAX_VERTEX_ATTRIBS: v[0] = BGL_MAX_ATTRIBS; return 1;
    case GL_MAX_TEXTURE_IMAGE_UNITS: case GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS: case GL_MAX_GEOMETRY_TEXTURE_IMAGE_UNITS:
    case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS: v[0] = BGL_MAX_UNITS; return 1;
    case GL_MAX_DRAW_BUFFERS: case GL_MAX_COLOR_ATTACHMENTS: v[0] = BGL_MAX_DRAW_BUFFERS; return 1;
    case GL_MAX_SAMPLES: case GL_MAX_COLOR_TEXTURE_SAMPLES: case GL_MAX_DEPTH_TEXTURE_SAMPLES:
    case GL_MAX_INTEGER_SAMPLES: v[0] = 8; return 1;
    case GL_MAX_UNIFORM_BUFFER_BINDINGS: case GL_MAX_COMBINED_UNIFORM_BLOCKS: v[0] = BGL_MAX_UBO; return 1;
    case GL_MAX_VERTEX_UNIFORM_BLOCKS: case GL_MAX_FRAGMENT_UNIFORM_BLOCKS: case GL_MAX_GEOMETRY_UNIFORM_BLOCKS:
        v[0] = 12; return 1;
    case GL_MAX_UNIFORM_BLOCK_SIZE: v[0] = 65536; return 1;
    case GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT: v[0] = 256; return 1;
    case GL_MAX_VERTEX_UNIFORM_COMPONENTS: case GL_MAX_FRAGMENT_UNIFORM_COMPONENTS:
    case GL_MAX_GEOMETRY_UNIFORM_COMPONENTS: v[0] = 4096; return 1;
    case GL_MAX_VERTEX_UNIFORM_VECTORS: case GL_MAX_FRAGMENT_UNIFORM_VECTORS: v[0] = 1024; return 1;
    case GL_MAX_VARYING_COMPONENTS: case GL_MAX_VERTEX_OUTPUT_COMPONENTS: case GL_MAX_FRAGMENT_INPUT_COMPONENTS:
        v[0] = 128; return 1;
    case GL_MAX_VARYING_VECTORS: v[0] = 32; return 1;
    case GL_MAX_ELEMENTS_VERTICES: case GL_MAX_ELEMENTS_INDICES: v[0] = 0x7fffffff; return 1;
    case GL_MAX_ELEMENT_INDEX: v[0] = 0xffffffffll; return 1;
    case GL_MAX_SERVER_WAIT_TIMEOUT: v[0] = 0x7fffffffffffffffll; return 1;
    case GL_MAX_TEXTURE_LOD_BIAS: v[0] = 15; return 1;
    case GL_MAX_CLIP_DISTANCES: v[0] = 8; return 1;
    case GL_MAX_DUAL_SOURCE_DRAW_BUFFERS: v[0] = 1; return 1;
    case GL_MAX_TEXTURE_MAX_ANISOTROPY: v[0] = 16; return 1;
    /* Tessellation. */
    case GL_MAX_PATCH_VERTICES: v[0] = 32; return 1;
    case GL_MAX_TESS_GEN_LEVEL: v[0] = 64; return 1;
    case GL_PATCH_VERTICES: v[0] = ctx->patch_vertices > 0 ? ctx->patch_vertices : 3; return 1;
    case GL_MAX_TESS_CONTROL_TEXTURE_IMAGE_UNITS: case GL_MAX_TESS_EVALUATION_TEXTURE_IMAGE_UNITS: v[0] = BGL_MAX_UNITS; return 1;
    case GL_MAX_TESS_CONTROL_UNIFORM_BLOCKS: case GL_MAX_TESS_EVALUATION_UNIFORM_BLOCKS: v[0] = 14; return 1;
    case GL_MAX_TESS_CONTROL_UNIFORM_COMPONENTS: case GL_MAX_TESS_EVALUATION_UNIFORM_COMPONENTS: v[0] = 4096; return 1;
    case GL_MAX_TESS_CONTROL_OUTPUT_COMPONENTS: case GL_MAX_TESS_EVALUATION_OUTPUT_COMPONENTS:
    case GL_MAX_TESS_CONTROL_INPUT_COMPONENTS: case GL_MAX_TESS_EVALUATION_INPUT_COMPONENTS: v[0] = 128; return 1;
    case GL_MAX_TESS_PATCH_COMPONENTS: v[0] = 120; return 1;
    case GL_MAX_TESS_CONTROL_TOTAL_OUTPUT_COMPONENTS: v[0] = 4096; return 1;
    /* Compute, storage blocks, images. */
    case GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS: v[0] = 1024; return 1;
    case GL_MAX_COMPUTE_SHARED_MEMORY_SIZE: v[0] = 32768; return 1;
    case GL_MAX_COMPUTE_UNIFORM_BLOCKS: v[0] = 14; return 1;
    case GL_MAX_COMPUTE_TEXTURE_IMAGE_UNITS: v[0] = BGL_MAX_UNITS; return 1;
    case GL_MAX_COMPUTE_UNIFORM_COMPONENTS: v[0] = 4096; return 1;
    case GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS: case GL_MAX_COMBINED_SHADER_STORAGE_BLOCKS: v[0] = BGL_MAX_SSBO; return 1;
    case GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS: case GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS:
    case GL_MAX_GEOMETRY_SHADER_STORAGE_BLOCKS: case GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS: v[0] = 8; return 1;
    case GL_MAX_SHADER_STORAGE_BLOCK_SIZE: v[0] = 134217728; return 1;
    case GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT: v[0] = 256; return 1;
    case GL_MAX_IMAGE_UNITS: case GL_MAX_COMBINED_IMAGE_UNIFORMS: v[0] = BGL_MAX_IMAGE_UNITS; return 1;
    case GL_MAX_VERTEX_IMAGE_UNIFORMS: case GL_MAX_FRAGMENT_IMAGE_UNIFORMS: case GL_MAX_GEOMETRY_IMAGE_UNIFORMS:
    case GL_MAX_COMPUTE_IMAGE_UNIFORMS: v[0] = 8; return 1;
    case GL_MAX_COMBINED_SHADER_OUTPUT_RESOURCES: v[0] = BGL_MAX_DRAW_BUFFERS + BGL_MAX_SSBO + BGL_MAX_IMAGE_UNITS; return 1;
    case GL_SHADER_STORAGE_BUFFER_BINDING: v[0] = NAME(ctx->shader_storage, BglBuffer); return 1;
    case GL_DISPATCH_INDIRECT_BUFFER_BINDING: v[0] = NAME(ctx->dispatch_indirect, BglBuffer); return 1;
    case GL_SUBPIXEL_BITS: v[0] = 8; return 1;
    case GL_SAMPLE_BUFFERS: case GL_SAMPLES: v[0] = 0; return 1;
    case GL_DOUBLEBUFFER: v[0] = 1; return 1;
    case GL_NUM_SHADER_BINARY_FORMATS: case GL_NUM_PROGRAM_BINARY_FORMATS: case GL_NUM_COMPRESSED_TEXTURE_FORMATS:
        v[0] = 0; return 1;
    /* Bindings. */
    case GL_DRAW_FRAMEBUFFER_BINDING: v[0] = NAME(ctx->draw_fbo, BglFramebuffer); return 1;
    case GL_READ_FRAMEBUFFER_BINDING: v[0] = NAME(ctx->read_fbo, BglFramebuffer); return 1;
    case GL_RENDERBUFFER_BINDING: v[0] = NAME(ctx->renderbuffer, BglTexture); return 1;
    case GL_ARRAY_BUFFER_BINDING: v[0] = NAME(ctx->array_buffer, BglBuffer); return 1;
    case GL_ELEMENT_ARRAY_BUFFER_BINDING: v[0] = NAME(ctx->vao->elements, BglBuffer); return 1;
    case GL_COPY_READ_BUFFER_BINDING: v[0] = NAME(ctx->copy_read, BglBuffer); return 1;
    case GL_COPY_WRITE_BUFFER_BINDING: v[0] = NAME(ctx->copy_write, BglBuffer); return 1;
    case GL_PIXEL_PACK_BUFFER_BINDING: v[0] = NAME(ctx->pixel_pack, BglBuffer); return 1;
    case GL_PIXEL_UNPACK_BUFFER_BINDING: v[0] = NAME(ctx->pixel_unpack, BglBuffer); return 1;
    case GL_UNIFORM_BUFFER_BINDING: v[0] = NAME(ctx->uniform_buffer, BglBuffer); return 1;
    case GL_VERTEX_ARRAY_BINDING: v[0] = ctx->vao == &ctx->default_vao ? 0 : ctx->vao->name; return 1;
    case GL_CURRENT_PROGRAM: v[0] = NAME(ctx->program, BglProgram); return 1;
    case GL_ACTIVE_TEXTURE: v[0] = GL_TEXTURE0 + ctx->active_unit; return 1;
    case GL_TEXTURE_BINDING_2D: v[0] = NAME(ctx->units[ctx->active_unit][0], BglTexture); return 1;
    case GL_TEXTURE_BINDING_2D_ARRAY: v[0] = NAME(ctx->units[ctx->active_unit][1], BglTexture); return 1;
    case GL_TEXTURE_BINDING_3D: v[0] = NAME(ctx->units[ctx->active_unit][2], BglTexture); return 1;
    case GL_TEXTURE_BINDING_CUBE_MAP: v[0] = NAME(ctx->units[ctx->active_unit][3], BglTexture); return 1;
    case GL_SAMPLER_BINDING: v[0] = NAME(ctx->samplers[ctx->active_unit], BglSampler); return 1;
    /* Pixel store. */
    case GL_PACK_ALIGNMENT: v[0] = ctx->pack.alignment; return 1;
    case GL_UNPACK_ALIGNMENT: v[0] = ctx->unpack.alignment; return 1;
    case GL_UNPACK_ROW_LENGTH: v[0] = ctx->unpack.row_length; return 1;
    case GL_UNPACK_SKIP_ROWS: v[0] = ctx->unpack.skip_rows; return 1;
    case GL_UNPACK_SKIP_PIXELS: v[0] = ctx->unpack.skip_pixels; return 1;
    case GL_PACK_ROW_LENGTH: v[0] = ctx->pack.row_length; return 1;
    /* Fixed function. */
    case GL_SCISSOR_TEST: v[0] = ctx->scissor_test; return 1;
    case GL_DEPTH_TEST: v[0] = ctx->depth_test; return 1;
    case GL_CULL_FACE: v[0] = ctx->cull_face; return 1;
    case GL_BLEND: v[0] = ctx->blend[0].blend; return 1;
    case GL_STENCIL_TEST: v[0] = ctx->stencil_test; return 1;
    case GL_POLYGON_OFFSET_FILL: v[0] = ctx->polygon_offset_fill; return 1;
    case GL_DEPTH_WRITEMASK: v[0] = ctx->depth_mask; return 1;
    case GL_DEPTH_FUNC: v[0] = ctx->depth_func; return 1;
    case GL_CULL_FACE_MODE: v[0] = ctx->cull_mode; return 1;
    case GL_FRONT_FACE: v[0] = ctx->front_face; return 1;
    case GL_BLEND_SRC_RGB: v[0] = ctx->blend[0].src_rgb; return 1;
    case GL_BLEND_DST_RGB: v[0] = ctx->blend[0].dst_rgb; return 1;
    case GL_BLEND_SRC_ALPHA: v[0] = ctx->blend[0].src_alpha; return 1;
    case GL_BLEND_DST_ALPHA: v[0] = ctx->blend[0].dst_alpha; return 1;
    case GL_BLEND_EQUATION_RGB: v[0] = ctx->blend[0].eq_rgb; return 1;
    case GL_BLEND_EQUATION_ALPHA: v[0] = ctx->blend[0].eq_alpha; return 1;
    case GL_COLOR_WRITEMASK: for (int i = 0; i < 4; ++i) v[i] = ctx->blend[0].color_mask[i]; return 4;
    case GL_STENCIL_FUNC: v[0] = ctx->stencil[0].func; return 1;
    case GL_STENCIL_REF: v[0] = ctx->stencil[0].ref; return 1;
    case GL_STENCIL_VALUE_MASK: v[0] = ctx->stencil[0].value_mask; return 1;
    case GL_STENCIL_WRITEMASK: v[0] = ctx->stencil[0].write_mask; return 1;
    case GL_STENCIL_FAIL: v[0] = ctx->stencil[0].fail; return 1;
    case GL_STENCIL_PASS_DEPTH_FAIL: v[0] = ctx->stencil[0].zfail; return 1;
    case GL_STENCIL_PASS_DEPTH_PASS: v[0] = ctx->stencil[0].zpass; return 1;
    case GL_POLYGON_MODE: v[0] = v[1] = ctx->polygon_mode; return 2;
    case GL_LOGIC_OP_MODE: v[0] = ctx->logic_op; return 1;
    case GL_PRIMITIVE_RESTART_INDEX: v[0] = ctx->primitive_restart_index; return 1;
    case GL_DRAW_BUFFER: case GL_DRAW_BUFFER0:
        v[0] = ctx->draw_fbo ? (GLint64)ctx->draw_fbo->draw_buffers[0] : GL_BACK; return 1;
    case GL_READ_BUFFER: v[0] = ctx->read_fbo ? (GLint64)ctx->read_fbo->read_buffer : GL_BACK; return 1;
    default:
        if (pname > GL_DRAW_BUFFER0 && pname < GL_DRAW_BUFFER0 + BGL_MAX_DRAW_BUFFERS) {
            v[0] = ctx->draw_fbo ? (GLint64)ctx->draw_fbo->draw_buffers[pname - GL_DRAW_BUFFER0] : GL_NONE;
            return 1;
        }
        return 0;
    }
}

static int query(GLenum pname, GLint64 *values)
{
    BglContext *ctx = bgl_current();
    if (!ctx) return 0;
    const int n = integer_state(ctx, pname, values);
    if (!n) {
        static __thread GLenum logged[64];
        int seen = 0;
        for (int i = 0; i < 64 && logged[i] && !seen; ++i) seen = logged[i] == pname;
        for (int i = 0; i < 64 && !seen; ++i) if (!logged[i]) { logged[i] = pname; break; }
        if (!seen) fprintf(stderr, "[GL] glGet: unhandled pname 0x%04x (returned 0)\n", pname);
        values[0] = 0;
        return 1;
    }
    return n;
}

void BGL_MS bgl_glGetInteger64v(GLenum pname, GLint64 *data)
{
    GLint64 v[4] = { 0 };
    const int n = query(pname, v);
    for (int i = 0; data && i < n; ++i) data[i] = v[i];
}

void BGL_MS bgl_glGetIntegerv(GLenum pname, GLint *data)
{
    GLint64 v[4] = { 0 };
    const int n = query(pname, v);
    for (int i = 0; data && i < n; ++i) data[i] = v[i] > 0x7fffffff ? 0x7fffffff : (GLint)v[i];
}

void BGL_MS bgl_glGetIntegeri_v(GLenum target, GLuint index, GLint *data)
{
    BGL_CTX(ctx);
    if (!data) return;
    if (target == GL_UNIFORM_BUFFER_BINDING && index < BGL_MAX_UBO) { data[0] = (GLint)NAME(ctx->ubo[index].buffer, BglBuffer); return; }
    if (target == GL_UNIFORM_BUFFER_START && index < BGL_MAX_UBO) { data[0] = (GLint)ctx->ubo[index].offset; return; }
    if (target == GL_UNIFORM_BUFFER_SIZE && index < BGL_MAX_UBO) { data[0] = (GLint)ctx->ubo[index].size; return; }
    if (target == GL_SHADER_STORAGE_BUFFER_BINDING && index < BGL_MAX_SSBO) { data[0] = (GLint)NAME(ctx->ssbo[index].buffer, BglBuffer); return; }
    if (target == GL_SHADER_STORAGE_BUFFER_START && index < BGL_MAX_SSBO) { data[0] = (GLint)ctx->ssbo[index].offset; return; }
    if (target == GL_SHADER_STORAGE_BUFFER_SIZE && index < BGL_MAX_SSBO) { data[0] = (GLint)ctx->ssbo[index].size; return; }
    if (target == GL_MAX_COMPUTE_WORK_GROUP_COUNT && index < 3) { data[0] = 65535; return; }
    if (target == GL_MAX_COMPUTE_WORK_GROUP_SIZE && index < 3) { data[0] = index == 2 ? 64 : 1024; return; }
    if (target == GL_IMAGE_BINDING_NAME && index < BGL_MAX_IMAGE_UNITS) { data[0] = (GLint)NAME(ctx->images[index].texture, BglTexture); return; }
    bgl_glGetIntegerv(target, data);
}

void BGL_MS bgl_glGetBooleanv(GLenum pname, GLboolean *data)
{
    GLint64 v[4] = { 0 };
    const int n = query(pname, v);
    for (int i = 0; data && i < n; ++i) data[i] = v[i] != 0;
}

void BGL_MS bgl_glGetFloatv(GLenum pname, GLfloat *data)
{
    BglContext *ctx = bgl_current();
    if (!ctx || !data) return;
    switch (pname) {
    case GL_COLOR_CLEAR_VALUE: memcpy(data, ctx->clear_color, sizeof(ctx->clear_color)); return;
    case GL_DEPTH_CLEAR_VALUE: data[0] = (GLfloat)ctx->clear_depth; return;
    case GL_DEPTH_RANGE: data[0] = ctx->depth_range[0]; data[1] = ctx->depth_range[1]; return;
    case GL_BLEND_COLOR: memcpy(data, ctx->blend_color, sizeof(ctx->blend_color)); return;
    case GL_LINE_WIDTH: data[0] = ctx->line_width; return;
    case GL_POINT_SIZE: data[0] = ctx->point_size; return;
    case GL_POLYGON_OFFSET_FACTOR: data[0] = ctx->polygon_offset_factor; return;
    case GL_POLYGON_OFFSET_UNITS: data[0] = ctx->polygon_offset_units; return;
    case GL_ALIASED_LINE_WIDTH_RANGE: case GL_SMOOTH_LINE_WIDTH_RANGE: data[0] = 1; data[1] = 1; return;
    case GL_POINT_SIZE_RANGE: data[0] = 1; data[1] = 64; return;
    default: break;
    }
    GLint64 v[4] = { 0 };
    const int n = query(pname, v);
    for (int i = 0; i < n; ++i) data[i] = (GLfloat)v[i];
}

void BGL_MS bgl_glGetDoublev(GLenum pname, GLdouble *data)
{
    GLfloat f[4] = { 0 };
    bgl_glGetFloatv(pname, f);
    for (int i = 0; data && i < 4 && (i == 0 || pname == GL_VIEWPORT || pname == GL_SCISSOR_BOX ||
                                       pname == GL_COLOR_CLEAR_VALUE || pname == GL_DEPTH_RANGE); ++i)
        data[i] = f[i];
}

void BGL_MS bgl_glHint(GLenum target, GLenum mode) { (void)target; (void)mode; }

/* ---- Viewport, scissor, clear values ---- */

void BGL_MS bgl_glViewport(GLint x, GLint y, GLsizei width, GLsizei height)
{
    BGL_CTX(ctx);
    if (width < 0 || height < 0) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    ctx->viewport[0] = x; ctx->viewport[1] = y; ctx->viewport[2] = width; ctx->viewport[3] = height;
}

void BGL_MS bgl_glScissor(GLint x, GLint y, GLsizei width, GLsizei height)
{
    BGL_CTX(ctx);
    if (width < 0 || height < 0) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    ctx->scissor[0] = x; ctx->scissor[1] = y; ctx->scissor[2] = width; ctx->scissor[3] = height;
}

void BGL_MS bgl_glClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha)
{
    BGL_CTX(ctx);
    ctx->clear_color[0] = red; ctx->clear_color[1] = green; ctx->clear_color[2] = blue; ctx->clear_color[3] = alpha;
}

void BGL_MS bgl_glClearDepth(GLdouble depth)
{
    BGL_CTX(ctx);
    ctx->clear_depth = depth < 0 ? 0 : depth > 1 ? 1 : depth;
}

void BGL_MS bgl_glClearDepthf(GLfloat depth) { bgl_glClearDepth(depth); }

void BGL_MS bgl_glClearStencil(GLint s) { BGL_CTX(ctx); ctx->clear_stencil = s; }

void BGL_MS bgl_glFlush(void) { BGL_CTX(ctx); bgl_flush(ctx, 0); }
void BGL_MS bgl_glFinish(void) { BGL_CTX(ctx); bgl_flush(ctx, 1); }

/* KHR_debug: accepted; BGL reports through stderr, not through the callback. */
void BGL_MS bgl_glDebugMessageCallback(BGL_GLDEBUGPROC callback, const void *userParam) { (void)callback; (void)userParam; }
void BGL_MS bgl_glDebugMessageControl(GLenum source, GLenum type, GLenum severity, GLsizei count, const GLuint *ids,
                                      GLboolean enabled)
{ (void)source; (void)type; (void)severity; (void)count; (void)ids; (void)enabled; }
void BGL_MS bgl_glObjectLabel(GLenum identifier, GLuint name, GLsizei length, const GLchar *label)
{ (void)identifier; (void)name; (void)length; (void)label; }
void BGL_MS bgl_glPushDebugGroup(GLenum source, GLuint id, GLsizei length, const GLchar *message)
{ (void)source; (void)id; (void)length; (void)message; }
void BGL_MS bgl_glPopDebugGroup(void) {}
