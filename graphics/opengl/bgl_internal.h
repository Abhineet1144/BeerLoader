/* Beer OpenGL (BGL): internal structures shared by the graphics/opengl sources. Built with SSE (D3D12_ABI_CFLAGS).
 *
 * Conventions (docs/opengl-design.md):
 *  - GL window coordinates are Vulkan image coordinates (image row 0 = GL bottom row); only presentation flips.
 *  - Every image lives in VK_IMAGE_LAYOUT_GENERAL. Hazards are covered by one full memory barrier whenever the
 *    command stream switches between transfer work and rendering, or a render pass ends (ctx->barrier_pending).
 *  - Buffer storage is host-visible (bd12 UPLOAD heaps): mapping is direct. Writes into storage the GPU may still
 *    read are either queued as GPU copies (sub-data) or given fresh storage (orphaning). */
#pragma once
#include <pthread.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#include "bd12.h"
#include "bgl.h"
#include "bgl_entries.h"
#include "bgl_log.h"

#define BGL_MS __attribute__((ms_abi))
#define BGL_RING 4                     /* command lists per context, reused once their submission retires */
#define BGL_MAX_ATTRIBS 16
#define BGL_MAX_UNITS 32               /* texture image units */
#define BGL_MAX_UBO 36                 /* uniform buffer binding points */
#define BGL_MAX_DRAW_BUFFERS 8
#define BGL_MAX_STAGES 6               /* vertex, fragment, geometry, compute, tess control, tess evaluation */
#define BGL_MAX_SSBO 16                /* shader storage buffer binding points */
#define BGL_MAX_IMAGE_UNITS 16         /* image units (glBindImageTexture) */

extern BglHost g_bgl_host;

/* ---- GPU resources with deferred destruction ---- */
enum { BGL_RES_BUFFER, BGL_RES_IMAGE };
typedef struct BglRes {
    int kind;
    BD12Buffer *buffer;                /* BGL_RES_BUFFER */
    BD12Image *image;                  /* BGL_RES_IMAGE */
    int initialized;                   /* image moved from UNDEFINED to GENERAL */
    uint64_t use_serial;               /* newest submission that referenced it */
    uint64_t stamp;                    /* command list that last recorded a reference (dedupes the ref list) */
    uint64_t dirty_epoch;              /* barrier interval of the last GPU write (see bgl_check / bgl_wrote) */
    VkDeviceSize dirty_lo, dirty_hi;   /* buffers: bytes written in that interval */
} BglRes;

/* ---- Object namespaces ---- */
typedef struct {
    void **items;                      /* index = GL name; NULL = free */
    uint32_t capacity;
} BglNames;

typedef struct BglShare {              /* objects shared between contexts (wglShareLists / hShareContext) */
    pthread_mutex_t lock;
    BglNames buffers, textures, samplers, renderbuffers, programs;   /* shaders and programs share one namespace */
} BglShare;

/* ---- Buffers ---- */
typedef struct BglBuffer {
    GLuint name;
    BglRes *storage;                   /* current storage (replaced on orphaning) */
    GLsizeiptr size;
    GLenum usage;
    uint8_t *mapped;                   /* pointer returned to the application, NULL when unmapped */
    GLintptr map_offset;
    GLsizeiptr map_length;
    GLbitfield map_access;
    BglRes *map_staging;               /* staging used for a mapping of busy storage */
    VkDeviceSize map_staging_offset;
    int vram;                          /* storage is device-local (no CPU pointer) */
    int cpu_access;                    /* mapped or read by the CPU: stays host-visible */
} BglBuffer;

/* ---- Textures and samplers ---- */
typedef struct {
    GLenum min_filter, mag_filter, wrap_s, wrap_t, wrap_r, compare_mode, compare_func;
    float min_lod, max_lod, lod_bias, max_anisotropy;
    float border[4];
} BglSamplerState;

typedef struct BglSampler {
    GLuint name;
    BglSamplerState state;
} BglSampler;

