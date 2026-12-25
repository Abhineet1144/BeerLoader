/* Beer OpenGL (BGL): fixed-function state, vertex arrays, pipelines and draws.
 *
 * A VkPipeline is cached per program and static key (attachment formats, blend/colour mask, vertex input formats,
 * topology class, polygon mode). Everything else is Vulkan 1.3 dynamic state set per draw: viewport, scissor, cull,
 * front face (GL_CCW = VK_FRONT_FACE_CLOCKWISE: GL window coordinates are image coordinates), topology, depth,
 * stencil, depth bias, blend constants, primitive restart, vertex strides. */
#include "bgl_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Defaults ---- */

void bgl_state_defaults(BglContext *ctx)
{
    ctx->vao = &ctx->default_vao;
    ctx->clear_depth = 1.0;
    ctx->depth_mask = GL_TRUE;
    ctx->depth_func = GL_LESS;
    ctx->depth_range[0] = 0.0f;
    ctx->depth_range[1] = 1.0f;
    ctx->cull_mode = GL_BACK;
    ctx->front_face = GL_CCW;
    ctx->polygon_mode = GL_FILL;
    ctx->logic_op = GL_COPY;
    ctx->provoking_vertex = GL_LAST_VERTEX_CONVENTION;
    ctx->line_width = ctx->point_size = 1.0f;
    for (int i = 0; i < BGL_MAX_DRAW_BUFFERS; ++i) {
        BglBlendState *b = &ctx->blend[i];
        b->src_rgb = b->src_alpha = GL_ONE;
        b->dst_rgb = b->dst_alpha = GL_ZERO;
        b->eq_rgb = b->eq_alpha = GL_FUNC_ADD;
        b->color_mask[0] = b->color_mask[1] = b->color_mask[2] = b->color_mask[3] = GL_TRUE;
    }
    for (int f = 0; f < 2; ++f) {
        BglStencilFace *s = &ctx->stencil[f];
        s->func = GL_ALWAYS;
        s->fail = s->zfail = s->zpass = GL_KEEP;
        s->value_mask = s->write_mask = 0xffffffffu;
    }
    for (int a = 0; a < BGL_MAX_ATTRIBS; ++a) ctx->current_attrib[a][3] = 1.0f;
    ctx->pack.alignment = ctx->unpack.alignment = 4;
}

/* ---- Capabilities ---- */

static int *capability(BglContext *ctx, GLenum cap)
{
    switch (cap) {
    case GL_SCISSOR_TEST: return &ctx->scissor_test;
    case GL_DEPTH_TEST: return &ctx->depth_test;
    case GL_CULL_FACE: return &ctx->cull_face;
    case GL_POLYGON_OFFSET_FILL: return &ctx->polygon_offset_fill;
    case GL_STENCIL_TEST: return &ctx->stencil_test;
    case GL_PRIMITIVE_RESTART: return &ctx->primitive_restart;
    case GL_PRIMITIVE_RESTART_FIXED_INDEX: return &ctx->primitive_restart_fixed;
    case GL_COLOR_LOGIC_OP: return &ctx->logic_op_enabled;
    case GL_DEPTH_CLAMP: return &ctx->depth_clamp;
    case GL_RASTERIZER_DISCARD: return &ctx->rasterizer_discard;
    case GL_FRAMEBUFFER_SRGB: return &ctx->framebuffer_srgb;
    default: return NULL;
    }
}

static void enable(BglContext *ctx, GLenum cap, int on)
{
    if (cap == GL_BLEND) { for (int i = 0; i < BGL_MAX_DRAW_BUFFERS; ++i) ctx->blend[i].blend = on; return; }
    int *flag = capability(ctx, cap);
    if (flag) { *flag = on; return; }
    switch (cap) {   /* accepted, no effect yet */
    case GL_DITHER: case GL_MULTISAMPLE: case GL_LINE_SMOOTH: case GL_POLYGON_SMOOTH: case GL_PROGRAM_POINT_SIZE:
    case GL_TEXTURE_CUBE_MAP_SEAMLESS: case GL_DEBUG_OUTPUT: case GL_DEBUG_OUTPUT_SYNCHRONOUS:
    case GL_POLYGON_OFFSET_LINE: case GL_POLYGON_OFFSET_POINT: case GL_SAMPLE_ALPHA_TO_COVERAGE: case GL_SAMPLE_COVERAGE:
    case GL_CLIP_DISTANCE0: case GL_CLIP_DISTANCE1: case GL_CLIP_DISTANCE2: case GL_CLIP_DISTANCE3:
        return;
    default:
        fprintf(stderr, "[GL] glEnable/glDisable: unhandled capability 0x%04x\n", cap);
        return;
    }
}

void BGL_MS bgl_glEnable(GLenum cap) { BGL_CTX(ctx); enable(ctx, cap, 1); }
void BGL_MS bgl_glDisable(GLenum cap) { BGL_CTX(ctx); enable(ctx, cap, 0); }

void BGL_MS bgl_glEnablei(GLenum cap, GLuint index)
{
    BGL_CTX(ctx);
    if (cap == GL_BLEND && index < BGL_MAX_DRAW_BUFFERS) ctx->blend[index].blend = 1;
    else enable(ctx, cap, 1);
}

void BGL_MS bgl_glDisablei(GLenum cap, GLuint index)
{
    BGL_CTX(ctx);
    if (cap == GL_BLEND && index < BGL_MAX_DRAW_BUFFERS) ctx->blend[index].blend = 0;
    else enable(ctx, cap, 0);
}

GLboolean BGL_MS bgl_glIsEnabled(GLenum cap)
{
    BGL_CTXV(ctx, GL_FALSE);
    if (cap == GL_BLEND) return (GLboolean)ctx->blend[0].blend;
    int *flag = capability(ctx, cap);
    return flag ? (GLboolean)*flag : GL_FALSE;
}

/* ---- Fixed-function state entry points ---- */

void BGL_MS bgl_glBlendFuncSeparate(GLenum src_rgb, GLenum dst_rgb, GLenum src_alpha, GLenum dst_alpha)
{
    BGL_CTX(ctx);
    for (int i = 0; i < BGL_MAX_DRAW_BUFFERS; ++i) {
        ctx->blend[i].src_rgb = src_rgb; ctx->blend[i].dst_rgb = dst_rgb;
        ctx->blend[i].src_alpha = src_alpha; ctx->blend[i].dst_alpha = dst_alpha;
    }
}
void BGL_MS bgl_glBlendFunc(GLenum src, GLenum dst) { bgl_glBlendFuncSeparate(src, dst, src, dst); }

void BGL_MS bgl_glBlendEquationSeparate(GLenum rgb, GLenum alpha)
{
    BGL_CTX(ctx);
    for (int i = 0; i < BGL_MAX_DRAW_BUFFERS; ++i) { ctx->blend[i].eq_rgb = rgb; ctx->blend[i].eq_alpha = alpha; }
}
void BGL_MS bgl_glBlendEquation(GLenum mode) { bgl_glBlendEquationSeparate(mode, mode); }

/* Per-draw-buffer blending (GL 4.0 / GL_ARB_draw_buffers_blend; Iris shaderpacks require it). */
void BGL_MS bgl_glBlendFuncSeparatei(GLuint buf, GLenum src_rgb, GLenum dst_rgb, GLenum src_alpha, GLenum dst_alpha)
{
    BGL_CTX(ctx);
    if (buf >= BGL_MAX_DRAW_BUFFERS) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    ctx->blend[buf].src_rgb = src_rgb; ctx->blend[buf].dst_rgb = dst_rgb;
    ctx->blend[buf].src_alpha = src_alpha; ctx->blend[buf].dst_alpha = dst_alpha;
}
void BGL_MS bgl_glBlendFunci(GLuint buf, GLenum src, GLenum dst) { bgl_glBlendFuncSeparatei(buf, src, dst, src, dst); }
void BGL_MS bgl_glBlendEquationSeparatei(GLuint buf, GLenum rgb, GLenum alpha)
{
    BGL_CTX(ctx);
    if (buf >= BGL_MAX_DRAW_BUFFERS) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    ctx->blend[buf].eq_rgb = rgb;
    ctx->blend[buf].eq_alpha = alpha;
}
void BGL_MS bgl_glBlendEquationi(GLuint buf, GLenum mode) { bgl_glBlendEquationSeparatei(buf, mode, mode); }
void BGL_MS bgl_glBlendFuncSeparateiARB(GLuint buf, GLenum a, GLenum b, GLenum c, GLenum d) { bgl_glBlendFuncSeparatei(buf, a, b, c, d); }
void BGL_MS bgl_glBlendFunciARB(GLuint buf, GLenum src, GLenum dst) { bgl_glBlendFunci(buf, src, dst); }
void BGL_MS bgl_glBlendEquationSeparateiARB(GLuint buf, GLenum rgb, GLenum alpha) { bgl_glBlendEquationSeparatei(buf, rgb, alpha); }
void BGL_MS bgl_glBlendEquationiARB(GLuint buf, GLenum mode) { bgl_glBlendEquationi(buf, mode); }

void BGL_MS bgl_glBlendColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
    BGL_CTX(ctx);
    ctx->blend_color[0] = r; ctx->blend_color[1] = g; ctx->blend_color[2] = b; ctx->blend_color[3] = a;
}

void BGL_MS bgl_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    BGL_CTX(ctx);
    for (int i = 0; i < BGL_MAX_DRAW_BUFFERS; ++i) {
        ctx->blend[i].color_mask[0] = r; ctx->blend[i].color_mask[1] = g;
        ctx->blend[i].color_mask[2] = b; ctx->blend[i].color_mask[3] = a;
    }
}

