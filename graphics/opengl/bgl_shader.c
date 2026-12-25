/* Beer OpenGL (BGL): shaders and programs.
 *
 * GLSL is compiled to SPIR-V by libshaderc (dlopen) with Vulkan rules relaxed: loose uniforms become each stage's
 * gl_DefaultUniformBlock, bindings and locations are assigned automatically, gl_VertexID maps onto gl_VertexIndex.
 * Vertex shaders are wrapped so clip-space z is remapped from GL's [-w, w] to Vulkan's [0, w].
 *
 * Linking reflects every stage's SPIR-V and renumbers its descriptor bindings program-wide (patching the Binding
 * literals): one binding per stage default block, one per uniform block name, one per sampler name; vertex input
 * locations take glBindAttribLocation's assignments. glUniform* writes CPU copies of the default blocks, uploaded
 * at draw time when they changed. */
#include "bgl_internal.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- libshaderc ---- */

typedef struct {
    void *(*compiler_initialize)(void);
    void *(*options_initialize)(void);
    void (*set_target_env)(void *, int, uint32_t);
    void (*set_relaxed)(void *, int);
    void (*set_auto_bind)(void *, int);
    void (*set_auto_map)(void *, int);
    void (*set_optimization)(void *, int);
    void (*set_debug_info)(void *);
    void *(*options_clone)(void *);
    void *(*compile)(void *, const char *, size_t, int, const char *, const char *, void *);
    int (*status)(void *);
    const char *(*error)(void *);
    size_t (*length)(void *);
    const char *(*bytes)(void *);
    void (*release)(void *);
    void *compiler, *options, *options_opt;   /* options_opt: performance passes, names kept as debug info */
    pthread_mutex_t lock;
    int state;   /* 0 untried, 1 ready, -1 unavailable */
} Shaderc;

static Shaderc g_sc = { .lock = PTHREAD_MUTEX_INITIALIZER };

static int shaderc_ready(void)
{
    if (g_sc.state) return g_sc.state > 0;
    void *lib = dlopen("libshaderc.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = dlopen("libshaderc_shared.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "[GL] libshaderc.so.1 not found: GLSL shaders cannot be compiled (install libshaderc1)\n");
        g_sc.state = -1;
        return 0;
    }
#define SYM(field, name) *(void **)&g_sc.field = dlsym(lib, name)
    SYM(compiler_initialize, "shaderc_compiler_initialize");
    SYM(options_initialize, "shaderc_compile_options_initialize");
    SYM(set_target_env, "shaderc_compile_options_set_target_env");
    SYM(set_relaxed, "shaderc_compile_options_set_vulkan_rules_relaxed");
    SYM(set_auto_bind, "shaderc_compile_options_set_auto_bind_uniforms");
    SYM(set_auto_map, "shaderc_compile_options_set_auto_map_locations");
    SYM(set_optimization, "shaderc_compile_options_set_optimization_level");
    SYM(set_debug_info, "shaderc_compile_options_set_generate_debug_info");
    SYM(options_clone, "shaderc_compile_options_clone");
    SYM(compile, "shaderc_compile_into_spv");
    SYM(status, "shaderc_result_get_compilation_status");
    SYM(error, "shaderc_result_get_error_message");
    SYM(length, "shaderc_result_get_length");
    SYM(bytes, "shaderc_result_get_bytes");
    SYM(release, "shaderc_result_release");
#undef SYM
    if (!g_sc.compiler_initialize || !g_sc.options_initialize || !g_sc.set_relaxed || !g_sc.compile || !g_sc.release) {
        fprintf(stderr, "[GL] libshaderc lacks the relaxed Vulkan rules: GLSL shaders cannot be compiled\n");
        g_sc.state = -1;
        return 0;
    }
    g_sc.compiler = g_sc.compiler_initialize();
    g_sc.options = g_sc.options_initialize();
    g_sc.set_target_env(g_sc.options, 0 /* vulkan */, (1u << 22) | (2u << 12) /* 1.2 */);
    g_sc.set_relaxed(g_sc.options, 1);
    g_sc.set_auto_bind(g_sc.options, 1);
    g_sc.set_auto_map(g_sc.options, 1);
    /* No spirv-opt passes: they strip the OpName debug names reflection matches varyings and uniforms by (the driver
     * optimises anyway). */
    if (g_sc.set_optimization) g_sc.set_optimization(g_sc.options, 0 /* zero */);
    /* The optimised variant keeps OpName through debug info (BEER_GL_SPIRV_OPT=1, or <BEER_GL_DUMP_DIR>/spirvopt
     * at compile time, so a shaderpack reload can compare both). */
    if (g_sc.options_clone && g_sc.set_debug_info && g_sc.set_optimization) {
        g_sc.options_opt = g_sc.options_clone(g_sc.options);
        if (g_sc.options_opt) {
            g_sc.set_optimization(g_sc.options_opt, 2 /* performance */);
            g_sc.set_debug_info(g_sc.options_opt);
        }
    }
    g_sc.state = 1;
    return 1;
}

/* ---- Objects ---- */

static void *object_get(BglContext *ctx, GLuint name) { return bgl_name_get(&ctx->objects->programs, name); }

static BglShader *shader_get(BglContext *ctx, GLuint name)
{
    BglShader *s = object_get(ctx, name);
    if (!s) { bgl_set_error(ctx, GL_INVALID_VALUE); return NULL; }
    if (s->is_program) { bgl_set_error(ctx, GL_INVALID_OPERATION); return NULL; }
    return s;
}

static BglProgram *program_get(BglContext *ctx, GLuint name)
{
    BglProgram *p = object_get(ctx, name);
    if (!p) { bgl_set_error(ctx, GL_INVALID_VALUE); return NULL; }
    if (!p->is_program) { bgl_set_error(ctx, GL_INVALID_OPERATION); return NULL; }
    return p;
}

static void code_free(BglStageCode *code)
{
    free(code->spirv); free(code->uniforms); free(code->blocks); free(code->ssbos); free(code->inputs); free(code->varyings);
    free(code->vin); free(code->vout);
    memset(code, 0, sizeof(*code));
}

static void shader_free(BglShader *s)
{
    code_free(&s->code);
    free(s->source); free(s->log); free(s);
}

GLuint BGL_MS bgl_glCreateShader(GLenum type)
{
    BGL_CTXV(ctx, 0);
    int stage;
    switch (type) {
    case GL_VERTEX_SHADER: stage = BGL_STAGE_VERTEX; break;
    case GL_FRAGMENT_SHADER: stage = BGL_STAGE_FRAGMENT; break;
    case GL_GEOMETRY_SHADER: stage = BGL_STAGE_GEOMETRY; break;
    case GL_COMPUTE_SHADER: stage = BGL_STAGE_COMPUTE; break;
    case GL_TESS_CONTROL_SHADER: stage = BGL_STAGE_TESS_CONTROL; break;
    case GL_TESS_EVALUATION_SHADER: stage = BGL_STAGE_TESS_EVAL; break;
    default: bgl_set_error(ctx, GL_INVALID_ENUM); return 0;
    }
    BglShader *s = calloc(1, sizeof(*s));
    if (!s) return 0;
    s->type = type;
    s->stage = stage;
    pthread_mutex_lock(&ctx->objects->lock);
    s->name = bgl_name_alloc(&ctx->objects->programs, s);
    pthread_mutex_unlock(&ctx->objects->lock);
    return s->name;
}

void BGL_MS bgl_glShaderSource(GLuint name, GLsizei count, const GLchar *const *strings, const GLint *lengths)
{
    BGL_CTX(ctx);
    BglShader *s = shader_get(ctx, name);
    if (!s || count < 0) return;
    size_t total = 1;
    for (GLsizei i = 0; i < count; ++i)
        total += lengths && lengths[i] >= 0 ? (size_t)lengths[i] : (strings[i] ? strlen(strings[i]) : 0);
    char *text = malloc(total);
    if (!text) { bgl_set_error(ctx, GL_OUT_OF_MEMORY); return; }
    size_t at = 0;
    for (GLsizei i = 0; i < count; ++i) {
        if (!strings[i]) continue;
        const size_t n = lengths && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]);
        memcpy(text + at, strings[i], n);
        at += n;
    }
    text[at] = 0;
    free(s->source);
    s->source = text;
}

/* Identifiers OpenGL GLSL allows but Vulkan GLSL reserves as type keywords (a Minecraft shader names a function
 * parameter `sampler`): renamed as whole words. */
static char *rename_reserved(char *source)
{
    static const char *const reserved[] = { "sampler", "samplerShadow" };
    for (size_t r = 0; r < sizeof(reserved) / sizeof(*reserved); ++r) {
        const size_t n = strlen(reserved[r]);
        size_t hits = 0;
        for (const char *p = strstr(source, reserved[r]); p; p = strstr(p + n, reserved[r])) ++hits;
        if (!hits) continue;
        char *out = malloc(strlen(source) + hits * 8 + 1);
        if (!out) return source;
        char *o = out;
        const char *s = source;
        for (const char *p = strstr(s, reserved[r]); p; p = strstr(s, reserved[r])) {
            const int word_start = p == source || !(p[-1] == '_' || (p[-1] >= '0' && p[-1] <= '9') ||
                                                    (p[-1] >= 'a' && p[-1] <= 'z') || (p[-1] >= 'A' && p[-1] <= 'Z'));
            const char e = p[n];
            const int word_end = !(e == '_' || (e >= '0' && e <= '9') || (e >= 'a' && e <= 'z') || (e >= 'A' && e <= 'Z'));
            memcpy(o, s, (size_t)(p - s));
            o += p - s;
            if (word_start && word_end) { memcpy(o, "bgl_", 4); o += 4; }
            memcpy(o, p, n);
            o += n;
            s = p + n;
        }
        strcpy(o, s);
        free(source);
        source = out;
    }
    return source;
}