typedef struct BglFormat {
    GLenum internal;                   /* sized internal format */
    VkFormat vk;
    uint32_t bytes;                    /* bytes per texel of vk */
    VkImageAspectFlags aspect;
    int depth, stencil, integer;
} BglFormat;

typedef struct BglTexture {
    GLuint name;
    GLenum target;                     /* GL_TEXTURE_2D, ..., or GL_RENDERBUFFER */
    const BglFormat *format;
    uint32_t width, height, depth;     /* level 0; depth = layers for arrays, 6 for cubes */
    uint32_t levels;                   /* mip levels of the image */
    uint32_t defined;                  /* bitmask of levels given contents/storage by the application */
    uint32_t samples;
    BglRes *image;
    BglSamplerState sampler;
    GLint base_level, max_level;
    GLenum swizzle[4];
    int immutable;
    /* GL_TEXTURE_BUFFER: a typed view of a buffer object (glTexBuffer), read by samplerBuffer. */
    struct BglBuffer *texel_buffer;
    GLenum texel_format;
    GLintptr texel_offset;
    GLsizeiptr texel_size;         /* 0 = to the end of the buffer */
} BglTexture;

/* ---- Framebuffers ---- */
typedef struct {
    BglTexture *texture;               /* texture or renderbuffer (a BglTexture with target GL_RENDERBUFFER) */
    GLint level, layer;                /* layer -1 = all (layered) */
} BglAttachment;

typedef struct BglFramebuffer {
    GLuint name;
    BglAttachment color[BGL_MAX_DRAW_BUFFERS], depth, stencil;
    GLenum draw_buffers[BGL_MAX_DRAW_BUFFERS];
    GLenum read_buffer;
} BglFramebuffer;

/* What a render pass draws into: the window surface (framebuffer 0) or a framebuffer object. */
typedef struct {
    uint32_t width, height;
    uint32_t color_count;              /* attachments 0..color_count-1, VK_NULL_HANDLE views where none */
    VkImageView color[BGL_MAX_DRAW_BUFFERS];
    VkFormat color_format[BGL_MAX_DRAW_BUFFERS];
    BglRes *color_res[BGL_MAX_DRAW_BUFFERS];
    VkImageView depth;                 /* depth and/or stencil view */
    VkFormat depth_format;
    VkImageAspectFlags depth_aspect;
    BglRes *depth_res;
} BglTarget;

/* ---- Shaders and programs ---- */
enum { BGL_STAGE_VERTEX, BGL_STAGE_FRAGMENT, BGL_STAGE_GEOMETRY, BGL_STAGE_COMPUTE, BGL_STAGE_TESS_CONTROL,
       BGL_STAGE_TESS_EVAL };

typedef struct {                       /* a member of a stage's default uniform block, or an opaque uniform */
    char name[64];
    GLenum type;                       /* GL_FLOAT_VEC4, GL_FLOAT_MAT4, GL_SAMPLER_2D, ... */
    uint32_t array;                    /* elements (1 when not an array) */
    uint32_t offset, stride, matrix_stride;
    uint32_t binding;                  /* opaque uniforms: SPIR-V binding (as compiled) */
    uint32_t binding_word;             /* index of the Binding literal in the SPIR-V words (patching) */
    int image;                         /* storage image (image2D...), not a sampler */
} BglReflUniform;

typedef struct {
    char name[64];
    uint32_t size;
    uint32_t binding, binding_word;
} BglReflBlock;

typedef struct {
    char name[64];
    uint32_t location, location_word;
    GLenum type;
    uint32_t components;
    int integer;
} BglReflInput;