void BGL_MS bgl_glColorMaski(GLuint index, GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    BGL_CTX(ctx);
    if (index >= BGL_MAX_DRAW_BUFFERS) return;
    ctx->blend[index].color_mask[0] = r; ctx->blend[index].color_mask[1] = g;
    ctx->blend[index].color_mask[2] = b; ctx->blend[index].color_mask[3] = a;
}

void BGL_MS bgl_glDepthFunc(GLenum func) { BGL_CTX(ctx); ctx->depth_func = func; }
void BGL_MS bgl_glDepthMask(GLboolean flag) { BGL_CTX(ctx); ctx->depth_mask = flag; }
void BGL_MS bgl_glDepthRange(GLdouble n, GLdouble f) { BGL_CTX(ctx); ctx->depth_range[0] = (float)n; ctx->depth_range[1] = (float)f; }
void BGL_MS bgl_glDepthRangef(GLfloat n, GLfloat f) { bgl_glDepthRange(n, f); }
void BGL_MS bgl_glCullFace(GLenum mode) { BGL_CTX(ctx); ctx->cull_mode = mode; }
void BGL_MS bgl_glFrontFace(GLenum mode) { BGL_CTX(ctx); ctx->front_face = mode; }
void BGL_MS bgl_glPolygonOffset(GLfloat factor, GLfloat units)
{
    BGL_CTX(ctx);
    ctx->polygon_offset_factor = factor;
    ctx->polygon_offset_units = units;
}
void BGL_MS bgl_glPolygonMode(GLenum face, GLenum mode) { BGL_CTX(ctx); (void)face; ctx->polygon_mode = mode; }
void BGL_MS bgl_glLineWidth(GLfloat width) { BGL_CTX(ctx); ctx->line_width = width; }
void BGL_MS bgl_glPointSize(GLfloat size) { BGL_CTX(ctx); ctx->point_size = size; }
void BGL_MS bgl_glLogicOp(GLenum op) { BGL_CTX(ctx); ctx->logic_op = op; }
void BGL_MS bgl_glPrimitiveRestartIndex(GLuint index) { BGL_CTX(ctx); ctx->primitive_restart_index = index; }
void BGL_MS bgl_glProvokingVertex(GLenum mode) { BGL_CTX(ctx); ctx->provoking_vertex = mode; }

void BGL_MS bgl_glStencilFuncSeparate(GLenum face, GLenum func, GLint ref, GLuint mask)
{
    BGL_CTX(ctx);
    for (int f = 0; f < 2; ++f)
        if ((f == 0 && face != GL_BACK) || (f == 1 && face != GL_FRONT)) {
            ctx->stencil[f].func = func; ctx->stencil[f].ref = ref; ctx->stencil[f].value_mask = mask;
        }
}
void BGL_MS bgl_glStencilFunc(GLenum func, GLint ref, GLuint mask) { bgl_glStencilFuncSeparate(GL_FRONT_AND_BACK, func, ref, mask); }

void BGL_MS bgl_glStencilOpSeparate(GLenum face, GLenum fail, GLenum zfail, GLenum zpass)
{
    BGL_CTX(ctx);
    for (int f = 0; f < 2; ++f)
        if ((f == 0 && face != GL_BACK) || (f == 1 && face != GL_FRONT)) {
            ctx->stencil[f].fail = fail; ctx->stencil[f].zfail = zfail; ctx->stencil[f].zpass = zpass;
        }
}
void BGL_MS bgl_glStencilOp(GLenum fail, GLenum zfail, GLenum zpass) { bgl_glStencilOpSeparate(GL_FRONT_AND_BACK, fail, zfail, zpass); }

void BGL_MS bgl_glStencilMaskSeparate(GLenum face, GLuint mask)
{
    BGL_CTX(ctx);
    for (int f = 0; f < 2; ++f)
        if ((f == 0 && face != GL_BACK) || (f == 1 && face != GL_FRONT)) ctx->stencil[f].write_mask = mask;
}
void BGL_MS bgl_glStencilMask(GLuint mask) { bgl_glStencilMaskSeparate(GL_FRONT_AND_BACK, mask); }

/* Constant attribute values (used while an attribute array is disabled). */
void BGL_MS bgl_glVertexAttrib4f(GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
    BGL_CTX(ctx);
    if (index >= BGL_MAX_ATTRIBS) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    ctx->current_attrib[index][0] = x; ctx->current_attrib[index][1] = y;
    ctx->current_attrib[index][2] = z; ctx->current_attrib[index][3] = w;
}
void BGL_MS bgl_glVertexAttrib1f(GLuint i, GLfloat x) { bgl_glVertexAttrib4f(i, x, 0, 0, 1); }
void BGL_MS bgl_glVertexAttrib2f(GLuint i, GLfloat x, GLfloat y) { bgl_glVertexAttrib4f(i, x, y, 0, 1); }
void BGL_MS bgl_glVertexAttrib3f(GLuint i, GLfloat x, GLfloat y, GLfloat z) { bgl_glVertexAttrib4f(i, x, y, z, 1); }
void BGL_MS bgl_glVertexAttrib4fv(GLuint i, const GLfloat *v) { bgl_glVertexAttrib4f(i, v[0], v[1], v[2], v[3]); }
void BGL_MS bgl_glVertexAttrib3fv(GLuint i, const GLfloat *v) { bgl_glVertexAttrib4f(i, v[0], v[1], v[2], 1); }
void BGL_MS bgl_glVertexAttrib2fv(GLuint i, const GLfloat *v) { bgl_glVertexAttrib4f(i, v[0], v[1], 0, 1); }
void BGL_MS bgl_glVertexAttrib1fv(GLuint i, const GLfloat *v) { bgl_glVertexAttrib4f(i, v[0], 0, 0, 1); }

/* ---- Vertex arrays ---- */

static void vao_free(BglContext *ctx, BglVao *vao)
{
    bgl_buffer_unref(ctx, vao->elements);
    for (int a = 0; a < BGL_MAX_ATTRIBS; ++a) bgl_buffer_unref(ctx, vao->attribs[a].buffer);
    free(vao);
}

void BGL_MS bgl_glGenVertexArrays(GLsizei n, GLuint *arrays)
{
    BGL_CTX(ctx);
    for (GLsizei i = 0; i < n; ++i) {
        BglVao *vao = calloc(1, sizeof(*vao));
        arrays[i] = vao ? (vao->name = bgl_name_alloc(&ctx->vaos, vao)) : 0;
    }
}

void BGL_MS bgl_glCreateVertexArrays(GLsizei n, GLuint *arrays) { bgl_glGenVertexArrays(n, arrays); }

void BGL_MS bgl_glDeleteVertexArrays(GLsizei n, const GLuint *arrays)
{
    BGL_CTX(ctx);
    for (GLsizei i = 0; i < n; ++i) {
        BglVao *vao = bgl_name_get(&ctx->vaos, arrays[i]);
        if (!vao) continue;
        if (ctx->vao == vao) ctx->vao = &ctx->default_vao;
        bgl_name_free(&ctx->vaos, arrays[i]);
        vao_free(ctx, vao);
    }
}

void BGL_MS bgl_glBindVertexArray(GLuint name)
{
    BGL_CTX(ctx);
    BglVao *vao = name ? bgl_name_get(&ctx->vaos, name) : &ctx->default_vao;
    if (!vao) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    ctx->vao = vao;
}

GLboolean BGL_MS bgl_glIsVertexArray(GLuint name)
{
    BGL_CTXV(ctx, GL_FALSE);
    return bgl_name_get(&ctx->vaos, name) != NULL;
}

void BGL_MS bgl_glEnableVertexAttribArray(GLuint index)
{
    BGL_CTX(ctx);
    if (index >= BGL_MAX_ATTRIBS) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    ctx->vao->attribs[index].enabled = 1;
}

void BGL_MS bgl_glDisableVertexAttribArray(GLuint index)
{
    BGL_CTX(ctx);
    if (index >= BGL_MAX_ATTRIBS) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    ctx->vao->attribs[index].enabled = 0;
}

static void attrib_pointer(BglContext *ctx, GLuint index, GLint size, GLenum type, GLboolean normalized, int integer,
                           GLsizei stride, const void *pointer)
{
    if (index >= BGL_MAX_ATTRIBS || stride < 0) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    BglAttrib *a = &ctx->vao->attribs[index];
    bgl_buffer_ref(ctx->array_buffer);
    bgl_buffer_unref(ctx, a->buffer);
    a->buffer = ctx->array_buffer;
    a->size = size;
    a->type = type;
    a->normalized = normalized;
    a->integer = integer;
    a->offset = (GLintptr)pointer;
    uint32_t component = type == GL_DOUBLE ? 8 : type == GL_FLOAT || type == GL_INT || type == GL_UNSIGNED_INT ? 4
                       : type == GL_SHORT || type == GL_UNSIGNED_SHORT || type == GL_HALF_FLOAT ? 2 : 1;
    const GLint n = size == GL_BGRA ? 4 : size;
    if (type == GL_INT_2_10_10_10_REV || type == GL_UNSIGNED_INT_2_10_10_10_REV) component = 1, size = 4;
    a->stride = stride ? stride : (GLsizei)(component * (uint32_t)(type == GL_INT_2_10_10_10_REV ||
                                                                   type == GL_UNSIGNED_INT_2_10_10_10_REV ? 4 : n));
    if (!ctx->array_buffer && pointer) bgl_unimplemented("client-side vertex arrays");
}

void BGL_MS bgl_glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride,
                                      const void *pointer)
{
    BGL_CTX(ctx);
    attrib_pointer(ctx, index, size, type, normalized, 0, stride, pointer);
}