static int ident_char(char c)
{
    return c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/* Precision qualifiers mean nothing in desktop GLSL and drivers ignore them, but glslang rejects overloads whose
 * parameters differ only in precision (Bliss: "overloaded functions must have the same parameter precision
 * qualifiers"). Blank `precision ...;` statements and every highp/mediump/lowp, in place. */
static void strip_precision(char *source)
{
    static const char *const words[] = { "precision", "highp", "mediump", "lowp" };
    for (size_t w = 0; w < sizeof(words) / sizeof(*words); ++w) {
        const size_t n = strlen(words[w]);
        for (char *p = strstr(source, words[w]); p; p = strstr(p + 1, words[w])) {
            if ((p > source && ident_char(p[-1])) || ident_char(p[n])) continue;
            char *end = p + n;
            if (w == 0) {               /* a `precision <qualifier> <type>;` statement, not the word in a comment */
                const char *q = end;
                while (*q == ' ' || *q == '\t') ++q;
                if (strncmp(q, "highp", 5) && strncmp(q, "mediump", 7) && strncmp(q, "lowp", 4)) continue;
                end = strchr(p, ';');
                if (!end || memchr(p, '\n', (size_t)(end - p))) continue;
                ++end;
            }
            memset(p, ' ', (size_t)(end - p));
        }
    }
}

/* Shaderpacks written against lenient drivers define their own versions of built-in math functions (Bliss:
 * `float tanh(float x)`); glslang rejects redefining a built-in ("overloaded functions must have the same parameter
 * precision qualifiers"). These compute the same thing as the built-in, so the definition (or prototype) is blanked
 * and calls reach the built-in. */
static void drop_builtin_redefinitions(char *source)
{
    static const char *const names[] = { "tanh", "sinh", "cosh", "asinh", "acosh", "atanh", "round", "roundEven",
                                         "trunc", "fma" };
    static const char *const types[] = { "float", "vec2", "vec3", "vec4", "double" };
    for (size_t n = 0; n < sizeof(names) / sizeof(*names); ++n) {
        const size_t len = strlen(names[n]);
        for (char *p = strstr(source, names[n]); p; p = strstr(p + 1, names[n])) {
            if ((p > source && ident_char(p[-1])) || ident_char(p[len])) continue;
            char *q = p + len;
            while (*q == ' ' || *q == '\t') ++q;
            if (*q != '(') continue;
            /* A return type right before it, at the start of a line: a declaration, not a call. */
            char *t = p;
            while (t > source && (t[-1] == ' ' || t[-1] == '\t')) --t;
            char *type_end = t;
            while (t > source && ident_char(t[-1])) --t;
            int is_type = 0;
            for (size_t k = 0; k < sizeof(types) / sizeof(*types); ++k)
                is_type |= (size_t)(type_end - t) == strlen(types[k]) && !strncmp(t, types[k], strlen(types[k]));
            char *line = t;
            while (line > source && (line[-1] == ' ' || line[-1] == '\t')) --line;
            if (!is_type || !(line == source || line[-1] == '\n')) continue;
            char *close = strchr(q, ')');
            if (!close) continue;
            char *after = close + 1;
            while (*after == ' ' || *after == '\t' || *after == '\n' || *after == '\r') ++after;
            char *end;
            if (*after == ';') end = after + 1;                         /* a prototype */
            else if (*after == '{') {                                   /* a definition: to the matching brace */
                int depth = 0;
                for (end = after; *end; ++end) {
                    if (*end == '{') ++depth;
                    else if (*end == '}' && --depth == 0) { ++end; break; }
                }
                if (depth) continue;
            } else continue;
            for (char *c = t; c < end; ++c) if (*c != '\n') *c = ' ';  /* keep line numbers */
            p = end - 1;
        }
    }
}

/* Vertex shaders: rename the user's main and wrap it, remapping clip-space z to Vulkan's range. */
static char *wrap_vertex_source(const char *source)
{
    const char *hit = NULL;
    for (const char *p = strstr(source, "main"); p; p = strstr(p + 4, "main")) {
        const char *before = p;
        while (before > source && (before[-1] == ' ' || before[-1] == '\t' || before[-1] == '\n' || before[-1] == '\r'))
            --before;
        const char *after = p + 4;
        while (*after == ' ' || *after == '\t' || *after == '\n' || *after == '\r') ++after;
        if (*after == '(' && before - source >= 4 && !strncmp(before - 4, "void", 4) &&
            (before - 4 == source || !((before[-5] >= 'a' && before[-5] <= 'z') || (before[-5] >= 'A' && before[-5] <= 'Z') ||
                                       (before[-5] >= '0' && before[-5] <= '9') || before[-5] == '_'))) {
            hit = p;
            break;
        }
    }
    if (!hit) return strdup(source);
    static const char tail[] =
        "\nvoid main() { bgl_user_main(); gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5; }\n";
    const size_t length = strlen(source);
    char *out = malloc(length + sizeof(tail) + 16);
    if (!out) return NULL;
    const size_t head = (size_t)(hit - source);
    memcpy(out, source, head);
    memcpy(out + head, "bgl_user_main", 13);
    strcpy(out + head + 13, hit + 4);
    strcat(out, tail);
    return out;
}

/* ---- SPIR-V reflection ---- */

typedef struct {
    uint16_t op;
    uint32_t a, b, c, d, e, f;
    uint32_t *members;
    uint32_t member_count;
} SpvType;

typedef struct {
    uint32_t bound;
    SpvType *types;
    const char **names;
    uint32_t *constants;
    uint32_t *binding_word, *location_word, *array_stride, *builtin, *block;
    struct { uint32_t id, member; const char *name; uint32_t offset, matrix_stride; int has_offset; } *members;
    uint32_t member_count, member_capacity;
} Spv;

static void *member_entry(Spv *s, uint32_t id, uint32_t member)
{
    for (uint32_t i = 0; i < s->member_count; ++i)
        if (s->members[i].id == id && s->members[i].member == member) return &s->members[i];
    if (s->member_count == s->member_capacity) {
        const uint32_t capacity = s->member_capacity ? s->member_capacity * 2 : 64;
        void *grown = realloc(s->members, capacity * sizeof(*s->members));
        if (!grown) return NULL;
        s->members = grown;
        s->member_capacity = capacity;
    }
    memset(&s->members[s->member_count], 0, sizeof(*s->members));
    s->members[s->member_count].id = id;
    s->members[s->member_count].member = member;
    return &s->members[s->member_count++];
}

static void spv_free(Spv *s)
{
    if (s->types) for (uint32_t i = 0; i < s->bound; ++i) free(s->types[i].members);
    free(s->types); free(s->names); free(s->constants); free(s->binding_word); free(s->location_word);
    free(s->array_stride); free(s->builtin); free(s->block); free(s->members);
}

static int spv_parse(Spv *s, const uint32_t *w, size_t n)
{
    memset(s, 0, sizeof(*s));
    if (n < 5 || w[0] != 0x07230203u) return 0;
    s->bound = w[3];
    const uint32_t bound = s->bound;
    s->types = calloc(bound, sizeof(*s->types));
    s->names = calloc(bound, sizeof(*s->names));
    s->constants = calloc(bound, sizeof(*s->constants));
    s->binding_word = calloc(bound, sizeof(uint32_t));
    s->location_word = calloc(bound, sizeof(uint32_t));
    s->array_stride = calloc(bound, sizeof(uint32_t));
    s->builtin = calloc(bound, sizeof(uint32_t));
    s->block = calloc(bound, sizeof(uint32_t));
    if (!s->types || !s->names || !s->constants || !s->binding_word || !s->location_word || !s->array_stride ||
        !s->builtin || !s->block)
        return 0;
    for (size_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xffff, count = w[i] >> 16;
        if (!count || i + count > n) return 0;
        const uint32_t *x = &w[i];
        switch (op) {
        case 5: if (x[1] < bound) s->names[x[1]] = (const char *)&x[2]; break;                 /* OpName */
        case 6: { void *m = member_entry(s, x[1], x[2]); if (m) ((typeof(s->members))m)->name = (const char *)&x[3]; break; }
        case 71:                                                                                /* OpDecorate */
            if (x[1] >= bound) break;
            if (x[2] == 33) s->binding_word[x[1]] = (uint32_t)(i + 3);
            else if (x[2] == 30) s->location_word[x[1]] = (uint32_t)(i + 3);
            else if (x[2] == 6) s->array_stride[x[1]] = x[3];
            else if (x[2] == 11) s->builtin[x[1]] = 1;
            else if (x[2] == 2 || x[2] == 3) s->block[x[1]] = x[2];   /* Block 2, BufferBlock 3 (storage) */
            break;
        case 72: {                                                                              /* OpMemberDecorate */
            if (x[3] != 35 && x[3] != 7 && x[3] != 11) break;
            void *mv = member_entry(s, x[1], x[2]);
            if (!mv) break;
            typeof(s->members) m = mv;
            if (x[3] == 35) { m->offset = x[4]; m->has_offset = 1; }
            else if (x[3] == 7) m->matrix_stride = x[4];
            else if (x[3] == 11 && x[1] < bound) s->builtin[x[1]] = 1;
            break;
        }
        case 20: case 21: case 22: case 23: case 24: case 25: case 26: case 27: case 28: case 29: case 30: case 32: {
            const uint32_t id = op == 32 ? x[1] : x[1];
            if (id >= bound) break;
            SpvType *t = &s->types[id];
            t->op = (uint16_t)op;
            if (op == 30) {
                t->member_count = count - 2;
                t->members = malloc(t->member_count * sizeof(uint32_t) + 1);
                if (t->members) memcpy(t->members, &x[2], t->member_count * sizeof(uint32_t));
            } else {
                t->a = count > 2 ? x[2] : 0;
                t->b = count > 3 ? x[3] : 0;
                t->c = count > 4 ? x[4] : 0;
                t->d = count > 5 ? x[5] : 0;
                t->e = count > 6 ? x[6] : 0;
                t->f = count > 7 ? x[7] : 0;   /* OpTypeImage: Sampled (2 = storage image) */
            }
            break;
        }
        case 43: if (x[2] < bound) s->constants[x[2]] = x[3]; break;                            /* OpConstant */
        default: break;
        }
        i += count;
    }
    return 1;
}

/* GL type of a scalar/vector/matrix type; components and whether integer. */
static GLenum gl_type(const Spv *s, uint32_t id, uint32_t *components, int *integer, uint32_t *columns)
{
    const SpvType *t = &s->types[id];
    *components = 1; *integer = 0; *columns = 1;
    uint32_t scalar = id, n = 1, cols = 0;
    if (t->op == 24) { cols = t->b; scalar = s->types[t->a].a; n = s->types[t->a].b; }
    else if (t->op == 23) { scalar = t->a; n = t->b; }
    const SpvType *st = &s->types[scalar];
    if (cols) {
        *components = n; *columns = cols;
        static const GLenum mats[3][3] = {
            { GL_FLOAT_MAT2, GL_FLOAT_MAT2x3, GL_FLOAT_MAT2x4 },
            { GL_FLOAT_MAT3x2, GL_FLOAT_MAT3, GL_FLOAT_MAT3x4 },
            { GL_FLOAT_MAT4x2, GL_FLOAT_MAT4x3, GL_FLOAT_MAT4 },
        };
        return cols >= 2 && cols <= 4 && n >= 2 && n <= 4 ? mats[cols - 2][n - 2] : GL_FLOAT_MAT4;
    }
    *components = n;
    if (st->op == 22) {
        static const GLenum f[] = { GL_FLOAT, GL_FLOAT_VEC2, GL_FLOAT_VEC3, GL_FLOAT_VEC4 };
        return f[n - 1];
    }
    if (st->op == 20) {
        static const GLenum b[] = { GL_BOOL, GL_BOOL_VEC2, GL_BOOL_VEC3, GL_BOOL_VEC4 };
        *integer = 1;
        return b[n - 1];
    }
    *integer = 1;
    if (st->op == 21 && st->b) {
        static const GLenum i[] = { GL_INT, GL_INT_VEC2, GL_INT_VEC3, GL_INT_VEC4 };
        return i[n - 1];
    }
    static const GLenum u[] = { GL_UNSIGNED_INT, GL_UNSIGNED_INT_VEC2, GL_UNSIGNED_INT_VEC3, GL_UNSIGNED_INT_VEC4 };
    return u[n - 1];
}

/* GL sampler type of an OpTypeSampledImage. */
static GLenum sampler_type(const Spv *s, uint32_t id)
{
    const SpvType *image = &s->types[s->types[id].a];
    const uint32_t dim = image->b, depth = image->c, arrayed = image->d, ms = image->e;
    const SpvType *sampled = &s->types[image->a];
    const int integer = sampled->op == 21, is_signed = integer && sampled->b;
    if (dim == 5) return integer ? (is_signed ? GL_INT_SAMPLER_BUFFER : GL_UNSIGNED_INT_SAMPLER_BUFFER) : GL_SAMPLER_BUFFER;
    if (dim == 3) return depth == 1 ? GL_SAMPLER_CUBE_SHADOW : integer ? (is_signed ? GL_INT_SAMPLER_CUBE : GL_UNSIGNED_INT_SAMPLER_CUBE) : GL_SAMPLER_CUBE;
    if (dim == 2) return integer ? (is_signed ? GL_INT_SAMPLER_3D : GL_UNSIGNED_INT_SAMPLER_3D) : GL_SAMPLER_3D;
    if (dim == 0) return arrayed ? GL_SAMPLER_1D_ARRAY : depth == 1 ? GL_SAMPLER_1D_SHADOW : GL_SAMPLER_1D;
    if (ms) return arrayed ? GL_SAMPLER_2D_MULTISAMPLE_ARRAY : integer ? (is_signed ? GL_INT_SAMPLER_2D_MULTISAMPLE : GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE) : GL_SAMPLER_2D_MULTISAMPLE;
    if (arrayed) return depth == 1 ? GL_SAMPLER_2D_ARRAY_SHADOW : integer ? (is_signed ? GL_INT_SAMPLER_2D_ARRAY : GL_UNSIGNED_INT_SAMPLER_2D_ARRAY) : GL_SAMPLER_2D_ARRAY;
    return depth == 1 ? GL_SAMPLER_2D_SHADOW : integer ? (is_signed ? GL_INT_SAMPLER_2D : GL_UNSIGNED_INT_SAMPLER_2D) : GL_SAMPLER_2D;
}

/* GL image type of a storage OpTypeImage. */
static GLenum image_type(const Spv *s, uint32_t id)
{
    const SpvType *image = &s->types[id];
    const uint32_t dim = image->b, arrayed = image->d;
    const SpvType *sampled = &s->types[image->a];
    const int k = sampled->op != 21 ? 0 : sampled->b ? 1 : 2;   /* float, int, uint */
    static const GLenum d2[] = { GL_IMAGE_2D, GL_INT_IMAGE_2D, GL_UNSIGNED_INT_IMAGE_2D };
    static const GLenum d2a[] = { GL_IMAGE_2D_ARRAY, GL_INT_IMAGE_2D_ARRAY, GL_UNSIGNED_INT_IMAGE_2D_ARRAY };
    static const GLenum d3[] = { GL_IMAGE_3D, GL_INT_IMAGE_3D, GL_UNSIGNED_INT_IMAGE_3D };
    static const GLenum d1[] = { GL_IMAGE_1D, GL_INT_IMAGE_1D, GL_UNSIGNED_INT_IMAGE_1D };
    static const GLenum cube[] = { GL_IMAGE_CUBE, GL_INT_IMAGE_CUBE, GL_UNSIGNED_INT_IMAGE_CUBE };
    static const GLenum buf[] = { GL_IMAGE_BUFFER, GL_INT_IMAGE_BUFFER, GL_UNSIGNED_INT_IMAGE_BUFFER };
    if (dim == 2) return d3[k];
    if (dim == 0) return d1[k];
    if (dim == 3) return cube[k];
    if (dim == 5) return buf[k];
    return arrayed ? d2a[k] : d2[k];
}

static uint32_t member_size(const Spv *s, uint32_t type, uint32_t matrix_stride)
{
    const SpvType *t = &s->types[type];
    if (t->op == 28) return s->constants[t->b] * (s->array_stride[type] ? s->array_stride[type] : 16);
    if (t->op == 24) return t->b * (matrix_stride ? matrix_stride : 16);
    if (t->op == 23) return t->b * 4;
    if (t->op == 30) {
        uint32_t size = 0;
        for (uint32_t m = 0; m < t->member_count; ++m) {
            uint32_t offset = 0, stride = 0;
            for (uint32_t i = 0; i < s->member_count; ++i)
                if (s->members[i].id == type && s->members[i].member == m) { offset = s->members[i].offset; stride = s->members[i].matrix_stride; }
            const uint32_t end = offset + member_size(s, t->members[m], stride);
            if (end > size) size = end;
        }
        return (size + 15) & ~15u;
    }
    return 4;
}

static void name_copy(char *dst, const char *src)
{
    snprintf(dst, 64, "%s", src ? src : "");
}

static int reflect(BglStageCode *code, int stage)
{
    Spv s;
    if (!spv_parse(&s, code->spirv, code->words)) { spv_free(&s); return 0; }
    const uint32_t *w = code->spirv;
    /* Statically used ids: any operand inside a function body. Like a GL driver, reflection then skips opaque
     * uniforms and storage blocks the shader never touches; otherwise Iris counts every declared sampler of a big
     * shaderpack program as active and runs out of texture units (Eclipse: "No more available texture units"). */
    uint8_t *used = calloc(s.bound ? s.bound : 1, 1);
    if (!used) { spv_free(&s); return 0; }
    {
        int in_function = 0;
        for (size_t i = 5; i < code->words;) {
            const uint32_t op = w[i] & 0xffff, count = w[i] >> 16;
            if (!count) break;
            if (op == 54) in_function = 1;                                       /* OpFunction */
            if (in_function)
                for (uint32_t k = 1; k < count; ++k) if (w[i + k] < s.bound) used[w[i + k]] = 1;
            i += count;
        }
    }
    uint32_t uniform_capacity = 0, block_capacity = 0, input_capacity = 0, varying_capacity = 0, ssbo_capacity = 0;
    for (size_t i = 5; i < code->words;) {
        const uint32_t op = w[i] & 0xffff, count = w[i] >> 16;
        if (op == 16 && count >= 6 && w[i + 2] == 17) {                     /* OpExecutionMode LocalSize */
            code->local_size[0] = w[i + 3]; code->local_size[1] = w[i + 4]; code->local_size[2] = w[i + 5];
        }
        if (op == 59) {                                                                         /* OpVariable */
            const uint32_t pointer = w[i + 1], id = w[i + 2], storage = w[i + 3];
            const uint32_t type = s.types[pointer].b;
            const SpvType *t = &s.types[type];
            if (((storage == 12 && t->op == 30 && s.block[type]) ||
                 (storage == 2 && t->op == 30 && s.block[type] == 3)) && !used[id]) {
                /* an unused storage block: inactive */
            } else if ((storage == 12 && t->op == 30 && s.block[type]) ||
                (storage == 2 && t->op == 30 && s.block[type] == 3)) {                          /* storage block */
                if (code->ssbo_count == ssbo_capacity) {
                    ssbo_capacity = ssbo_capacity ? ssbo_capacity * 2 : 4;
                    code->ssbos = realloc(code->ssbos, ssbo_capacity * sizeof(*code->ssbos));
                }
                if (code->ssbos) {
                    BglReflBlock *b = &code->ssbos[code->ssbo_count++];
                    memset(b, 0, sizeof(*b));
                    name_copy(b->name, s.names[type] ? s.names[type] : s.names[id]);
                    b->size = member_size(&s, type, 0);
                    b->binding_word = s.binding_word[id];
                    b->binding = b->binding_word ? w[b->binding_word] : 0;
                }
            } else if (storage == 2 && t->op == 30 && s.block[type]) {                          /* uniform block */
                const char *type_name = s.names[type] ? s.names[type] : "";
                if (!strcmp(type_name, "gl_DefaultUniformBlock")) {
                    code->has_default_block = 1;
                    code->default_binding_word = s.binding_word[id];
                    code->default_size = member_size(&s, type, 0);
                    for (uint32_t m = 0; m < t->member_count; ++m) {
                        if (code->uniform_count == uniform_capacity) {
                            uniform_capacity = uniform_capacity ? uniform_capacity * 2 : 16;
                            code->uniforms = realloc(code->uniforms, uniform_capacity * sizeof(*code->uniforms));
                        }
                        BglReflUniform *u = &code->uniforms[code->uniform_count++];
                        memset(u, 0, sizeof(*u));
                        uint32_t member_type = t->members[m];
                        for (uint32_t k = 0; k < s.member_count; ++k)
                            if (s.members[k].id == type && s.members[k].member == m) {
                                name_copy(u->name, s.members[k].name);
                                u->offset = s.members[k].offset;
                                u->matrix_stride = s.members[k].matrix_stride;
                            }
                        u->array = 1;
                        if (s.types[member_type].op == 28) {
                            u->array = s.constants[s.types[member_type].b];
                            u->stride = s.array_stride[member_type];
                            member_type = s.types[member_type].a;
                        }
                        uint32_t components, columns;
                        int integer;
                        u->type = gl_type(&s, member_type, &components, &integer, &columns);
                        if (!u->stride) u->stride = columns > 1 ? columns * (u->matrix_stride ? u->matrix_stride : 16)
                                                                : components * 4;
                    }
                } else {
                    if (code->block_count == block_capacity) {
                        block_capacity = block_capacity ? block_capacity * 2 : 8;
                        code->blocks = realloc(code->blocks, block_capacity * sizeof(*code->blocks));
                    }
                    BglReflBlock *b = &code->blocks[code->block_count++];
                    memset(b, 0, sizeof(*b));
                    name_copy(b->name, type_name);
                    b->size = member_size(&s, type, 0);
                    b->binding_word = s.binding_word[id];
                }
            } else if (storage == 0) {                                                          /* UniformConstant */
                uint32_t value_type = type, array = 1;
                if (s.types[value_type].op == 28) { array = s.constants[s.types[value_type].b]; value_type = s.types[value_type].a; }
                const int storage_image = s.types[value_type].op == 25 && s.types[value_type].f == 2;
                if ((s.types[value_type].op == 27 || storage_image) && used[id]) {
                    if (code->uniform_count == uniform_capacity) {
                        uniform_capacity = uniform_capacity ? uniform_capacity * 2 : 16;
                        code->uniforms = realloc(code->uniforms, uniform_capacity * sizeof(*code->uniforms));
                    }
                    BglReflUniform *u = &code->uniforms[code->uniform_count++];
                    memset(u, 0, sizeof(*u));
                    name_copy(u->name, s.names[id]);
                    u->type = storage_image ? image_type(&s, value_type) : sampler_type(&s, value_type);
                    u->image = storage_image;
                    u->array = array;
                    u->binding_word = s.binding_word[id];
                    u->binding = u->binding_word ? w[u->binding_word] : 0;
                    u->offset = 0xffffffffu;   /* opaque */
                }
            }
            /* Inter-stage interface of every stage: inputs (not the vertex shader's attributes) and outputs (not the
             * fragment shader's colours). Arrayed per-vertex variables name their element's block. */
            if (((storage == 1 && stage != BGL_STAGE_VERTEX) || (storage == 3 && stage != BGL_STAGE_FRAGMENT)) &&
                stage != BGL_STAGE_COMPUTE && !s.builtin[id] && s.location_word[id]) {
                uint32_t elem = type;
                if (s.types[elem].op == 28 || s.types[elem].op == 29) elem = s.types[elem].a;
                if (!s.builtin[elem]) {
                    BglReflInput **list = storage == 1 ? &code->vin : &code->vout;
                    uint32_t *n = storage == 1 ? &code->vin_count : &code->vout_count;
                    if (!(*n & (*n + 1)) || !*list) {   /* grow at 0, 1, 3, 7, ... */
                        void *grown = realloc(*list, (size_t)(*n * 2 + 2) * sizeof(**list));
                        if (grown) *list = grown;
                    }
                    if (*list) {
                        BglReflInput *v = &(*list)[(*n)++];
                        memset(v, 0, sizeof(*v));
                        name_copy(v->name, s.types[elem].op == 30 && s.block[elem] && s.names[elem] ? s.names[elem]
                                                                                                : s.names[id]);
                        v->location_word = s.location_word[id];
                        v->location = w[v->location_word];
                    }
                }
            }
            if (0) {
            } else if ((storage == 3 && stage == BGL_STAGE_VERTEX) || (storage == 1 && stage == BGL_STAGE_FRAGMENT)) {
                if (!s.builtin[id] && !s.builtin[type] && s.location_word[id]) {   /* varying */
                    if (code->varying_count == varying_capacity) {
                        varying_capacity = varying_capacity ? varying_capacity * 2 : 16;
                        code->varyings = realloc(code->varyings, varying_capacity * sizeof(*code->varyings));
                    }
                    BglReflInput *v = &code->varyings[code->varying_count++];
                    memset(v, 0, sizeof(*v));
                    /* Interface blocks match by block name across stages (`out DATA {..} data_out` feeds
                     * `in DATA {..} data_in`); plain varyings by variable name. Eclipse's cutout terrain read
                     * zeros through its block, and its leaves and grass were all discarded. */
                    name_copy(v->name, t->op == 30 && s.block[type] && s.names[type] ? s.names[type] : s.names[id]);
                    v->location_word = s.location_word[id];
                    v->location = w[v->location_word];
                }
            } else if ((storage == 1 && stage == BGL_STAGE_VERTEX) || (storage == 3 && stage == BGL_STAGE_FRAGMENT)) {
                if (!s.builtin[id] && !s.builtin[type] && s.location_word[id]) {
                    if (code->input_count == input_capacity) {
                        input_capacity = input_capacity ? input_capacity * 2 : 16;
                        code->inputs = realloc(code->inputs, input_capacity * sizeof(*code->inputs));
                    }
                    BglReflInput *in = &code->inputs[code->input_count++];
                    memset(in, 0, sizeof(*in));
                    name_copy(in->name, s.names[id]);
                    in->location_word = s.location_word[id];
                    in->location = w[in->location_word];
                    uint32_t columns;
                    uint32_t value_type = type;
                    if (s.types[value_type].op == 28) value_type = s.types[value_type].a;
                    in->type = gl_type(&s, value_type, &in->components, &in->integer, &columns);
                }
            }
        }
        i += count ? count : 1;
    }
    free(used);
    spv_free(&s);
    return 1;
}

/* glslang stores `uniform bool b` (and bvecN) in the default block as uint: SPIR-V no longer says it was a bool.
 * Iris then rejects the uniform ("program expects unsupported type 5125"). The declaration in the source tells. */
static int declared_bool(const char *source, const char *name, uint32_t *components)
{
    const size_t n = strlen(name);
    if (!n) return 0;
    for (const char *p = strstr(source, name); p; p = strstr(p + 1, name)) {
        if ((p > source && ident_char(p[-1])) || ident_char(p[n])) continue;
        const char *t = p;
        while (t > source && (t[-1] == ' ' || t[-1] == '\t')) --t;
        const char *end = t;
        while (t > source && ident_char(t[-1])) --t;
        const size_t len = (size_t)(end - t);
        if (len == 4 && !strncmp(t, "bool", 4)) { *components = 1; return 1; }
        if (len == 5 && !strncmp(t, "bvec", 4) && t[4] >= '2' && t[4] <= '4') { *components = (uint32_t)(t[4] - '0'); return 1; }
    }
    return 0;
}

static void restore_bool_types(BglStageCode *code, const char *source)
{
    static const GLenum bools[] = { GL_BOOL, GL_BOOL_VEC2, GL_BOOL_VEC3, GL_BOOL_VEC4 };
    for (uint32_t i = 0; i < code->uniform_count; ++i) {
        BglReflUniform *u = &code->uniforms[i];
        if (u->type != GL_UNSIGNED_INT && u->type != GL_UNSIGNED_INT_VEC2 && u->type != GL_UNSIGNED_INT_VEC3 &&
            u->type != GL_UNSIGNED_INT_VEC4)
            continue;
        uint32_t components;
        if (declared_bool(source, u->name, &components)) u->type = bools[components - 1];
    }
}

static void set_log(char **log, const char *text)
{
    free(*log);
    *log = strdup(text ? text : "");
}

void BGL_MS bgl_glCompileShader(GLuint name)
{
    BGL_CTX(ctx);
    BglShader *s = shader_get(ctx, name);
    if (!s) return;
    s->compiled = 0;
    code_free(&s->code);
    if (!s->source) { set_log(&s->log, "no source"); return; }
    if (!shaderc_ready()) { set_log(&s->log, "Beer OpenGL: libshaderc is unavailable"); return; }
    /* The z rewrite is needed only without depth clip control, and is right only for programs whose vertex shader
     * is the last stage before rasterisation (geometry and tessellation shaders write the final position). */
    char *source = s->stage == BGL_STAGE_VERTEX && !bgl_gl_clip_depth() ? wrap_vertex_source(s->source)
                                                                         : strdup(s->source);
    if (source) source = rename_reserved(source);
    if (source) strip_precision(source);
    if (source) drop_builtin_redefinitions(source);
    if (source) {
        /* "#version N compatibility": SPIR-V compilation has no compatibility profile. Core works for shaders that
         * do not use the legacy built-ins (iterationT's "lines" program); the others fail with a clear error. */
        char *v = strstr(source, "#version");
        char *eol = v ? strchr(v, '\n') : NULL;
        char *c = v ? strstr(v, "compatibility") : NULL;
        if (c && (!eol || c < eol)) memcpy(c, "core         ", 13);
    }
    if (!source) { set_log(&s->log, "out of memory"); return; }
    static const int kinds[] = { 0 /* vertex */, 1 /* fragment */, 3 /* geometry */, 2 /* compute */,
                                 4 /* tess control */, 5 /* tess evaluation */ };
    pthread_mutex_lock(&g_sc.lock);
    int optimise = 0;
    {
        const char *env = getenv("BEER_GL_SPIRV_OPT"), *dir = getenv("BEER_GL_DUMP_DIR");
        optimise = env && *env == '1';
        if (dir) {
            char path[512];
            snprintf(path, sizeof(path), "%s/spirvopt", dir);
            if (access(path, F_OK) == 0) optimise = 1;
        }
    }
    void *options = optimise && g_sc.options_opt ? g_sc.options_opt : g_sc.options;
    void *result = g_sc.compile(g_sc.compiler, source, strlen(source), kinds[s->stage], "shader", "main", options);
    pthread_mutex_unlock(&g_sc.lock);
    if (!result || g_sc.status(result) != 0) {
        const char *dir = getenv("BEER_GL_DUMP_DIR");   /* the exact text glslang saw */
        if (dir) {
            char path[512];
            snprintf(path, sizeof(path), "%s/shader%u-failed.glsl", dir, name);
            FILE *f = fopen(path, "w");
            if (f) { fputs(source, f); fclose(f); }
        }
    }
    free(source);
    if (!result || g_sc.status(result) != 0) {
        const char *message = result ? g_sc.error(result) : "shaderc failed";
        set_log(&s->log, message);
        fprintf(stderr, "[GL] shader %u (%s) failed to compile:\n%s\n", name,
                s->stage == BGL_STAGE_VERTEX ? "vertex" : s->stage == BGL_STAGE_FRAGMENT ? "fragment" :
                s->stage == BGL_STAGE_GEOMETRY ? "geometry" : s->stage == BGL_STAGE_COMPUTE ? "compute" :
                s->stage == BGL_STAGE_TESS_CONTROL ? "tess control" : "tess evaluation",
                message);
        if (result) g_sc.release(result);
        return;
    }
    const size_t length = g_sc.length(result);
    s->code.spirv = malloc(length);
    if (s->code.spirv) memcpy(s->code.spirv, g_sc.bytes(result), length);
    s->code.words = length / 4;
    g_sc.release(result);
    if (!s->code.spirv || !reflect(&s->code, s->stage)) { set_log(&s->log, "SPIR-V reflection failed"); code_free(&s->code); return; }
    restore_bool_types(&s->code, s->source);
    set_log(&s->log, "");
    s->compiled = 1;
}

void BGL_MS bgl_glGetShaderiv(GLuint name, GLenum pname, GLint *params)
{
    BGL_CTX(ctx);
    BglShader *s = shader_get(ctx, name);
    if (!s || !params) return;
    switch (pname) {
    case GL_SHADER_TYPE: *params = (GLint)s->type; break;
    case GL_COMPILE_STATUS: *params = s->compiled; break;
    case GL_DELETE_STATUS: *params = s->delete_pending; break;
    case GL_INFO_LOG_LENGTH: *params = s->log && s->log[0] ? (GLint)strlen(s->log) + 1 : 0; break;
    case GL_SHADER_SOURCE_LENGTH: *params = s->source ? (GLint)strlen(s->source) + 1 : 0; break;
    default: bgl_set_error(ctx, GL_INVALID_ENUM); break;
    }
}

static void copy_log(const char *log, GLsizei size, GLsizei *length, GLchar *out)
{
    const size_t n = log ? strlen(log) : 0;
    if (size <= 0 || !out) { if (length) *length = 0; return; }
    const size_t copy = n < (size_t)size - 1 ? n : (size_t)size - 1;
    if (copy) memcpy(out, log, copy);
    out[copy] = 0;
    if (length) *length = (GLsizei)copy;
}

void BGL_MS bgl_glGetShaderInfoLog(GLuint name, GLsizei size, GLsizei *length, GLchar *log)
{
    BGL_CTX(ctx);
    BglShader *s = shader_get(ctx, name);
    if (s) copy_log(s->log, size, length, log);
}

void BGL_MS bgl_glGetShaderSource(GLuint name, GLsizei size, GLsizei *length, GLchar *source)
{
    BGL_CTX(ctx);
    BglShader *s = shader_get(ctx, name);
    if (s) copy_log(s->source, size, length, source);
}

void BGL_MS bgl_glDeleteShader(GLuint name)
{
    BGL_CTX(ctx);
    if (!name) return;
    BglShader *s = shader_get(ctx, name);
    if (!s) return;
    if (s->attached) { s->delete_pending = 1; return; }
    pthread_mutex_lock(&ctx->objects->lock);
    bgl_name_free(&ctx->objects->programs, name);
    pthread_mutex_unlock(&ctx->objects->lock);
    shader_free(s);
}

GLboolean BGL_MS bgl_glIsShader(GLuint name)
{
    BGL_CTXV(ctx, GL_FALSE);
    BglShader *s = object_get(ctx, name);
    return s && !s->is_program;
}

/* ---- Programs ---- */

GLuint BGL_MS bgl_glCreateProgram(void)
{
    BGL_CTXV(ctx, 0);
    BglProgram *p = calloc(1, sizeof(*p));
    if (!p) return 0;
    p->is_program = 1;
    pthread_mutex_lock(&ctx->objects->lock);
    p->name = bgl_name_alloc(&ctx->objects->programs, p);
    pthread_mutex_unlock(&ctx->objects->lock);
    return p->name;
}

void BGL_MS bgl_glAttachShader(GLuint program, GLuint shader)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, program);
    BglShader *s = p ? shader_get(ctx, shader) : NULL;
    if (!s) return;
    for (uint32_t i = 0; i < p->shader_count; ++i) if (p->shaders[i] == s) { bgl_set_error(ctx, GL_INVALID_OPERATION); return; }
    if (p->shader_count == 8) return;
    p->shaders[p->shader_count++] = s;
    s->attached++;
}