typedef struct {
    uint32_t *spirv;
    size_t words;
    int has_default_block;
    uint32_t default_size, default_binding_word;
    BglReflUniform *uniforms;          /* default-block members and samplers */
    uint32_t uniform_count;
    BglReflBlock *blocks;
    uint32_t block_count;
    BglReflBlock *ssbos;               /* shader storage blocks; binding = the compiled (layout) binding */
    uint32_t ssbo_count;
    uint32_t local_size[3];            /* compute: LocalSize */
    BglReflInput *inputs;              /* vertex inputs, or fragment outputs (by location) */
    uint32_t input_count;
    BglReflInput *varyings;            /* vertex outputs, or fragment inputs: matched by name at link */
    uint32_t varying_count;
    BglReflInput *vin, *vout;          /* inter-stage inputs / outputs of every stage (by name; blocks by block name) */
    uint32_t vin_count, vout_count;
} BglStageCode;

typedef struct BglShader {
    int is_program;                    /* 0: shader */
    GLuint name;
    GLenum type;
    char *source;
    char *log;
    int compiled;
    int stage;
    BglStageCode code;
    int delete_pending;
    int attached;
} BglShader;

/* A program-wide uniform (location = index; arrays occupy consecutive locations). */
typedef struct {
    char name[64];
    GLenum type;
    uint32_t array;
    uint32_t location;
    int opaque;                        /* sampler: `unit` holds the texture unit */
    int texel_buffer;                  /* samplerBuffer: a UNIFORM_TEXEL_BUFFER descriptor */
    int image;                         /* image2D...: a STORAGE_IMAGE descriptor, `unit` holds the image unit */
    int32_t stage_offset[BGL_MAX_STAGES];   /* offset in each stage's default block, -1 when unused there */
    uint32_t stride, matrix_stride;
    uint32_t binding;                  /* opaque: program binding */
    GLint unit[16];                    /* opaque: texture unit per array element */
} BglUniform;

typedef struct {
    char name[64];
    uint32_t size;
    uint32_t binding;                  /* program descriptor binding */
    GLuint point;                      /* GL binding point (glUniformBlockBinding / glShaderStorageBlockBinding) */
} BglBlock;

enum { BGL_BIND_DEFAULT_UBO, BGL_BIND_UBO, BGL_BIND_SAMPLER, BGL_BIND_SSBO };   /* images: BGL_BIND_SAMPLER, u->image */
typedef struct { int kind; uint32_t index; uint32_t stage_mask; } BglBinding;   /* index: stage, block or uniform */

typedef struct BglPipelineEntry {
    uint64_t key_hash;
    void *key;
    size_t key_size;
    VkPipeline pipeline;
    struct BglPipelineEntry *next;
} BglPipelineEntry;

typedef struct BglProgram {
    int is_program;                    /* 1 */
    GLuint name;
    BglShader *shaders[8];
    uint32_t shader_count;
    char *log;
    int linked, link_attempted, delete_pending;
    struct { char name[64]; GLuint location; } attrib_bindings[BGL_MAX_ATTRIBS];
    uint32_t attrib_binding_count;
    /* Link results. */
    VkShaderModule modules[BGL_MAX_STAGES];
    int stage_present[BGL_MAX_STAGES];
    BglReflInput inputs[BGL_MAX_ATTRIBS];
    uint32_t input_count;
    uint32_t output_mask;              /* fragment output locations written */
    BglUniform *uniforms;
    uint32_t uniform_count, location_count;
    uint32_t *location_uniform;        /* location -> uniform index */
    BglBlock blocks[16];
    uint32_t block_count;
    BglBlock ssbos[16];
    uint32_t ssbo_count;
    uint32_t local_size[3];            /* compute programs */
    VkPipeline compute_pipeline;
    uint8_t *defaults[BGL_MAX_STAGES]; /* CPU copy of each stage's default uniform block */
    uint32_t default_size[BGL_MAX_STAGES];
    uint64_t defaults_version;         /* bumped by glUniform*: forces a fresh upload */
    /* Reuse within one command list (ctx->stamp): the last default-block upload and the last descriptor set. */
    uint64_t uploaded_stamp, uploaded_version;
    VkDescriptorBufferInfo uploaded[BGL_MAX_STAGES];
    uint64_t set_stamp, set_hash;
    VkDescriptorSet set;
    BglBinding bindings[64];
    uint32_t binding_count;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    BglPipelineEntry *pipelines[64];   /* hash buckets */
} BglProgram;