void BGL_MS bgl_glVertexAttribIPointer(GLuint index, GLint size, GLenum type, GLsizei stride, const void *pointer)
{
    BGL_CTX(ctx);
    attrib_pointer(ctx, index, size, type, GL_FALSE, 1, stride, pointer);
}

void BGL_MS bgl_glVertexAttribDivisor(GLuint index, GLuint divisor)
{
    BGL_CTX(ctx);
    if (index >= BGL_MAX_ATTRIBS) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    ctx->vao->attribs[index].divisor = divisor;
    if (divisor > 1) bgl_unimplemented("glVertexAttribDivisor > 1");
}

void BGL_MS bgl_glGetVertexAttribiv(GLuint index, GLenum pname, GLint *params)
{
    BGL_CTX(ctx);
    if (index >= BGL_MAX_ATTRIBS || !params) return;
    const BglAttrib *a = &ctx->vao->attribs[index];
    switch (pname) {
    case GL_VERTEX_ATTRIB_ARRAY_ENABLED: *params = a->enabled; break;
    case GL_VERTEX_ATTRIB_ARRAY_SIZE: *params = a->size ? a->size : 4; break;
    case GL_VERTEX_ATTRIB_ARRAY_STRIDE: *params = a->stride; break;
    case GL_VERTEX_ATTRIB_ARRAY_TYPE: *params = a->type ? (GLint)a->type : GL_FLOAT; break;
    case GL_VERTEX_ATTRIB_ARRAY_NORMALIZED: *params = a->normalized; break;
    case GL_VERTEX_ATTRIB_ARRAY_INTEGER: *params = a->integer; break;
    case GL_VERTEX_ATTRIB_ARRAY_DIVISOR: *params = (GLint)a->divisor; break;
    case GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING: *params = a->buffer ? (GLint)a->buffer->name : 0; break;
    default: *params = 0; break;
    }
}

/* ---- Format and enum mapping ---- */

static VkFormat attrib_format_raw(const BglAttrib *a);

/* The vertex format a shader input reads. The numeric type follows the shader: integer data read by a float input
 * (glVertexAttribIPointer + vec2) converts like the GL drivers do (SCALED), float/normalized data read by an
 * integer input reads integers. Vulkan requires the format's numeric type to match the shader's. */
static VkFormat attrib_format(const BglAttrib *a, int shader_integer, const BglProgram *p, const BglReflInput *in)
{
    BglAttrib b = *a;
    const int integer_type = b.type != GL_FLOAT && b.type != GL_HALF_FLOAT && b.type != GL_DOUBLE;
    if (b.integer && !shader_integer) b.integer = 0, b.normalized = 0;           /* -> SSCALED / USCALED */
    else if (!b.integer && shader_integer && integer_type) b.integer = 1;       /* -> SINT / UINT */
    if (b.integer != a->integer) {
        static int logged;
        if (logged++ < 8)
            fprintf(stderr, "[GL] program %u input %s (location %u): attribute type 0x%04x x%d %s data read by %s "
                            "shader input (converted)\n", p->name, in->name, in->location, a->type, a->size,
                    a->integer ? "integer" : "float", shader_integer ? "an integer" : "a float");
    }
    return attrib_format_raw(&b);
}

static VkFormat attrib_format_raw(const BglAttrib *a)
{
    const int n = a->size == GL_BGRA ? 4 : a->size;
    if (n < 1 || n > 4) return VK_FORMAT_UNDEFINED;
    /* 3-component 8/16-bit formats are rarely vertex-fetchable: read 4 (the extra component is ignored). */
    const int n4 = (n == 3 && a->type != GL_FLOAT && a->type != GL_INT && a->type != GL_UNSIGNED_INT) ? 4 : n;
#define PICK(f1, f2, f3, f4) (n4 == 1 ? f1 : n4 == 2 ? f2 : n4 == 3 ? f3 : f4)
    switch (a->type) {
    case GL_FLOAT:
        return PICK(VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT);
    case GL_HALF_FLOAT:
        return PICK(VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT);
    case GL_UNSIGNED_BYTE:
        if (a->size == GL_BGRA) return VK_FORMAT_B8G8R8A8_UNORM;
        if (a->integer) return PICK(VK_FORMAT_R8_UINT, VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_UINT);
        if (a->normalized) return PICK(VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM);
        return PICK(VK_FORMAT_R8_USCALED, VK_FORMAT_R8G8_USCALED, VK_FORMAT_R8G8B8A8_USCALED, VK_FORMAT_R8G8B8A8_USCALED);
    case GL_BYTE:
        if (a->integer) return PICK(VK_FORMAT_R8_SINT, VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R8G8B8A8_SINT);
        if (a->normalized) return PICK(VK_FORMAT_R8_SNORM, VK_FORMAT_R8G8_SNORM, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_SNORM);
        return PICK(VK_FORMAT_R8_SSCALED, VK_FORMAT_R8G8_SSCALED, VK_FORMAT_R8G8B8A8_SSCALED, VK_FORMAT_R8G8B8A8_SSCALED);
    case GL_UNSIGNED_SHORT:
        if (a->integer) return PICK(VK_FORMAT_R16_UINT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_UINT);
        if (a->normalized) return PICK(VK_FORMAT_R16_UNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_UNORM);
        return PICK(VK_FORMAT_R16_USCALED, VK_FORMAT_R16G16_USCALED, VK_FORMAT_R16G16B16A16_USCALED, VK_FORMAT_R16G16B16A16_USCALED);
    case GL_SHORT:
        if (a->integer) return PICK(VK_FORMAT_R16_SINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16B16A16_SINT, VK_FORMAT_R16G16B16A16_SINT);
        if (a->normalized) return PICK(VK_FORMAT_R16_SNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_SNORM);
        return PICK(VK_FORMAT_R16_SSCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED);
    case GL_UNSIGNED_INT:
        return PICK(VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT);
    case GL_INT:
        return PICK(VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32A32_SINT);
    case GL_INT_2_10_10_10_REV: return a->normalized ? VK_FORMAT_A2B10G10R10_SNORM_PACK32 : VK_FORMAT_A2B10G10R10_SSCALED_PACK32;
    case GL_UNSIGNED_INT_2_10_10_10_REV: return a->normalized ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_A2B10G10R10_USCALED_PACK32;
    default: return VK_FORMAT_UNDEFINED;
    }
#undef PICK
}

static int format_is_integer(VkFormat format)
{
    switch (format) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT:
        return 1;
    default:
        return 0;
    }
}