static void detach(BglContext *ctx, BglProgram *p, BglShader *s)
{
    for (uint32_t i = 0; i < p->shader_count; ++i)
        if (p->shaders[i] == s) {
            p->shaders[i] = p->shaders[--p->shader_count];
            if (!--s->attached && s->delete_pending) {
                pthread_mutex_lock(&ctx->objects->lock);
                bgl_name_free(&ctx->objects->programs, s->name);
                pthread_mutex_unlock(&ctx->objects->lock);
                shader_free(s);
            }
            return;
        }
}

void BGL_MS bgl_glDetachShader(GLuint program, GLuint shader)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, program);
    BglShader *s = p ? shader_get(ctx, shader) : NULL;
    if (s) detach(ctx, p, s);
}

void BGL_MS bgl_glBindAttribLocation(GLuint program, GLuint index, const GLchar *name)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, program);
    if (!p || !name || index >= BGL_MAX_ATTRIBS) return;
    for (uint32_t i = 0; i < p->attrib_binding_count; ++i)
        if (!strcmp(p->attrib_bindings[i].name, name)) { p->attrib_bindings[i].location = index; return; }
    if (p->attrib_binding_count < BGL_MAX_ATTRIBS) {
        name_copy(p->attrib_bindings[p->attrib_binding_count].name, name);
        p->attrib_bindings[p->attrib_binding_count++].location = index;
    }
}