/* ---- Vertex arrays ---- */
typedef struct {
    int enabled, integer, normalized;
    GLint size;
    GLenum type;
    GLsizei stride;
    GLintptr offset;
    BglBuffer *buffer;
    GLuint divisor;
} BglAttrib;

typedef struct BglVao {
    GLuint name;
    BglAttrib attribs[BGL_MAX_ATTRIBS];
    BglBuffer *elements;
} BglVao;

/* ---- Fixed-function state ---- */
typedef struct {
    int blend;
    GLenum src_rgb, dst_rgb, src_alpha, dst_alpha, eq_rgb, eq_alpha;
    GLboolean color_mask[4];
} BglBlendState;

typedef struct {
    GLenum func, fail, zfail, zpass;
    GLint ref;
    GLuint value_mask, write_mask;
} BglStencilFace;

/* ---- Upload and descriptor memory per command list ---- */
typedef struct {
    BglRes **chunks;                   /* UPLOAD storage chunks; [0..used] hold this list's data */
    uint32_t chunk_count, chunk_capacity, current;
    VkDeviceSize offset;               /* in chunks[current] */
    VkDescriptorPool *pools;
    uint32_t pool_count, pool_capacity, pool_current;
    BglRes **refs;                     /* resources the list references (use_serial set at submit) */
    uint32_t ref_count, ref_capacity;
    BglRes **dead;                     /* resources released while this list recorded */
    uint32_t dead_count, dead_capacity;
    VkQueryPool queries;               /* BEER_GL_STATS: GPU timestamps (list start, pass begin/end pairs, list end) */
    uint32_t query_count;
    uint8_t query_kind[2048];          /* 0 list start, 1 pass begin, 2 pass end, 3 list end */
    uint16_t query_pass[2048];         /* pass begins: index into pass_meta */
    struct { uint32_t width, height, format, program, draws; } pass_meta[512];
    uint32_t pass_count;
} BglSlot;

