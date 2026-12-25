#define _GNU_SOURCE
/* BD11 part 3: ID3D11DeviceContext. One implementation serves immediate and deferred contexts:
 * every method builds a B11Op; ctx_emit() either executes it (immediate) or records it
 * (deferred). ExecuteCommandList replays the recorded ops through the immediate path. */

#include "bd11.h"
#include "bd11_context_state.h"
#include <sys/mman.h>
#include <stdatomic.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { B11Obj *obj; uint32_t stride, offset; } VbEnt;
typedef struct {
    B11Obj *rtv[B11_MAX_RT];
    B11Obj *dsv;
    uint32_t rtv_count;
    uint32_t uav_start, uav_count;
    B11Obj *uav[B11_MAX_UAV];
    uint32_t uav_initial[B11_MAX_UAV];
} RtOp;

/* Scoped C guards keep typed Win64 entry points (including float arguments)
 * intact, and release on every early return. Changing protection mode while
 * other threads make unprotected calls requires caller synchronization, just
 * as using the context with protection disabled does. */
typedef struct { pthread_mutex_t *lock; } B11ContextGuard;
static B11ContextGuard context_guard(B11Context *c)
{
    B11ContextGuard g = { NULL };
    if (c->type == 0 && atomic_load(&c->multithread_protected)) {
        g.lock = &c->obj.dev->lock;
        pthread_mutex_lock(g.lock);
    }
    return g;
}
static void context_guard_leave(B11ContextGuard *g)
{
    if (g->lock) pthread_mutex_unlock(g->lock);
}
#define CTX_GUARD(c) B11ContextGuard guard __attribute__((cleanup(context_guard_leave))) = context_guard(c)

/* ---- shadow state ------------------------------------------------------------------------- */

static void set_obj(B11Obj **slot, B11Obj *obj)
{
    if (*slot == obj) return;
    b11_retain(obj);
    B11Obj *old = *slot;
    *slot = obj;
    if (old) b11_release(old);
}

void b11_state_clear(B11Context *ctx)
{
    CTX_GUARD(ctx);
    b11_pipeline_state_reset(&ctx->st);
    b11_context_state_invalidate(ctx);
}

B11HR b11_context_state_swap(B11Context *ctx, B11ContextState *state, B11ContextState **previous)
{
    if (!ctx) return B11_E_INVALIDARG;
    CTX_GUARD(ctx);
    if (!state) return B11_S_OK;
    if (ctx->type != 0 || state->dev != ctx->obj.dev ||
        state->feature_level != ctx->obj.dev->feature_level) return B11_E_INVALIDARG;
    if (ctx->active_state == state) {
        if (previous) { b11_context_state_retain(state); *previous = state; }
        return B11_S_OK;
    }
    /* All fallible work precedes mutation. Materialize the original default
     * only on the first switch, preserving the then-current application state. */
    if (!ctx->default_state) {
        B11ContextState *initial;
        B11HR hr = b11_context_state_create(ctx->obj.dev, ctx->obj.dev->feature_level, &initial);
        if (hr != B11_S_OK) return hr;
        ctx->default_state = initial;
        b11_context_state_retain(initial);
        ctx->active_state = initial;
    }
    B11ContextState *outgoing = ctx->active_state;
    b11_pipeline_state_copy(&outgoing->st, &ctx->st);
    b11_context_state_retain(state);
    b11_pipeline_state_copy(&ctx->st, &state->st);
    ctx->active_state = state;
    b11_context_state_invalidate(ctx);
    if (previous) { b11_context_state_retain(outgoing); *previous = outgoing; }
    b11_context_state_release(outgoing);
    return B11_S_OK;
}

static B11Obj *view_resource(B11Obj *view) { return view ? ((B11View *)view)->resource : NULL; }

static void set_srv(B11PipelineState *s, uint32_t stage, uint32_t slot, B11Obj *view)
{
    set_obj(&s->srv[stage][slot], view);
    s->srv_res[stage][slot] = view_resource(view);
    if (view && slot >= s->srv_end[stage]) s->srv_end[stage] = slot + 1;
}

/* D3D11 unbinds shader-resource/UAV bindings of a resource that becomes a render target. */
static void unbind_hazards(B11Context *ctx, B11Obj *resource)
{
    if (!resource) return;
    B11PipelineState *s = &ctx->st;
    for (int st = 0; st < B11_STAGE_COUNT; ++st) {
        for (uint32_t i = 0; i < s->srv_end[st]; ++i)
            if (s->srv_res[st][i] == resource) set_srv(s, (uint32_t)st, i, NULL);
        for (int i = 0; i < B11_MAX_UAV; ++i)
            if (s->uav[st][i] && view_resource(s->uav[st][i]) == resource) set_obj(&s->uav[st][i], NULL);
    }
}

static void apply_state(B11Context *ctx, const B11Op *op)
{
    B11PipelineState *s = &ctx->st;
    switch (op->type) {
    case B11_OP_SET_IA_LAYOUT: set_obj(&s->layout, op->obj[0]); ctx->dirty |= B11_DIRTY_PIPELINE; break;
    case B11_OP_SET_IA_VB: {
        const VbEnt *e = op->data;
        for (uint32_t i = 0; i < op->b && op->a + i < B11_MAX_VB; ++i) {
            const uint32_t slot = op->a + i;
            set_obj(&s->vb[slot], e[i].obj);
            s->vb_stride[slot] = e[i].stride;
            s->vb_offset[slot] = e[i].offset;
        }
        ctx->dirty |= B11_DIRTY_VB;
        break;
    }
    case B11_OP_SET_IA_IB:
        set_obj(&s->ib, op->obj[0]); s->ib_format = op->a; s->ib_offset = op->b; ctx->dirty |= B11_DIRTY_IB; break;
    case B11_OP_SET_TOPOLOGY: s->topology = op->a; ctx->dirty |= B11_DIRTY_TOPOLOGY | B11_DIRTY_PIPELINE; break;
    case B11_OP_SET_SHADER: if (op->a < B11_STAGE_COUNT) set_obj(&s->shader[op->a], op->obj[0]); ctx->dirty |= B11_DIRTY_PIPELINE; break;
    case B11_OP_SET_CB: {
        B11Obj *const *e = op->data;
        for (uint32_t i = 0; i < op->c && op->b + i < B11_MAX_CBV; ++i) set_obj(&s->cb[op->a][op->b + i], e[i]);
        break;
    }
    case B11_OP_SET_SRV: {
        B11Obj *const *e = op->data;
        for (uint32_t i = 0; i < op->c && op->b + i < B11_MAX_SRV; ++i) {
            /* Rebinding the bound view: it was checked against the targets when bound, and binding a target
             * since then would have unbound it. */
            if (e[i] && s->srv[op->a][op->b + i] == e[i]) continue;
            B11Obj *res = view_resource(e[i]);
            /* A resource bound for writing cannot also be read. */
            if (res) {
                for (uint32_t r = 0; r < s->rtv_count; ++r)
                    if (view_resource(s->rtv[r]) == res) { res = NULL; break; }
                if (res && s->dsv && view_resource(s->dsv) == res &&
                    !(((B11View *)s->dsv)->flags & 1)) res = NULL;
            }
            set_srv(s, op->a, op->b + i, res || !e[i] ? e[i] : NULL);
        }
        break;
    }
    case B11_OP_SET_SAMPLER: {
        B11Obj *const *e = op->data;
        for (uint32_t i = 0; i < op->c && op->b + i < B11_MAX_SAMPLER; ++i) set_obj(&s->sampler[op->a][op->b + i], e[i]);
        break;
    }
    case B11_OP_SET_UAV_CS: {
        const struct { B11Obj *obj; uint32_t initial; } *e = op->data;
        if (g_b11_trace_frame >= 0 && (long)ctx->obj.dev->frame == g_b11_trace_frame && getenv("BEER_BD11_TRACE_CS")) {
            fprintf(stderr, "[BD11 CSUAV] start=%u num=%u:", op->a, op->b);
            for (uint32_t i = 0; i < op->b; ++i)
                fprintf(stderr, " %p", e[i].obj ? (void *)((B11View *)e[i].obj)->resource : NULL);
            fprintf(stderr, "\n");
        }
        for (uint32_t i = 0; i < op->b && op->a + i < B11_MAX_UAV; ++i) {
            set_obj(&s->uav[B11_STAGE_CS][op->a + i], e[i].obj);
            s->uav_initial[B11_STAGE_CS][op->a + i] = e[i].initial;
        }
        break;
    }
    case B11_OP_SET_RT: {
        const RtOp *r = op->data;
        for (uint32_t i = 0; i < B11_MAX_RT; ++i) set_obj(&s->rtv[i], i < r->rtv_count ? r->rtv[i] : NULL);
        set_obj(&s->dsv, r->dsv);
        s->rtv_count = r->rtv_count;
        for (uint32_t i = 0; i < r->rtv_count; ++i) unbind_hazards(ctx, view_resource(r->rtv[i]));
        if (r->dsv && !(((B11View *)r->dsv)->flags & 1)) unbind_hazards(ctx, view_resource(r->dsv));
        if (r->uav_start != 0xffffffffu)
            for (uint32_t i = 0; i < r->uav_count && r->uav_start + i < B11_MAX_UAV; ++i) {
                set_obj(&s->uav[B11_STAGE_PS][r->uav_start + i], r->uav[i]);
                s->uav_initial[B11_STAGE_PS][r->uav_start + i] = r->uav_initial[i];
                unbind_hazards(ctx, view_resource(r->uav[i]));
            }
        ctx->dirty |= B11_DIRTY_TARGETS | B11_DIRTY_PIPELINE | B11_DIRTY_VIEWPORT | B11_DIRTY_SCISSOR;
        break;
    }
    case B11_OP_SET_BLEND:
        set_obj(&s->blend, op->obj[0]);
        s->blend_factor[0] = *(const float *)&op->b; s->blend_factor[1] = *(const float *)&op->c;
        s->blend_factor[2] = *(const float *)&op->d; s->blend_factor[3] = *(const float *)&op->e;
        s->sample_mask = op->a;
        ctx->dirty |= B11_DIRTY_PIPELINE | B11_DIRTY_BLEND_CONST;
        break;
    case B11_OP_SET_DEPTH: set_obj(&s->depth, op->obj[0]); s->stencil_ref = op->a; ctx->dirty |= B11_DIRTY_PIPELINE | B11_DIRTY_STENCIL_REF; break;
    case B11_OP_SET_RASTER: set_obj(&s->raster, op->obj[0]); ctx->dirty |= B11_DIRTY_PIPELINE | B11_DIRTY_SCISSOR; break;
    case B11_OP_SET_VIEWPORTS:
        s->viewport_count = op->a > B11_MAX_VIEWPORTS ? B11_MAX_VIEWPORTS : op->a;
        if (op->data) memcpy(s->viewports, op->data, (size_t)s->viewport_count * 24);
        ctx->dirty |= B11_DIRTY_VIEWPORT | B11_DIRTY_SCISSOR;
        break;
    case B11_OP_SET_SCISSORS:
        s->scissor_count = op->a > B11_MAX_VIEWPORTS ? B11_MAX_VIEWPORTS : op->a;
        if (op->data) memcpy(s->scissors, op->data, (size_t)s->scissor_count * 16);
        ctx->dirty |= B11_DIRTY_SCISSOR;
        break;
    case B11_OP_SET_PREDICATION: set_obj(&s->predicate, op->obj[0]); s->predicate_value = op->a; break;
    case B11_OP_CLEAR_STATE: b11_state_clear(ctx); break;
    default: break;
    }
}

/* Payload of B11_OP_BUFFER_RENAME: the slice a deferred DISCARD map wrote, owned by the op until it executes. */
typedef struct { BD12Buffer *slice; int consumed; } B11RenameOp;

/* ---- texture state ------------------------------------------------------------------------- */

static int bd12_format_has_stencil(uint32_t dxgi)
{
    return (dxgi >= 19 && dxgi <= 22) || (dxgi >= 44 && dxgi <= 47);
}

void b11_texture_use(B11Context *ctx, B11Texture *t, uint32_t state)
{
    CTX_GUARD(ctx);
    if (!t->image || t->state == state) return;
    BD12CmdList *cmd = b11_cmd(ctx->obj.dev);
    bd12_cmd_transition_image(cmd, t->image, BD12_ALL_SUBRESOURCES, t->state, state);
    t->state = state;
}

static void buffer_mark_used(B11Buffer *b)
{
    if (b->desc.usage != B11_USAGE_DYNAMIC && b->desc.usage != B11_USAGE_STAGING) return;
    b->backing_serial[b->current] = b->obj.dev->serial + 1;
}

/* ---- pipeline cache ------------------------------------------------------------------------ */

static const uint8_t *shader_code(B11Obj *s, size_t *size)
{
    if (!s) { *size = 0; return NULL; }
    *size = ((B11Shader *)s)->size;
    return ((B11Shader *)s)->bytecode;
}

static BD12GraphicsPipeline *get_pso(B11Context *ctx)
{
    B11Device *dev = ctx->obj.dev;
    B11PipelineState *s = &ctx->st;
    B11Shader *vs = (B11Shader *)s->shader[B11_STAGE_VS], *ps = (B11Shader *)s->shader[B11_STAGE_PS];
    B11Shader *hs = (B11Shader *)s->shader[B11_STAGE_HS], *ds = (B11Shader *)s->shader[B11_STAGE_DS],
              *gs = (B11Shader *)s->shader[B11_STAGE_GS];
    if (!vs) return NULL;
    if (!hs || !ds) hs = ds = NULL;        /* a lone hull or domain shader is inactive */
    uint32_t topo_type = 3;
    switch (s->topology) {
    case 1: topo_type = 1; break;
    case 2: case 3: case 10: case 11: topo_type = 2; break;
    default: topo_type = 3; break;
    }
    if (s->topology >= 33) topo_type = 4;
    uint32_t rt_formats[B11_MAX_RT];
    for (uint32_t i = 0; i < s->rtv_count; ++i) rt_formats[i] = s->rtv[i] ? ((B11View *)s->rtv[i])->format : 0;
    const uint32_t ds_format = s->dsv ? ((B11View *)s->dsv)->format : 0;
    uint32_t samples = 1;
    /* The first bound attachment gives the sample count. A depth- or stencil-only pass has just the DSV; building its
     * pipeline single-sampled drew at the wrong scale into a multisampled target (Skia's stencil-then-cover paths). */
    const B11View *sampled = (const B11View *)s->dsv;
    for (uint32_t i = s->rtv_count; i-- > 0;) if (s->rtv[i]) sampled = (const B11View *)s->rtv[i];
    if (sampled && sampled->resource && sampled->resource->kind == B11_TEXTURE)
        samples = ((B11Texture *)sampled->resource)->desc.samples;
    const B11State *blend = (const B11State *)s->blend, *depth = (const B11State *)s->depth,
                   *raster = (const B11State *)s->raster;
    const B11Layout *layout = (const B11Layout *)s->layout;
    uint64_t key = 1469598103934665603ull;
#define MIX(v) do { key = (key ^ (uint64_t)(v)) * 1099511628211ull; } while (0)
    MIX(vs->hash); MIX(ps ? ps->hash : 0); MIX(layout ? layout->hash : 0);
    MIX(hs ? hs->hash : 4); MIX(ds ? ds->hash : 5); MIX(gs ? gs->hash : 6);
    MIX(blend ? blend->hash : 1); MIX(depth ? depth->hash : 2); MIX(raster ? raster->hash : 3);
    MIX(topo_type); MIX(s->rtv_count); MIX(ds_format); MIX(samples);
    for (uint32_t i = 0; i < s->rtv_count; ++i) MIX(rt_formats[i]);
#undef MIX
    B11PsoEntry *e = dev->pso[key & 4095];
    for (; e; e = e->next) if (e->key == key) return e->pipeline;

    BD12PsoDesc pso;
    bd12_pso_defaults(&pso);
    size_t vs_size = 0, ps_size = 0;
    pso.vs = shader_code(&vs->obj, &vs_size); pso.vs_size = vs_size;
    pso.ps = shader_code(ps ? &ps->obj : NULL, &ps_size); pso.ps_size = ps_size;
    pso.hs = shader_code(hs ? &hs->obj : NULL, &pso.hs_size);
    pso.ds = shader_code(ds ? &ds->obj : NULL, &pso.ds_size);
    pso.gs = shader_code(gs ? &gs->obj : NULL, &pso.gs_size);
    if (layout) { pso.input_elements = layout->elements; pso.input_count = layout->count; }
    if (blend) {
        const uint32_t *w = (const uint32_t *)blend->desc;
        pso.alpha_to_coverage = w[0];
        pso.independent_blend = w[1];
        for (int i = 0; i < 8; ++i) {
            const uint32_t *r = w + 2 + i * 8;
            pso.blend[i] = (BD12PsoBlend){ r[0], 0, r[1], r[2], r[3], r[4], r[5], r[6], 4, r[7] & 0xf };
            if (getenv("BEER_BD11_NO_BLEND")) pso.blend[i].enable = 0;     /* diagnostic: opaque output */
        }
    }
    if (depth) {
        const uint32_t *w = (const uint32_t *)depth->desc;
        pso.depth_enable = w[0]; pso.depth_write_mask = w[1]; pso.depth_func = w[2]; pso.stencil_enable = w[3];
        if (getenv("BEER_BD11_NO_STENCIL")) pso.stencil_enable = 0;       /* diagnostic */
        pso.stencil_read_mask = depth->desc[16]; pso.stencil_write_mask = depth->desc[17];
        pso.stencil_front = (BD12PsoStencil){ w[5], w[6], w[7], w[8] };
        pso.stencil_back = (BD12PsoStencil){ w[9], w[10], w[11], w[12] };
    }
    if (raster) {
        const uint32_t *w = (const uint32_t *)raster->desc;
        pso.fill_mode = w[0]; pso.cull_mode = w[1]; pso.front_ccw = w[2];
        pso.depth_bias = (int32_t)w[3];
        memcpy(&pso.depth_bias_clamp, &w[4], 4); memcpy(&pso.slope_bias, &w[5], 4);
        pso.depth_clip = w[6];
    }
    pso.topology_type = topo_type;
    pso.strip_cut = (s->topology == 3 || s->topology == 5) ? 1 : 0;
    pso.rt_count = s->rtv_count;
    for (uint32_t i = 0; i < s->rtv_count; ++i) pso.rt_formats[i] = rt_formats[i];
    pso.ds_format = ds_format;
    pso.samples = samples;
    BD12GraphicsPipeline *pipeline = bd12_pso_create_graphics(dev->bd, &pso);
    if (!pipeline) fprintf(stderr, "[BD11] pipeline creation failed (vs=%016llx ps=%016llx)\n",
                           (unsigned long long)vs->hash, (unsigned long long)(ps ? ps->hash : 0));
    e = calloc(1, sizeof(*e));
    if (e) {
        e->key = key; e->pipeline = pipeline;
        e->next = dev->pso[key & 4095];
        dev->pso[key & 4095] = e;
    }
    return pipeline;
}