void BGL_MS bgl_glBindFragDataLocation(GLuint program, GLuint color, const GLchar *name)
{
    (void)program; (void)color; (void)name;   /* single-output shaders: location 0 either way */
}

static void program_release_link(BglProgram *p)
{
    BD12Device *dev = g_bgl.device;
    for (int b = 0; b < 64; ++b)
        while (p->pipelines[b]) {
            BglPipelineEntry *e = p->pipelines[b];
            p->pipelines[b] = e->next;
            dev->vk.DestroyPipeline(dev->device, e->pipeline, NULL);   /* the caller made sure the GPU is idle */
            free(e->key);
            free(e);
        }
    for (int s = 0; s < BGL_MAX_STAGES; ++s) {
        if (p->modules[s]) dev->vk.DestroyShaderModule(dev->device, p->modules[s], NULL);
        p->modules[s] = VK_NULL_HANDLE;
        free(p->defaults[s]);
        p->defaults[s] = NULL;
        p->default_size[s] = 0;
        p->stage_present[s] = 0;
    }
    if (p->compute_pipeline) dev->vk.DestroyPipeline(dev->device, p->compute_pipeline, NULL);
    p->compute_pipeline = VK_NULL_HANDLE;
    if (p->layout) dev->vk.DestroyPipelineLayout(dev->device, p->layout, NULL);
    if (p->set_layout) dev->vk.DestroyDescriptorSetLayout(dev->device, p->set_layout, NULL);
    p->layout = VK_NULL_HANDLE;
    p->set_layout = VK_NULL_HANDLE;
    free(p->uniforms);
    free(p->location_uniform);
    p->uniforms = NULL;
    p->location_uniform = NULL;
    p->uniform_count = p->location_count = p->block_count = p->ssbo_count = p->binding_count = p->input_count = 0;
    p->output_mask = 0;
    p->linked = 0;
}