typedef struct BglContext {
    /* Creation attributes. */
    int major, minor;
    int profile;                       /* WGL_CONTEXT_CORE_PROFILE_BIT_ARB 1 / COMPATIBILITY 2 */
    int flags;                         /* WGL_CONTEXT_DEBUG_BIT_ARB 1 / FORWARD_COMPATIBLE 2 */
    BglShare *objects;
    pthread_t thread;
    int current;
    uint64_t hdc;
    struct BglSurface *draw, *read;

    /* Command recording (bd11's immediate-context pattern). */
    BD12CmdAllocator *allocators[BGL_RING];
    BD12CmdList *lists[BGL_RING];
    uint64_t list_serial[BGL_RING];
    BglSlot slots[BGL_RING];
    uint32_t ring;
    uint64_t stamp;                    /* identifies the open list (BglRes.stamp) */
    BD12CmdList *cmd;                  /* open list, NULL when nothing is recorded */
    int rendering;                     /* inside vkCmdBeginRendering */
    int barrier_pending;               /* transfer or render work since the last full barrier */
    uint64_t epoch;                    /* current barrier interval (new on every barrier and command list) */
    int hazard;                        /* an operation being prepared touches something written in this interval */
    uint64_t last_serial;

    /* Per-context objects. */
    BglNames vaos, framebuffers;
    BglVao default_vao;

    /* Bindings. */
    BglProgram *program;
    BglVao *vao;
    BglBuffer *array_buffer, *copy_read, *copy_write, *pixel_pack, *pixel_unpack, *uniform_buffer, *texture_buffer;
    struct { BglBuffer *buffer; GLintptr offset; GLsizeiptr size; } ubo[BGL_MAX_UBO], ssbo[BGL_MAX_SSBO];
    BglBuffer *shader_storage, *dispatch_indirect;
    struct { BglTexture *texture; GLint level, layer; GLboolean layered; GLenum access, format; } images[BGL_MAX_IMAGE_UNITS];
    GLuint active_unit;
#define BGL_UNIT_SLOTS 7
    BglTexture *units[BGL_MAX_UNITS][BGL_UNIT_SLOTS];   /* per target slot: 2D, 2D_ARRAY, 3D, CUBE, 2D_MS, 1D, BUFFER */
    BglSampler *samplers[BGL_MAX_UNITS];
    BglFramebuffer *draw_fbo, *read_fbo;   /* NULL = window */
    BglTexture *renderbuffer;

    /* Fixed-function state. */
    GLenum error;
    float clear_color[4];
    double clear_depth;
    GLint clear_stencil;
    GLint viewport[4];
    float depth_range[2];
    GLint scissor[4];
    int scissor_test, depth_test, cull_face, polygon_offset_fill, stencil_test, primitive_restart,
        primitive_restart_fixed, logic_op_enabled, depth_clamp, rasterizer_discard, framebuffer_srgb;
    GLboolean depth_mask;
    GLenum depth_func, cull_mode, front_face, polygon_mode, logic_op, provoking_vertex;
    float polygon_offset_factor, polygon_offset_units, line_width, point_size;
    BglBlendState blend[BGL_MAX_DRAW_BUFFERS];
    float blend_color[4];
    BglStencilFace stencil[2];         /* front, back */
    GLuint primitive_restart_index;
    float current_attrib[BGL_MAX_ATTRIBS][4];
    struct { GLint alignment, row_length, image_height, skip_pixels, skip_rows, skip_images; } pack, unpack;
    int viewport_initialized;
    GLint patch_vertices;              /* glPatchParameteri(GL_PATCH_VERTICES) */
    int swap_interval;

    /* Draw-time caches. */
    VkPipeline bound_pipeline;
    BglTarget target;                  /* the open render pass */
} BglContext;

typedef struct BglSurface {
    uint64_t hwnd;
    int pixel_format;
    uint32_t width, height;
    BglRes *color, *depth, *present;
    struct BglSurface *next;
} BglSurface;

/* Process-wide Vulkan state (bgl_vk.c). */
typedef struct {
    BD12Device *device;
    BD12Queue *queue;
    BD12Fence *retire;                 /* timeline: every BGL submission signals the next serial */
    uint64_t serial;
    pthread_mutex_t lock;
    VkFormat depth_format;             /* D24S8 when supported, else D32S8 */
    char renderer[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE + 32];   /* GL_RENDERER */
    BglRes *dummy_buffer;              /* 64 KiB of zeros: unbound uniform blocks and constant attributes */
    BglRes *dummy_image;               /* 1x1 RGBA (0,0,0,1): unbound or incomplete textures */
    VkSampler dummy_sampler;
    float timestamp_period;            /* ns per timestamp tick */
} BglVk;

extern BglVk g_bgl;

/* Vulkan 1.3 dynamic-state commands bd12's function table does not load. */
typedef struct {
    PFN_vkCmdSetCullMode CmdSetCullMode;
    PFN_vkCmdSetFrontFace CmdSetFrontFace;
    PFN_vkCmdSetDepthTestEnable CmdSetDepthTestEnable;
    PFN_vkCmdSetDepthWriteEnable CmdSetDepthWriteEnable;
    PFN_vkCmdSetDepthCompareOp CmdSetDepthCompareOp;
    PFN_vkCmdSetDepthBiasEnable CmdSetDepthBiasEnable;
    PFN_vkCmdSetDepthBias CmdSetDepthBias;
    PFN_vkCmdSetStencilTestEnable CmdSetStencilTestEnable;
    PFN_vkCmdSetStencilOp CmdSetStencilOp;
    PFN_vkCmdSetStencilCompareMask CmdSetStencilCompareMask;
    PFN_vkCmdSetStencilWriteMask CmdSetStencilWriteMask;
    PFN_vkCmdSetPrimitiveRestartEnable CmdSetPrimitiveRestartEnable;
    PFN_vkCmdSetRasterizerDiscardEnable CmdSetRasterizerDiscardEnable;
} BglVkExtra;
extern BglVkExtra g_bglvk;