static VkBlendFactor blend_factor(GLenum f)
{
    switch (f) {
    case GL_ZERO: return VK_BLEND_FACTOR_ZERO;
    case GL_ONE: return VK_BLEND_FACTOR_ONE;
    case GL_SRC_COLOR: return VK_BLEND_FACTOR_SRC_COLOR;
    case GL_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case GL_DST_COLOR: return VK_BLEND_FACTOR_DST_COLOR;
    case GL_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case GL_SRC_ALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
    case GL_ONE_MINUS_SRC_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case GL_DST_ALPHA: return VK_BLEND_FACTOR_DST_ALPHA;
    case GL_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case GL_CONSTANT_COLOR: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case GL_ONE_MINUS_CONSTANT_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case GL_CONSTANT_ALPHA: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case GL_ONE_MINUS_CONSTANT_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    case GL_SRC_ALPHA_SATURATE: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case GL_SRC1_COLOR: return VK_BLEND_FACTOR_SRC1_COLOR;
    case GL_ONE_MINUS_SRC1_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case GL_SRC1_ALPHA: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case GL_ONE_MINUS_SRC1_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

static VkBlendOp blend_op(GLenum e)
{
    switch (e) {
    case GL_FUNC_SUBTRACT: return VK_BLEND_OP_SUBTRACT;
    case GL_FUNC_REVERSE_SUBTRACT: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case GL_MIN: return VK_BLEND_OP_MIN;
    case GL_MAX: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare(GLenum func)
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

static VkStencilOp stencil_op(GLenum op)
{
    switch (op) {
    case GL_ZERO: return VK_STENCIL_OP_ZERO;
    case GL_REPLACE: return VK_STENCIL_OP_REPLACE;
    case GL_INCR: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case GL_DECR: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case GL_INVERT: return VK_STENCIL_OP_INVERT;
    case GL_INCR_WRAP: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case GL_DECR_WRAP: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static int topology(GLenum mode, VkPrimitiveTopology *out, int *cls)
{
    switch (mode) {
    case GL_POINTS: *out = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return 1;
    case GL_LINES: *out = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return 1;
    case GL_LINE_STRIP: *out = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return 1;
    case GL_TRIANGLES: *out = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return 1;
    case GL_TRIANGLE_STRIP: *out = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return 1;
    case GL_TRIANGLE_FAN: *out = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; *cls = 2; return 1;
    case GL_LINES_ADJACENCY: *out = VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY; *cls = 1; return 1;
    case GL_TRIANGLES_ADJACENCY: *out = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY; *cls = 2; return 1;
    case GL_PATCHES: *out = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST; *cls = 3; return 1;
    default: return 0;   /* GL_LINE_LOOP, GL_QUADS: not in core profiles */
    }
}

/* ---- Pipelines ---- */

typedef struct {
    uint32_t color_format[BGL_MAX_DRAW_BUFFERS];
    uint32_t color_count, depth_format, depth_aspect;
    uint32_t attrib_format[BGL_MAX_ATTRIBS];   /* by location; 0 = none */
    uint32_t attrib_instanced;                 /* bitmask */
    uint16_t blend[BGL_MAX_DRAW_BUFFERS][7];   /* enable, src/dst/eq rgb, src/dst/eq alpha */
    uint8_t mask[BGL_MAX_DRAW_BUFFERS];
    uint8_t topology_class, polygon_mode, depth_clamp, logic_op_enable;
    uint16_t logic_op, provoking;
    uint32_t patch_vertices;                   /* tessellation programs */
} BglPipelineKey;

static uint64_t key_hash(const void *data, size_t size)
{
    const uint8_t *p = data;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < size; ++i) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static VkPipeline pipeline_create_inner(BglContext *ctx, BglProgram *p, const BglPipelineKey *key);
static VkPipeline pipeline_create(BglContext *ctx, BglProgram *p, const BglPipelineKey *key)
{
    const uint64_t t0 = bgl_now_ns();
    VkPipeline pipeline = pipeline_create_inner(ctx, p, key);
    g_bgl_stats.pipelines_created++;
    g_bgl_stats.pipeline_ns += bgl_now_ns() - t0;
    return pipeline;
}

static VkPipeline pipeline_create_inner(BglContext *ctx, BglProgram *p, const BglPipelineKey *key)
{
    BD12Device *dev = g_bgl.device;
    VkPipelineShaderStageCreateInfo stages[BGL_MAX_STAGES];
    uint32_t stage_count = 0;
    static const VkShaderStageFlagBits bits[] = { VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
                                                  VK_SHADER_STAGE_GEOMETRY_BIT, VK_SHADER_STAGE_COMPUTE_BIT,
                                                  VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
                                                  VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT };
    for (int st = 0; st < BGL_MAX_STAGES; ++st)
        if (p->modules[st] && st != BGL_STAGE_COMPUTE)
            stages[stage_count++] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = bits[st],
                .module = p->modules[st], .pName = "main" };
    VkVertexInputBindingDescription bindings[BGL_MAX_ATTRIBS];
    VkVertexInputAttributeDescription attributes[BGL_MAX_ATTRIBS];
    uint32_t count = 0;
    for (uint32_t l = 0; l < BGL_MAX_ATTRIBS; ++l) {
        if (!key->attrib_format[l]) continue;
        bindings[count] = (VkVertexInputBindingDescription){
            l, 0, (key->attrib_instanced >> l) & 1 ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX };
        attributes[count] = (VkVertexInputAttributeDescription){ l, l, (VkFormat)key->attrib_format[l], 0 };
        ++count;
    }
    const VkPipelineVertexInputStateCreateInfo vertex = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = count, .pVertexBindingDescriptions = bindings,
        .vertexAttributeDescriptionCount = count, .pVertexAttributeDescriptions = attributes,
    };
    static const VkPrimitiveTopology class_topology[] = { VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
                                                          VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
                                                          VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                                                          VK_PRIMITIVE_TOPOLOGY_PATCH_LIST };
    /* Tessellation: GL's domain origin is lower-left (Beer keeps GL's bottom-up window coordinates). */
    const VkPipelineTessellationDomainOriginStateCreateInfo domain = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO,
        .domainOrigin = VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT };
    const VkPipelineTessellationStateCreateInfo tessellation = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, .pNext = &domain,
        .patchControlPoints = key->patch_vertices ? key->patch_vertices : 3 };
    const int tessellated = p->modules[BGL_STAGE_TESS_CONTROL] || p->modules[BGL_STAGE_TESS_EVAL];
    const VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = class_topology[key->topology_class],
    };
    /* GL's clip depth [-w, w] directly (VK_EXT_depth_clip_control); without it vertex shaders are rewritten instead. */
    const VkPipelineViewportDepthClipControlCreateInfoEXT clip_control = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT, .negativeOneToOne = VK_TRUE };
    const VkPipelineViewportStateCreateInfo viewport = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .pNext = bgl_gl_clip_depth() ? &clip_control : NULL };
    const VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .depthClampEnable = key->depth_clamp,
        .polygonMode = key->polygon_mode == 1 ? VK_POLYGON_MODE_LINE : key->polygon_mode == 2 ? VK_POLYGON_MODE_POINT
                                                                                              : VK_POLYGON_MODE_FILL,
        .lineWidth = 1.0f,
    };
    const VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    const VkPipelineDepthStencilStateCreateInfo depth = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState blends[BGL_MAX_DRAW_BUFFERS];
    for (uint32_t i = 0; i < key->color_count; ++i)
        blends[i] = (VkPipelineColorBlendAttachmentState){
            .blendEnable = key->blend[i][0],
            .srcColorBlendFactor = blend_factor(key->blend[i][1]), .dstColorBlendFactor = blend_factor(key->blend[i][2]),
            .colorBlendOp = blend_op(key->blend[i][3]),
            .srcAlphaBlendFactor = blend_factor(key->blend[i][4]), .dstAlphaBlendFactor = blend_factor(key->blend[i][5]),
            .alphaBlendOp = blend_op(key->blend[i][6]),
            .colorWriteMask = key->mask[i],
        };
    const VkPipelineColorBlendStateCreateInfo blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        /* GL's logic ops are in Vulkan's order (GL_CLEAR 0x1500 .. GL_SET 0x150F). */
        .logicOpEnable = key->logic_op_enable, .logicOp = (VkLogicOp)(key->logic_op_enable ? key->logic_op - 0x1500 : 3),
        .attachmentCount = key->color_count, .pAttachments = blends,
    };
    static const VkDynamicState dynamic_states[] = {
        VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
        VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE,
    };
    const VkPipelineDynamicStateCreateInfo dynamic = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        /* VERTEX_INPUT_BINDING_STRIDE (last) only with vertex attributes: it requires vkCmdBindVertexBuffers2. */
        .dynamicStateCount = sizeof(dynamic_states) / sizeof(*dynamic_states) - (count ? 0 : 1),
        .pDynamicStates = dynamic_states,
    };
    VkFormat color_formats[BGL_MAX_DRAW_BUFFERS];
    for (uint32_t i = 0; i < key->color_count; ++i) color_formats[i] = (VkFormat)key->color_format[i];
    const VkPipelineRenderingCreateInfo rendering = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = key->color_count, .pColorAttachmentFormats = color_formats,
        .depthAttachmentFormat = key->depth_aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? (VkFormat)key->depth_format : VK_FORMAT_UNDEFINED,
        .stencilAttachmentFormat = key->depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT ? (VkFormat)key->depth_format : VK_FORMAT_UNDEFINED,
    };
    const VkGraphicsPipelineCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rendering,
        .stageCount = stage_count, .pStages = stages, .pVertexInputState = &vertex, .pInputAssemblyState = &assembly,
        .pTessellationState = tessellated ? &tessellation : NULL,
        .pViewportState = &viewport, .pRasterizationState = &raster, .pMultisampleState = &multisample,
        .pDepthStencilState = &depth, .pColorBlendState = &blend, .pDynamicState = &dynamic, .layout = p->layout,
    };
    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult result = dev->vk.CreateGraphicsPipelines(dev->device, dev->pipeline_cache, 1, &info, NULL, &pipeline);
    if (result != VK_SUCCESS) {
        fprintf(stderr, "[GL] program %u: pipeline creation failed (%d)\n", p->name, (int)result);
        return VK_NULL_HANDLE;
    }
    (void)ctx;
    return pipeline;
}

static VkPipeline pipeline_get(BglContext *ctx, BglProgram *p, const BglPipelineKey *key)
{
    const uint64_t hash = key_hash(key, sizeof(*key));
    BglPipelineEntry **bucket = &p->pipelines[hash & 63];
    for (BglPipelineEntry *e = *bucket; e; e = e->next)
        if (e->key_hash == hash && !memcmp(e->key, key, sizeof(*key))) return e->pipeline;
    VkPipeline pipeline = pipeline_create(ctx, p, key);
    if (!pipeline) return VK_NULL_HANDLE;
    BglPipelineEntry *e = calloc(1, sizeof(*e));
    if (!e) return pipeline;
    e->key = malloc(sizeof(*key));
    if (e->key) memcpy(e->key, key, sizeof(*key));
    e->key_size = sizeof(*key);
    e->key_hash = hash;
    e->pipeline = pipeline;
    e->next = *bucket;
    *bucket = e;
    return pipeline;
}

/* ---- Draws ---- */

static int sampler_slot(GLenum type)
{
    switch (type) {
    case GL_SAMPLER_2D_ARRAY: case GL_SAMPLER_2D_ARRAY_SHADOW: case GL_INT_SAMPLER_2D_ARRAY:
    case GL_UNSIGNED_INT_SAMPLER_2D_ARRAY: return 1;
    case GL_SAMPLER_3D: case GL_INT_SAMPLER_3D: case GL_UNSIGNED_INT_SAMPLER_3D: return 2;
    case GL_SAMPLER_CUBE: case GL_SAMPLER_CUBE_SHADOW: case GL_INT_SAMPLER_CUBE: case GL_UNSIGNED_INT_SAMPLER_CUBE: return 3;
    case GL_SAMPLER_2D_MULTISAMPLE: case GL_INT_SAMPLER_2D_MULTISAMPLE: case GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE: return 4;
    case GL_SAMPLER_1D: case GL_SAMPLER_1D_SHADOW: case GL_SAMPLER_1D_ARRAY: return 5;
    case GL_SAMPLER_BUFFER: case GL_INT_SAMPLER_BUFFER: case GL_UNSIGNED_INT_SAMPLER_BUFFER: return 6;
    default: return 0;
    }
}

/* A skipped draw is logged with its reason (the first few times per reason, then every 1000th). */
/* ---- Descriptors (draws and dispatches) ---- */