static VkShaderStageFlags stage_bit(int st)
{
    switch (st) {
    case BGL_STAGE_VERTEX: return VK_SHADER_STAGE_VERTEX_BIT;
    case BGL_STAGE_FRAGMENT: return VK_SHADER_STAGE_FRAGMENT_BIT;
    case BGL_STAGE_GEOMETRY: return VK_SHADER_STAGE_GEOMETRY_BIT;
    case BGL_STAGE_TESS_CONTROL: return VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
    case BGL_STAGE_TESS_EVAL: return VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
    default: return VK_SHADER_STAGE_COMPUTE_BIT;
    }
}

static int uniform_find(BglProgram *p, const char *name)
{
    for (uint32_t i = 0; i < p->uniform_count; ++i) if (!strcmp(p->uniforms[i].name, name)) return (int)i;
    return -1;
}

static int link_program(BglContext *ctx, BglProgram *p)
{
    BglShader *stages[BGL_MAX_STAGES] = { 0 };
    for (uint32_t i = 0; i < p->shader_count; ++i) {
        BglShader *s = p->shaders[i];
        if (!s->compiled) { set_log(&p->log, "an attached shader is not compiled"); return 0; }
        stages[s->stage] = s;
    }
    const int compute = stages[BGL_STAGE_COMPUTE] != NULL;
    if (compute && (stages[BGL_STAGE_VERTEX] || stages[BGL_STAGE_FRAGMENT] || stages[BGL_STAGE_GEOMETRY] ||
                    stages[BGL_STAGE_TESS_CONTROL] || stages[BGL_STAGE_TESS_EVAL])) {
        set_log(&p->log, "a compute shader cannot be linked with other stages");
        return 0;
    }
    if (!compute && !stages[BGL_STAGE_VERTEX]) { set_log(&p->log, "no vertex shader"); return 0; }
    uint32_t *spirv[BGL_MAX_STAGES] = { 0 };
    for (int st = 0; st < BGL_MAX_STAGES; ++st)
        if (stages[st]) {
            spirv[st] = malloc(stages[st]->code.words * 4);
            if (!spirv[st]) goto fail;
            memcpy(spirv[st], stages[st]->code.spirv, stages[st]->code.words * 4);
            p->stage_present[st] = 1;
        }
    VkDescriptorSetLayoutBinding layout_bindings[64];
    uint32_t binding = 0;
    /* Default uniform blocks: one binding per stage. */
    for (int st = 0; st < BGL_MAX_STAGES; ++st) {
        if (!stages[st] || !stages[st]->code.has_default_block) continue;
        BglStageCode *code = &stages[st]->code;
        spirv[st][code->default_binding_word] = binding;
        p->default_size[st] = code->default_size ? code->default_size : 16;
        p->defaults[st] = calloc(1, p->default_size[st]);
        p->bindings[p->binding_count++] = (BglBinding){ BGL_BIND_DEFAULT_UBO, (uint32_t)st, 1u << st };
        layout_bindings[binding] = (VkDescriptorSetLayoutBinding){ binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, 0, NULL };
        ++binding;
    }
    /* Uniforms (default-block members merged by name) and samplers. */
    for (int st = 0; st < BGL_MAX_STAGES; ++st) {
        if (!stages[st]) continue;
        BglStageCode *code = &stages[st]->code;
        for (uint32_t i = 0; i < code->uniform_count; ++i) {
            const BglReflUniform *r = &code->uniforms[i];
            int index = uniform_find(p, r->name);
            if (index < 0) {
                p->uniforms = realloc(p->uniforms, (p->uniform_count + 1) * sizeof(*p->uniforms));
                if (!p->uniforms) goto fail;
                index = (int)p->uniform_count++;
                BglUniform *u = &p->uniforms[index];
                memset(u, 0, sizeof(*u));
                name_copy(u->name, r->name);
                u->type = r->type;
                u->array = r->array ? r->array : 1;
                for (int k = 0; k < BGL_MAX_STAGES; ++k) u->stage_offset[k] = -1;
                u->opaque = r->offset == 0xffffffffu;
                u->texel_buffer = r->type == GL_SAMPLER_BUFFER || r->type == GL_INT_SAMPLER_BUFFER ||
                                  r->type == GL_UNSIGNED_INT_SAMPLER_BUFFER;
                u->image = r->image;
                /* An image's unit starts at its layout(binding = N) (GL's initial value); glUniform1i changes it. */
                if (u->image) for (uint32_t e = 0; e < 16; ++e) u->unit[e] = (GLint)(r->binding + e);
                u->stride = r->stride;
                u->matrix_stride = r->matrix_stride;
                if (u->opaque) {
                    if (binding >= 64) goto fail;
                    u->binding = binding;
                    p->bindings[p->binding_count++] = (BglBinding){ BGL_BIND_SAMPLER, (uint32_t)index, 0 };
                    layout_bindings[binding] = (VkDescriptorSetLayoutBinding){
                        binding, u->image ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                 : u->texel_buffer ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
                                                   : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                        u->array > 16 ? 16 : u->array, 0, NULL };
                    ++binding;
                }
            }
            BglUniform *u = &p->uniforms[index];
            if (u->opaque) {
                spirv[st][r->binding_word] = u->binding;
                layout_bindings[u->binding].stageFlags |= stage_bit(st);
            } else {
                u->stage_offset[st] = (int32_t)r->offset;
            }
        }
    }
    /* Uniform blocks, merged by name. */
    for (int st = 0; st < BGL_MAX_STAGES; ++st) {
        if (!stages[st]) continue;
        BglStageCode *code = &stages[st]->code;
        for (uint32_t i = 0; i < code->block_count; ++i) {
            const BglReflBlock *r = &code->blocks[i];
            uint32_t index = 0;
            while (index < p->block_count && strcmp(p->blocks[index].name, r->name)) ++index;
            if (index == p->block_count) {
                if (index >= 16 || binding >= 64) goto fail;
                BglBlock *b = &p->blocks[p->block_count++];
                memset(b, 0, sizeof(*b));
                name_copy(b->name, r->name);
                b->size = r->size;
                b->binding = binding;
                p->bindings[p->binding_count++] = (BglBinding){ BGL_BIND_UBO, index, 0 };
                layout_bindings[binding] = (VkDescriptorSetLayoutBinding){ binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, 0, NULL };
                ++binding;
            }
            spirv[st][r->binding_word] = p->blocks[index].binding;
            layout_bindings[p->blocks[index].binding].stageFlags |= stage_bit(st);
        }
    }
    /* Shader storage blocks, merged by name; the GL binding point starts at layout(binding = N). */
    for (int st = 0; st < BGL_MAX_STAGES; ++st) {
        if (!stages[st]) continue;
        BglStageCode *code = &stages[st]->code;
        for (uint32_t i = 0; i < code->ssbo_count; ++i) {
            const BglReflBlock *r = &code->ssbos[i];
            uint32_t index = 0;
            while (index < p->ssbo_count && strcmp(p->ssbos[index].name, r->name)) ++index;
            if (index == p->ssbo_count) {
                if (index >= 16 || binding >= 64) goto fail;
                BglBlock *b = &p->ssbos[p->ssbo_count++];
                memset(b, 0, sizeof(*b));
                name_copy(b->name, r->name);
                b->size = r->size;
                b->binding = binding;
                b->point = r->binding;
                p->bindings[p->binding_count++] = (BglBinding){ BGL_BIND_SSBO, index, 0 };
                layout_bindings[binding] = (VkDescriptorSetLayoutBinding){ binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, 0, NULL };
                ++binding;
            }
            if (r->binding_word) spirv[st][r->binding_word] = p->ssbos[index].binding;
            layout_bindings[p->ssbos[index].binding].stageFlags |= stage_bit(st);
        }
    }
    for (uint32_t b = 0; b < p->binding_count; ++b)
        if (p->bindings[b].kind == BGL_BIND_DEFAULT_UBO) {
            const int st = (int)p->bindings[b].index;
            layout_bindings[b].stageFlags = stage_bit(st);
        }
    /* Locations: uniforms in order, arrays consecutive. */
    p->location_count = 0;
    for (uint32_t i = 0; i < p->uniform_count; ++i) p->location_count += p->uniforms[i].array;
    p->location_uniform = calloc(p->location_count ? p->location_count : 1, sizeof(uint32_t));
    for (uint32_t i = 0, at = 0; i < p->uniform_count; ++i) {
        p->uniforms[i].location = at;
        for (uint32_t e = 0; e < p->uniforms[i].array; ++e) p->location_uniform[at++] = i;
    }
    /* Vertex inputs: glBindAttribLocation, then the remaining ones on free locations. */
    BglStageCode no_inputs;
    memset(&no_inputs, 0, sizeof(no_inputs));
    BglStageCode *vs = compute ? &no_inputs : &stages[BGL_STAGE_VERTEX]->code;
    uint32_t used = 0;
    for (uint32_t i = 0; i < vs->input_count && i < BGL_MAX_ATTRIBS; ++i) {
        BglReflInput in = vs->inputs[i];
        for (uint32_t k = 0; k < p->attrib_binding_count; ++k)
            if (!strcmp(p->attrib_bindings[k].name, in.name)) { in.location = p->attrib_bindings[k].location; in.location_word |= 0x80000000u; }
        p->inputs[p->input_count++] = in;
    }
    for (uint32_t i = 0; i < p->input_count; ++i) if (p->inputs[i].location_word & 0x80000000u) used |= 1u << p->inputs[i].location;
    for (uint32_t i = 0; i < p->input_count; ++i) {
        BglReflInput *in = &p->inputs[i];
        if (!(in->location_word & 0x80000000u)) {
            if (used & (1u << in->location)) {
                uint32_t free_location = 0;
                while (free_location < BGL_MAX_ATTRIBS && (used & (1u << free_location))) ++free_location;
                in->location = free_location;
            }
            used |= 1u << in->location;
        }
        const int bound = (in->location_word & 0x80000000u) != 0;
        in->location_word &= 0x7fffffffu;
        spirv[BGL_STAGE_VERTEX][in->location_word] = in->location;
        if (getenv("BEER_GL_LOG_LINK"))
            fprintf(stderr, "[GL] program %u input %-24s location %2u (%s) %s components %u\n", p->name, in->name,
                    in->location, bound ? "glBindAttribLocation" : "compiled", in->integer ? "integer" : "float",
                    in->components);
    }
    /* Varyings: GL matches each stage's inputs to the previous stage's outputs by name (interface blocks by block
     * name); shaderc numbered every stage in its own declaration order. Each consumer's inputs take the producer's
     * output locations; an input with no producer gets a location no output uses. SEUS PTGI declares its
     * vertex/geometry/fragment varyings in different orders: its voxel pass read the wrong values. */
    if (!compute) {
        static const int order[] = { BGL_STAGE_VERTEX, BGL_STAGE_TESS_CONTROL, BGL_STAGE_TESS_EVAL, BGL_STAGE_GEOMETRY,
                                     BGL_STAGE_FRAGMENT };
        int producer = -1;
        for (size_t k = 0; k < sizeof(order) / sizeof(*order); ++k) {
            const int st = order[k];
            if (!stages[st]) continue;
            if (producer >= 0) {
                const BglStageCode *out = &stages[producer]->code, *in = &stages[st]->code;
                uint32_t next_free = 0;
                for (uint32_t i = 0; i < out->vout_count; ++i)
                    if (out->vout[i].location + 4 > next_free) next_free = out->vout[i].location + 4;
                for (uint32_t i = 0; i < in->vin_count; ++i) {
                    uint32_t location = next_free;
                    int matched = 0;
                    for (uint32_t j = 0; j < out->vout_count && !matched; ++j)
                        if (!strcmp(out->vout[j].name, in->vin[i].name)) { location = out->vout[j].location; matched = 1; }
                    if (!matched) next_free += 4;
                    spirv[st][in->vin[i].location_word] = location;
                    if (getenv("BEER_GL_LOG_LINK"))
                        fprintf(stderr, "[GL] program %u stage %d input %-24s location %2u (compiled %2u)%s\n", p->name, st,
                                in->vin[i].name, location, in->vin[i].location, matched ? "" : " unmatched");
                }
            }
            producer = st;
        }
    }
    if (stages[BGL_STAGE_FRAGMENT])
        for (uint32_t i = 0; i < stages[BGL_STAGE_FRAGMENT]->code.input_count; ++i)
            p->output_mask |= 1u << stages[BGL_STAGE_FRAGMENT]->code.inputs[i].location;
    /* Vulkan objects. */
    BD12Device *dev = g_bgl.device;
    const VkDescriptorSetLayoutCreateInfo set_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = binding, .pBindings = layout_bindings,
    };
    if (dev->vk.CreateDescriptorSetLayout(dev->device, &set_info, NULL, &p->set_layout) != VK_SUCCESS) goto fail;
    const VkPipelineLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &p->set_layout,
    };
    if (dev->vk.CreatePipelineLayout(dev->device, &layout_info, NULL, &p->layout) != VK_SUCCESS) goto fail;
    for (int st = 0; st < BGL_MAX_STAGES; ++st) {
        if (!stages[st]) continue;
        const VkShaderModuleCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = stages[st]->code.words * 4, .pCode = spirv[st],
        };
        if (dev->vk.CreateShaderModule(dev->device, &info, NULL, &p->modules[st]) != VK_SUCCESS) goto fail;
    }
    if (compute) {
        BglStageCode *cs = &stages[BGL_STAGE_COMPUTE]->code;
        for (int k = 0; k < 3; ++k) p->local_size[k] = cs->local_size[k] ? cs->local_size[k] : 1;
        const VkComputePipelineCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                       .module = p->modules[BGL_STAGE_COMPUTE], .pName = "main" },
            .layout = p->layout,
        };
        if (dev->vk.CreateComputePipelines(dev->device, VK_NULL_HANDLE, 1, &info, NULL, &p->compute_pipeline) != VK_SUCCESS) {
            set_log(&p->log, "compute pipeline creation failed");
            goto fail;
        }
    }
    for (int st = 0; st < BGL_MAX_STAGES; ++st) free(spirv[st]);
    p->defaults_version++;
    set_log(&p->log, "");
    (void)ctx;
    return 1;