BglContext *bgl_current(void);
void bgl_set_error(BglContext *ctx, GLenum error);
#define BGL_CTX(ctx) BglContext *ctx = bgl_current(); if (!ctx) return
#define BGL_CTXV(ctx, value) BglContext *ctx = bgl_current(); if (!ctx) return value

/* bgl_vk.c: device, recording, memory */
int bgl_vk_init(void);
BD12CmdList *bgl_cmd(BglContext *ctx);
uint64_t bgl_flush(BglContext *ctx, int wait);
int bgl_wait_serial(uint64_t serial);
uint64_t bgl_completed(void);
BglRes *bgl_res_buffer(VkDeviceSize size);                       /* host-visible storage (zeroed) */
BglRes *bgl_res_buffer_vram(VkDeviceSize size);                  /* device-local storage (contents undefined) */
BglRes *bgl_res_image(const BD12ImageDesc *desc);
void bgl_res_release(BglContext *ctx, BglRes *res);              /* destroyed once the GPU is done with it */
void bgl_ref(BglContext *ctx, BglRes *res);                      /* the open list uses `res` */
int bgl_res_busy(BglContext *ctx, BglRes *res);
void bgl_image_init(BglContext *ctx, BglRes *res);               /* UNDEFINED -> GENERAL, outside a render pass */
void *bgl_upload(BglContext *ctx, VkDeviceSize size, VkDeviceSize align, BglRes **res, VkDeviceSize *offset);
VkDescriptorSet bgl_descriptor_set(BglContext *ctx, VkDescriptorSetLayout layout);
void bgl_transfer_begin(BglContext *ctx);                        /* ends rendering; barrier before transfers */
/* Hazard tracking: an operation checks what it reads and writes (bgl_check), barriers only when one of them was
 * written by the GPU in the current interval (bgl_sync), then records its writes (bgl_wrote). */
void bgl_check(BglContext *ctx, BglRes *res);
void bgl_check_range(BglContext *ctx, BglRes *res, VkDeviceSize offset, VkDeviceSize size);
void bgl_wrote(BglContext *ctx, BglRes *res);
void bgl_wrote_range(BglContext *ctx, BglRes *res, VkDeviceSize offset, VkDeviceSize size);
void bgl_sync(BglContext *ctx);                                  /* outside a render pass */
/* A transfer reading `src` (may be NULL) and writing [dst_offset, +dst_size) of `dst` (size 0 = all of it). */
void bgl_transfer(BglContext *ctx, BglRes *src, BglRes *dst, VkDeviceSize dst_offset, VkDeviceSize dst_size);
void bgl_barrier(BglContext *ctx);                               /* full barrier now (outside a render pass) */
int bgl_begin_rendering(BglContext *ctx);
int bgl_gl_clip_depth(void);
int bgl_mipgen_compute(BglContext *ctx, struct BglTexture *texture, uint32_t base, uint32_t top);   /* bgl_mipgen.c */                                     /* pipelines use GL clip depth */
void bgl_end_rendering(BglContext *ctx);
int bgl_surface_resize(BglSurface *surface, uint32_t width, uint32_t height);
int bgl_present(BglContext *ctx, BglSurface *surface);
void bgl_context_release_vk(BglContext *ctx);

/* bgl_objects.c: names and share groups */
BglShare *bgl_share_create(void);
GLuint bgl_name_alloc(BglNames *names, void *object);
void *bgl_name_get(BglNames *names, GLuint name);
void bgl_name_set(BglNames *names, GLuint name, void *object);
void bgl_name_free(BglNames *names, GLuint name);