/* ---- descriptor resolution (called by BD12 at draw / dispatch) ----------------------------- */

static uint32_t translator_stage_to_b11(uint32_t stage)
{
    switch (stage) {
    case 0: return B11_STAGE_CS;
    case 1: return B11_STAGE_VS;
    case 2: return B11_STAGE_PS;
    case 5: return B11_STAGE_GS;
    case 6: return B11_STAGE_HS;
    case 7: return B11_STAGE_DS;
    default: return B11_STAGE_VS;
    }
}

VkDescriptorSet b11_resolve_hook(BD12CmdList *list, void *user, const BD12ShaderBinding *bindings,
                                 const VkDescriptorType *types, uint32_t count,
                                 VkDescriptorSetLayout layout, int compute)
{
    (void)compute;
    B11Context *ctx = user;
    CTX_GUARD(ctx);
    B11Device *dev = ctx->obj.dev;
    BD12Device *bd = list->device;
    /* Allocated here only if the writes overflow the arrays; otherwise BD12's set cache reuses an identical set. */
    VkDescriptorSet set = VK_NULL_HANDLE;
    enum { MAX = 128 };
    VkWriteDescriptorSet writes[MAX];
    VkDescriptorBufferInfo buffer_infos[MAX];
    VkDescriptorImageInfo image_infos[MAX];
    VkBufferView views[MAX];
    uint32_t wn = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const BD12ShaderBinding *b = &bindings[i];
        const uint32_t stage = translator_stage_to_b11(b->stage);
        if (wn == MAX) {
            if (!set && !(set = bd12_allocate_descriptor_set(list->allocator, layout))) return VK_NULL_HANDLE;
            for (uint32_t k = 0; k < wn; ++k) writes[k].dstSet = set;
            bd->vk.UpdateDescriptorSets(bd->device, wn, writes, 0, NULL);
            wn = 0;
        }
        VkWriteDescriptorSet *w = &writes[wn];
        *w = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                                     .dstBinding = b->binding, .descriptorCount = 1, .descriptorType = types[i] };
        const uint32_t reg = b->reg;
        switch (types[i]) {
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: {
            B11Buffer *cb = reg < B11_MAX_CBV ? (B11Buffer *)ctx->st.cb[stage][reg] : NULL;
            VkBuffer vb = VK_NULL_HANDLE;
            VkDeviceSize range = 0;
            if (cb) {
                BD12Buffer *bk = b11_buffer_current(cb);
                buffer_mark_used(cb);
                vb = bk->buffer;
                range = (cb->desc.byte_width + 15u) & ~15u;
                if (range > bd->max_uniform_range) range = bd->max_uniform_range;
            } else if (dev->null_buffer) {
                vb = dev->null_buffer->buffer;
                range = 4096 * 16;
            }
            buffer_infos[wn] = (VkDescriptorBufferInfo){ vb, 0, range ? range : VK_WHOLE_SIZE };
            w->pBufferInfo = &buffer_infos[wn];
            break;
        }
        case VK_DESCRIPTOR_TYPE_SAMPLER: {
            B11State *ss = reg < B11_MAX_SAMPLER ? (B11State *)ctx->st.sampler[stage][reg] : NULL;
            VkSamplerCreateInfo info;
            if (ss) info = ss->sampler;
            else info = (VkSamplerCreateInfo){ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
                .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = VK_LOD_CLAMP_NONE };
            if (getenv("BEER_BD11_FORCE_NEAREST")) {          /* diagnostic: filtering a depth image may be what breaks depth reads */
                info.magFilter = info.minFilter = VK_FILTER_NEAREST;
                info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                info.anisotropyEnable = VK_FALSE;
            }
            image_infos[wn] = (VkDescriptorImageInfo){ bd12_sampler_get(bd, &info), VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
            w->pImageInfo = &image_infos[wn];
            break;
        }
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: {
            B11View *v = NULL;
            if (types[i] == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) v = reg < B11_MAX_SRV ? (B11View *)ctx->st.srv[stage][reg] : NULL;
            else v = reg < B11_MAX_UAV ? (B11View *)ctx->st.uav[stage][reg] : NULL;
            VkImageView iv = VK_NULL_HANDLE;
            VkImageLayout layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
            if (v && v->desc && v->desc->image_view) {
                iv = v->desc->image_view;
                layout_ = v->desc->image_layout;
                if (v->desc->image) bd12_image_ensure_initialized(list, v->desc->image);
            }
            image_infos[wn] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, iv, layout_ };
            w->pImageInfo = &image_infos[wn];
            break;
        }
        default: {   /* texel buffers */
            B11View *v = NULL;
            if (types[i] == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) v = reg < B11_MAX_SRV ? (B11View *)ctx->st.srv[stage][reg] : NULL;
            else v = reg < B11_MAX_UAV ? (B11View *)ctx->st.uav[stage][reg] : NULL;
            VkBufferView bv = VK_NULL_HANDLE;
            if (v && v->desc) {
                bv = v->desc->buffer_view;
                /* A renamed buffer (dynamic Map DISCARD, CPU-written versions) lives in a different VkBuffer than
                 * the one the view was created on: view its current version. */
                BD12Buffer *src = v->desc->source_buffer;
                if (v->resource && v->resource->kind == B11_BUFFER && ((B11Buffer *)v->resource)->backing_count) {
                    BD12Buffer *cur = b11_buffer_current((B11Buffer *)v->resource);
                    if (cur && cur != src) { src = cur; bv = VK_NULL_HANDLE; }
                }
                if (!bv && src)
                    bv = bd12_buffer_view(src, v->desc->format, v->desc->offset, v->desc->range,
                                          types[i] == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER);
                if (v->resource && v->resource->kind == B11_BUFFER) buffer_mark_used((B11Buffer *)v->resource);
            }
            views[wn] = bv;
            w->pTexelBufferView = &views[wn];
            break;
        }
        }
        ++wn;
    }
    if (!set) return bd12_descriptor_set_for_writes(list->allocator, layout, writes, wn);
    for (uint32_t k = 0; k < wn; ++k) writes[k].dstSet = set;
    if (wn) bd->vk.UpdateDescriptorSets(bd->device, wn, writes, 0, NULL);
    return set;
}

/* ---- draw preparation --------------------------------------------------------------------- */