fail:
    for (int st = 0; st < BGL_MAX_STAGES; ++st) free(spirv[st]);
    if (!p->log || !p->log[0]) set_log(&p->log, "link failed (resources)");
    return 0;
}

void BGL_MS bgl_glLinkProgram(GLuint name)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, name);
    if (!p) return;
    if (p->linked) {   /* pipelines may still be in flight */
        bgl_flush(ctx, 1);
        program_release_link(p);
    }
    p->link_attempted = 1;
    p->linked = link_program(ctx, p);
    if (!p->linked) {
        fprintf(stderr, "[GL] program %u failed to link: %s\n", name, p->log ? p->log : "");
        program_release_link(p);
    }
}

void BGL_MS bgl_glUseProgram(GLuint name)
{
    BGL_CTX(ctx);
    BglProgram *p = name ? program_get(ctx, name) : NULL;
    if (name && !p) return;
    BglProgram *old = ctx->program;
    ctx->program = p;
    if (old && old != p && old->delete_pending) {
        bgl_flush(ctx, 1);
        program_release_link(old);
        pthread_mutex_lock(&ctx->objects->lock);
        bgl_name_free(&ctx->objects->programs, old->name);
        pthread_mutex_unlock(&ctx->objects->lock);
        free(old->log);
        free(old);
    }
}