typedef struct {
    VkDescriptorImageInfo infos[64 * 4];      /* samplers and storage images */
    VkBufferView texel_views[64 * 4];
    uint32_t first[64];                       /* per binding: its first entry in infos / texel_views */
    VkDescriptorBufferInfo buffers[64];       /* storage buffers */
    BglRes *writes[64];                       /* storage buffers and images the operation may write */
    uint32_t write_count;
} BglDescriptors;

/* After the operation's barrier decision: its storage writes count as written in the current interval. */
static void descriptors_wrote(BglContext *ctx, const BglDescriptors *d)
{
    for (uint32_t i = 0; i < d->write_count; ++i) bgl_wrote(ctx, d->writes[i]);
}

/* A 1x1 RGBA8 storage image for image uniforms whose unit has nothing bound. */
static VkImageView dummy_storage_view(BglContext *ctx)
{
    static BglRes *image;
    if (!image) {
        BD12ImageDesc d;
        memset(&d, 0, sizeof(d));
        d.type = VK_IMAGE_TYPE_2D;
        d.format = VK_FORMAT_R8G8B8A8_UNORM;
        d.width = d.height = d.depth_or_layers = d.mip_levels = d.samples = 1;
        d.allow_uav = 1;
        image = bgl_res_image(&d);
        if (!image) return VK_NULL_HANDLE;
    }
    bgl_image_init(ctx, image);
    bgl_ref(ctx, image);
    return bd12_image_view(image->image, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT,
                           0, 1, 0, 1);
}

/* Resolves textures, images and storage buffers and initialises their images: outside a render pass. */
static int descriptors_resolve(BglContext *ctx, BglProgram *p, BglDescriptors *d)
{
    uint32_t count = 0;
    d->write_count = 0;
    /* Uniform blocks: buffers that copies may have written. */
    for (uint32_t k = 0; k < p->block_count; ++k) {
        BglBuffer *ubo = ctx->ubo[p->blocks[k].point].buffer;
        if (ubo) bgl_check(ctx, ubo->storage);
    }
    for (uint32_t b = 0; b < p->binding_count; ++b) {
        d->first[b] = count;
        if (p->bindings[b].kind == BGL_BIND_SSBO) {
            const BglBlock *block = &p->ssbos[p->bindings[b].index];
            VkDescriptorBufferInfo *info = &d->buffers[b];
            BglBuffer *buffer = block->point < BGL_MAX_SSBO ? ctx->ssbo[block->point].buffer : NULL;
            if (buffer && bgl_buffer_ensure(ctx, buffer)) {
                info->buffer = buffer->storage->buffer->buffer;
                info->offset = (VkDeviceSize)ctx->ssbo[block->point].offset;
                info->range = ctx->ssbo[block->point].size > 0 ? (VkDeviceSize)ctx->ssbo[block->point].size
                                                                : VK_WHOLE_SIZE;
                bgl_ref(ctx, buffer->storage);
                bgl_check(ctx, buffer->storage);
                if (d->write_count < 64) d->writes[d->write_count++] = buffer->storage;
            } else {
                static int warned;
                if (warned++ < 8)
                    fprintf(stderr, "[GL] program %u storage block %s reads binding %u: no buffer bound (dummy used)\n",
                            p->name, block->name, block->point);
                info->buffer = g_bgl.dummy_buffer->buffer->buffer;
                info->offset = 0;
                info->range = VK_WHOLE_SIZE;
                bgl_ref(ctx, g_bgl.dummy_buffer);
            }
            continue;
        }
        if (p->bindings[b].kind != BGL_BIND_SAMPLER) continue;
        const BglUniform *u = &p->uniforms[p->bindings[b].index];
        const uint32_t elements = u->array > 16 ? 16 : u->array;
        for (uint32_t e = 0; e < elements && count < 64 * 4; ++e) {
            const GLint unit = u->unit[e];
            if (u->image) {
                VkDescriptorImageInfo *info = &d->infos[count++];
                info->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                info->sampler = VK_NULL_HANDLE;
                BglTexture *texture = unit >= 0 && unit < BGL_MAX_IMAGE_UNITS ? ctx->images[unit].texture : NULL;
                VkImageView view = texture && texture->image
                                       ? bgl_texture_storage_view(texture, (uint32_t)ctx->images[unit].level,
                                                                  ctx->images[unit].layered, ctx->images[unit].layer)
                                       : VK_NULL_HANDLE;
                if (view) {
                    bgl_image_init(ctx, texture->image);
                    bgl_ref(ctx, texture->image);
                    bgl_check(ctx, texture->image);
                    if (d->write_count < 64) d->writes[d->write_count++] = texture->image;
                    info->imageView = view;
                } else {
                    static int warned;
                    if (warned++ < 8)
                        fprintf(stderr, "[GL] program %u image %s[%u] uses image unit %d: %s (dummy used)\n", p->name,
                                u->name, e, unit, texture ? "the texture cannot be a storage image" : "nothing bound");
                    info->imageView = dummy_storage_view(ctx);
                    if (!info->imageView) return 0;
                }
                continue;
            }
            BglTexture *texture = unit >= 0 && unit < BGL_MAX_UNITS ? ctx->units[unit][sampler_slot(u->type)] : NULL;
            if (u->texel_buffer) {
                if (texture && texture->texel_buffer) bgl_check(ctx, texture->texel_buffer->storage);
                VkBufferView view = bgl_texture_buffer_view(ctx, texture);
                if (!view) {
                    view = bd12_buffer_view(g_bgl.dummy_buffer->buffer, VK_FORMAT_R32G32B32A32_SFLOAT, 0, 65536, 0);
                    bgl_ref(ctx, g_bgl.dummy_buffer);
                }
                d->texel_views[count++] = view;
                continue;
            }
            VkDescriptorImageInfo *info = &d->infos[count++];
            info->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            VkImageView view = texture && texture->image ? bgl_texture_view(texture, 1, 0, 0) : VK_NULL_HANDLE;
            if (view) {
                bgl_image_init(ctx, texture->image);
                bgl_ref(ctx, texture->image);
                bgl_check(ctx, texture->image);
                info->imageView = view;
                const BglSamplerState *state = ctx->samplers[unit] ? &ctx->samplers[unit]->state : &texture->sampler;
                info->sampler = bgl_sampler_for(ctx, state, texture);
            } else {
                static int warned;
                if (warned++ < 8)
                    fprintf(stderr, "[GL] program %u sampler %s[%u] reads unit %d: no %s texture bound there (dummy used)\n",
                            p->name, u->name, e, unit, texture ? "complete" : "matching");
                bgl_image_init(ctx, g_bgl.dummy_image);
                bgl_ref(ctx, g_bgl.dummy_image);
                info->imageView = bd12_image_view(g_bgl.dummy_image->image, VK_IMAGE_VIEW_TYPE_2D,
                                                  VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1);
                info->sampler = g_bgl.dummy_sampler;
            }
        }
    }
    return 1;
}

/* Allocates, writes and binds the program's descriptor set (after its pipeline is bound). */
static int descriptors_write(BglContext *ctx, BglProgram *p, BglDescriptors *d, VkPipelineBindPoint bind_point)
{
    if (!p->binding_count) return 1;
    BD12Device *dev = g_bgl.device;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorBufferInfo defaults[BGL_MAX_STAGES], buffers[64];
    bgl_program_upload_defaults(ctx, p, defaults);
    VkWriteDescriptorSet writes[64];
    uint32_t write_count = 0;
    for (uint32_t b = 0; b < p->binding_count; ++b) {
        const BglBinding *binding = &p->bindings[b];
        VkWriteDescriptorSet *w = &writes[write_count];
        memset(w, 0, sizeof(*w));
        w->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w->dstSet = set;
        w->dstBinding = b;
        w->descriptorCount = 1;
        if (binding->kind == BGL_BIND_DEFAULT_UBO) {
            if (!defaults[binding->index].buffer) continue;
            w->descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            w->pBufferInfo = &defaults[binding->index];
        } else if (binding->kind == BGL_BIND_SSBO) {
            w->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w->pBufferInfo = &d->buffers[b];
        } else if (binding->kind == BGL_BIND_UBO) {
            const BglBlock *block = &p->blocks[binding->index];
            VkDescriptorBufferInfo *info = &buffers[b];
            BglBuffer *buffer = ctx->ubo[block->point].buffer;
            if (buffer && bgl_buffer_ensure(ctx, buffer)) {
                info->buffer = buffer->storage->buffer->buffer;
                info->offset = (VkDeviceSize)ctx->ubo[block->point].offset;
                VkDeviceSize range = ctx->ubo[block->point].size > 0 ? (VkDeviceSize)ctx->ubo[block->point].size
                                                                     : buffer->storage->buffer->size - info->offset;
                if (range > 65536) range = 65536;
                info->range = range;
                bgl_ref(ctx, buffer->storage);
            } else {
                info->buffer = g_bgl.dummy_buffer->buffer->buffer;
                info->offset = 0;
                info->range = block->size > 65536 ? 65536 : (block->size ? block->size : 16);
                bgl_ref(ctx, g_bgl.dummy_buffer);
            }
            w->descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            w->pBufferInfo = info;
        } else {
            const BglUniform *u = &p->uniforms[binding->index];
            w->descriptorCount = u->array > 16 ? 16 : u->array;
            if (u->image) {
                w->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                w->pImageInfo = &d->infos[d->first[b]];
            } else if (u->texel_buffer) {
                w->descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
                w->pTexelBufferView = &d->texel_views[d->first[b]];
            } else {
                w->descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                w->pImageInfo = &d->infos[d->first[b]];
            }
        }
        ++write_count;
    }
    /* Identical contents to this program's last set in this command list: bind that set again instead of
     * allocating and writing a new one (most consecutive draws of a program change no binding). */
    uint64_t hash = 1469598103934665603ull;
#define HASH_BYTES(ptr, len) do { const uint8_t *hb = (const uint8_t *)(ptr); \
        for (size_t hi = 0; hi < (size_t)(len); ++hi) { hash ^= hb[hi]; hash *= 1099511628211ull; } } while (0)
    for (uint32_t i = 0; i < write_count; ++i) {
        const VkWriteDescriptorSet *w = &writes[i];
        HASH_BYTES(&w->dstBinding, sizeof(w->dstBinding));
        if (w->pBufferInfo) HASH_BYTES(w->pBufferInfo, sizeof(*w->pBufferInfo) * w->descriptorCount);
        if (w->pImageInfo) HASH_BYTES(w->pImageInfo, sizeof(*w->pImageInfo) * w->descriptorCount);
        if (w->pTexelBufferView) HASH_BYTES(w->pTexelBufferView, sizeof(*w->pTexelBufferView) * w->descriptorCount);
    }