static void use_srvs(B11Context *ctx, int compute)
{
    B11PipelineState *s = &ctx->st;
    const int first = compute ? B11_STAGE_CS : 0, last = compute ? B11_STAGE_CS : B11_STAGE_PS;
    for (int st = first; st <= last; ++st) {
        if (!s->shader[st]) continue;
        for (uint32_t i = 0; i < s->srv_end[st]; ++i) {
            B11Obj *r = s->srv_res[st][i];
            if (r && r->kind == B11_TEXTURE)
                b11_texture_use(ctx, (B11Texture *)r, BD12_STATE_PIXEL_SHADER_RESOURCE | BD12_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        for (int i = 0; i < B11_MAX_UAV; ++i) {
            B11View *v = (B11View *)s->uav[st][i];
            if (v && v->resource && v->resource->kind == B11_TEXTURE)
                b11_texture_use(ctx, (B11Texture *)v->resource, BD12_STATE_UNORDERED_ACCESS);
        }
    }
}

uint64_t g_b11_stats[16];
uint64_t g_b11_map_stats[8][3];
enum { ST_DRAW, ST_DRAW_SKIPPED, ST_CLEAR_RTV, ST_CLEAR_DSV, ST_COPY, ST_UPDATE, ST_BUFWRITE, ST_REPLAY_OPS, ST_LISTS,
       ST_INDIRECT };

static int prepare_draw(B11Context *ctx)
{
    B11Device *dev = ctx->obj.dev;
    B11PipelineState *s = &ctx->st;
    BD12CmdList *cmd = b11_cmd(dev);
    if (ctx->generation != dev->cmd_generation) {
        ctx->generation = dev->cmd_generation;
        ctx->dirty = B11_DIRTY_ALL;
        memset(ctx->bound_vb_va, 0, sizeof(ctx->bound_vb_va));
        ctx->bound_ib_va = 0;
    }
    cmd->resolve_user = ctx;
    BD12GraphicsPipeline *pipeline = get_pso(ctx);
    if (!pipeline) { g_b11_stats[ST_DRAW_SKIPPED]++; return 0; }
    g_b11_stats[ST_DRAW]++;

    /* Resource states first: transitions cannot happen inside a rendering scope. */
    use_srvs(ctx, 0);
    BD12Descriptor rtv[B11_MAX_RT];
    const BD12Descriptor *rtv_ptr[B11_MAX_RT];
    uint32_t rt_w = 0, rt_h = 0;
    for (uint32_t i = 0; i < s->rtv_count; ++i) {
        B11View *v = (B11View *)s->rtv[i];
        if (!v || !v->desc) { memset(&rtv[i], 0, sizeof(rtv[i])); rtv_ptr[i] = &rtv[i]; continue; }
        if (v->resource && v->resource->kind == B11_TEXTURE) b11_texture_use(ctx, (B11Texture *)v->resource, BD12_STATE_RENDER_TARGET);
        rtv[i] = *v->desc;
        rtv_ptr[i] = &rtv[i];
        if (!rt_w) { rt_w = v->desc->width; rt_h = v->desc->height; }
    }
    BD12Descriptor dsv;
    const BD12Descriptor *dsv_ptr = NULL;
    if (s->dsv) {
        B11View *v = (B11View *)s->dsv;
        if (v->desc) {
            const int has_stencil = v->resource && v->resource->kind == B11_TEXTURE &&
                                    bd12_format_has_stencil(((B11Texture *)v->resource)->desc.format);
            const uint32_t ro = !(v->flags & 1) ? BD12_STATE_DEPTH_WRITE :
                                (has_stencil && !(v->flags & 2)) ? BD12_STATE_DEPTH_READ_STENCIL_WRITE : BD12_STATE_DEPTH_READ;
            if (v->resource && v->resource->kind == B11_TEXTURE) b11_texture_use(ctx, (B11Texture *)v->resource, ro);
            dsv = *v->desc;
            dsv_ptr = &dsv;
            if (!rt_w) { rt_w = v->desc->width; rt_h = v->desc->height; }
        }
    }
    if (ctx->dirty & (B11_DIRTY_TARGETS)) {
        bd12_cmd_set_render_targets(cmd, rtv_ptr, s->rtv_count, dsv_ptr);
    }
    if (ctx->dirty & B11_DIRTY_PIPELINE) bd12_cmd_set_graphics_pipeline(cmd, pipeline);
    else bd12_cmd_set_graphics_pipeline(cmd, pipeline);   /* cheap: BD12 skips an unchanged pipeline */

    if (ctx->dirty & B11_DIRTY_VIEWPORT) {
        VkViewport vp[B11_MAX_VIEWPORTS];
        uint32_t n = s->viewport_count;
        if (!n) { vp[0] = (VkViewport){ 0, 0, (float)rt_w, (float)rt_h, 0.0f, 1.0f }; n = 1; }
        else for (uint32_t i = 0; i < n; ++i)
            vp[i] = (VkViewport){ s->viewports[i][0], s->viewports[i][1], s->viewports[i][2], s->viewports[i][3],
                                  s->viewports[i][4], s->viewports[i][5] };
        bd12_cmd_set_viewports(cmd, vp, n);
    }
    if (ctx->dirty & B11_DIRTY_SCISSOR) {
        VkRect2D sc[B11_MAX_VIEWPORTS];
        uint32_t n = s->viewport_count ? s->viewport_count : 1;
        const B11State *raster = (const B11State *)s->raster;
        const int enabled = raster && ((const uint32_t *)raster->desc)[7];
        for (uint32_t i = 0; i < n; ++i) {
            if (enabled && i < s->scissor_count) {
                const int32_t *r = s->scissors[i];
                sc[i] = (VkRect2D){ { r[0], r[1] }, { (uint32_t)(r[2] > r[0] ? r[2] - r[0] : 0),
                                                       (uint32_t)(r[3] > r[1] ? r[3] - r[1] : 0) } };
            } else {
                sc[i] = (VkRect2D){ { 0, 0 }, { rt_w ? rt_w : 16384, rt_h ? rt_h : 16384 } };
            }
        }
        bd12_cmd_set_scissors(cmd, sc, n);
    }
    if (ctx->dirty & B11_DIRTY_TOPOLOGY) {
        bd12_cmd_set_d3d_topology(cmd, s->topology ? s->topology : 4);
    }
    {   /* A Map(DISCARD) renamed backing changes the VA without any Set* call: re-validate. */
        uint64_t ib_va = 0;
        if (s->ib) ib_va = b11_buffer_current((B11Buffer *)s->ib)->va + s->ib_offset;
        if (ib_va != ctx->bound_ib_va) { ctx->dirty |= B11_DIRTY_IB; ctx->bound_ib_va = ib_va; }
        for (uint32_t i = 0; i < B11_MAX_VB; ++i) {
            uint64_t va = s->vb[i] ? b11_buffer_current((B11Buffer *)s->vb[i])->va + s->vb_offset[i] : 0;
            if (va != ctx->bound_vb_va[i]) { ctx->dirty |= B11_DIRTY_VB; ctx->bound_vb_va[i] = va; }
        }
    }
    if (ctx->dirty & B11_DIRTY_VB) {
        uint64_t va[B11_MAX_VB]; uint32_t sizes[B11_MAX_VB], strides[B11_MAX_VB];
        uint32_t n = 0;
        for (uint32_t i = 0; i < B11_MAX_VB; ++i) {
            B11Buffer *vb = (B11Buffer *)s->vb[i];
            if (vb) {
                BD12Buffer *bk = b11_buffer_current(vb);
                va[i] = bk->va + s->vb_offset[i];
                sizes[i] = vb->desc.byte_width > s->vb_offset[i] ? vb->desc.byte_width - s->vb_offset[i] : 0;
                strides[i] = s->vb_stride[i];
                n = i + 1;
            } else { va[i] = 0; sizes[i] = 0; strides[i] = 0; }
        }
        if (n) bd12_cmd_set_vertex_buffers(cmd, 0, va, sizes, strides, n);
    }
    if (ctx->dirty & B11_DIRTY_IB) {
        B11Buffer *ib = (B11Buffer *)s->ib;
        if (ib) {
            BD12Buffer *bk = b11_buffer_current(ib);
            bd12_cmd_set_index_buffer(cmd, bk->va + s->ib_offset, ib->desc.byte_width - s->ib_offset,
                                      s->ib_format == 42 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        }
    }
    if (ctx->dirty & B11_DIRTY_BLEND_CONST) bd12_cmd_set_blend_constants(cmd, s->blend_factor);
    if (ctx->dirty & B11_DIRTY_STENCIL_REF) bd12_cmd_set_stencil_ref(cmd, s->stencil_ref);
    ctx->dirty = 0;
    /* Dynamic vertex/index/constant data written by Map must not be clobbered while in flight. */
    for (uint32_t i = 0; i < B11_MAX_VB; ++i) if (s->vb[i]) buffer_mark_used((B11Buffer *)s->vb[i]);
    if (s->ib) buffer_mark_used((B11Buffer *)s->ib);
    ctx->draw_count++;
    return 1;
}

/* BEER_BD11_SPLIT_DRAWS=1: close the rendering scope after every draw so BD12's per-pass capture
 * (BEER_BD12_CAPTURE_RT) writes one image per draw. */
static void after_draw(B11Context *ctx)
{
    static int split = -1;
    if (split < 0) split = getenv("BEER_BD11_SPLIT_DRAWS") != NULL;
    if (split) bd12_cmd_end_rendering(b11_cmd(ctx->obj.dev));
    /* BEER_BD11_DUMP_DRAWS=<dir> with BEER_BD11_TRACE=<frame>: write RT0 after every draw of that frame as PPM. */
    if (getenv("BEER_BD11_DUMP_DRAWS") && g_b11_trace_frame >= 0 && (long)ctx->obj.dev->frame == g_b11_trace_frame &&
        ctx->st.rtv_count && ctx->st.rtv[0]) {
        B11Device *dev = ctx->obj.dev;
        const unsigned rtv_pick = getenv("BEER_BD11_DUMP_RTV") ? (unsigned)atoi(getenv("BEER_BD11_DUMP_RTV")) : 0;
        static unsigned n;
        static unsigned every;
        if (!every) every = getenv("BEER_BD11_DUMP_EVERY") ? (unsigned)atoi(getenv("BEER_BD11_DUMP_EVERY")) : 1;
        static unsigned seen;
        const unsigned from = getenv("BEER_BD11_DUMP_FROM") ? (unsigned)atoi(getenv("BEER_BD11_DUMP_FROM")) : 0;
        const unsigned to = getenv("BEER_BD11_DUMP_TO") ? (unsigned)atoi(getenv("BEER_BD11_DUMP_TO")) : ~0u;
        const unsigned my = seen++;
        int pick = my >= from && my <= to && (my % every) == 0;
        if (getenv("BEER_BD11_DUMP_PS")) {          /* comma-separated pixel shader hash prefixes: dump only those draws */
            pick = 0;
            B11Shader *dps = (B11Shader *)ctx->st.shader[B11_STAGE_PS];
            char hs[24]; snprintf(hs, sizeof(hs), "%016llx", (unsigned long long)(dps ? dps->hash : 0));
            char list[256]; snprintf(list, sizeof(list), "%s", getenv("BEER_BD11_DUMP_PS"));
            for (char *tok = strtok(list, ","); tok; tok = strtok(NULL, ","))
                if (!strncmp(hs, tok, strlen(tok))) pick = 1;
        }
        /* BEER_BD11_DUMP_SRV="6,7,8": also dump those pixel-shader SRV textures (labelled by slot) */
        int slots[9], nslots = 0;
        slots[nslots++] = -1;                       /* -1 = the render target */
        if (getenv("BEER_BD11_DUMP_SRV")) {
            const char *q = getenv("BEER_BD11_DUMP_SRV");
            while (*q && nslots < 9) { slots[nslots++] = atoi(q); while (*q && *q != ',') ++q; if (*q == ',') ++q; }
        }
        for (int si = 0; si < nslots; ++si) {
        B11Texture *t = NULL;
        if (slots[si] < 0) {
            B11View *v = (B11View *)ctx->st.rtv[rtv_pick < ctx->st.rtv_count ? rtv_pick : 0];
            t = v->resource && v->resource->kind == B11_TEXTURE ? (B11Texture *)v->resource : NULL;
        } else if (slots[si] < B11_MAX_SRV && ctx->st.srv[B11_STAGE_PS][slots[si]]) {
            B11View *v = (B11View *)ctx->st.srv[B11_STAGE_PS][slots[si]];
            t = v->resource && v->resource->kind == B11_TEXTURE ? (B11Texture *)v->resource : NULL;
        }
        if (pick && t && t->image && (t->desc.format == 28 || t->desc.format == 24 || t->desc.format == 26 || t->desc.format == 10)) {
            const uint32_t w = t->desc.width, h = t->desc.height;
            const uint32_t bpp = t->desc.format == 10 ? 8 : 4;
            const uint32_t slices = t->desc.dimension == 3 ? t->desc.depth : 1;
            BD12Buffer *rb = bd12_buffer_create_committed(dev->bd, BD12_HEAP_READBACK, (size_t)w * h * bpp * slices);
            if (rb) {
                BD12ImagePoint origin = {0};
                const uint32_t old = t->state;
                b11_texture_use(ctx, t, BD12_STATE_COPY_SOURCE);
                bd12_cmd_global_barrier(b11_cmd(dev));
                bd12_cmd_copy_image_to_buffer(b11_cmd(dev), rb, 0, w * bpp, t->image, origin, w, h, slices);
                b11_texture_use(ctx, t, old);
                b11_flush(dev, 1);
                char path[600];
                snprintf(path, sizeof(path), "%s/draw%03u_s%d_%ux%u_f%u.ppm", getenv("BEER_BD11_DUMP_DRAWS"), n++, slots[si], w, h, t->desc.format);
                if (getenv("BEER_BD11_DUMP_NOFILE")) snprintf(path, sizeof(path), "/dev/null");
                FILE *f = fopen(path, "wb");
                if (f) {
                    fprintf(f, "P6\n%u %u\n255\n", w, h);
                    const uint32_t *px = rb->cpu;
                    {   /* statistics including alpha: a cleared target is opaque black, so alpha shows the readback works */
                        uint64_t rgb_pixels = 0, alpha_sum = 0, raw_nonzero = 0;
                        for (size_t i = 0; i < (size_t)w * h; ++i) {
                            if (px[i]) ++raw_nonzero;
                            if (t->desc.format == 28) { if (px[i] & 0x00ffffffu) ++rgb_pixels; alpha_sum += px[i] >> 24; }
                        }
                        fprintf(stderr, "[BD11 DUMP] draw %u: %llu non-black pixels, %llu non-zero words, mean alpha %.1f\n", n - 1,
                                (unsigned long long)rgb_pixels, (unsigned long long)raw_nonzero, (double)(alpha_sum / ((uint64_t)w * h)));
                    }
                    if (t->desc.format == 10 && slices > 1) {             /* 3D volumes: per-slice mean RGBA */
                        const uint16_t *hv = (const uint16_t *)rb->cpu;
                        for (uint32_t z = 0; z < slices; z += (slices > 8 ? slices / 8 : 1)) {
                            double acc[4] = {0}; size_t cnt = 0;
                            for (size_t i = 0; i < (size_t)w * h; i += 3, ++cnt)
                                for (int c = 0; c < 4; ++c) {
                                    const uint16_t q = hv[((size_t)z * w * h + i) * 4 + c]; const int e = (q >> 10) & 31;
                                    float v = e == 0 ? 0.0f : (1.0f + (q & 1023) / 1024.0f) * (e >= 15 ? (float)(1 << (e - 15)) : 1.0f / (float)(1 << (15 - e)));
                                    if (q & 0x8000) v = -v;
                                    acc[c] += v;
                                }
                            fprintf(stderr, "[BD11 VOL] slice %u/%u mean rgba=(%g %g %g %g)\n", z, slices, acc[0] / cnt, acc[1] / cnt, acc[2] / cnt, acc[3] / cnt);
                        }
                    }
                    if (t->desc.format == 10 || t->desc.format == 26) {   /* HDR targets: linear-light statistics */
                        double sum[3] = {0}, mx = 0; size_t pos = 0;
                        for (size_t i = 0; i < (size_t)w * h * slices; i += 7) {
                            float v[3];
                            if (t->desc.format == 10) {
                                const uint16_t *hp = (const uint16_t *)rb->cpu + i * 4;
                                for (int c = 0; c < 3; ++c) {
                                    const uint16_t hv = hp[c]; const int e = (hv >> 10) & 31;
                                    v[c] = e == 0 ? 0.0f : (1.0f + (hv & 1023) / 1024.0f) * (e >= 15 ? (float)(1 << (e - 15)) : 1.0f / (float)(1 << (15 - e)));
                                }
                            } else {
                                const uint32_t u = px[i]; const uint32_t m[3] = { u & 0x7ff, (u >> 11) & 0x7ff, (u >> 22) & 0x3ff };
                                for (int c = 0; c < 3; ++c) {
                                    const int mb = c == 2 ? 5 : 6; const uint32_t e = m[c] >> mb, mant = m[c] & ((1u << mb) - 1);
                                    v[c] = e == 0 ? 0.0f : (1.0f + mant / (float)(1u << mb)) * (e >= 15 ? (float)(1 << (e - 15)) : 1.0f / (float)(1 << (15 - e)));
                                }
                            }
                            for (int c = 0; c < 3; ++c) { sum[c] += v[c]; if (v[c] > mx) mx = v[c]; }
                            ++pos;
                        }
                        fprintf(stderr, "[BD11 HDR] draw %u: mean=(%g %g %g) max=%g\n", n - 1, sum[0] / pos, sum[1] / pos, sum[2] / pos, mx);
                    }
                    for (size_t i = 0; i < (size_t)w * h; ++i) {
                        uint8_t rgb[3];
                        if (t->desc.format == 10) {
                            const uint16_t *hp = (const uint16_t *)rb->cpu + i * 4;
                            for (int c = 0; c < 3; ++c) {
                                const uint16_t hv = hp[c];
                                const int e = (hv >> 10) & 31;
                                float v = e == 0 ? (hv & 1023) / 1024.0f / 16384.0f : (1.0f + (hv & 1023) / 1024.0f) * (e >= 15 ? (float)(1 << (e - 15)) : 1.0f / (float)(1 << (15 - e)));
                                if (hv & 0x8000) v = 0;
                                v = v / (1.0f + v);
                                rgb[c] = (uint8_t)(v * 255.0f + 0.5f);
                            }
                        } else if (t->desc.format == 26) {
                            const uint32_t u = px[i];
                            const uint32_t m[3] = { u & 0x7ff, (u >> 11) & 0x7ff, (u >> 22) & 0x3ff };
                            for (int c = 0; c < 3; ++c) {
                                const int mb = c == 2 ? 5 : 6;
                                const uint32_t e = m[c] >> mb, mant = m[c] & ((1u << mb) - 1);
                                float v = e == 0 ? 0.0f : (1.0f + mant / (float)(1u << mb)) * (e >= 15 ? (float)(1 << (e - 15)) : 1.0f / (float)(1 << (15 - e)));
                                v = v / (1.0f + v);
                                rgb[c] = (uint8_t)(v * 255.0f + 0.5f);
                            }
                        } else if (t->desc.format == 28) { rgb[0] = px[i] & 255; rgb[1] = (px[i] >> 8) & 255; rgb[2] = (px[i] >> 16) & 255; }
                        else { rgb[0] = ((px[i] & 1023) >> 2); rgb[1] = (((px[i] >> 10) & 1023) >> 2); rgb[2] = (((px[i] >> 20) & 1023) >> 2); }
                        fwrite(rgb, 1, 3, f);
                    }
                    fclose(f);
                }
                bd12_buffer_destroy(rb);
            }
        }
        }
    }
    /* BEER_BD11_DUMP_DEPTH=<dir> with BEER_BD11_TRACE_FILE: depth plane of the bound DSV after each draw (min/max + PGM). */
    if (getenv("BEER_BD11_DUMP_DEPTH") && g_b11_trace_frame >= 0 && (long)ctx->obj.dev->frame == g_b11_trace_frame &&
        (ctx->st.dsv || getenv("BEER_BD11_DUMP_DEPTH_SRV"))) {
        B11Device *dev = ctx->obj.dev;
        B11View *dv = (B11View *)ctx->st.dsv;
        if (getenv("BEER_BD11_DUMP_DEPTH_SRV")) dv = (B11View *)ctx->st.srv[B11_STAGE_PS][atoi(getenv("BEER_BD11_DUMP_DEPTH_SRV"))];
        if (!dv) goto skip_depth_dump;
        B11Texture *dt = dv->resource && dv->resource->kind == B11_TEXTURE ? (B11Texture *)dv->resource : NULL;
        static unsigned dn;
        const unsigned from = getenv("BEER_BD11_DUMP_FROM") ? (unsigned)atoi(getenv("BEER_BD11_DUMP_FROM")) : 0;
        const unsigned to = getenv("BEER_BD11_DUMP_TO") ? (unsigned)atoi(getenv("BEER_BD11_DUMP_TO")) : ~0u;
        const unsigned my = dn++;
        if (dt && dt->image && my >= from && my <= to && (my % 4) == 0 && (dt->desc.format == 19 || dt->desc.format == 20)) {
            const uint32_t w = dt->desc.width, h = dt->desc.height;
            BD12Buffer *rb = bd12_buffer_create_committed(dev->bd, BD12_HEAP_READBACK, (size_t)w * h * 4);
            if (rb) {
                BD12ImagePoint origin = {0};
                const uint32_t old = dt->state;
                b11_texture_use(ctx, dt, BD12_STATE_COPY_SOURCE);
                bd12_cmd_global_barrier(b11_cmd(dev));
                bd12_cmd_copy_image_to_buffer(b11_cmd(dev), rb, 0, w * 4, dt->image, origin, w, h, 1);
                b11_texture_use(ctx, dt, old);
                b11_flush(dev, 1);
                const float *z = rb->cpu;
                float mn = 1e30f, mx = -1e30f; size_t nz = 0;
                for (size_t i = 0; i < (size_t)w * h; ++i) { if (z[i] < mn) mn = z[i]; if (z[i] > mx) mx = z[i]; if (z[i] != 0.0f) ++nz; }
                fprintf(stderr, "[BD11 DEPTH] after dump-draw %u: min=%g max=%g nonzero=%zu of %zu\n", my, mn, mx, nz, (size_t)w * h);
                char path[600];
                snprintf(path, sizeof(path), "%s/depth%03u.pgm", getenv("BEER_BD11_DUMP_DEPTH"), my);
                FILE *f = fopen(path, "wb");
                if (f) {
                    fprintf(f, "P5\n%u %u\n255\n", w, h);
                    for (size_t i = 0; i < (size_t)w * h; ++i) { float v = mx > mn ? (z[i] - mn) / (mx - mn) : 0.0f; fputc((int)(v * 255.0f), f); }
                    fclose(f);
                }
                bd12_buffer_destroy(rb);
            }
            /* stencil plane (plane 1 of the subresource numbering) */
            BD12Buffer *sb = bd12_buffer_create_committed(dev->bd, BD12_HEAP_READBACK, (size_t)w * h);
            if (sb) {
                BD12ImagePoint origin = { .subresource = dt->desc.mips * dt->desc.array_size };
                const uint32_t old = dt->state;
                b11_texture_use(ctx, dt, BD12_STATE_COPY_SOURCE);
                bd12_cmd_global_barrier(b11_cmd(dev));
                bd12_cmd_copy_image_to_buffer(b11_cmd(dev), sb, 0, w, dt->image, origin, w, h, 1);
                b11_texture_use(ctx, dt, old);
                b11_flush(dev, 1);
                const uint8_t *st = sb->cpu;
                size_t hist[256] = {0};
                for (size_t i = 0; i < (size_t)w * h; ++i) hist[st[i]]++;
                fprintf(stderr, "[BD11 STENCIL] after dump-draw %u:", my);
                for (int v = 0; v < 256; ++v) if (hist[v]) fprintf(stderr, " %02x:%zu", v, hist[v]);
                fprintf(stderr, "\n");
                bd12_buffer_destroy(sb);
            }
        }
    }
skip_depth_dump:
    static int sync = -1;
    if (sync < 0) sync = getenv("BEER_BD11_SYNC_DRAWS") != NULL;
    if (sync) b11_flush(ctx->obj.dev, 1);
}

/* ---- operations with GPU effect ------------------------------------------------------------- */

static void do_clear_rtv(B11Context *ctx, const B11Op *op)
{
    B11View *v = (B11View *)op->obj[0];
    if (!v || !v->desc) return;
    if (v->resource && v->resource->kind == B11_TEXTURE) b11_texture_use(ctx, (B11Texture *)v->resource, BD12_STATE_RENDER_TARGET);
    float color[4];
    memcpy(color, op->data, 16);
    if (g_b11_trace_frame >= 0 && (long)ctx->obj.dev->frame == g_b11_trace_frame)
        fprintf(stderr, "[BD11 CLEAR] rtv res=%p %g %g %g %g\n", (void *)v->resource, color[0], color[1], color[2], color[3]);
    bd12_cmd_clear_rtv(b11_cmd(ctx->obj.dev), v->desc, color, 0, NULL);
}

/* ClearUnorderedAccessViewUint/Float. Games clear accumulation volumes/buffers before compute passes add into them;
 * without this they start from uninitialised memory. */
static void do_clear_uav(B11Context *ctx, const B11Op *op, int is_float)
{
    B11View *v = (B11View *)op->obj[0];
    if (!v || !v->desc || !op->data) return;
    BD12CmdList *cmd = b11_cmd(ctx->obj.dev);
    if (v->resource && v->resource->kind == B11_TEXTURE) {
        B11Texture *t = (B11Texture *)v->resource;
        b11_texture_use(ctx, t, BD12_STATE_UNORDERED_ACCESS);
        VkClearColorValue color;
        const VkFormat vf = b11_vk_format(v->format ? v->format : t->desc.format);
        const int integer = vf != VK_FORMAT_UNDEFINED && ((vf >= VK_FORMAT_R8_UINT && vf <= VK_FORMAT_A2B10G10R10_SINT_PACK32 &&
                              (vf == VK_FORMAT_R8_UINT || vf == VK_FORMAT_R8_SINT || vf == VK_FORMAT_R8G8_UINT || vf == VK_FORMAT_R8G8_SINT ||
                               vf == VK_FORMAT_R8G8B8A8_UINT || vf == VK_FORMAT_R8G8B8A8_SINT || vf == VK_FORMAT_A2B10G10R10_UINT_PACK32)) ||
                              (vf >= VK_FORMAT_R16_UINT && vf <= VK_FORMAT_R16G16B16A16_SINT && ((vf - VK_FORMAT_R16_UINT) % 7) < 2) ||
                              (vf >= VK_FORMAT_R32_UINT && vf <= VK_FORMAT_R32G32B32A32_SINT));
        if (is_float && !integer) memcpy(color.float32, op->data, 16);
        else if (!is_float && !integer) { for (int k = 0; k < 4; ++k) { uint32_t u; memcpy(&u, (const uint8_t *)op->data + 4 * k, 4); color.float32[k] = (float)u; } }
        else memcpy(color.uint32, op->data, 16);
        bd12_cmd_clear_uav_image(cmd, v->desc, &color);
    } else if (v->resource && v->resource->kind == B11_BUFFER && v->desc->source_buffer) {
        uint32_t value;
        memcpy(&value, op->data, 4);
        bd12_cmd_clear_uav_buffer(cmd, v->desc->source_buffer, v->desc->offset, v->desc->range, value);
        buffer_mark_used((B11Buffer *)v->resource);
    }
}

static void do_clear_dsv(B11Context *ctx, const B11Op *op)
{
    B11View *v = (B11View *)op->obj[0];
    if (!v || !v->desc) return;
    if (v->resource && v->resource->kind == B11_TEXTURE) b11_texture_use(ctx, (B11Texture *)v->resource, BD12_STATE_DEPTH_WRITE);
    VkImageAspectFlags aspects = 0;
    if (op->a & 1) aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (op->a & 2) aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
    float depth;
    memcpy(&depth, &op->b, 4);
    bd12_cmd_clear_dsv(b11_cmd(ctx->obj.dev), v->desc, aspects, depth, op->c, 0, NULL);
}

/* Copies between full resources or boxes; buffer<->buffer and image<->image (+ staging images). */
static void texture_extent(const B11Texture *t, uint32_t mip, uint32_t *w, uint32_t *h, uint32_t *d)
{
    *w = t->desc.width >> mip; if (!*w) *w = 1;
    *h = t->desc.dimension == 1 ? 1 : t->desc.height >> mip; if (!*h) *h = 1;
    *d = t->desc.dimension == 3 ? t->desc.depth >> mip : 1; if (!*d) *d = 1;
}

static void do_copy(B11Context *ctx, B11Obj *dst_o, uint32_t dst_sub, uint32_t dx, uint32_t dy, uint32_t dz,
                    B11Obj *src_o, uint32_t src_sub, const uint32_t *box, int whole)
{
    B11Device *dev = ctx->obj.dev;
    BD12CmdList *cmd = b11_cmd(dev);
    if (!dst_o || !src_o) return;
    if (g_b11_trace_frame >= 0 && (long)dev->frame == g_b11_trace_frame && dst_o->kind == B11_TEXTURE && src_o->kind == B11_TEXTURE)
        fprintf(stderr, "[BD11 COPY] dst=%p fmt=%u %ux%u sub=%u <- src=%p fmt=%u %ux%u sub=%u whole=%d box=%d\n", (void *)dst_o,
                ((B11Texture *)dst_o)->desc.format, ((B11Texture *)dst_o)->desc.width, ((B11Texture *)dst_o)->desc.height, dst_sub,
                (void *)src_o, ((B11Texture *)src_o)->desc.format, ((B11Texture *)src_o)->desc.width, ((B11Texture *)src_o)->desc.height, src_sub, whole, box != NULL);
    if (dst_o->kind == B11_BUFFER && src_o->kind == B11_BUFFER) {
        B11Buffer *d = (B11Buffer *)dst_o, *s = (B11Buffer *)src_o;
        if (d->renamed) {                               /* back to a GPU-written buffer: CPU renames would drop this copy */
            d->renamed = 0;
            d->versions_copy_valid = 0;
            BD12Buffer *own = bd12_buffer_create_committed(dev->bd, BD12_HEAP_DEFAULT, (d->desc.byte_width + 255u) & ~255u);
            if (own) {
                bd12_cmd_global_barrier(cmd);
                bd12_cmd_copy_buffer(cmd, own, 0, d->backing[0], 0, d->desc.byte_width);
                b11_slice_retire(dev, d->backing[0]);
                d->backing[0] = own;
            } else d->renamed = 1;
        }
        d->gpu_written = 1;
        BD12Buffer *db = b11_buffer_write_backing(d, 0), *sb = b11_buffer_current(s);
        uint64_t sz = s->desc.byte_width, off = 0;
        if (!whole && box) { off = box[0]; sz = box[3] - box[0]; }
        if (dx + sz > d->desc.byte_width) sz = d->desc.byte_width - dx;
        bd12_cmd_global_barrier(cmd);
        bd12_cmd_copy_buffer(cmd, db, dx, sb, off, sz);
        bd12_cmd_global_barrier(cmd);
        buffer_mark_used(d); buffer_mark_used(s);
        return;
    }
    if (dst_o->kind != B11_TEXTURE || src_o->kind != B11_TEXTURE) return;
    B11Texture *d = (B11Texture *)dst_o, *s = (B11Texture *)src_o;
    const uint32_t mips_s = s->desc.mips, mips_d = d->desc.mips;
    const uint32_t smip = src_sub % mips_s, dmip = dst_sub % mips_d;
    uint32_t sw, sh, sd;
    texture_extent(s, smip, &sw, &sh, &sd);
    uint32_t bx = 0, by = 0, bz = 0, w = sw, h = sh, depth = sd;
    if (!whole && box) { bx = box[0]; by = box[1]; bz = box[2]; w = box[3] - box[0]; h = box[4] - box[1]; depth = box[5] - box[2]; }
    if (d->image && s->image) {
        b11_texture_use(ctx, s, BD12_STATE_COPY_SOURCE);
        b11_texture_use(ctx, d, BD12_STATE_COPY_DEST);
        bd12_cmd_copy_image(cmd, d->image, (BD12ImagePoint){ dst_sub, (int32_t)dx, (int32_t)dy, (int32_t)dz },
                            s->image, (BD12ImagePoint){ src_sub, (int32_t)bx, (int32_t)by, (int32_t)bz }, w, h, depth);
    } else if (d->staging && s->image) {            /* GPU -> staging readback */
        b11_texture_use(ctx, s, BD12_STATE_COPY_SOURCE);
        bd12_cmd_copy_image_to_buffer(cmd, d->staging, d->sub_offset[dst_sub], d->sub_pitch[dst_sub], s->image,
                                      (BD12ImagePoint){ src_sub, (int32_t)bx, (int32_t)by, (int32_t)bz }, w, h, depth);
        bd12_cmd_host_visibility(cmd, d->staging);
        d->last_use_serial = dev->serial + 1;
    } else if (d->image && s->staging) {            /* staging -> GPU */
        if (getenv("BEER_BD11_TEXLOG")) {
            size_t nz = 0;
            const uint8_t *m = s->staging->cpu ? (const uint8_t *)s->staging->cpu + s->sub_offset[src_sub] : NULL;
            for (size_t b = 0; m && b < 4096; ++b) nz += m[b] != 0;
            fprintf(stderr, "[BD11 TEX] staging->gpu %ux%u fmt=%u dst_sub=%u src_sub=%u nonzero-in-first-4K=%zu\n", w, h, d->desc.format, dst_sub, src_sub, nz);
        }
        b11_texture_use(ctx, d, BD12_STATE_COPY_DEST);
        bd12_cmd_copy_buffer_to_image(cmd, d->image, (BD12ImagePoint){ dst_sub, (int32_t)dx, (int32_t)dy, (int32_t)dz },
                                      s->staging, s->sub_offset[src_sub], s->sub_pitch[src_sub], w, h, depth);
        s->last_use_serial = dev->serial + 1;      /* a later Map must not overwrite what this copy reads */
    }
}

/* ResolveSubresource: a multisampled subresource averaged into a single-sampled one (Skia draws the browser's icons
 * and other paths multisampled and resolves them). A source with one sample is a plain copy. */
static void do_resolve(B11Context *ctx, B11Obj *dst_o, uint32_t dst_sub, B11Obj *src_o, uint32_t src_sub)
{
    if (!dst_o || !src_o || dst_o->kind != B11_TEXTURE || src_o->kind != B11_TEXTURE) return;
    B11Texture *d = (B11Texture *)dst_o, *s = (B11Texture *)src_o;
    if (s->desc.samples <= 1) { do_copy(ctx, dst_o, dst_sub, 0, 0, 0, src_o, src_sub, NULL, 0); return; }
    if (!d->image || !s->image || d->desc.samples > 1 || dst_sub >= d->desc.mips * d->desc.array_size ||
        src_sub >= s->desc.mips * s->desc.array_size) return;
    uint32_t dw, dh, dd, sw, sh, sd;
    texture_extent(d, dst_sub % d->desc.mips, &dw, &dh, &dd);
    texture_extent(s, src_sub % s->desc.mips, &sw, &sh, &sd);
    if (d->image->desc.format != s->image->desc.format || dw != sw || dh != sh) {      /* Vulkan needs both the same */
        static int warned;
        if (!warned++) fprintf(stderr, "[BD11] ResolveSubresource skipped: format %u %ux%u -> format %u %ux%u\n",
                               s->desc.format, sw, sh, d->desc.format, dw, dh);
        return;
    }
    if (g_b11_trace_frame >= 0 && (long)ctx->obj.dev->frame == g_b11_trace_frame)
        fprintf(stderr, "[BD11 RESOLVE] dst=%p %ux%u sub=%u <- src=%p %ux%u x%u sub=%u fmt=%u\n", (void *)d, d->desc.width, d->desc.height,
                dst_sub, (void *)s, s->desc.width, s->desc.height, s->desc.samples, src_sub, s->desc.format);
    b11_texture_use(ctx, s, BD12_STATE_RESOLVE_SOURCE);
    b11_texture_use(ctx, d, BD12_STATE_RESOLVE_DEST);
    bd12_cmd_resolve_image(b11_cmd(ctx->obj.dev), d->image, dst_sub, s->image, src_sub);
}

static void do_update(B11Context *ctx, const B11Op *op)
{
    B11Device *dev = ctx->obj.dev;
    BD12CmdList *cmd = b11_cmd(dev);
    const uint8_t *payload = op->data;
    if (!payload || !op->obj[0]) return;
    const uint32_t *box = op->d ? (const uint32_t *)payload : NULL;
    const uint8_t *src = payload + (op->d ? 24 : 0);
    if (op->obj[0]->kind == B11_BUFFER) {
        B11Buffer *b = (B11Buffer *)op->obj[0];
        const uint32_t off = box ? box[0] : 0;
        const uint32_t size = box ? box[3] - box[0] : b->desc.byte_width;
        if (getenv("BEER_BD11_MAPLOG") && b->desc.byte_width > 1000000) {
            fprintf(stderr, "[BD11 UPDBIG] buf=%p off=%u size=%u box=%d first:", (void *)b, off, size, box != NULL);
            for (int k = 0; k < 8 && (uint32_t)k * 4 + 4 <= size; ++k) { uint32_t w; memcpy(&w, src + k * 4, 4); fprintf(stderr, " %08x", w); }
            fprintf(stderr, "\n");
        }
        if (getenv("BEER_BD11_TEXLOG")) {
            static unsigned logged;
            if (logged++ < 40) {
                unsigned nz = 0;
                for (uint32_t k = 0; k < size && k < 4096; ++k) nz += src[k] != 0;
                fprintf(stderr, "[BD11 UPD] buffer %p bind=%u usage=%u size=%u offset=%u box=%d nonzero4K=%u\n", (void *)b, b->desc.bind, b->desc.usage, size, off, box != NULL, nz);
            }
        }
        if (off > b->desc.byte_width || size > b->desc.byte_width - off) return;
        /* Small constant/vertex/index buffers are renamed: every update writes a fresh upload slice on the CPU
         * (copying the rest of the previous version), so the update costs no GPU copy and, above all, no
         * pipeline barrier. Games update such buffers between most draws; a barrier-bracketed GPU copy each
         * time serialised the GPU (thousands of full barriers per frame). Buffers with views (SRV/UAV/stream
         * out) keep their VkBuffer; so do buffers a GPU copy has written. The switch happens on a whole-buffer
         * update, when the old device-local contents no longer matter. */
        const int renamable = b->desc.usage == 0 && !(b->desc.bind & ~7u) && !b->gpu_written &&
                              b->desc.byte_width <= 65536 && !getenv("BEER_BD11_NO_RENAME");
        if (renamable && (b->renamed || (off == 0 && size == b->desc.byte_width))) {
            BD12Buffer *slice = b11_slice_get(dev, b->desc.byte_width);
            if (slice && slice->cpu) {
                BD12Buffer *old = b->backing[0];
                const int whole = off == 0 && size == b->desc.byte_width;
                if (!b->versions_copy) b->versions_copy = malloc(b->desc.byte_width);
                if (b->versions_copy && (whole || b->versions_copy_valid)) {
                    /* The next version is built in cached memory, then written to the slice in one sequential pass. */
                    memcpy(b->versions_copy + off, src, size);
                    memcpy(slice->cpu, b->versions_copy, b->desc.byte_width);
                    b->versions_copy_valid = 1;
                } else {                                  /* no current copy (a deferred Map wrote this version) */
                    if (b->renamed && !whole) memcpy(slice->cpu, old->cpu, b->desc.byte_width);
                    memcpy((uint8_t *)slice->cpu + off, src, size);
                    if (b->versions_copy) {               /* one slow read to resume the fast path */
                        memcpy(b->versions_copy, slice->cpu, b->desc.byte_width);
                        b->versions_copy_valid = 1;
                    }
                }
                if (b->renamed) b11_slice_retire(dev, old);
                else b11_defer(dev, b11_free_buffer_fn, old);
                b->backing[0] = slice;
                b->current = 0;
                b->renamed = 1;
                return;
            }
        }
        BD12Buffer *bk = b11_buffer_write_backing(b, 0);
        if (b->host_visible && !b->renamed && bk->cpu) { memcpy((uint8_t *)bk->cpu + off, src, size); buffer_mark_used(b); return; }
        if (size <= 65536 && (off & 3) == 0 && (size & 3) == 0) {
            bd12_cmd_update_buffer(cmd, bk, off, size, src);   /* brackets itself with barriers */
            return;
        }
        BD12Buffer *stage = size <= B11_SLICE_MAX ? b11_slice_get(dev, size) : NULL;
        const int pooled = stage != NULL;
        if (!stage) stage = bd12_buffer_create_committed(dev->bd, BD12_HEAP_UPLOAD, (size + 255u) & ~255u);
        if (!stage || !stage->cpu) return;
        memcpy(stage->cpu, src, size);
        bd12_cmd_global_barrier(cmd);                 /* earlier draws may still read this buffer */
        bd12_cmd_copy_buffer(cmd, bk, off, stage, 0, size);
        if (pooled) b11_slice_retire(dev, stage); else b11_defer(dev, b11_free_buffer_fn, stage);
        bd12_cmd_global_barrier(cmd);
        return;
    }
    if (op->obj[0]->kind != B11_TEXTURE) return;
    B11Texture *t = (B11Texture *)op->obj[0];
    if (!t->image) return;
    const uint32_t sub = op->a, mip = sub % t->desc.mips;
    uint32_t w, h, d;
    texture_extent(t, mip, &w, &h, &d);
    uint32_t x0 = 0, y0 = 0, z0 = 0;
    if (box) { x0 = box[0]; y0 = box[1]; z0 = box[2]; w = box[3] - box[0]; h = box[4] - box[1]; d = box[5] - box[2]; }
    const VkFormat f = b11_vk_format(t->desc.format);
    uint32_t bw = 1, bh = 1, bytes = bd12_dxgi_bytes(t->desc.format);
    if (f != VK_FORMAT_UNDEFINED) bd12_format_block(f, VK_IMAGE_ASPECT_COLOR_BIT, &bw, &bh, &bytes);
    const uint32_t row_bytes = ((w + bw - 1) / bw) * bytes, rows = (h + bh - 1) / bh;
    const uint64_t stage_bytes = (uint64_t)row_bytes * rows * d;
    BD12Buffer *stage = stage_bytes <= B11_SLICE_MAX ? b11_slice_get(dev, stage_bytes) : NULL;
    const int pooled = stage != NULL;
    if (!stage) stage = bd12_buffer_create_committed(dev->bd, BD12_HEAP_UPLOAD, (stage_bytes + 255u) & ~255ull);
    if (!stage || !stage->cpu) return;
    for (uint32_t z = 0; z < d; ++z)
        for (uint32_t r = 0; r < rows; ++r)
            memcpy((uint8_t *)stage->cpu + ((uint64_t)z * rows + r) * row_bytes,
                   src + (uint64_t)z * op->c + (uint64_t)r * op->b, row_bytes);
    if (getenv("BEER_BD11_TEXLOG")) {
        size_t nz = 0;
        for (size_t b = 0; b < 4096 && b < (size_t)row_bytes * rows; ++b) nz += ((uint8_t *)stage->cpu)[b] != 0;
        fprintf(stderr, "[BD11 TEX] update %ux%u fmt=%u sub=%u bytes=%zu nonzero-in-first-4K=%zu\n", w, h, t->desc.format, sub, (size_t)row_bytes * rows, nz);
    }
    b11_texture_use(ctx, t, BD12_STATE_COPY_DEST);
    bd12_cmd_copy_buffer_to_image(cmd, t->image, (BD12ImagePoint){ sub, (int32_t)x0, (int32_t)y0, (int32_t)z0 },
                                  stage, 0, row_bytes, w, h, d);
    if (pooled) b11_slice_retire(dev, stage); else b11_defer(dev, b11_free_buffer_fn, stage);
}

static void do_buffer_write(B11Context *ctx, const B11Op *op)
{
    (void)ctx;
    B11Buffer *b = (B11Buffer *)op->obj[0];
    if (!b || !op->data) return;
    BD12Buffer *bk = b11_buffer_write_backing(b, op->a != 0);
    if (bk && bk->cpu) {
        memcpy((uint8_t *)bk->cpu + op->b, op->data, op->data_size);
        /* A discarded Map hands the game a fresh buffer: what it did not write (trailing zeros were trimmed when the
         * map was recorded) must read back as zero, not as stale data from the recycled backing. */
        if (op->a) {
            const size_t end = (size_t)op->b + op->data_size;
            if (op->b) memset(bk->cpu, 0, op->b);
            if (end < b->desc.byte_width) memset((uint8_t *)bk->cpu + end, 0, b->desc.byte_width - end);
        }
    }
    buffer_mark_used(b);
}

/* BEER_BD11_TRACE_CS with a traced frame: mean RGBA of every float16 texture a compute dispatch left bound as a UAV. */
static void b11_trace_cs_outputs(B11Context *ctx, B11Shader *cs, uint32_t gx, uint32_t gy, uint32_t gz)
{
    B11Device *dev = ctx->obj.dev;
    fprintf(stderr, "[BD11 CS] cs=%016llx groups=%u,%u,%u\n", (unsigned long long)cs->hash, gx, gy, gz);
    for (int i = 0; i < B11_MAX_SRV; ++i) {
        B11View *v = (B11View *)ctx->st.srv[B11_STAGE_CS][i];
        if (v && v->resource && v->resource->kind == B11_TEXTURE) {
            const B11Texture *t = (const B11Texture *)v->resource;
            fprintf(stderr, "    t%d res=%p fmt=%u %ux%u\n", i, (void *)t, t->desc.format, t->desc.width, t->desc.height);
        }
    }
    for (int i = 0; i < B11_MAX_UAV; ++i) {
        B11View *v = (B11View *)ctx->st.uav[B11_STAGE_CS][i];
        B11Texture *t = v && v->resource && v->resource->kind == B11_TEXTURE ? (B11Texture *)v->resource : NULL;
        if (t && !t->image) fprintf(stderr, "    u%d res=%p fmt=%u %ux%u: no image\n", i, (void *)t, t->desc.format, t->desc.width, t->desc.height);
        if (v && !t && (!v->resource || v->resource->kind != B11_BUFFER)) fprintf(stderr, "    u%d view without resource\n", i);
        if (!t || !t->image) continue;
        if (t->desc.format != 10) {                 /* other formats: report size/format and whether anything non-zero was written */
            const uint32_t bw = bd12_dxgi_bytes(t->desc.format);
            const uint32_t w2 = t->desc.width, h2 = t->desc.height, sl2 = t->desc.dimension == 3 ? t->desc.depth : 1;
            if (!bw || (size_t)w2 * h2 * sl2 * bw > (64u << 20)) { fprintf(stderr, "    u%d fmt=%u %ux%ux%u (skipped)\n", i, t->desc.format, w2, h2, sl2); continue; }
            BD12Buffer *rb2 = bd12_buffer_create_committed(dev->bd, BD12_HEAP_READBACK, (size_t)w2 * h2 * sl2 * bw);
            if (!rb2) continue;
            BD12ImagePoint o2 = {0};
            const uint32_t old2 = t->state;
            b11_texture_use(ctx, t, BD12_STATE_COPY_SOURCE);
            bd12_cmd_global_barrier(b11_cmd(dev));
            bd12_cmd_copy_image_to_buffer(b11_cmd(dev), rb2, 0, w2 * bw, t->image, o2, w2, h2, sl2);
            b11_texture_use(ctx, t, old2);
            b11_flush(dev, 1);
            const uint32_t *wd = rb2->cpu;
            size_t nz = 0, total = (size_t)w2 * h2 * sl2 * bw / 4;
            for (size_t k = 0; k < total; ++k) nz += wd[k] != 0;
            fprintf(stderr, "    u%d res=%p fmt=%u %ux%ux%u: %zu/%zu non-zero words, first %08x %08x %08x %08x\n", i, (void *)t, t->desc.format, w2, h2, sl2, nz, total, wd[0], wd[1], wd[2], wd[3]);
            bd12_buffer_destroy(rb2);
            continue;
        }
        const uint32_t w = t->desc.width, h = t->desc.height, slices = t->desc.dimension == 3 ? t->desc.depth : 1;
        BD12Buffer *rb = bd12_buffer_create_committed(dev->bd, BD12_HEAP_READBACK, (size_t)w * h * 8 * slices);
        if (!rb) continue;
        BD12ImagePoint origin = {0};
        const uint32_t old = t->state;
        b11_texture_use(ctx, t, BD12_STATE_COPY_SOURCE);
        bd12_cmd_global_barrier(b11_cmd(dev));
        bd12_cmd_copy_image_to_buffer(b11_cmd(dev), rb, 0, w * 8, t->image, origin, w, h, slices);
        b11_texture_use(ctx, t, old);
        b11_flush(dev, 1);
        const uint16_t *hv = rb->cpu;
        fprintf(stderr, "    u%d %ux%ux%u:", i, w, h, slices);
        for (uint32_t z = 0; z < slices; z += (slices > 4 ? slices / 4 : 1)) {
            double acc[4] = {0}; size_t cnt = 0;
            for (size_t k = 0; k < (size_t)w * h; k += 5, ++cnt)
                for (int c = 0; c < 4; ++c) {
                    const uint16_t q = hv[((size_t)z * w * h + k) * 4 + c]; const int e = (q >> 10) & 31;
                    float x = e == 0 ? 0.0f : (1.0f + (q & 1023) / 1024.0f) * (e >= 15 ? (float)(1 << (e - 15)) : 1.0f / (float)(1 << (15 - e)));
                    if (q & 0x8000) x = -x;
                    acc[c] += x;
                }
            fprintf(stderr, " z%u(%.3g %.3g %.3g %.3g)", z, acc[0] / cnt, acc[1] / cnt, acc[2] / cnt, acc[3] / cnt);
        }
        fprintf(stderr, "\n");
        bd12_buffer_destroy(rb);
    }
}

static void do_dispatch_any(B11Context *ctx, uint32_t x, uint32_t y, uint32_t z, B11Buffer *args, uint32_t offset);
static void do_dispatch(B11Context *ctx, uint32_t x, uint32_t y, uint32_t z) { do_dispatch_any(ctx, x, y, z, NULL, 0); }
static void do_dispatch_any(B11Context *ctx, uint32_t x, uint32_t y, uint32_t z, B11Buffer *args, uint32_t offset)
{
    B11Device *dev = ctx->obj.dev;
    B11Shader *cs = (B11Shader *)ctx->st.shader[B11_STAGE_CS];
    if (!cs || (!args && (!x || !y || !z))) return;   /* indirect: the group counts come from the GPU buffer */
    BD12CmdList *cmd = b11_cmd(dev);
    if (ctx->generation != dev->cmd_generation) {
        ctx->generation = dev->cmd_generation;
        ctx->dirty = B11_DIRTY_ALL;
        memset(ctx->bound_vb_va, 0, sizeof(ctx->bound_vb_va));
        ctx->bound_ib_va = 0;
    }
    cmd->resolve_user = ctx;
    const uint64_t key = cs->hash * 0x9e3779b97f4a7c15ull + 0x5bd1e995ull;
    B11PsoEntry *e = dev->pso[key & 4095];
    for (; e; e = e->next) if (e->key == key && e->compute) break;
    if (!e) {
        BD12ComputePipeline *pipeline = bd12_compute_pipeline_create_dxbc(dev->bd, cs->bytecode, cs->size, cs->hash);
        if (!pipeline) fprintf(stderr, "[BD11] compute pipeline creation failed (cs=%016llx)\n", (unsigned long long)cs->hash);
        e = calloc(1, sizeof(*e));
        if (!e) return;
        e->key = key; e->compute = pipeline;
        e->next = dev->pso[key & 4095];
        dev->pso[key & 4095] = e;
    }
    if (!e->compute) return;
    bd12_cmd_end_rendering(cmd);                  /* resource transitions cannot happen inside a rendering scope */
    use_srvs(ctx, 1);
    for (int i = 0; i < B11_MAX_UAV; ++i) {
        B11View *v = (B11View *)ctx->st.uav[B11_STAGE_CS][i];
        if (v && v->resource && v->resource->kind == B11_BUFFER) buffer_mark_used((B11Buffer *)v->resource);
    }
    bd12_cmd_global_barrier(cmd);                 /* earlier draws/copies may feed or read the UAVs */
    bd12_cmd_set_pipeline(cmd, e->compute);
    BD12Buffer *args_backing = args ? b11_buffer_current(args) : NULL;
    if (args) buffer_mark_used(args);
    if (args ? (args_backing && bd12_cmd_dispatch_indirect_bound(cmd, args_backing, offset))
             : bd12_cmd_dispatch_bound(cmd, x, y, z)) bd12_cmd_global_barrier(cmd);
    else {
        static int warned;
        if (warned++ < 5) fprintf(stderr, "[BD11] dispatch dropped (cs=%016llx)\n", (unsigned long long)cs->hash);
    }
    if (g_b11_trace_frame >= 0 && (long)dev->frame == g_b11_trace_frame && getenv("BEER_BD11_TRACE_CS")) b11_trace_cs_outputs(ctx, cs, x, y, z);
    ctx->dirty |= B11_DIRTY_ALL;                  /* graphics state must be re-applied after compute work */
}


/* BEER_BD11_TRACE=<frame>: describe every draw of that presented frame. */
static void trace_draw(B11Context *ctx, const char *kind, const B11Op *op)
{
    B11Device *dev = ctx->obj.dev;
    if (g_b11_trace_frame < 0 || (long)dev->frame != g_b11_trace_frame) return;
    B11PipelineState *s = &ctx->st;
    B11Shader *vs = (B11Shader *)s->shader[B11_STAGE_VS], *ps = (B11Shader *)s->shader[B11_STAGE_PS];
    fprintf(stderr, "[BD11 DRAW] %s a=%u b=%u c=%u d=%u vs=%016llx ps=%016llx topo=%u rt=%u fmt0=%u vp=%u(%.0f,%.0f %.0fx%.0f z %.2f-%.2f)\n",
            kind, op->a, op->b, op->c, op->d, (unsigned long long)(vs ? vs->hash : 0), (unsigned long long)(ps ? ps->hash : 0),
            s->topology, s->rtv_count, s->rtv_count && s->rtv[0] ? ((B11View *)s->rtv[0])->format : 0, s->viewport_count,
            s->viewports[0][0], s->viewports[0][1], s->viewports[0][2], s->viewports[0][3], s->viewports[0][4], s->viewports[0][5]);
    for (uint32_t i = 0; i < s->rtv_count; ++i) if (s->rtv[i]) fprintf(stderr, "    rtv[%u] res=%p\n", i, (void *)((B11View *)s->rtv[i])->resource);
    for (int i = 0; i < B11_MAX_UAV; ++i) if (s->uav[B11_STAGE_PS][i]) fprintf(stderr, "    psuav[%d] res=%p\n", i, (void *)((B11View *)s->uav[B11_STAGE_PS][i])->resource);
    for (int i = 0; i < B11_MAX_SRV; ++i) if (s->srv[4][i]) fprintf(stderr, "    srv4[%d] res=%p\n", i, (void *)((B11View *)s->srv[4][i])->resource);
    const B11State *bl = (const B11State *)s->blend, *dp = (const B11State *)s->depth, *rs = (const B11State *)s->raster;
    if (bl) { const uint32_t *w = (const uint32_t *)bl->desc; fprintf(stderr, "    blend: en=%u src=%u dst=%u op=%u a:%u/%u/%u mask=%x\n", w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9]); }
    if (dp) {
        const uint32_t *w = (const uint32_t *)dp->desc;
        fprintf(stderr, "    depth: en=%u write=%u func=%u stencil=%u\n", w[0], w[1], w[2], w[3]);
        fprintf(stderr, "    stencil: ref=%u rmask=%02x wmask=%02x front{fail=%u zfail=%u pass=%u func=%u} back{fail=%u zfail=%u pass=%u func=%u} dsv=%p dsvfmt=%u\n",
                s->stencil_ref, dp->desc[16], dp->desc[17], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12],
                (void *)s->dsv, s->dsv ? ((B11View *)s->dsv)->format : 0);
        if (s->dsv) fprintf(stderr, "    dsv-resource=%p flags=%u\n", (void *)((B11View *)s->dsv)->resource, ((B11View *)s->dsv)->flags);
    }
    if (rs) { const uint32_t *w = (const uint32_t *)rs->desc; fprintf(stderr, "    raster: fill=%u cull=%u ccw=%u clip=%u scissor=%u\n", w[0], w[1], w[2], w[6], w[7]); }
    for (int st = B11_STAGE_VS; st <= B11_STAGE_PS; ++st) {
        for (int i = 0; i < B11_MAX_SRV; ++i) {
            B11View *v = (B11View *)s->srv[st][i];
            if (!v) continue;
            if (v->resource->kind == B11_TEXTURE) {
                B11Texture *t = (B11Texture *)v->resource;
                fprintf(stderr, "    srv[%d][%d] tex %ux%u fmt=%u mips=%u view fmt=%u mip=%u+%u layers=%u+%u state=%x bind=%x%s\n", st, i, t->desc.width, t->desc.height,
                        t->desc.format, t->desc.mips, v->format, v->base_mip, v->mip_count, v->base_layer, v->layer_count, t->state,
                        t->desc.bind, t->image ? "" : " NO-IMAGE");
            } else fprintf(stderr, "    srv[%d][%d] buffer bytes=%u first=%u count=%u\n", st, i, ((B11Buffer *)v->resource)->desc.byte_width, v->first, v->count);
        }
        for (int i = 0; i < B11_MAX_CBV; ++i) {
            B11Buffer *b = (B11Buffer *)s->cb[st][i];
            if (b) fprintf(stderr, "    cb[%d][%d] %u bytes\n", st, i, b->desc.byte_width);
        }
        for (int i = 0; i < B11_MAX_SAMPLER; ++i)
            if (s->sampler[st][i]) {
                const uint32_t *w = (const uint32_t *)((B11State *)s->sampler[st][i])->desc;
                fprintf(stderr, "    sampler[%d][%d] filter=%x addr=%u,%u,%u\n", st, i, w[0], w[1], w[2], w[3]);
            }
    }
    for (int i = 0; i < B11_MAX_VB; ++i)
        if (s->vb[i]) fprintf(stderr, "    vb[%d] bytes=%u stride=%u offset=%u\n", i, ((B11Buffer *)s->vb[i])->desc.byte_width, s->vb_stride[i], s->vb_offset[i]);
    if (s->ib) fprintf(stderr, "    ib bytes=%u fmt=%u offset=%u\n", ((B11Buffer *)s->ib)->desc.byte_width, s->ib_format, s->ib_offset);
    if (s->ib && s->vb[0] && (op->type == B11_OP_DRAW_INDEXED)) {
        B11Buffer *ib = (B11Buffer *)s->ib, *vb = (B11Buffer *)s->vb[0];
        BD12Buffer *ibk = b11_buffer_current(ib), *vbk = b11_buffer_current(vb);
        if (ibk->cpu && vbk->cpu) {
            const uint32_t isz = s->ib_format == 42 ? 4 : 2;
            fprintf(stderr, "    indices:");
            for (uint32_t i = 0; i < op->a && i < 12; ++i) {
                uint32_t v = 0;
                memcpy(&v, (const uint8_t *)ibk->cpu + s->ib_offset + (size_t)(op->b + i) * isz, isz);
                fprintf(stderr, " %u", v);
            }
            fprintf(stderr, "\n    verts@%u:", s->vb_offset[0]);
            const uint32_t stride = s->vb_stride[0] ? s->vb_stride[0] : 16;
            for (uint32_t i = 0; i < 4; ++i) {
                fprintf(stderr, " [");
                const uint8_t *p = (const uint8_t *)vbk->cpu + s->vb_offset[0] + (size_t)((int32_t)op->c + i) * stride;
                for (uint32_t k = 0; k < stride; ++k) fprintf(stderr, "%02x", p[k]);
                if (stride >= 12) { float ff[2]; memcpy(ff, p + 4, 8); fprintf(stderr, " xy@4=%g,%g", ff[0], ff[1]); }
                fprintf(stderr, "]");
            }
            if (getenv("BEER_BD11_VBDUMP")) {
                FILE *f = fopen(getenv("BEER_BD11_VBDUMP"), "wb");
                if (f) { fwrite(vbk->cpu, 1, vb->desc.byte_width, f); fclose(f); }
                f = fopen("/tmp/d11i/ib.bin", "wb");
                if (f) { fwrite(ibk->cpu, 1, ib->desc.byte_width, f); fclose(f); }
            }
            fprintf(stderr, "\n    vbraw:");
            for (uint32_t i = 0; i < 40; ++i) {
                uint32_t w; memcpy(&w, (const uint8_t *)vbk->cpu + s->vb_offset[0] + i * 4, 4);
                fprintf(stderr, " %08x", w);
            }
            fprintf(stderr, "\n");
        }
    }
    if (getenv("BEER_BD11_TRACE_PSCB")) {
        for (int slot = 0; slot < B11_MAX_CBV; ++slot) {
            B11Buffer *cb = (B11Buffer *)s->cb[B11_STAGE_PS][slot];
            if (!cb) continue;
            BD12Buffer *ck = b11_buffer_current(cb);
            if (!ck || !ck->cpu) continue;
            const float *f = ck->cpu;
            fprintf(stderr, "    pscb%d(%u):", slot, cb->desc.byte_width);
            const uint32_t lim = slot == 8 ? 300 : 48;
            for (uint32_t k = 0; k < lim && k * 4 < cb->desc.byte_width; ++k) fprintf(stderr, " %.9g", f[k]);
            fprintf(stderr, "\n");
        }
    }
    if (s->cb[B11_STAGE_VS][0]) {
        BD12Buffer *cbk = b11_buffer_current((B11Buffer *)s->cb[B11_STAGE_VS][0]);
        if (cbk->cpu) {
            const float *f = (const float *)cbk->cpu;
            fprintf(stderr, "    vscb0:");
            for (int i = 0; i < 24; ++i) fprintf(stderr, " %g", f[i]);
            fprintf(stderr, "\n");
            if (getenv("BEER_BD11_TRACE_CBALL")) {      /* every non-zero float4 of the buffer, with its index */
                const uint32_t n = ((B11Buffer *)s->cb[B11_STAGE_VS][0])->desc.byte_width / 16;
                fprintf(stderr, "    vscb0-all(%u float4):", n);
                for (uint32_t v = 0; v < n; ++v)
                    if (f[v * 4] != 0 || f[v * 4 + 1] != 0 || f[v * 4 + 2] != 0 || f[v * 4 + 3] != 0)
                        fprintf(stderr, " [%u: %g %g %g %g]", v, f[v * 4], f[v * 4 + 1], f[v * 4 + 2], f[v * 4 + 3]);
                fprintf(stderr, "\n");
            }
        }
    }
    B11Layout *ly = (B11Layout *)s->layout;
    if (ly) for (uint32_t i = 0; i < ly->count; ++i) {
        const uint32_t *e = (const uint32_t *)(ly->elements + (size_t)i * 32);
        fprintf(stderr, "    input %s%u fmt=%u slot=%u off=%u class=%u\n", ly->names[i], e[2], e[3], e[4], e[5], e[6]);
    }
}

static void execute(B11Context *ctx, const B11Op *op)
{
    apply_state(ctx, op);
    B11PipelineState *s = &ctx->st;
    (void)s;
    switch (op->type) {
    case B11_OP_DRAW:
        trace_draw(ctx, "Draw", op);
        if (prepare_draw(ctx)) { bd12_cmd_draw(b11_cmd(ctx->obj.dev), op->a, 1, op->b, 0); after_draw(ctx); }
        break;
    case B11_OP_DRAW_INSTANCED:
        trace_draw(ctx, "DrawInstanced", op);
        if (prepare_draw(ctx)) { bd12_cmd_draw(b11_cmd(ctx->obj.dev), op->a, op->b, op->c, op->d); after_draw(ctx); }
        break;
    case B11_OP_DRAW_INDEXED:
        trace_draw(ctx, "DrawIndexed", op);
        if (prepare_draw(ctx)) { bd12_cmd_draw_indexed(b11_cmd(ctx->obj.dev), op->a, 1, op->b, (int32_t)op->c, 0); after_draw(ctx); }
        break;
    case B11_OP_DRAW_INDEXED_INSTANCED:
        trace_draw(ctx, "DrawIndexedInstanced", op);
        if (prepare_draw(ctx)) { bd12_cmd_draw_indexed(b11_cmd(ctx->obj.dev), op->a, op->b, op->c, (int32_t)op->d, op->e); after_draw(ctx); }
        break;
    case B11_OP_DISPATCH: do_dispatch(ctx, op->a, op->b, op->c); break;
    case B11_OP_DISPATCH_INDIRECT:
        g_b11_stats[ST_INDIRECT]++;
        do_dispatch_any(ctx, 0, 0, 0, (B11Buffer *)op->obj[0], op->a);
        break;
    case B11_OP_DRAW_INDEXED_INDIRECT:
    case B11_OP_DRAW_INSTANCED_INDIRECT: {
        /* The arguments are usually written by a compute pass or a copy right before. */
        B11Buffer *args = (B11Buffer *)op->obj[0];
        BD12Buffer *bk = args ? b11_buffer_current(args) : NULL;
        if (!bk) break;
        g_b11_stats[ST_INDIRECT]++;
        buffer_mark_used(args);
        bd12_cmd_global_barrier(b11_cmd(ctx->obj.dev));
        trace_draw(ctx, op->type == B11_OP_DRAW_INDEXED_INDIRECT ? "DrawIndexedInstancedIndirect" : "DrawInstancedIndirect", op);
        if (!prepare_draw(ctx)) break;
        if (op->type == B11_OP_DRAW_INDEXED_INDIRECT) bd12_cmd_draw_indexed_indirect(b11_cmd(ctx->obj.dev), bk, op->a, 1, 20);
        else bd12_cmd_draw_indirect(b11_cmd(ctx->obj.dev), bk, op->a, 1, 16);
        after_draw(ctx);
        break;
    }
    case B11_OP_CLEAR_RTV: g_b11_stats[ST_CLEAR_RTV]++; do_clear_rtv(ctx, op); break;
    case B11_OP_CLEAR_UAV_UINT: do_clear_uav(ctx, op, 0); break;
    case B11_OP_CLEAR_UAV_FLOAT: do_clear_uav(ctx, op, 1); break;
    case B11_OP_CLEAR_DSV: g_b11_stats[ST_CLEAR_DSV]++; do_clear_dsv(ctx, op); break;
    case B11_OP_COPY_RESOURCE: do_copy(ctx, op->obj[0], 0, 0, 0, 0, op->obj[1], 0, NULL, 1); break;
    case B11_OP_RESOLVE: do_resolve(ctx, op->obj[0], op->a, op->obj[1], op->b); break;
    case B11_OP_COPY_REGION:
        do_copy(ctx, op->obj[0], op->a, op->b, op->c, op->d, op->obj[1], op->e, op->f ? (const uint32_t *)op->data : NULL, !op->f);
        break;
    case B11_OP_UPDATE: g_b11_stats[ST_UPDATE]++; do_update(ctx, op); break;
    case B11_OP_BUFFER_WRITE: g_b11_stats[ST_BUFWRITE]++; do_buffer_write(ctx, op); break;
    case B11_OP_BUFFER_RENAME: {
        B11RenameOp *r = op->data;
        if (r && !r->consumed && op->obj[0]) {
            b11_buffer_rename((B11Buffer *)op->obj[0], r->slice);
            r->consumed = 1;
        } else if (r && r->consumed) {
            static int warned;
            if (!warned++) fprintf(stderr, "[BD11] command list with a discarded Map executed twice: later runs keep the first contents\n");
        }
        break;
    }
    default: break;
    }
}

/* ---- emit / record / replay --------------------------------------------------------------- */

static void op_release(B11Op *op)
{
    if (op->type == B11_OP_BUFFER_RENAME && op->data && op->obj[0]) {     /* never executed: give the slice back */
        B11RenameOp *r = op->data;
        if (!r->consumed) b11_slice_retire(op->obj[0]->dev, r->slice);
    }
    for (int i = 0; i < 3; ++i) if (op->obj[i]) b11_release(op->obj[i]);
    if (op->data) {
        if (op->type == B11_OP_SET_IA_VB) { VbEnt *e = op->data; for (uint32_t i = 0; i < op->b; ++i) if (e[i].obj) b11_release(e[i].obj); }
        else if (op->type == B11_OP_SET_CB || op->type == B11_OP_SET_SRV || op->type == B11_OP_SET_SAMPLER) {
            B11Obj **e = op->data; for (uint32_t i = 0; i < op->c; ++i) if (e[i]) b11_release(e[i]);
        } else if (op->type == B11_OP_SET_UAV_CS) {
            struct { B11Obj *obj; uint32_t initial; } *e = op->data;
            for (uint32_t i = 0; i < op->b; ++i) if (e[i].obj) b11_release(e[i].obj);
        } else if (op->type == B11_OP_SET_RT) {
            RtOp *r = op->data;
            for (uint32_t i = 0; i < r->rtv_count; ++i) if (r->rtv[i]) b11_release(r->rtv[i]);
            if (r->dsv) b11_release(r->dsv);
            for (uint32_t i = 0; i < r->uav_count && i < B11_MAX_UAV; ++i) if (r->uav[i]) b11_release(r->uav[i]);
        }
        free(op->data);
    }
    memset(op, 0, sizeof(*op));
}

/* Takes ownership of op->data. Objects in op->obj[] and payload arrays are retained here. */
static void retain_op_refs(B11Op *op)
{
    for (int i = 0; i < 3; ++i) b11_retain(op->obj[i]);
    if (!op->data) return;
    if (op->type == B11_OP_SET_IA_VB) { VbEnt *e = op->data; for (uint32_t i = 0; i < op->b; ++i) b11_retain(e[i].obj); }
    else if (op->type == B11_OP_SET_CB || op->type == B11_OP_SET_SRV || op->type == B11_OP_SET_SAMPLER) {
        B11Obj **e = op->data; for (uint32_t i = 0; i < op->c; ++i) b11_retain(e[i]);
    } else if (op->type == B11_OP_SET_UAV_CS) {
        struct { B11Obj *obj; uint32_t initial; } *e = op->data;
        for (uint32_t i = 0; i < op->b; ++i) b11_retain(e[i].obj);
    } else if (op->type == B11_OP_SET_RT) {
        RtOp *r = op->data;
        for (uint32_t i = 0; i < r->rtv_count; ++i) b11_retain(r->rtv[i]);
        b11_retain(r->dsv);
        for (uint32_t i = 0; i < r->uav_count && i < B11_MAX_UAV; ++i) b11_retain(r->uav[i]);
    }
}

static void ctx_emit(B11Context *ctx, B11Op *op)
{
    CTX_GUARD(ctx);
    B11Device *dev = ctx->obj.dev;
    if (ctx->type == 1) {                       /* deferred: shadow + record */
        apply_state(ctx, op);
        if (ctx->op_count == ctx->op_capacity) {
            const size_t cap = ctx->op_capacity ? ctx->op_capacity * 2 : 256;
            B11Op *n = realloc(ctx->ops, cap * sizeof(*n));
            if (!n) { free(op->data); return; }
            ctx->ops = n; ctx->op_capacity = cap;
        }
        retain_op_refs(op);
        ctx->ops[ctx->op_count++] = *op;
        return;
    }
    pthread_mutex_lock(&dev->lock);
    execute(ctx, op);
    pthread_mutex_unlock(&dev->lock);
    free(op->data);
}

void b11_context_replay(B11Context *imm, B11CmdList *list)
{
    CTX_GUARD(imm);
    B11Device *dev = imm->obj.dev;
    pthread_mutex_lock(&dev->lock);
    g_b11_stats[ST_LISTS]++;
    g_b11_stats[ST_REPLAY_OPS] += list->count;
    for (size_t i = 0; i < list->count; ++i) execute(imm, &list->ops[i]);
    pthread_mutex_unlock(&dev->lock);
}

static void cmdlist_destroy(B11Obj *o)
{
    B11CmdList *l = (B11CmdList *)o;
    B11Device *dev = o->dev;
    for (size_t i = 0; i < l->count; ++i) op_release(&l->ops[i]);
    free(l->ops);
    free(l);
    b11_release(&dev->obj);
}

/* ---- ID3D11DeviceContext methods ------------------------------------------------------------ */

static void *g_ctx_vtable[115];
static void *g_ctx_probe_vtable[147];   /* BEER_BD11_PROBE_EXTENDED: Context3's slots (bd11.h) */
static void ctx_probe_log(int slot)
{
    static _Atomic(unsigned) logged;
    if (atomic_fetch_add(&logged, 1) < 400)
        fprintf(stderr, "[BD11 PROBE] ID3D11DeviceContext3 slot %d called (not implemented)\n", slot);
}
static B11HR B11_MS probe_ctx_115(void) { ctx_probe_log(115); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_116(void) { ctx_probe_log(116); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_117(void) { ctx_probe_log(117); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_118(void) { ctx_probe_log(118); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_119(void) { ctx_probe_log(119); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_120(void) { ctx_probe_log(120); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_121(void) { ctx_probe_log(121); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_122(void) { ctx_probe_log(122); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_123(void) { ctx_probe_log(123); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_124(void) { ctx_probe_log(124); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_125(void) { ctx_probe_log(125); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_126(void) { ctx_probe_log(126); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_127(void) { ctx_probe_log(127); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_128(void) { ctx_probe_log(128); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_129(void) { ctx_probe_log(129); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_130(void) { ctx_probe_log(130); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_131(void) { ctx_probe_log(131); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_132(void) { ctx_probe_log(132); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_133(void) { ctx_probe_log(133); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_134(void) { ctx_probe_log(134); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_135(void) { ctx_probe_log(135); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_136(void) { ctx_probe_log(136); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_137(void) { ctx_probe_log(137); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_138(void) { ctx_probe_log(138); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_139(void) { ctx_probe_log(139); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_140(void) { ctx_probe_log(140); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_141(void) { ctx_probe_log(141); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_142(void) { ctx_probe_log(142); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_143(void) { ctx_probe_log(143); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_144(void) { ctx_probe_log(144); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_145(void) { ctx_probe_log(145); return B11_E_NOTIMPL; }
static B11HR B11_MS probe_ctx_146(void) { ctx_probe_log(146); return B11_E_NOTIMPL; }
static void *vt_cmdlist[8];

static B11HR B11_MS ctx_qi(B11Obj *self, const uint8_t *riid, void **out) { return b11_query_interface(self, riid, out); }
static uint32_t B11_MS ctx_addref(B11Obj *self) { return b11_add_ref(self); }
static uint32_t B11_MS ctx_release(B11Obj *self) { return b11_release(self); }
static void B11_MS ctx_get_device(B11Context *self, void **dev)
{
    CTX_GUARD(self);
    if (!dev) return;
    *dev = self->obj.dev;
    b11_add_ref(&self->obj.dev->obj);
}

static B11Op op_new(B11OpType t) { B11Op op; memset(&op, 0, sizeof(op)); op.type = t; return op; }

static void *dup_objs(B11Obj *const *objs, uint32_t n)
{
    B11Obj **copy = calloc(n ? n : 1, sizeof(*copy));
    if (copy && objs) memcpy(copy, objs, (size_t)n * sizeof(*copy));
    return copy;
}

static void stage_set_cb(B11Context *c, uint32_t stage, uint32_t start, uint32_t num, B11Obj *const *objs)
{
    B11Op op = op_new(B11_OP_SET_CB); op.a = stage; op.b = start; op.c = num; op.data = dup_objs(objs, num);
    ctx_emit(c, &op);
}
static void stage_set_srv(B11Context *c, uint32_t stage, uint32_t start, uint32_t num, B11Obj *const *objs)
{
    B11Op op = op_new(B11_OP_SET_SRV); op.a = stage; op.b = start; op.c = num; op.data = dup_objs(objs, num);
    ctx_emit(c, &op);
}
static void stage_set_sampler(B11Context *c, uint32_t stage, uint32_t start, uint32_t num, B11Obj *const *objs)
{
    B11Op op = op_new(B11_OP_SET_SAMPLER); op.a = stage; op.b = start; op.c = num; op.data = dup_objs(objs, num);
    ctx_emit(c, &op);
}
static void stage_set_shader(B11Context *c, uint32_t stage, B11Obj *shader)
{
    if (c->st.shader[stage] == shader) return;       /* redundant set */
    B11Op op = op_new(B11_OP_SET_SHADER); op.a = stage; op.obj[0] = shader;
    ctx_emit(c, &op);
}

#define STAGE_FUNCS(NAME, STAGE) \
static void B11_MS ctx_##NAME##_cb(B11Context *c, uint32_t s, uint32_t n, B11Obj *const *o) { CTX_GUARD(c); stage_set_cb(c, STAGE, s, n, o); } \
static void B11_MS ctx_##NAME##_srv(B11Context *c, uint32_t s, uint32_t n, B11Obj *const *o) { CTX_GUARD(c); stage_set_srv(c, STAGE, s, n, o); } \
static void B11_MS ctx_##NAME##_samp(B11Context *c, uint32_t s, uint32_t n, B11Obj *const *o) { CTX_GUARD(c); stage_set_sampler(c, STAGE, s, n, o); } \
static void B11_MS ctx_##NAME##_shader(B11Context *c, B11Obj *sh, void *ci, uint32_t n) { CTX_GUARD(c); (void)ci; (void)n; stage_set_shader(c, STAGE, sh); }
STAGE_FUNCS(vs, B11_STAGE_VS)
STAGE_FUNCS(hs, B11_STAGE_HS)
STAGE_FUNCS(ds, B11_STAGE_DS)
STAGE_FUNCS(gs, B11_STAGE_GS)
STAGE_FUNCS(ps, B11_STAGE_PS)
STAGE_FUNCS(cs, B11_STAGE_CS)

static void B11_MS ctx_draw_indexed(B11Context *c, uint32_t count, uint32_t start, int32_t base)
{ CTX_GUARD(c); B11Op op = op_new(B11_OP_DRAW_INDEXED); op.a = count; op.b = start; op.c = (uint32_t)base; ctx_emit(c, &op); }
static void B11_MS ctx_draw(B11Context *c, uint32_t count, uint32_t start)
{ CTX_GUARD(c); B11Op op = op_new(B11_OP_DRAW); op.a = count; op.b = start; ctx_emit(c, &op); }
static void B11_MS ctx_draw_indexed_instanced(B11Context *c, uint32_t count, uint32_t inst, uint32_t start, int32_t base, uint32_t sinst)
{ CTX_GUARD(c); B11Op op = op_new(B11_OP_DRAW_INDEXED_INSTANCED); op.a = count; op.b = inst; op.c = start; op.d = (uint32_t)base; op.e = sinst; ctx_emit(c, &op); }
static void B11_MS ctx_draw_instanced(B11Context *c, uint32_t count, uint32_t inst, uint32_t start, uint32_t sinst)
{ CTX_GUARD(c); B11Op op = op_new(B11_OP_DRAW_INSTANCED); op.a = count; op.b = inst; op.c = start; op.d = sinst; ctx_emit(c, &op); }
static void B11_MS ctx_dispatch(B11Context *c, uint32_t x, uint32_t y, uint32_t z)
{ CTX_GUARD(c); B11Op op = op_new(B11_OP_DISPATCH); op.a = x; op.b = y; op.c = z; ctx_emit(c, &op); }
static void B11_MS ctx_draw_indexed_instanced_indirect(B11Context *c, B11Obj *args, uint32_t offset)
{ CTX_GUARD(c); if (!args) return; B11Op op = op_new(B11_OP_DRAW_INDEXED_INDIRECT); op.obj[0] = args; op.a = offset; ctx_emit(c, &op); }
static void B11_MS ctx_draw_instanced_indirect(B11Context *c, B11Obj *args, uint32_t offset)
{ CTX_GUARD(c); if (!args) return; B11Op op = op_new(B11_OP_DRAW_INSTANCED_INDIRECT); op.obj[0] = args; op.a = offset; ctx_emit(c, &op); }
static void B11_MS ctx_dispatch_indirect(B11Context *c, B11Obj *args, uint32_t offset)
{ CTX_GUARD(c); if (!args) return; B11Op op = op_new(B11_OP_DISPATCH_INDIRECT); op.obj[0] = args; op.a = offset; ctx_emit(c, &op); }
/* Not implemented yet: report which ones a game uses (once each). */
static void B11_MS ctx_copy_structure_count(B11Context *c, B11Obj *dst, uint32_t offset, B11Obj *uav)
{
    CTX_GUARD(c);
    (void)c; (void)dst; (void)offset; (void)uav;
    static int warned;
    if (!warned++) fprintf(stderr, "[BD11] CopyStructureCount not implemented (UAV counters)\n");
}
static void B11_MS ctx_so_targets(B11Context *c, uint32_t n, B11Obj *const *t, const uint32_t *o)
{
    CTX_GUARD(c);
    (void)c; (void)t; (void)o;
    static int warned;
    if (n && !warned++) fprintf(stderr, "[BD11] SOSetTargets (stream output) not implemented\n");
}
static void B11_MS ctx_draw_auto(B11Context *c)
{
    CTX_GUARD(c);
    (void)c;
    static int warned;
    if (!warned++) fprintf(stderr, "[BD11] DrawAuto (stream output) not implemented\n");
}

static void B11_MS ctx_ia_layout(B11Context *c, B11Obj *layout)
{
    CTX_GUARD(c);
    if (c->st.layout == layout) return;
    B11Op op = op_new(B11_OP_SET_IA_LAYOUT); op.obj[0] = layout; ctx_emit(c, &op);
}
static void B11_MS ctx_ia_vb(B11Context *c, uint32_t start, uint32_t num, B11Obj *const *bufs, const uint32_t *strides, const uint32_t *offsets)
{
    CTX_GUARD(c);
    VbEnt *e = calloc(num ? num : 1, sizeof(*e));
    if (!e) return;
    for (uint32_t i = 0; i < num; ++i) {
        e[i].obj = bufs ? bufs[i] : NULL;
        e[i].stride = strides ? strides[i] : 0;
        e[i].offset = offsets ? offsets[i] : 0;
    }
    B11Op op = op_new(B11_OP_SET_IA_VB); op.a = start; op.b = num; op.data = e; ctx_emit(c, &op);
}
static void B11_MS ctx_ia_ib(B11Context *c, B11Obj *buf, uint32_t format, uint32_t offset)
{
    CTX_GUARD(c);
    B11Op op = op_new(B11_OP_SET_IA_IB); op.obj[0] = buf; op.a = format; op.b = offset; ctx_emit(c, &op);
}
static void B11_MS ctx_ia_topology(B11Context *c, uint32_t topology)
{
    CTX_GUARD(c);
    if (c->st.topology == topology) return;
    B11Op op = op_new(B11_OP_SET_TOPOLOGY); op.a = topology; ctx_emit(c, &op);
}

static void B11_MS ctx_om_rt(B11Context *c, uint32_t num, B11Obj *const *rtvs, B11Obj *dsv)
{
    CTX_GUARD(c);
    RtOp *r = calloc(1, sizeof(*r));
    if (!r) return;
    r->rtv_count = num > B11_MAX_RT ? B11_MAX_RT : num;
    for (uint32_t i = 0; i < r->rtv_count; ++i) r->rtv[i] = rtvs ? rtvs[i] : NULL;
    r->dsv = dsv;
    r->uav_start = 0xffffffffu;
    B11Op op = op_new(B11_OP_SET_RT); op.data = r; ctx_emit(c, &op);
}
static void B11_MS ctx_om_rt_uav(B11Context *c, uint32_t num, B11Obj *const *rtvs, B11Obj *dsv,
                                 uint32_t uav_start, uint32_t uav_count, B11Obj *const *uavs, const uint32_t *initial)
{
    CTX_GUARD(c);
    RtOp *r = calloc(1, sizeof(*r));
    if (!r) return;
    const int keep_rt = num == 0xffffffffu;
    r->rtv_count = keep_rt ? c->st.rtv_count : (num > B11_MAX_RT ? B11_MAX_RT : num);
    for (uint32_t i = 0; i < r->rtv_count; ++i) r->rtv[i] = keep_rt ? c->st.rtv[i] : (rtvs ? rtvs[i] : NULL);
    r->dsv = keep_rt ? c->st.dsv : dsv;
    r->uav_start = uav_count == 0xffffffffu ? 0xffffffffu : uav_start;
    r->uav_count = uav_count == 0xffffffffu ? 0 : (uav_count > B11_MAX_UAV ? B11_MAX_UAV : uav_count);
    for (uint32_t i = 0; i < r->uav_count; ++i) {
        r->uav[i] = uavs ? uavs[i] : NULL;
        r->uav_initial[i] = initial ? initial[i] : 0xffffffffu;
    }
    B11Op op = op_new(B11_OP_SET_RT); op.data = r; ctx_emit(c, &op);
}
static void B11_MS ctx_om_blend(B11Context *c, B11Obj *state, const float *factor, uint32_t mask)
{
    CTX_GUARD(c);
    static const float ones[4] = { 1, 1, 1, 1 };
    if (!factor) factor = ones;
    B11Op op = op_new(B11_OP_SET_BLEND); op.obj[0] = state; op.a = mask;
    memcpy(&op.b, &factor[0], 4); memcpy(&op.c, &factor[1], 4); memcpy(&op.d, &factor[2], 4); memcpy(&op.e, &factor[3], 4);
    ctx_emit(c, &op);
}
static void B11_MS ctx_om_depth(B11Context *c, B11Obj *state, uint32_t ref)
{
    CTX_GUARD(c);
    if (c->st.depth == state && c->st.stencil_ref == ref) return;
    B11Op op = op_new(B11_OP_SET_DEPTH); op.obj[0] = state; op.a = ref; ctx_emit(c, &op);
}
static void B11_MS ctx_rs_state(B11Context *c, B11Obj *state)
{
    CTX_GUARD(c);
    if (c->st.raster == state) return;
    B11Op op = op_new(B11_OP_SET_RASTER); op.obj[0] = state; ctx_emit(c, &op);
}
static void B11_MS ctx_rs_viewports(B11Context *c, uint32_t num, const float *vp)
{
    CTX_GUARD(c);
    B11Op op = op_new(B11_OP_SET_VIEWPORTS); op.a = num;
    if (vp && num) { op.data = malloc((size_t)num * 24); if (op.data) memcpy(op.data, vp, (size_t)num * 24); }
    ctx_emit(c, &op);
}
static void B11_MS ctx_rs_scissors(B11Context *c, uint32_t num, const int32_t *rects)
{
    CTX_GUARD(c);
    B11Op op = op_new(B11_OP_SET_SCISSORS); op.a = num;
    if (rects && num) { op.data = malloc((size_t)num * 16); if (op.data) memcpy(op.data, rects, (size_t)num * 16); }
    ctx_emit(c, &op);
}
static void B11_MS ctx_set_predication(B11Context *c, B11Obj *pred, int value)
{
    CTX_GUARD(c);
    B11Op op = op_new(B11_OP_SET_PREDICATION); op.obj[0] = pred; op.a = value != 0; ctx_emit(c, &op);
}
static void B11_MS ctx_cs_uav(B11Context *c, uint32_t start, uint32_t num, B11Obj *const *uavs, const uint32_t *initial)
{
    CTX_GUARD(c);
    struct { B11Obj *obj; uint32_t initial; } *e = calloc(num ? num : 1, sizeof(*e));
    if (!e) return;
    for (uint32_t i = 0; i < num; ++i) { e[i].obj = uavs ? uavs[i] : NULL; e[i].initial = initial ? initial[i] : 0xffffffffu; }
    B11Op op = op_new(B11_OP_SET_UAV_CS); op.a = start; op.b = num; op.data = e; ctx_emit(c, &op);
}

static void B11_MS ctx_clear_rtv(B11Context *c, B11Obj *rtv, const float *color)
{
    CTX_GUARD(c);
    B11Op op = op_new(B11_OP_CLEAR_RTV); op.obj[0] = rtv;
    op.data = malloc(16);
    if (!op.data) return;
    memcpy(op.data, color, 16);
    ctx_emit(c, &op);
}
static void B11_MS ctx_clear_dsv(B11Context *c, B11Obj *dsv, uint32_t flags, float depth, uint8_t stencil)
{
    CTX_GUARD(c);
    B11Op op = op_new(B11_OP_CLEAR_DSV); op.obj[0] = dsv; op.a = flags; memcpy(&op.b, &depth, 4); op.c = stencil;
    ctx_emit(c, &op);
}
static void B11_MS ctx_clear_uav_uint(B11Context *c, B11Obj *uav, const uint32_t *values)
{
    CTX_GUARD(c);
    if (!uav || !values) return;
    B11Op op = op_new(B11_OP_CLEAR_UAV_UINT); op.obj[0] = uav; op.data = malloc(16);
    if (!op.data) return;
    memcpy(op.data, values, 16);
    ctx_emit(c, &op);
}
static void B11_MS ctx_clear_uav_float(B11Context *c, B11Obj *uav, const float *values)
{
    CTX_GUARD(c);
    if (!uav || !values) return;
    B11Op op = op_new(B11_OP_CLEAR_UAV_FLOAT); op.obj[0] = uav; op.data = malloc(16);
    if (!op.data) return;
    memcpy(op.data, values, 16);
    ctx_emit(c, &op);
}

static void B11_MS ctx_copy_resource(B11Context *c, B11Obj *dst, B11Obj *src)
{
    CTX_GUARD(c);
    B11Op op = op_new(B11_OP_COPY_RESOURCE); op.obj[0] = dst; op.obj[1] = src; ctx_emit(c, &op);
}
static void B11_MS ctx_copy_region(B11Context *c, B11Obj *dst, uint32_t dsub, uint32_t dx, uint32_t dy, uint32_t dz,
                                   B11Obj *src, uint32_t ssub, const uint32_t *box)
{
    CTX_GUARD(c);
    B11Op op = op_new(B11_OP_COPY_REGION); op.obj[0] = dst; op.obj[1] = src;
    op.a = dsub; op.b = dx; op.c = dy; op.d = dz; op.e = ssub; op.f = box != NULL;
    if (box) { op.data = malloc(24); if (!op.data) return; memcpy(op.data, box, 24); }
    ctx_emit(c, &op);
}
static void B11_MS ctx_update(B11Context *c, B11Obj *dst, uint32_t sub, const uint32_t *box, const void *data,
                              uint32_t row_pitch, uint32_t slice_pitch)
{
    CTX_GUARD(c);
    if (!dst || !data) return;
    size_t size = 0;
    if (dst->kind == B11_BUFFER) {
        const B11Buffer *b = (const B11Buffer *)dst;
        size = box ? box[3] - box[0] : b->desc.byte_width;
    } else if (dst->kind == B11_TEXTURE) {
        const B11Texture *t = (const B11Texture *)dst;
        const uint32_t mip = sub % t->desc.mips;
        uint32_t w, h, d;
        texture_extent(t, mip, &w, &h, &d);
        if (box) { h = box[4] - box[1]; d = box[5] - box[2]; }
        if (!slice_pitch) slice_pitch = row_pitch * h;
        const VkFormat f = b11_vk_format(t->desc.format);
        uint32_t bw = 1, bh = 1, bytes = 4;
        if (f != VK_FORMAT_UNDEFINED) bd12_format_block(f, VK_IMAGE_ASPECT_COLOR_BIT, &bw, &bh, &bytes);
        const uint32_t rows = (h + bh - 1) / bh;
        size = (size_t)slice_pitch * (d ? d - 1 : 0) + (size_t)row_pitch * (rows ? rows - 1 : 0) + row_pitch;
        if (!row_pitch) size = 0;
    }
    if (!size) return;
    uint8_t *payload = malloc(24 + size);
    if (!payload) return;
    if (box) memcpy(payload, box, 24);
    /* D3D11 runtime quirk: for a buffer on a deferred context the source pointer addresses the start of the whole
     * destination range, so the bytes of a boxed update are read at pSrcData + box.left. */
    const uint8_t *src_bytes = data;
    if (box && dst->kind == B11_BUFFER && c->type == 1 && !getenv("BEER_BD11_NO_SRC_OFFSET")) src_bytes += box[0];
    memcpy(payload + (box ? 24 : 0), src_bytes, size);
    B11Op op = op_new(B11_OP_UPDATE); op.obj[0] = dst; op.a = sub; op.b = row_pitch; op.c = slice_pitch;
    op.d = box != NULL; op.data = payload; op.data_size = size;
    ctx_emit(c, &op);
}
static void B11_MS ctx_generate_mips(B11Context *c, B11Obj *srv)
{
    CTX_GUARD(c);
    (void)c; (void)srv;
    static int warned;
    if (!warned++) fprintf(stderr, "[BD11] GenerateMips not implemented yet\n");
}
static void B11_MS ctx_set_min_lod(B11Context *c, B11Obj *res, float lod) { CTX_GUARD(c); (void)res; (void)lod; }
static float B11_MS ctx_get_min_lod(B11Context *c, B11Obj *res) { CTX_GUARD(c); (void)res; return 0.0f; }
static void B11_MS ctx_resolve(B11Context *c, B11Obj *dst, uint32_t dsub, B11Obj *src, uint32_t ssub, uint32_t fmt)
{
    CTX_GUARD(c);
    (void)fmt;                                       /* both textures' own format; typeless ones resolve as created */
    if (!dst || !src) return;
    B11Op op = op_new(B11_OP_RESOLVE); op.obj[0] = dst; op.obj[1] = src; op.a = dsub; op.b = ssub; ctx_emit(c, &op);
}

/* Map / Unmap ------------------------------------------------------------------------------ */

/* ---- lazily populated scratch for deferred buffer maps ----------------------------------------
 * A Map on a deferred context hands the game a buffer-sized scratch. Sekiro maps multi-megabyte streaming buffers
 * hundreds of times per frame and writes a few hundred bytes each time, so copying the old contents in and
 * diffing everything out cost seconds per frame. The scratch is PROT_NONE; the first touch of a page faults, the
 * loader's fault handler calls b11_lazy_fault() which fills the page (from the live buffer, or zeros for a discard)
 * and marks it dirty, and Unmap only looks at dirty pages. */
extern int (*g_beer_lazy_fault_hook)(void *addr);
#define B11_MAX_LAZY 512
typedef struct {
    _Atomic uintptr_t start, end;
    const uint8_t *base;               /* live buffer contents, NULL for a discard (zero fill) */
    size_t base_size;
    uint8_t *dirty;
    size_t pages;
} B11Lazy;
static B11Lazy g_b11_lazy[B11_MAX_LAZY];

static int b11_lazy_fault(void *addr)
{
    const uintptr_t a = (uintptr_t)addr;
    for (int i = 0; i < B11_MAX_LAZY; ++i) {
        const uintptr_t st = atomic_load_explicit(&g_b11_lazy[i].start, memory_order_acquire);
        if (!st || a < st || a >= g_b11_lazy[i].end) continue;
        const size_t page = (a - st) >> 12;
        uint8_t *p = (uint8_t *)st + (page << 12);
        if (mprotect(p, 4096, PROT_READ | PROT_WRITE) != 0) return 0;
        const size_t off = page << 12;
        if (g_b11_lazy[i].base && g_b11_lazy[i].base_size > off) {
            const size_t n = g_b11_lazy[i].base_size - off < 4096 ? g_b11_lazy[i].base_size - off : 4096;
            memcpy(p, g_b11_lazy[i].base + off, n);
        }
        g_b11_lazy[i].dirty[page] = 1;
        return 1;
    }
    return 0;
}

/* Returns the scratch (or NULL) and the registry slot + 1 in *slot. */
static uint8_t *b11_lazy_alloc(size_t size, const uint8_t *base, int *slot)
{
    const size_t pages = (size + 4095) >> 12;
    uint8_t *dirty = calloc(pages, 1);
    void *mem = mmap(NULL, pages << 12, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (!dirty || mem == MAP_FAILED) { free(dirty); if (mem != MAP_FAILED) munmap(mem, pages << 12); return NULL; }
    static _Atomic int hint;
    for (int tries = 0; tries < B11_MAX_LAZY; ++tries) {
        const int i = (atomic_fetch_add(&hint, 1) & 0x7fffffff) % B11_MAX_LAZY;
        uintptr_t expected = 0;
        if (atomic_load(&g_b11_lazy[i].start) != 0) continue;
        g_b11_lazy[i].base = base; g_b11_lazy[i].base_size = size; g_b11_lazy[i].dirty = dirty; g_b11_lazy[i].pages = pages;
        g_b11_lazy[i].end = (uintptr_t)mem + (pages << 12);
        if (atomic_compare_exchange_strong(&g_b11_lazy[i].start, &expected, (uintptr_t)mem)) {
            g_beer_lazy_fault_hook = b11_lazy_fault;
            *slot = i + 1;
            return mem;
        }
    }
    free(dirty); munmap(mem, pages << 12);
    return NULL;
}

static void b11_lazy_free(int slot)
{
    B11Lazy *l = &g_b11_lazy[slot - 1];
    const uintptr_t st = l->start;
    atomic_store(&l->start, 0);
    munmap((void *)st, l->pages << 12);
    free(l->dirty);
    l->dirty = NULL;
}

/* Word-at-a-time scans for the lazy map collector (these run over multi-megabyte buffers hundreds of times a frame). */
static size_t b11_first_diff(const uint8_t *a, const uint8_t *b, size_t n)
{
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t x, y; memcpy(&x, a + i, 8); memcpy(&y, b + i, 8); if (x != y) break; }
    while (i < n && a[i] == b[i]) ++i;
    return i;
}
static size_t b11_last_diff_end(const uint8_t *a, const uint8_t *b, size_t lo, size_t n)
{
    size_t e = n;
    for (; e >= lo + 8; e -= 8) { uint64_t x, y; memcpy(&x, a + e - 8, 8); memcpy(&y, b + e - 8, 8); if (x != y) break; }
    while (e > lo && a[e - 1] == b[e - 1]) --e;
    return e;
}
static size_t b11_trim_zero_end(const uint8_t *m, size_t lo, size_t e)
{
    for (; e >= lo + 8; e -= 8) { uint64_t x; memcpy(&x, m + e - 8, 8); if (x) break; }
    while (e > lo && m[e - 1] == 0) --e;
    return e;
}

/* Emits one BUFFER_WRITE op per run of consecutive written pages (so a ring buffer written at two far-apart places does
 * not copy everything in between). The first op of a discarded map carries the "rename + zero the rest" flag. */
static void b11_lazy_emit(B11Context *c, B11Obj *res, int slot, int discard, size_t total)
{
    B11Lazy *l = &g_b11_lazy[slot - 1];
    const uint8_t *mem = (const uint8_t *)atomic_load(&l->start);
    int first_op = 1;
    size_t pg = 0;
    /* a discard drops the old contents: without any written page it still has to rename the backing */
    while (pg < l->pages) {
        if (!l->dirty[pg]) { ++pg; continue; }
        size_t run_first = (size_t)-1, run_last = 0, end_pg = pg;
        for (; end_pg < l->pages && l->dirty[end_pg]; ++end_pg) {
            const size_t off = end_pg << 12, n = total - off < 4096 ? total - off : 4096;
            size_t a = 0, e = n;
            if (!discard) {
                if (!memcmp(mem + off, l->base + off, n)) continue;
                a = b11_first_diff(mem + off, l->base + off, n);
                e = b11_last_diff_end(mem + off, l->base + off, a, n);
            }
            if (off + a < run_first) run_first = off + a;
            if (off + e > run_last) run_last = off + e;
        }
        if (run_first != (size_t)-1 && run_last > run_first) {
            size_t f = run_first, e = run_last;
            if (discard) {
                f = pg << 12;
                e = b11_trim_zero_end(mem, f, e);                 /* the rest reads as zero anyway */
                e = (e + 15u) & ~(size_t)15u;
                if (e > total) e = total;
            }
            if (e > f) {
                uint8_t *out = malloc(e - f);
                if (out) {
                    for (size_t o = f; o < e; ) {
                        const size_t p2 = o >> 12, stop = (p2 + 1) << 12 < e ? (p2 + 1) << 12 : e;
                        if (l->dirty[p2]) memcpy(out + (o - f), mem + o, stop - o);
                        else if (discard) memset(out + (o - f), 0, stop - o);
                        else memcpy(out + (o - f), l->base + o, stop - o);
                        o = stop;
                    }
                    B11Op op = op_new(B11_OP_BUFFER_WRITE);
                    op.obj[0] = res;
                    op.a = discard && first_op;
                    op.b = (uint32_t)f;
                    op.data_size = e - f;
                    op.data = out;
                    ctx_emit(c, &op);
                    first_op = 0;
                }
            }
        }
        pg = end_pg;
    }
    if (discard && first_op) {                                    /* all-zero discard: still renames to a cleared buffer */
        B11Op op = op_new(B11_OP_BUFFER_WRITE);
        op.obj[0] = res; op.a = 1; op.b = 0; op.data_size = 16; op.data = calloc(1, 16);
        if (op.data) ctx_emit(c, &op);
    }
}

static B11HR B11_MS ctx_map(B11Context *c, B11Obj *res, uint32_t sub, uint32_t type, uint32_t flags, uint8_t *mapped)
{
    CTX_GUARD(c);
    (void)flags;
    B11Device *dev = c->obj.dev;
    if (!res || !mapped) return B11_E_INVALIDARG;
    memset(mapped, 0, 16);
    void *data = NULL;
    uint32_t row_pitch = 0, depth_pitch = 0;
    size_t map_size = 0;
    int lazy_slot = 0, direct = 0;
    BD12Buffer *slice = NULL;
    if (res->kind == B11_BUFFER) {
        B11Buffer *b = (B11Buffer *)res;
        map_size = b->desc.byte_width;
        if (c->type == 1) {                        /* deferred: scratch the unmap turns into an op */
            {   /* BEER_BD11_STATS: deferred maps by type (1 READ 2 WRITE 4 DISCARD 5 NO_OVERWRITE) and size */
                extern uint64_t g_b11_map_stats[8][3];
                __atomic_fetch_add(&g_b11_map_stats[type & 7][map_size <= 65536 ? 0 : map_size <= (1u << 20) ? 1 : 2], 1, __ATOMIC_RELAXED);
            }
            BD12Buffer *bk = b11_buffer_current(b);
            /* DISCARD: the game writes straight into a fresh upload slice that replaces the buffer's contents when
             * the list executes, and later NO_OVERWRITE maps in this list reuse that slice. No scratch copy, page
             * faults or diffs (the lazy scratch below stays for maps without a discard in this list). */
            if (b->desc.usage == B11_USAGE_DYNAMIC && map_size <= B11_SLICE_MAX && !getenv("BEER_BD11_LAZY_MAPS")) {
                if (type == B11_MAP_WRITE_DISCARD && (slice = b11_slice_get(dev, map_size)) && slice->cpu) {
                    data = slice->cpu;
                    uint32_t d = 0;
                    while (d < c->discard_count && c->discards[d].buffer != res) ++d;
                    if (d == c->discard_count) {
                        if (c->discard_count < 64) c->discard_count++;
                        else d = (uint32_t)(dev->frame % 64);
                    }
                    c->discards[d].buffer = res;
                    c->discards[d].slice = slice;
                } else if (type == B11_MAP_WRITE_NO_OVERWRITE) {
                    for (uint32_t d = 0; d < c->discard_count; ++d)
                        if (c->discards[d].buffer == res) { data = c->discards[d].slice->cpu; direct = 1; break; }
                }
                if (slice && !data) { b11_slice_retire(dev, slice); slice = NULL; }
            }
            if (!data && (type == B11_MAP_WRITE_DISCARD || ((type == B11_MAP_WRITE_NO_OVERWRITE || type == B11_MAP_WRITE) && bk && bk->cpu))) {
                data = b11_lazy_alloc(map_size, type == B11_MAP_WRITE_DISCARD ? NULL : bk->cpu, &lazy_slot);
            }
            if (!data) {
                data = calloc(1, map_size);
                if (!data) return B11_E_OUTOFMEMORY;
                if (type != B11_MAP_WRITE_DISCARD && bk && bk->cpu) memcpy(data, bk->cpu, map_size);
            }
        } else {
            pthread_mutex_lock(&dev->lock);
            if (b->desc.usage == B11_USAGE_STAGING) {
                /* D3D11 Map waits for the GPU's pending use of a staging resource (reads need its copies done,
                 * writes must not overwrite data a queued copy still reads); other work keeps running. */
                b11_wait_gpu_use(dev, b->backing_serial[b->current]);
                data = b11_buffer_current(b)->cpu;
            } else {
                BD12Buffer *bk = b11_buffer_write_backing(b, type == B11_MAP_WRITE_DISCARD);
                data = bk ? bk->cpu : NULL;
            }
            pthread_mutex_unlock(&dev->lock);
            if (!data) return B11_E_FAIL;
        }
        row_pitch = depth_pitch = b->desc.byte_width;
    } else if (res->kind == B11_TEXTURE) {
        B11Texture *t = (B11Texture *)res;
        if (t->staging) {
            if (c->type == 0) {
                pthread_mutex_lock(&dev->lock);
                b11_wait_gpu_use(dev, t->last_use_serial);
                pthread_mutex_unlock(&dev->lock);
            }
            data = (uint8_t *)t->staging->cpu + t->sub_offset[sub];
            row_pitch = t->sub_pitch[sub];
            depth_pitch = t->sub_slice[sub];
        } else {
            /* DYNAMIC (and CPU-writable DEFAULT) textures: the game writes a CPU copy of the subresource in the
             * tight layout reported through RowPitch/DepthPitch; Unmap uploads it like UpdateSubresource. The copy
             * persists between maps, so NO_OVERWRITE/WRITE keep the bytes the game wrote before. Reads of
             * GPU-written contents are not supported. */
            const uint32_t count = t->desc.mips * (t->desc.dimension == 3 ? 1 : t->desc.array_size);
            if (sub >= count) return B11_E_INVALIDARG;
            if (type == B11_MAP_READ || type == B11_MAP_READ_WRITE) {
                static int warned;
                if (!warned++) fprintf(stderr, "[BD11] Map for reading of a GPU texture (usage %u) not supported\n", t->desc.usage);
            }
            uint32_t w, h, d, bw = 1, bh = 1, bytes = 4;
            texture_extent(t, sub % t->desc.mips, &w, &h, &d);
            const VkFormat f = b11_vk_format(t->desc.format);
            if (f != VK_FORMAT_UNDEFINED) bd12_format_block(f, VK_IMAGE_ASPECT_COLOR_BIT, &bw, &bh, &bytes);
            row_pitch = ((w + bw - 1) / bw) * bytes;
            depth_pitch = row_pitch * ((h + bh - 1) / bh);
            map_size = (size_t)depth_pitch * (d ? d : 1);
            pthread_mutex_lock(&dev->lock);
            if (!t->map_shadow) t->map_shadow = calloc(count, sizeof(*t->map_shadow));
            if (t->map_shadow && !t->map_shadow[sub]) t->map_shadow[sub] = calloc(1, map_size);
            data = t->map_shadow ? t->map_shadow[sub] : NULL;
            pthread_mutex_unlock(&dev->lock);
            if (!data) return B11_E_OUTOFMEMORY;
        }
    } else return B11_E_INVALIDARG;
    int slot = -1;
    for (int i = 0; i < 64; ++i) if (!c->mapped[i].resource) { slot = i; break; }
    if (slot < 0) {
        if (c->type == 1 && res->kind == B11_BUFFER) {
            if (slice) b11_slice_retire(dev, slice);
            else if (lazy_slot) b11_lazy_free(lazy_slot);
            else if (!direct) free(data);
        }
        return B11_E_FAIL;
    }
    c->mapped[slot].resource = res;
    c->mapped[slot].subresource = sub;
    c->mapped[slot].map_type = type;
    c->mapped[slot].data = data;
    c->mapped[slot].size = map_size;
    c->mapped[slot].lazy_slot = lazy_slot;
    c->mapped[slot].slice = slice;
    c->mapped[slot].direct = direct;
    memcpy(mapped, &data, 8);
    memcpy(mapped + 8, &row_pitch, 4);
    memcpy(mapped + 12, &depth_pitch, 4);
    return B11_S_OK;
}

static void B11_MS ctx_unmap(B11Context *c, B11Obj *res, uint32_t sub)
{
    CTX_GUARD(c);
    for (int i = 0; i < 64; ++i) {
        if (c->mapped[i].resource != res || c->mapped[i].subresource != sub) continue;
        if (c->type == 1 && res->kind == B11_BUFFER && (c->mapped[i].map_type & (B11_MAP_WRITE | B11_MAP_WRITE_DISCARD | B11_MAP_WRITE_NO_OVERWRITE))) {
            B11Buffer *b = (B11Buffer *)res;
            uint8_t *data = c->mapped[i].data;
            size_t first = 0, last = b->desc.byte_width;
            if (c->mapped[i].slice || c->mapped[i].direct) {
                if (c->mapped[i].slice) {
                    B11RenameOp *r = calloc(1, sizeof(*r));
                    if (r) {
                        r->slice = c->mapped[i].slice;
                        B11Op op = op_new(B11_OP_BUFFER_RENAME);
                        op.obj[0] = res;
                        op.data = r;
                        ctx_emit(c, &op);
                    } else {
                        b11_slice_retire(c->obj.dev, c->mapped[i].slice);
                    }
                }
                memset(&c->mapped[i], 0, sizeof(c->mapped[i]));
                return;
            }
            if (c->mapped[i].lazy_slot) {
                b11_lazy_emit(c, res, c->mapped[i].lazy_slot, c->mapped[i].map_type == B11_MAP_WRITE_DISCARD, b->desc.byte_width);
                b11_lazy_free(c->mapped[i].lazy_slot);
                memset(&c->mapped[i], 0, sizeof(c->mapped[i]));
                return;
            }
            if (c->mapped[i].map_type == B11_MAP_WRITE_DISCARD) {
                while (last > 0 && data[last - 1] == 0) --last;
                last = (last + 15u) & ~(size_t)15u;
                if (last > b->desc.byte_width) last = b->desc.byte_width;
            } else {
                BD12Buffer *bk = b11_buffer_current(b);
                if (bk && bk->cpu) {
                    const uint8_t *base = bk->cpu;
                    while (first < last && data[first] == base[first]) ++first;
                    while (last > first && data[last - 1] == base[last - 1]) --last;
                }
            }
            if (getenv("BEER_BD11_MAPLOG")) {
                fprintf(stderr, "[BD11 MAP] ctx=%p buf=%p bytes=%u type=%u range=%zu..%zu first:", (void *)c, (void *)b, b->desc.byte_width, c->mapped[i].map_type, first, last);
                for (size_t k = 0; k < 8 && first + k * 4 + 4 <= last; ++k) { uint32_t w; memcpy(&w, data + first + k * 4, 4); fprintf(stderr, " %08x", w); }
                fprintf(stderr, "\n");
            }
            if (last > first) {
                B11Op op = op_new(B11_OP_BUFFER_WRITE);
                op.obj[0] = res;
                op.a = c->mapped[i].map_type == B11_MAP_WRITE_DISCARD;
                op.b = (uint32_t)first;
                op.data_size = last - first;
                op.data = malloc(op.data_size);
                if (op.data) { memcpy(op.data, data + first, op.data_size); ctx_emit(c, &op); }
            }
            free(data);
        } else if (res->kind == B11_TEXTURE && !((B11Texture *)res)->staging &&
                   (c->mapped[i].map_type & (B11_MAP_WRITE | B11_MAP_WRITE_DISCARD | B11_MAP_WRITE_NO_OVERWRITE))) {
            /* the texture's CPU copy (see ctx_map) goes to the GPU as a whole-subresource update */
            const B11Texture *t = (const B11Texture *)res;
            uint32_t w, h, d, bw = 1, bh = 1, bytes = 4;
            texture_extent(t, sub % t->desc.mips, &w, &h, &d);
            const VkFormat f = b11_vk_format(t->desc.format);
            if (f != VK_FORMAT_UNDEFINED) bd12_format_block(f, VK_IMAGE_ASPECT_COLOR_BIT, &bw, &bh, &bytes);
            const uint32_t row_pitch = ((w + bw - 1) / bw) * bytes;
            ctx_update(c, res, sub, NULL, c->mapped[i].data, row_pitch, row_pitch * ((h + bh - 1) / bh));
        }
        memset(&c->mapped[i], 0, sizeof(c->mapped[i]));
        return;
    }
}

/* Queries (M1: results are immediately available) ---------------------------------------------- */

static void B11_MS ctx_begin(B11Context *c, B11Obj *q) { CTX_GUARD(c); if (q) ((B11Query *)q)->issued = 1; }
static void B11_MS ctx_end(B11Context *c, B11Obj *q)
{
    CTX_GUARD(c);
    (void)c;
    if (!q) return;
    B11Query *query = (B11Query *)q;
    query->issued = 1;
    query->ended = 1;
}
uint64_t g_b11_query_counts[8];   /* GetData per query type, printed with BEER_BD11_STATS */

/* Occlusion results are not measured yet. A count of 1 reads as "barely visible" to engines that
 * compare against a pixel threshold, so report more samples than any render target has. */
static uint64_t b11_occlusion_samples(void)
{
    static uint64_t samples;
    if (!samples) {
        const char *e = getenv("BEER_BD11_OCCLUSION_SAMPLES");
        samples = e && *e ? strtoull(e, NULL, 0) : (1ull << 24);
    }
    return samples;
}

static B11HR B11_MS ctx_get_data(B11Context *c, B11Obj *q, void *data, uint32_t size, uint32_t flags)
{
    CTX_GUARD(c);
    (void)c; (void)flags;
    if (!q) return B11_E_INVALIDARG;
    B11Query *query = (B11Query *)q;
    if (query->type < 8) g_b11_query_counts[query->type]++;
    if (!query->ended) return B11_S_FALSE;
    if (!data || !size) return B11_S_OK;
    memset(data, 0, size);
    switch (query->type) {
    case 0: *(uint32_t *)data = 1; break;                                    /* EVENT: done */
    case 1: *(uint64_t *)data = b11_occlusion_samples(); break;              /* OCCLUSION: visible */
    case 2: { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
              *(uint64_t *)data = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; break; }
    case 3: if (size >= 16) { *(uint64_t *)data = 1000000000ull; ((uint32_t *)data)[2] = 0; } break;  /* DISJOINT */
    case 5: *(uint32_t *)data = 1; break;                                    /* OCCLUSION_PREDICATE */
    default: break;
    }
    return B11_S_OK;
}

/* Misc ---------------------------------------------------------------------------------- */

static void B11_MS ctx_clear_state(B11Context *c) { CTX_GUARD(c); B11Op op = op_new(B11_OP_CLEAR_STATE); ctx_emit(c, &op); }
static void B11_MS ctx_flush(B11Context *c)
{
    CTX_GUARD(c);
    if (c->type == 0) b11_flush(c->obj.dev, 0);
}
static uint32_t B11_MS ctx_get_type(B11Context *c) { CTX_GUARD(c); return c->type; }
static uint32_t B11_MS ctx_get_flags(B11Context *c) { CTX_GUARD(c); return c->flags; }

static void B11_MS ctx_execute_list(B11Context *c, B11Obj *list, uint32_t restore)
{
    CTX_GUARD(c);
    if (!list || list->kind != B11_CMDLIST || c->type != 0 || list->dev != c->obj.dev) return;
    B11CmdList *l = (B11CmdList *)list;
    B11PipelineState saved;
    if (restore) b11_pipeline_state_capture(&saved, &c->st);
    /* A command list always starts from defaults, never the caller's state. */
    b11_state_clear(c);
    b11_context_replay(c, l);
    if (restore) {
        b11_pipeline_state_copy(&c->st, &saved);
        b11_pipeline_state_dispose(&saved);
        b11_context_state_invalidate(c);
    } else b11_state_clear(c);
}

static B11HR B11_MS ctx_finish_list(B11Context *c, uint32_t restore, void **out)
{
    CTX_GUARD(c);
    if (c->type != 1) return B11_E_FAIL;
    B11CmdList *l = b11_obj_new(c->obj.dev, B11_CMDLIST, sizeof(*l), vt_cmdlist, cmdlist_destroy);
    if (!l) return B11_E_OUTOFMEMORY;
    b11_retain(&c->obj.dev->obj);
    l->ops = c->ops;
    l->count = c->op_count;
    l->restore_state = restore;
    l->context_flags = c->flags;
    c->ops = NULL; c->op_count = c->op_capacity = 0;
    if (!restore) b11_state_clear(c);
    for (int i = 0; i < 64; ++i) {                       /* unmatched deferred maps are dropped */
        if (c->mapped[i].resource && c->mapped[i].resource->kind == B11_BUFFER && c->type == 1) {
            if (c->mapped[i].slice) b11_slice_retire(c->obj.dev, c->mapped[i].slice);
            else if (c->mapped[i].direct) {}
            else if (c->mapped[i].lazy_slot) b11_lazy_free(c->mapped[i].lazy_slot); else free(c->mapped[i].data);
        }
        memset(&c->mapped[i], 0, sizeof(c->mapped[i]));
    }
    c->discard_count = 0;                                /* the discarded slices now belong to the list's ops */
    if (out) *out = l; else b11_release(&l->obj);
    return B11_S_OK;
}

static void B11_MS ctx_get_om_rt(B11Context *c, uint32_t num, B11Obj **rtvs, B11Obj **dsv)
{
    CTX_GUARD(c);
    for (uint32_t i = 0; rtvs && i < num; ++i) {
        rtvs[i] = i < B11_MAX_RT ? c->st.rtv[i] : NULL;
        b11_retain(rtvs[i]);
    }
    if (dsv) { *dsv = c->st.dsv; b11_retain(*dsv); }
}
static void B11_MS ctx_get_noop(B11Context *c) { CTX_GUARD(c); }

static void ctx_destroy(B11Obj *o)
{
    B11Context *c = (B11Context *)o;
    B11Device *dev = o->dev;
    b11_state_clear(c);
    b11_context_state_release(c->active_state);
    b11_context_state_release(c->default_state);
    for (size_t i = 0; i < c->op_count; ++i) op_release(&c->ops[i]);
    free(c->ops);
    for (int i = 0; i < 64; ++i) {
        if (c->type != 1 || !c->mapped[i].resource || c->mapped[i].resource->kind != B11_BUFFER) continue;
        if (c->mapped[i].slice) b11_slice_retire(dev, c->mapped[i].slice);
        else if (c->mapped[i].lazy_slot) b11_lazy_free(c->mapped[i].lazy_slot);
        else if (!c->mapped[i].direct) free(c->mapped[i].data);
    }
    free(c);
    b11_release(&dev->obj);
}

B11Context *b11_context_create(B11Device *dev, uint32_t type, uint32_t flags)
{
    if (!dev || type > 1) return NULL;
    b11_init_vtables();
    B11Context *c = b11_obj_new(dev, B11_CONTEXT, sizeof(*c), b11_probe_extended() ? g_ctx_probe_vtable : g_ctx_vtable,
                                ctx_destroy);
    if (!c) return NULL;
    c->type = type;
    c->flags = flags;
    atomic_init(&c->multithread_protected, 0);
    b11_multithread_init(&c->multithread, &c->obj);
    b11_retain(&dev->obj);
    b11_state_clear(c);
    return c;
}

/* Command lists are not contexts: do not reinterpret their payload as the
 * context's guard/flags. They retain the existing DeviceChild semantics. */
static void B11_MS cmdlist_get_device(B11Obj *o, void **out)
{
    if (out) { *out = o->dev; b11_add_ref(&o->dev->obj); }
}
static uint32_t B11_MS cmdlist_get_flags(B11Obj *o) { return ((B11CmdList *)o)->context_flags; }

void b11_context_init_vtable(void)
{
    void **v = g_ctx_vtable;
    for (int i = 0; i < 115; ++i) v[i] = (void *)ctx_get_noop;
    v[0] = (void *)ctx_qi; v[1] = (void *)ctx_addref; v[2] = (void *)ctx_release;
    /* Private storage synchronizes independently, without a context guard:
     * foreign IUnknown callbacks must run with no BD11 lock held here. */
    v[3] = (void *)ctx_get_device; v[4] = (void *)b11_get_private_data;
    v[5] = (void *)b11_set_private_data; v[6] = (void *)b11_set_private_data_interface;
    v[7] = (void *)ctx_vs_cb; v[8] = (void *)ctx_ps_srv; v[9] = (void *)ctx_ps_shader; v[10] = (void *)ctx_ps_samp;
    v[11] = (void *)ctx_vs_shader; v[12] = (void *)ctx_draw_indexed; v[13] = (void *)ctx_draw;
    v[14] = (void *)ctx_map; v[15] = (void *)ctx_unmap; v[16] = (void *)ctx_ps_cb;
    v[17] = (void *)ctx_ia_layout; v[18] = (void *)ctx_ia_vb; v[19] = (void *)ctx_ia_ib;
    v[20] = (void *)ctx_draw_indexed_instanced; v[21] = (void *)ctx_draw_instanced;
    v[22] = (void *)ctx_gs_cb; v[23] = (void *)ctx_gs_shader; v[24] = (void *)ctx_ia_topology;
    v[25] = (void *)ctx_vs_srv; v[26] = (void *)ctx_vs_samp;
    v[27] = (void *)ctx_begin; v[28] = (void *)ctx_end; v[29] = (void *)ctx_get_data; v[30] = (void *)ctx_set_predication;
    v[31] = (void *)ctx_gs_srv; v[32] = (void *)ctx_gs_samp;
    v[33] = (void *)ctx_om_rt; v[34] = (void *)ctx_om_rt_uav; v[35] = (void *)ctx_om_blend; v[36] = (void *)ctx_om_depth;
    v[37] = (void *)ctx_so_targets; v[38] = (void *)ctx_draw_auto;
    v[39] = (void *)ctx_draw_indexed_instanced_indirect; v[40] = (void *)ctx_draw_instanced_indirect;
    v[41] = (void *)ctx_dispatch; v[42] = (void *)ctx_dispatch_indirect; v[49] = (void *)ctx_copy_structure_count;
    v[43] = (void *)ctx_rs_state; v[44] = (void *)ctx_rs_viewports; v[45] = (void *)ctx_rs_scissors;
    v[46] = (void *)ctx_copy_region; v[47] = (void *)ctx_copy_resource; v[48] = (void *)ctx_update;
    v[50] = (void *)ctx_clear_rtv; v[51] = (void *)ctx_clear_uav_uint; v[52] = (void *)ctx_clear_uav_float;
    v[53] = (void *)ctx_clear_dsv; v[54] = (void *)ctx_generate_mips; v[55] = (void *)ctx_set_min_lod;
    v[56] = (void *)ctx_get_min_lod; v[57] = (void *)ctx_resolve; v[58] = (void *)ctx_execute_list;
    v[59] = (void *)ctx_hs_srv; v[60] = (void *)ctx_hs_shader; v[61] = (void *)ctx_hs_samp; v[62] = (void *)ctx_hs_cb;
    v[63] = (void *)ctx_ds_srv; v[64] = (void *)ctx_ds_shader; v[65] = (void *)ctx_ds_samp; v[66] = (void *)ctx_ds_cb;
    v[67] = (void *)ctx_cs_srv; v[68] = (void *)ctx_cs_uav; v[69] = (void *)ctx_cs_shader; v[70] = (void *)ctx_cs_samp;
    v[71] = (void *)ctx_cs_cb;
    v[89] = (void *)ctx_get_om_rt;
    v[110] = (void *)ctx_clear_state; v[111] = (void *)ctx_flush; v[112] = (void *)ctx_get_type;
    v[113] = (void *)ctx_get_flags; v[114] = (void *)ctx_finish_list;
    /* ID3D11CommandList */
    vt_cmdlist[0] = (void *)ctx_qi; vt_cmdlist[1] = (void *)ctx_addref; vt_cmdlist[2] = (void *)ctx_release;
    vt_cmdlist[3] = (void *)cmdlist_get_device; vt_cmdlist[4] = (void *)b11_get_private_data;
    vt_cmdlist[5] = (void *)b11_set_private_data; vt_cmdlist[6] = (void *)b11_set_private_data_interface;
    vt_cmdlist[7] = (void *)cmdlist_get_flags;
    memcpy(g_ctx_probe_vtable, g_ctx_vtable, sizeof(g_ctx_vtable));
#define PROBE_SLOT(n) g_ctx_probe_vtable[n] = (void *)probe_ctx_##n;
    PROBE_SLOT(115)
    PROBE_SLOT(116)
    PROBE_SLOT(117)
    PROBE_SLOT(118)
    PROBE_SLOT(119)
    PROBE_SLOT(120)
    PROBE_SLOT(121)
    PROBE_SLOT(122)
    PROBE_SLOT(123)
    PROBE_SLOT(124)
    PROBE_SLOT(125)
    PROBE_SLOT(126)
    PROBE_SLOT(127)
    PROBE_SLOT(128)
    PROBE_SLOT(129)
    PROBE_SLOT(130)
    PROBE_SLOT(131)
    PROBE_SLOT(132)
    PROBE_SLOT(133)
    PROBE_SLOT(134)
    PROBE_SLOT(135)
    PROBE_SLOT(136)
    PROBE_SLOT(137)
    PROBE_SLOT(138)
    PROBE_SLOT(139)
    PROBE_SLOT(140)
    PROBE_SLOT(141)
    PROBE_SLOT(142)
    PROBE_SLOT(143)
    PROBE_SLOT(144)
    PROBE_SLOT(145)
    PROBE_SLOT(146)
#undef PROBE_SLOT
    g_ctx_probe_vtable[131] = (void *)b11_ctx_swap_device_context_state;
}