void BGL_MS bgl_glDeleteProgram(GLuint name)
{
    BGL_CTX(ctx);
    if (!name) return;
    BglProgram *p = program_get(ctx, name);
    if (!p) return;
    while (p->shader_count) detach(ctx, p, p->shaders[0]);
    if (ctx->program == p) { p->delete_pending = 1; return; }
    bgl_flush(ctx, 1);
    program_release_link(p);
    pthread_mutex_lock(&ctx->objects->lock);
    bgl_name_free(&ctx->objects->programs, name);
    pthread_mutex_unlock(&ctx->objects->lock);
    free(p->log);
    free(p);
}

GLboolean BGL_MS bgl_glIsProgram(GLuint name)
{
    BGL_CTXV(ctx, GL_FALSE);
    BglProgram *p = object_get(ctx, name);
    return p && p->is_program;
}

void BGL_MS bgl_glValidateProgram(GLuint name) { (void)name; }

void BGL_MS bgl_glGetProgramiv(GLuint name, GLenum pname, GLint *params)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, name);
    if (!p || !params) return;
    switch (pname) {
    case GL_LINK_STATUS: *params = p->linked; break;
    case GL_VALIDATE_STATUS: *params = p->linked; break;
    case GL_DELETE_STATUS: *params = p->delete_pending; break;
    case GL_INFO_LOG_LENGTH: *params = p->log && p->log[0] ? (GLint)strlen(p->log) + 1 : 0; break;
    case GL_ATTACHED_SHADERS: *params = (GLint)p->shader_count; break;
    case GL_ACTIVE_UNIFORMS: *params = (GLint)p->uniform_count; break;
    case GL_ACTIVE_UNIFORM_MAX_LENGTH: *params = 64; break;
    case GL_ACTIVE_ATTRIBUTES: *params = (GLint)p->input_count; break;
    case GL_ACTIVE_ATTRIBUTE_MAX_LENGTH: *params = 64; break;
    case GL_ACTIVE_UNIFORM_BLOCKS: *params = (GLint)p->block_count; break;
    case GL_ACTIVE_UNIFORM_BLOCK_MAX_NAME_LENGTH: *params = 64; break;
    case GL_COMPUTE_WORK_GROUP_SIZE: for (int k = 0; k < 3; ++k) params[k] = (GLint)p->local_size[k]; break;
    default: *params = 0; break;
    }
}

void BGL_MS bgl_glGetProgramInfoLog(GLuint name, GLsizei size, GLsizei *length, GLchar *log)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, name);
    if (p) copy_log(p->log, size, length, log);
}

void BGL_MS bgl_glGetAttachedShaders(GLuint name, GLsizei max, GLsizei *count, GLuint *shaders)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, name);
    GLsizei n = 0;
    for (uint32_t i = 0; p && i < p->shader_count && n < max; ++i) shaders[n++] = p->shaders[i]->name;
    if (count) *count = n;
}

GLint BGL_MS bgl_glGetAttribLocation(GLuint name, const GLchar *attrib)
{
    BGL_CTXV(ctx, -1);
    BglProgram *p = program_get(ctx, name);
    if (!p || !p->linked || !attrib) return -1;
    for (uint32_t i = 0; i < p->input_count; ++i) if (!strcmp(p->inputs[i].name, attrib)) return (GLint)p->inputs[i].location;
    return -1;
}

GLint BGL_MS bgl_glGetFragDataLocation(GLuint name, const GLchar *output)
{
    (void)name; (void)output;
    return 0;
}

void BGL_MS bgl_glGetActiveAttrib(GLuint name, GLuint index, GLsizei size, GLsizei *length, GLint *count, GLenum *type,
                                  GLchar *out)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, name);
    if (!p || index >= p->input_count) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    copy_log(p->inputs[index].name, size, length, out);
    if (count) *count = 1;
    if (type) *type = p->inputs[index].type;
}

/* ---- Uniforms ---- */

GLint BGL_MS bgl_glGetUniformLocation(GLuint name, const GLchar *uniform)
{
    BGL_CTXV(ctx, -1);
    BglProgram *p = program_get(ctx, name);
    if (!p || !p->linked || !uniform) return -1;
    char base[64];
    name_copy(base, uniform);
    uint32_t element = 0;
    char *bracket = strchr(base, '[');
    if (bracket) { element = (uint32_t)strtoul(bracket + 1, NULL, 10); *bracket = 0; }
    const int index = uniform_find(p, base);
    if (index < 0 || element >= p->uniforms[index].array) return -1;
    return (GLint)(p->uniforms[index].location + element);
}

void BGL_MS bgl_glGetActiveUniform(GLuint name, GLuint index, GLsizei size, GLsizei *length, GLint *count,
                                   GLenum *type, GLchar *out)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, name);
    if (!p || index >= p->uniform_count) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    char label[72];
    snprintf(label, sizeof(label), p->uniforms[index].array > 1 ? "%s[0]" : "%s", p->uniforms[index].name);
    copy_log(label, size, length, out);
    if (count) *count = (GLint)p->uniforms[index].array;
    if (type) *type = p->uniforms[index].type;
}

/* Writes `count` elements of `components` 32-bit values (columns x rows for matrices) from `data`. */
static void uniform_write(BglContext *ctx, GLint location, GLsizei count, uint32_t columns, uint32_t rows,
                          GLboolean transpose, const void *data, int is_int)
{
    BglProgram *p = ctx->program;
    if (location == -1) return;
    if (!p || !p->linked || location < 0 || (uint32_t)location >= p->location_count || count < 0) {
        bgl_set_error(ctx, GL_INVALID_OPERATION);
        return;
    }
    BglUniform *u = &p->uniforms[p->location_uniform[location]];
    const uint32_t element = (uint32_t)location - u->location;
    {
        static const char *trace;
        static int checked;
        if (!checked) { trace = getenv("BEER_GL_TRACE_UNIFORM"); checked = 1; }
        if (trace && strstr(trace, u->name)) {
            static int traced;
            if (traced++ < 200) {
                const float *f = data;
                const int32_t *n = data;
                fprintf(stderr, "[GLTRACE] program %u uniform %s[%u] = %s %g %g %g %g (int %d %d)\n", p->name, u->name, element,
                        is_int ? "int" : "float", is_int ? (double)n[0] : f[0], rows > 1 ? (double)(is_int ? n[1] : f[1]) : 0.0,
                        rows > 2 ? (double)(is_int ? n[2] : f[2]) : 0.0, rows > 3 ? (double)(is_int ? n[3] : f[3]) : 0.0,
                        n[0], rows > 1 ? n[1] : 0);
            }
        }
    }
    if ((uint32_t)count > u->array - element) count = (GLsizei)(u->array - element);
    if (u->opaque) {
        for (GLsizei i = 0; i < count && element + (uint32_t)i < 16; ++i)
            u->unit[element + (uint32_t)i] = is_int ? ((const GLint *)data)[i] : (GLint)((const GLfloat *)data)[i];
        return;
    }
    const uint32_t *values = data;
    for (int st = 0; st < BGL_MAX_STAGES; ++st) {
        if (u->stage_offset[st] < 0 || !p->defaults[st]) continue;
        for (GLsizei i = 0; i < count; ++i) {
            uint8_t *dst = p->defaults[st] + u->stage_offset[st] + (element + (uint32_t)i) * u->stride;
            const uint32_t *src = values + (size_t)i * columns * rows;
            if (columns == 1) {
                if (dst + rows * 4 <= p->defaults[st] + p->default_size[st]) memcpy(dst, src, rows * 4);
                continue;
            }
            const uint32_t mstride = u->matrix_stride ? u->matrix_stride : 16;
            for (uint32_t c = 0; c < columns; ++c)
                for (uint32_t r = 0; r < rows; ++r) {
                    const uint32_t value = transpose ? src[r * columns + c] : src[c * rows + r];
                    uint8_t *at = dst + c * mstride + r * 4;
                    if (at + 4 <= p->defaults[st] + p->default_size[st]) memcpy(at, &value, 4);
                }
        }
    }
    p->defaults_version++;
}