#undef HASH_BYTES
    if (p->set && p->set_stamp == ctx->stamp && p->set_hash == hash) {
        set = p->set;
    } else {
        set = bgl_descriptor_set(ctx, p->set_layout);
        if (!set) return 0;
        for (uint32_t i = 0; i < write_count; ++i) writes[i].dstSet = set;
        dev->vk.UpdateDescriptorSets(dev->device, write_count, writes, 0, NULL);
        p->set = set;
        p->set_stamp = ctx->stamp;
        p->set_hash = hash;
    }
    dev->vk.CmdBindDescriptorSets(ctx->cmd->command_buffer, bind_point, p->layout, 0, 1, &set, 0, NULL);
    return 1;
}

static void draw_skip(const char *reason, const BglProgram *p)
{
    static const char *reasons[32];
    static unsigned counts[32];
    unsigned i = 0;
    while (i < 32 && reasons[i] && reasons[i] != reason) ++i;
    if (i == 32) return;
    reasons[i] = reason;
    const unsigned n = ++counts[i];
    if (n <= 3 || n % 1000 == 0)
        fprintf(stderr, "[GL] draw skipped (%s), program %u, %u so far\n", reason, p ? p->name : 0, n);
}
#define SKIP(reason) do { draw_skip(reason, ctx->program); return 0; } while (0)