/* bgl_buffer.c */
BglBuffer *bgl_buffer_get(BglContext *ctx, GLuint name);
BglBuffer **bgl_buffer_target(BglContext *ctx, GLenum target);
int bgl_buffer_ensure(BglContext *ctx, BglBuffer *buffer);       /* storage exists (size >= 1) */
void *bgl_buffer_cpu(BglContext *ctx, BglBuffer *buffer);        /* CPU view (moves VRAM storage back to the host) */
void bgl_buffer_ref(BglBuffer *buffer);                          /* VAO attachments hold references */
void bgl_buffer_unref(BglContext *ctx, BglBuffer *buffer);

/* bgl_texture.c */
const BglFormat *bgl_format(GLenum internal);
BglTexture *bgl_texture_create(GLenum target);
void bgl_texture_ref(BglTexture *texture);                       /* framebuffer attachments hold references */
void bgl_texture_unref(BglContext *ctx, BglTexture *texture);
BglTexture *bgl_texture_get(BglContext *ctx, GLuint name);
int bgl_texture_alloc(BglContext *ctx, BglTexture *texture, const BglFormat *format, uint32_t width, uint32_t height,
                      uint32_t depth, uint32_t levels, uint32_t samples);
VkImageView bgl_texture_view(BglTexture *texture, int for_sampling, uint32_t level, int32_t layer);
VkBufferView bgl_texture_buffer_view(BglContext *ctx, BglTexture *texture);
VkSampler bgl_sampler_for(BglContext *ctx, const BglSamplerState *state, const BglTexture *texture);
int bgl_unit_slot(GLenum target);
void bgl_sampler_defaults(BglSamplerState *state, GLenum target);

/* bgl_fbo.c */
int bgl_target_build(BglContext *ctx, BglTarget *target);       /* the current draw framebuffer */

/* bgl_shader.c */
void bgl_program_upload_defaults(BglContext *ctx, BglProgram *program, VkDescriptorBufferInfo *out);

/* bgl_draw.c */
void bgl_state_defaults(BglContext *ctx);

/* bgl_texture.c */
VkImageView bgl_texture_storage_view(BglTexture *texture, uint32_t level, int layered, int32_t layer);

/* bgl_debug.c: BEER_GL_STATS=1 prints these every 2 seconds */
typedef struct {
    uint64_t draws, dispatches, draw_ns, descriptor_sets, pipelines_created, pipeline_ns, upload_bytes, render_passes,
        barriers, submits, fence_submits, waits, wait_ns, ring_waits, ring_wait_ns, transfers, vram_promotions,
        vram_bytes, vram_demotions, gpu_lists, gpu_span_ns, gpu_pass_ns, barrier_why[6];
} BglStats;
extern BglStats g_bgl_stats;
extern int g_bgl_stats_on;
uint64_t bgl_now_ns(void);
void bgl_stats_pass_draw(BglContext *ctx, uint32_t program, uint32_t draws);   /* attribute draws to the open pass */
void bgl_stats_pass_time(uint32_t width, uint32_t height, uint32_t format, uint32_t program, uint32_t draws, uint64_t ns);
void bgl_stats_pass_report(double frames);
/* bgl_debug.c */
void bgl_debug_frame(BglContext *ctx);                           /* BEER_GL_DUMP_DIR texture dumps */
int bgl_trace_texture(const BglTexture *texture);               /* BEER_GL_TRACE_TEXTURE=<name> */
/* Runtime debug switches: files <BEER_GL_DUMP_DIR>/nocull, blendnodepth, nodepth (checked every frame). */
extern int g_bgl_dbg_nocull, g_bgl_dbg_blend_nodepth, g_bgl_dbg_nodepth, g_bgl_dbg_noblend;
extern int g_bgl_dbg_checkidx, g_bgl_dbg_pixel;
void bgl_debug_pixel_after(BglContext *ctx, GLenum mode, GLsizei count);
void bgl_debug_check_draw(BglContext *ctx, GLsizei count, GLenum type, const void *indices, GLint base_vertex);