#define UNIFORM_V(suffix, type, n, is_int) \
    void BGL_MS bgl_glUniform##n##suffix##v(GLint location, GLsizei count, const type *value) \
    { BGL_CTX(ctx); uniform_write(ctx, location, count, 1, n, GL_FALSE, value, is_int); }
UNIFORM_V(f, GLfloat, 1, 0) UNIFORM_V(f, GLfloat, 2, 0) UNIFORM_V(f, GLfloat, 3, 0) UNIFORM_V(f, GLfloat, 4, 0)
UNIFORM_V(i, GLint, 1, 1) UNIFORM_V(i, GLint, 2, 1) UNIFORM_V(i, GLint, 3, 1) UNIFORM_V(i, GLint, 4, 1)
UNIFORM_V(ui, GLuint, 1, 1) UNIFORM_V(ui, GLuint, 2, 1) UNIFORM_V(ui, GLuint, 3, 1) UNIFORM_V(ui, GLuint, 4, 1)

void BGL_MS bgl_glUniform1f(GLint l, GLfloat a) { bgl_glUniform1fv(l, 1, &a); }
void BGL_MS bgl_glUniform2f(GLint l, GLfloat a, GLfloat b) { const GLfloat v[] = { a, b }; bgl_glUniform2fv(l, 1, v); }
void BGL_MS bgl_glUniform3f(GLint l, GLfloat a, GLfloat b, GLfloat c) { const GLfloat v[] = { a, b, c }; bgl_glUniform3fv(l, 1, v); }
void BGL_MS bgl_glUniform4f(GLint l, GLfloat a, GLfloat b, GLfloat c, GLfloat d) { const GLfloat v[] = { a, b, c, d }; bgl_glUniform4fv(l, 1, v); }
void BGL_MS bgl_glUniform1i(GLint l, GLint a) { bgl_glUniform1iv(l, 1, &a); }
void BGL_MS bgl_glUniform2i(GLint l, GLint a, GLint b) { const GLint v[] = { a, b }; bgl_glUniform2iv(l, 1, v); }
void BGL_MS bgl_glUniform3i(GLint l, GLint a, GLint b, GLint c) { const GLint v[] = { a, b, c }; bgl_glUniform3iv(l, 1, v); }
void BGL_MS bgl_glUniform4i(GLint l, GLint a, GLint b, GLint c, GLint d) { const GLint v[] = { a, b, c, d }; bgl_glUniform4iv(l, 1, v); }
void BGL_MS bgl_glUniform1ui(GLint l, GLuint a) { bgl_glUniform1uiv(l, 1, &a); }
void BGL_MS bgl_glUniform2ui(GLint l, GLuint a, GLuint b) { const GLuint v[] = { a, b }; bgl_glUniform2uiv(l, 1, v); }
void BGL_MS bgl_glUniform3ui(GLint l, GLuint a, GLuint b, GLuint c) { const GLuint v[] = { a, b, c }; bgl_glUniform3uiv(l, 1, v); }
void BGL_MS bgl_glUniform4ui(GLint l, GLuint a, GLuint b, GLuint c, GLuint d) { const GLuint v[] = { a, b, c, d }; bgl_glUniform4uiv(l, 1, v); }

#define UNIFORM_M(name, c, r) \
    void BGL_MS bgl_glUniformMatrix##name##fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat *value) \
    { BGL_CTX(ctx); uniform_write(ctx, location, count, c, r, transpose, value, 0); }
UNIFORM_M(2, 2, 2) UNIFORM_M(3, 3, 3) UNIFORM_M(4, 4, 4)
UNIFORM_M(2x3, 2, 3) UNIFORM_M(3x2, 3, 2) UNIFORM_M(2x4, 2, 4) UNIFORM_M(4x2, 4, 2) UNIFORM_M(3x4, 3, 4) UNIFORM_M(4x3, 4, 3)

void BGL_MS bgl_glGetUniformfv(GLuint name, GLint location, GLfloat *params)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, name);
    if (!p || !p->linked || location < 0 || (uint32_t)location >= p->location_count || !params) return;
    const BglUniform *u = &p->uniforms[p->location_uniform[location]];
    if (u->opaque) { params[0] = (GLfloat)u->unit[location - (GLint)u->location]; return; }
    for (int st = 0; st < BGL_MAX_STAGES; ++st)
        if (u->stage_offset[st] >= 0 && p->defaults[st]) {
            memcpy(params, p->defaults[st] + u->stage_offset[st] + ((uint32_t)location - u->location) * u->stride, 4);
            return;
        }
}

void BGL_MS bgl_glGetUniformiv(GLuint name, GLint location, GLint *params)
{
    {   /* A sampler's or image's unit is an integer: through the float path it came back as float bits. */
        BGL_CTX(ctx);
        BglProgram *p = program_get(ctx, name);
        if (p && p->linked && location >= 0 && (uint32_t)location < p->location_count && params) {
            const BglUniform *u = &p->uniforms[p->location_uniform[location]];
            if (u->opaque) { params[0] = u->unit[location - (GLint)u->location]; return; }
        }
    }
    bgl_glGetUniformfv(name, location, (GLfloat *)params);
}

/* ---- Uniform blocks ---- */

GLuint BGL_MS bgl_glGetUniformBlockIndex(GLuint name, const GLchar *block)
{
    BGL_CTXV(ctx, GL_INVALID_INDEX);
    BglProgram *p = program_get(ctx, name);
    if (!p || !block) return GL_INVALID_INDEX;
    for (uint32_t i = 0; i < p->block_count; ++i) if (!strcmp(p->blocks[i].name, block)) return i;
    return GL_INVALID_INDEX;
}

void BGL_MS bgl_glUniformBlockBinding(GLuint name, GLuint index, GLuint point)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, name);
    if (!p || index >= p->block_count || point >= BGL_MAX_UBO) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    p->blocks[index].point = point;
}

void BGL_MS bgl_glGetActiveUniformBlockiv(GLuint name, GLuint index, GLenum pname, GLint *params)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, name);
    if (!p || index >= p->block_count || !params) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    const BglBlock *b = &p->blocks[index];
    switch (pname) {
    case GL_UNIFORM_BLOCK_BINDING: *params = (GLint)b->point; break;
    case GL_UNIFORM_BLOCK_DATA_SIZE: *params = (GLint)b->size; break;
    case GL_UNIFORM_BLOCK_NAME_LENGTH: *params = (GLint)strlen(b->name) + 1; break;
    case GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS: *params = 0; break;
    default: *params = 0; break;
    }
}

void BGL_MS bgl_glGetActiveUniformBlockName(GLuint name, GLuint index, GLsizei size, GLsizei *length, GLchar *out)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, name);
    if (!p || index >= p->block_count) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    copy_log(p->blocks[index].name, size, length, out);
}

/* ---- Draw-time ---- */

void bgl_program_upload_defaults(BglContext *ctx, BglProgram *p, VkDescriptorBufferInfo *out)
{
    /* Unchanged since the last upload in this command list: the same copy serves (it is referenced already). */
    if (ctx->stamp && p->uploaded_stamp == ctx->stamp && p->uploaded_version == p->defaults_version) {
        memcpy(out, p->uploaded, sizeof(p->uploaded));
        return;
    }
    for (int st = 0; st < BGL_MAX_STAGES; ++st) {
        out[st].buffer = VK_NULL_HANDLE;
        if (!p->defaults[st]) continue;
        BglRes *res;
        VkDeviceSize offset;
        void *dst = bgl_upload(ctx, p->default_size[st], 256, &res, &offset);
        if (!dst) continue;
        memcpy(dst, p->defaults[st], p->default_size[st]);
        out[st].buffer = res->buffer->buffer;
        out[st].offset = offset;
        out[st].range = p->default_size[st];
    }
    memcpy(p->uploaded, out, sizeof(p->uploaded));
    p->uploaded_stamp = ctx->stamp;
    p->uploaded_version = p->defaults_version;
}

/* ---- Shader storage blocks ---- */

void BGL_MS bgl_glShaderStorageBlockBinding(GLuint name, GLuint index, GLuint binding)
{
    BGL_CTX(ctx);
    BglProgram *p = program_get(ctx, name);
    if (!p) return;
    if (index >= p->ssbo_count || binding >= BGL_MAX_SSBO) { bgl_set_error(ctx, GL_INVALID_VALUE); return; }
    p->ssbos[index].point = binding;
}

GLuint BGL_MS bgl_glGetProgramResourceIndex(GLuint name, GLenum interface, const GLchar *resource)
{
    BGL_CTXV(ctx, GL_INVALID_INDEX);
    BglProgram *p = program_get(ctx, name);
    if (!p || !resource) return GL_INVALID_INDEX;
    if (interface == GL_SHADER_STORAGE_BLOCK) {
        for (uint32_t i = 0; i < p->ssbo_count; ++i) if (!strcmp(p->ssbos[i].name, resource)) return i;
    } else if (interface == GL_UNIFORM_BLOCK) {
        for (uint32_t i = 0; i < p->block_count; ++i) if (!strcmp(p->blocks[i].name, resource)) return i;
    }
    return GL_INVALID_INDEX;
}

/* Internal shaders (bgl_mipgen.c): GLSL to SPIR-V with the same compiler; NULL on failure. The caller frees. */
uint32_t *bgl_compile_internal(const char *source, int compute_kind, size_t *words)
{
    *words = 0;
    if (!shaderc_ready()) return NULL;
    pthread_mutex_lock(&g_sc.lock);
    void *result = g_sc.compile(g_sc.compiler, source, strlen(source), compute_kind, "bgl_internal", "main", g_sc.options);
    pthread_mutex_unlock(&g_sc.lock);
    if (!result || g_sc.status(result) != 0) {
        fprintf(stderr, "[GL] internal shader failed to compile:\n%s\n", result ? g_sc.error(result) : "shaderc failed");
        if (result) g_sc.release(result);
        return NULL;
    }
    const size_t length = g_sc.length(result);
    uint32_t *code = malloc(length);
    if (code) { memcpy(code, g_sc.bytes(result), length); *words = length / 4; }
    g_sc.release(result);
    return code;
}