/* Everything a draw needs; 0 when it must be skipped. */
static int draw_prepare(BglContext *ctx, GLenum mode, int indexed)
{
    BglProgram *p = ctx->program;
    if (!p || !p->linked) { bgl_set_error(ctx, GL_INVALID_OPERATION); SKIP("no linked program"); }
    VkPrimitiveTopology topo;
    int cls;
    if (!topology(mode, &topo, &cls)) {
        static int warned;
        if (!warned++) fprintf(stderr, "[GL] draw mode 0x%04x is not supported\n", mode);
        SKIP("draw mode");
    }
    if (!bgl_cmd(ctx)) SKIP("command list");
    BglDescriptors desc;
    if (!descriptors_resolve(ctx, p, &desc)) SKIP("descriptor resources");
    for (uint32_t i = 0; i < p->input_count; ++i) {   /* vertex buffers that copies may have written */
        const BglAttrib *a = &ctx->vao->attribs[p->inputs[i].location];
        if (a->enabled && a->buffer) bgl_check(ctx, a->buffer->storage);
    }
    /* Something this draw reads was written since the last barrier, inside an open pass: end it so the next begin
     * barriers first. */
    if (ctx->rendering && ctx->hazard) bgl_end_rendering(ctx);
    if (!bgl_begin_rendering(ctx)) SKIP("render pass (framebuffer)");
    descriptors_wrote(ctx, &desc);
    bgl_stats_pass_draw(ctx, p->name, 1);
    const BglTarget *target = &ctx->target;
    if (ctx->draw_fbo && bgl_trace_texture(ctx->draw_fbo->color[0].texture)) {
        static int traced;
        extern int g_bgl_trace_rearm;
        if (g_bgl_trace_rearm) { traced = 0; g_bgl_trace_rearm = 0; }   /* <dir>/checkidx re-arms this trace */
        if (traced++ < 400)
            fprintf(stderr, "[GLTRACE] draw into tex %u level %d (target %ux%u) program %u mode 0x%04x viewport %d,%d %dx%d "
                            "scissor %d (%d,%d %dx%d) inputs %u\n", ctx->draw_fbo->color[0].texture->name,
                    ctx->draw_fbo->color[0].level, target->width, target->height, p->name, mode, ctx->viewport[0],
                    ctx->viewport[1], ctx->viewport[2], ctx->viewport[3], ctx->scissor_test, ctx->scissor[0],
                    ctx->scissor[1], ctx->scissor[2], ctx->scissor[3], p->input_count);
        if (traced < 400) {
            for (uint32_t k = 0; k < p->block_count; ++k) {
                const BglBlock *block = &p->blocks[k];
                BglBuffer *ubo = ctx->ubo[block->point].buffer;
                if (!ubo || !ubo->storage || !ubo->storage->buffer->cpu) continue;
                const float *f = (const float *)((const uint8_t *)ubo->storage->buffer->cpu + ctx->ubo[block->point].offset);
                fprintf(stderr, "[GLTRACE]   block %s point %u buffer %u offset %lld size %lld busy %d: m0 %.4f %.4f %.4f %.4f "
                                "pad %.5f %.5f mip %d\n", block->name, block->point, ubo->name,
                        (long long)ctx->ubo[block->point].offset, (long long)ctx->ubo[block->point].size,
                        bgl_res_busy(ctx, ubo->storage), f[0], f[5], f[12], f[13], f[32], f[33], ((const int *)f)[34]);
            }
            for (uint32_t k = 0; k < p->uniform_count; ++k) {
                const BglUniform *u = &p->uniforms[k];
                if (!u->opaque || u->texel_buffer) continue;
                const BglTexture *t = u->unit[0] >= 0 && u->unit[0] < BGL_MAX_UNITS ? ctx->units[u->unit[0]][0] : NULL;
                if (t) fprintf(stderr, "[GLTRACE]   sampler %s unit %d -> tex %u %ux%u levels %u defined 0x%x base %d max %d "
                                       "min 0x%04x wrap 0x%04x\n", u->name, u->unit[0], t->name, t->width, t->height,
                               t->levels, t->defined, t->base_level, t->max_level, t->sampler.min_filter, t->sampler.wrap_s);
            }
        }
    }
    /* Pipeline key. */
    BglPipelineKey key;
    memset(&key, 0, sizeof(key));
    key.color_count = target->color_count;
    for (uint32_t i = 0; i < target->color_count; ++i) {
        key.color_format[i] = target->color[i] ? (uint32_t)target->color_format[i] : VK_FORMAT_UNDEFINED;
        const BglBlendState *b = &ctx->blend[i];
        /* GL does not blend integer colour buffers, and Vulkan forbids enabling it for them. */
        key.blend[i][0] = (uint16_t)(b->blend && !g_bgl_dbg_noblend && !format_is_integer(target->color_format[i]));
        key.blend[i][1] = (uint16_t)b->src_rgb; key.blend[i][2] = (uint16_t)b->dst_rgb; key.blend[i][3] = (uint16_t)b->eq_rgb;
        key.blend[i][4] = (uint16_t)b->src_alpha; key.blend[i][5] = (uint16_t)b->dst_alpha; key.blend[i][6] = (uint16_t)b->eq_alpha;
        key.mask[i] = (uint8_t)((b->color_mask[0] ? 1 : 0) | (b->color_mask[1] ? 2 : 0) | (b->color_mask[2] ? 4 : 0) |
                                (b->color_mask[3] ? 8 : 0));
        if (!(p->output_mask & (1u << i))) key.mask[i] = 0;
    }
    /* glEnable(GL_COLOR_LOGIC_OP) + glLogicOp (Minecraft's text-selection highlight inverts with it); it was
     * stored and never applied. BEER_GL_LOGIC_OP=0 ignores it again. */
    static int logic_ops = -1;
    if (logic_ops < 0) { const char *e = getenv("BEER_GL_LOGIC_OP"); logic_ops = !(e && e[0] == '0'); }
    if (logic_ops && ctx->logic_op_enabled && ctx->logic_op >= 0x1500 && ctx->logic_op <= 0x150f && ctx->logic_op != GL_COPY) {
        key.logic_op_enable = 1;
        key.logic_op = (uint16_t)ctx->logic_op;
    }
    key.depth_format = target->depth ? (uint32_t)target->depth_format : 0;
    key.depth_aspect = target->depth ? target->depth_aspect : 0;
    key.topology_class = (uint8_t)cls;
    if (p->modules[BGL_STAGE_TESS_CONTROL] || p->modules[BGL_STAGE_TESS_EVAL]) {
        if (cls != 3) SKIP("tessellation program drawn without GL_PATCHES");
        key.patch_vertices = (uint32_t)(ctx->patch_vertices > 0 ? ctx->patch_vertices : 3);
    } else if (cls == 3) SKIP("GL_PATCHES without tessellation shaders");
    key.polygon_mode = ctx->polygon_mode == GL_LINE ? 1 : ctx->polygon_mode == GL_POINT ? 2 : 0;
    key.depth_clamp = (uint8_t)ctx->depth_clamp;
    BglVao *vao = ctx->vao;
    VkBuffer vb[BGL_MAX_ATTRIBS];
    VkDeviceSize vb_offset[BGL_MAX_ATTRIBS], vb_stride[BGL_MAX_ATTRIBS];
    for (uint32_t i = 0; i < p->input_count; ++i) {
        const uint32_t l = p->inputs[i].location;
        if (l >= BGL_MAX_ATTRIBS) continue;
        const BglAttrib *a = &vao->attribs[l];
        if (a->enabled && a->buffer && bgl_buffer_ensure(ctx, a->buffer)) {
            const VkFormat format = attrib_format(a, p->inputs[i].integer, p, &p->inputs[i]);
            if (format == VK_FORMAT_UNDEFINED) SKIP("vertex format");
            key.attrib_format[l] = (uint32_t)format;
            if (a->divisor) key.attrib_instanced |= 1u << l;
            vb[l] = a->buffer->storage->buffer->buffer;
            vb_offset[l] = (VkDeviceSize)a->offset;
            vb_stride[l] = (VkDeviceSize)a->stride;
            bgl_ref(ctx, a->buffer->storage);
        } else {   /* the constant value, as a 16-byte buffer read with stride 0 */
            BglRes *res;
            VkDeviceSize offset;
            float *value = bgl_upload(ctx, 16, 16, &res, &offset);
            if (!value) SKIP("constant attribute upload");
            memcpy(value, ctx->current_attrib[l], 16);
            key.attrib_format[l] = p->inputs[i].integer ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_SFLOAT;
            vb[l] = res->buffer->buffer;
            vb_offset[l] = offset;
            vb_stride[l] = 0;
        }
    }
    VkPipeline pipeline = pipeline_get(ctx, p, &key);
    if (!pipeline) SKIP("pipeline");
    VkCommandBuffer cb = ctx->cmd->command_buffer;
    BD12Device *dev = g_bgl.device;
    if (ctx->bound_pipeline != pipeline) {
        dev->vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        ctx->bound_pipeline = pipeline;
    }
    /* Descriptors. */
    if (!descriptors_write(ctx, p, &desc, VK_PIPELINE_BIND_POINT_GRAPHICS)) SKIP("descriptor set");
    /* Vertex buffers. */
    for (uint32_t l = 0; l < BGL_MAX_ATTRIBS; ++l)
        if (key.attrib_format[l]) dev->vk.CmdBindVertexBuffers2(cb, l, 1, &vb[l], &vb_offset[l], NULL, &vb_stride[l]);
    /* Dynamic state. */
    const VkViewport vp = { (float)ctx->viewport[0], (float)ctx->viewport[1], (float)ctx->viewport[2],
                            (float)ctx->viewport[3], ctx->depth_range[0], ctx->depth_range[1] };
    if (vp.width <= 0 || vp.height <= 0) SKIP("empty viewport");
    dev->vk.CmdSetViewportWithCount(cb, 1, &vp);
    VkRect2D scissor = { { 0, 0 }, { target->width, target->height } };
    if (ctx->scissor_test) {
        int32_t x0 = ctx->scissor[0] > 0 ? ctx->scissor[0] : 0, y0 = ctx->scissor[1] > 0 ? ctx->scissor[1] : 0;
        int32_t x1 = ctx->scissor[0] + ctx->scissor[2], y1 = ctx->scissor[1] + ctx->scissor[3];
        if (x1 > (int32_t)target->width) x1 = (int32_t)target->width;
        if (y1 > (int32_t)target->height) y1 = (int32_t)target->height;
        if (x1 <= x0 || y1 <= y0) SKIP("empty scissor");
        scissor = (VkRect2D){ { x0, y0 }, { (uint32_t)(x1 - x0), (uint32_t)(y1 - y0) } };
    }
    dev->vk.CmdSetScissorWithCount(cb, 1, &scissor);
    g_bglvk.CmdSetCullMode(cb, !ctx->cull_face || g_bgl_dbg_nocull ? VK_CULL_MODE_NONE : ctx->cull_mode == GL_FRONT ? VK_CULL_MODE_FRONT_BIT
                                              : ctx->cull_mode == GL_FRONT_AND_BACK ? VK_CULL_MODE_FRONT_AND_BACK
                                                                                    : VK_CULL_MODE_BACK_BIT);
    g_bglvk.CmdSetFrontFace(cb, ctx->front_face == GL_CW ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
    dev->vk.CmdSetPrimitiveTopology(cb, topo);
    const int has_depth = target->depth && (target->depth_aspect & VK_IMAGE_ASPECT_DEPTH_BIT);
    g_bglvk.CmdSetDepthTestEnable(cb, has_depth && ctx->depth_test && !g_bgl_dbg_nodepth);
    g_bglvk.CmdSetDepthWriteEnable(cb, has_depth && ctx->depth_test && ctx->depth_mask &&
                                       !(g_bgl_dbg_blend_nodepth && ctx->blend[0].blend));
    g_bglvk.CmdSetDepthCompareOp(cb, compare(ctx->depth_func));
    g_bglvk.CmdSetDepthBiasEnable(cb, ctx->polygon_offset_fill);
    g_bglvk.CmdSetDepthBias(cb, ctx->polygon_offset_units, 0.0f, ctx->polygon_offset_factor);
    const int has_stencil = target->depth && (target->depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT);
    g_bglvk.CmdSetStencilTestEnable(cb, has_stencil && ctx->stencil_test);
    for (int f = 0; f < 2; ++f) {
        const VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
        const BglStencilFace *s = &ctx->stencil[f];
        g_bglvk.CmdSetStencilOp(cb, face, stencil_op(s->fail), stencil_op(s->zpass), stencil_op(s->zfail), compare(s->func));
        g_bglvk.CmdSetStencilCompareMask(cb, face, s->value_mask);
        g_bglvk.CmdSetStencilWriteMask(cb, face, s->write_mask);
        dev->vk.CmdSetStencilReference(cb, face, (uint32_t)s->ref);
    }
    dev->vk.CmdSetBlendConstants(cb, ctx->blend_color);
    const int strip = topo == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP || topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP ||
                      topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    g_bglvk.CmdSetPrimitiveRestartEnable(cb, indexed && strip && (ctx->primitive_restart || ctx->primitive_restart_fixed));
    g_bglvk.CmdSetRasterizerDiscardEnable(cb, ctx->rasterizer_discard);
    return 1;
}

static void draw_arrays(BglContext *ctx, GLenum mode, GLint first, GLsizei count, GLsizei instances, GLuint base_instance)
{
    if (count <= 0 || instances <= 0) return;
    const uint64_t t0 = g_bgl_stats_on > 0 ? bgl_now_ns() : 0;
    g_bgl_stats.draws++;
    if (!draw_prepare(ctx, mode, 0)) return;
    if (t0) g_bgl_stats.draw_ns += bgl_now_ns() - t0;
    g_bgl.device->vk.CmdDraw(ctx->cmd->command_buffer, (uint32_t)count, (uint32_t)instances, (uint32_t)first, base_instance);
    if (g_bgl_dbg_pixel) bgl_debug_pixel_after(ctx, mode, count);
}

/* Binds the index data (element buffer, or client memory uploaded); returns the first index. */
static int bind_indices(BglContext *ctx, GLsizei count, GLenum type, const void *indices, uint32_t *first)
{
    VkIndexType vk_type;
    uint32_t size;
    switch (type) {
    case GL_UNSIGNED_INT: vk_type = VK_INDEX_TYPE_UINT32; size = 4; break;
    case GL_UNSIGNED_SHORT: vk_type = VK_INDEX_TYPE_UINT16; size = 2; break;
    case GL_UNSIGNED_BYTE: vk_type = VK_INDEX_TYPE_UINT16; size = 1; break;
    default: bgl_set_error(ctx, GL_INVALID_ENUM); return 0;
    }
    BglBuffer *elements = ctx->vao->elements;
    const uint8_t *source = NULL;
    if (elements && bgl_buffer_ensure(ctx, elements)) {
        if (size != 1) {
            const VkDeviceSize offset = (VkDeviceSize)(uintptr_t)indices;
            if (offset % size) {   /* unaligned offset: copy through the upload ring */
                source = bgl_buffer_cpu(ctx, elements);
                if (source) source += offset;
            } else {
                g_bgl.device->vk.CmdBindIndexBuffer(ctx->cmd->command_buffer, elements->storage->buffer->buffer, 0, vk_type);
                bgl_ref(ctx, elements->storage);
                *first = (uint32_t)(offset / size);
                return 1;
            }
        } else {
            source = bgl_buffer_cpu(ctx, elements);
            if (source) source += (uintptr_t)indices;
        }
    } else {
        source = indices;   /* client-side indices (compatibility) */
    }
    if (!source) return 0;
    BglRes *res;
    VkDeviceSize offset;
    const uint32_t out_size = size == 1 ? 2 : size;
    uint8_t *dst = bgl_upload(ctx, (VkDeviceSize)count * out_size, 4, &res, &offset);
    if (!dst) return 0;
    if (size == 1) for (GLsizei i = 0; i < count; ++i) ((uint16_t *)dst)[i] = source[i];
    else memcpy(dst, source, (size_t)count * size);
    g_bgl.device->vk.CmdBindIndexBuffer(ctx->cmd->command_buffer, res->buffer->buffer, offset, vk_type);
    *first = 0;
    return 1;
}

static void draw_elements(BglContext *ctx, GLenum mode, GLsizei count, GLenum type, const void *indices,
                          GLsizei instances, GLint base_vertex, GLuint base_instance)
{
    if (count <= 0 || instances <= 0) return;
    if (g_bgl_dbg_checkidx && ctx->blend[0].blend) bgl_debug_check_draw(ctx, count, type, indices, base_vertex);
    if (ctx->vao->elements) bgl_check(ctx, ctx->vao->elements->storage);
    const uint64_t t0 = g_bgl_stats_on > 0 ? bgl_now_ns() : 0;
    g_bgl_stats.draws++;
    if (!draw_prepare(ctx, mode, 1)) return;
    uint32_t first = 0;
    if (!bind_indices(ctx, count, type, indices, &first)) { draw_skip("index binding", ctx->program); return; }
    if (t0) g_bgl_stats.draw_ns += bgl_now_ns() - t0;
    g_bgl.device->vk.CmdDrawIndexed(ctx->cmd->command_buffer, (uint32_t)count, (uint32_t)instances, first, base_vertex,
                                    base_instance);
    if (g_bgl_dbg_pixel) bgl_debug_pixel_after(ctx, mode, count);
}

void BGL_MS bgl_glDrawArrays(GLenum mode, GLint first, GLsizei count)
{ BGL_CTX(ctx); draw_arrays(ctx, mode, first, count, 1, 0); }
void BGL_MS bgl_glDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei instances)
{ BGL_CTX(ctx); draw_arrays(ctx, mode, first, count, instances, 0); }
void BGL_MS bgl_glDrawArraysInstancedBaseInstance(GLenum mode, GLint first, GLsizei count, GLsizei instances, GLuint base)
{ BGL_CTX(ctx); draw_arrays(ctx, mode, first, count, instances, base); }
void BGL_MS bgl_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices)
{ BGL_CTX(ctx); draw_elements(ctx, mode, count, type, indices, 1, 0, 0); }
void BGL_MS bgl_glDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type, const void *indices, GLsizei instances)
{ BGL_CTX(ctx); draw_elements(ctx, mode, count, type, indices, instances, 0, 0); }
void BGL_MS bgl_glDrawElementsBaseVertex(GLenum mode, GLsizei count, GLenum type, const void *indices, GLint base_vertex)
{ BGL_CTX(ctx); draw_elements(ctx, mode, count, type, indices, 1, base_vertex, 0); }
void BGL_MS bgl_glDrawElementsInstancedBaseVertex(GLenum mode, GLsizei count, GLenum type, const void *indices,
                                                  GLsizei instances, GLint base_vertex)
{ BGL_CTX(ctx); draw_elements(ctx, mode, count, type, indices, instances, base_vertex, 0); }
void BGL_MS bgl_glDrawElementsInstancedBaseVertexBaseInstance(GLenum mode, GLsizei count, GLenum type,
                                                              const void *indices, GLsizei instances, GLint base_vertex,
                                                              GLuint base_instance)
{ BGL_CTX(ctx); draw_elements(ctx, mode, count, type, indices, instances, base_vertex, base_instance); }
void BGL_MS bgl_glDrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void *indices)
{ BGL_CTX(ctx); (void)start; (void)end; draw_elements(ctx, mode, count, type, indices, 1, 0, 0); }
void BGL_MS bgl_glDrawRangeElementsBaseVertex(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type,
                                              const void *indices, GLint base_vertex)
{ BGL_CTX(ctx); (void)start; (void)end; draw_elements(ctx, mode, count, type, indices, 1, base_vertex, 0); }

void BGL_MS bgl_glMultiDrawArrays(GLenum mode, const GLint *first, const GLsizei *count, GLsizei drawcount)
{
    BGL_CTX(ctx);
    for (GLsizei i = 0; i < drawcount; ++i) draw_arrays(ctx, mode, first[i], count[i], 1, 0);
}

static int multi_draw_fast(BglContext *ctx, GLenum mode, const GLsizei *count, GLenum type, const void *const *indices,
                           GLsizei drawcount, const GLint *base_vertex);
void BGL_MS bgl_glMultiDrawElements(GLenum mode, const GLsizei *count, GLenum type, const void *const *indices,
                                    GLsizei drawcount)
{
    BGL_CTX(ctx);
    if (drawcount > 1 && multi_draw_fast(ctx, mode, count, type, indices, drawcount, NULL)) return;
    for (GLsizei i = 0; i < drawcount; ++i) draw_elements(ctx, mode, count[i], type, indices[i], 1, 0, 0);
}

/* Multi-draws share every piece of state: one draw_prepare (pipeline, descriptors, uniforms, dynamic state) and one
 * index-buffer bind, then a vkCmdDrawIndexed per sub-draw. Sodium submits its terrain this way (thousands of
 * sub-draws per frame); preparing each like a separate draw was most of Beer's CPU time. Falls back to separate draws
 * for client-side, byte or unaligned indices. */
static int multi_draw_fast(BglContext *ctx, GLenum mode, const GLsizei *count, GLenum type, const void *const *indices,
                           GLsizei drawcount, const GLint *base_vertex)
{
    const uint32_t size = type == GL_UNSIGNED_INT ? 4 : type == GL_UNSIGNED_SHORT ? 2 : 0;
    BglBuffer *elements = ctx->vao->elements;
    if (!size || !elements || g_bgl_dbg_checkidx || g_bgl_dbg_pixel) return 0;
    for (GLsizei i = 0; i < drawcount; ++i) if ((uintptr_t)indices[i] % size) return 0;
    if (!bgl_buffer_ensure(ctx, elements)) return 0;
    bgl_check(ctx, elements->storage);
    const uint64_t t0 = g_bgl_stats_on > 0 ? bgl_now_ns() : 0;
    if (!draw_prepare(ctx, mode, 1)) return 1;
    VkCommandBuffer cb = ctx->cmd->command_buffer;
    g_bgl.device->vk.CmdBindIndexBuffer(cb, elements->storage->buffer->buffer, 0,
                                        size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
    bgl_ref(ctx, elements->storage);
    for (GLsizei i = 0; i < drawcount; ++i) {
        if (count[i] <= 0) continue;
        g_bgl.device->vk.CmdDrawIndexed(cb, (uint32_t)count[i], 1, (uint32_t)((uintptr_t)indices[i] / size),
                                        base_vertex ? base_vertex[i] : 0, 0);
        g_bgl_stats.draws++;
    }
    if (t0) g_bgl_stats.draw_ns += bgl_now_ns() - t0;
    return 1;
}

void BGL_MS bgl_glMultiDrawElementsBaseVertex(GLenum mode, const GLsizei *count, GLenum type, const void *const *indices,
                                              GLsizei drawcount, const GLint *base_vertex)
{
    BGL_CTX(ctx);
    if (drawcount > 1 && multi_draw_fast(ctx, mode, count, type, indices, drawcount, base_vertex)) return;
    for (GLsizei i = 0; i < drawcount; ++i) draw_elements(ctx, mode, count[i], type, indices[i], 1, base_vertex[i], 0);
}

/* ---- Compute ---- */

/* Binds the current compute program and its descriptors outside any render pass; 0 when it cannot run. */
static int dispatch_prepare(BglContext *ctx)
{
    BglProgram *p = ctx->program;
    if (!p || !p->linked || !p->compute_pipeline) { bgl_set_error(ctx, GL_INVALID_OPERATION); return 0; }
    if (!bgl_cmd(ctx)) return 0;
    bgl_end_rendering(ctx);
    BglDescriptors desc;
    if (!descriptors_resolve(ctx, p, &desc)) return 0;
    { extern int g_bgl_barrier_why; g_bgl_barrier_why = 4; }
    bgl_sync(ctx);                                /* barrier only when the dispatch touches fresh writes */
    descriptors_wrote(ctx, &desc);
    g_bgl.device->vk.CmdBindPipeline(ctx->cmd->command_buffer, VK_PIPELINE_BIND_POINT_COMPUTE, p->compute_pipeline);
    if (!descriptors_write(ctx, p, &desc, VK_PIPELINE_BIND_POINT_COMPUTE)) return 0;
    return 1;
}

void BGL_MS bgl_glDispatchCompute(GLuint x, GLuint y, GLuint z)
{
    BGL_CTX(ctx);
    if (!x || !y || !z) return;
    g_bgl_stats.dispatches++;
    if (!dispatch_prepare(ctx)) return;
    g_bgl.device->vk.CmdDispatch(ctx->cmd->command_buffer, x, y, z);
}

void BGL_MS bgl_glDispatchComputeIndirect(GLintptr offset)
{
    BGL_CTX(ctx);
    BglBuffer *buffer = ctx->dispatch_indirect;
    if (!buffer || offset < 0 || (offset & 3) || offset + 12 > buffer->size) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    if (!bgl_buffer_ensure(ctx, buffer) || !dispatch_prepare(ctx)) return;
    g_bgl.device->vk.CmdDispatchIndirect(ctx->cmd->command_buffer, buffer->storage->buffer->buffer, (VkDeviceSize)offset);
    bgl_ref(ctx, buffer->storage);
}

/* Every draw, dispatch and copy is already separated by a full barrier once the render pass ends; writes made
 * inside a render pass (image stores and storage writes from fragment shaders) need the pass to end first. */
void BGL_MS bgl_glMemoryBarrier(GLbitfield barriers)
{
    BGL_CTX(ctx);
    (void)barriers;
    if (ctx->rendering) bgl_end_rendering(ctx);
    ctx->barrier_pending = 1;
    ctx->hazard = 1;   /* conservative: the next operation barriers */
}

void BGL_MS bgl_glMemoryBarrierByRegion(GLbitfield barriers) { bgl_glMemoryBarrier(barriers); }

void BGL_MS bgl_glPatchParameteri(GLenum pname, GLint value)
{
    BGL_CTX(ctx);
    if (pname != GL_PATCH_VERTICES || value <= 0 || value > 32) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    ctx->patch_vertices = value;
}

void BGL_MS bgl_glPatchParameterfv(GLenum pname, const GLfloat *values) { (void)pname; (void)values; }
