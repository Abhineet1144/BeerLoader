/* Beer shader compiler (BSC): DXIL container and metadata. See bsc_dxil.h. */
#include "bsc_dxil.h"

#include <stdio.h>
#include <string.h>

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

int bsc_dxil_find_program(const uint8_t *c, size_t size, const uint8_t **bitcode, size_t *bitcode_size,
                          uint32_t *stage, uint32_t *sm_major, uint32_t *sm_minor)
{
    if (!c || size < 32 || memcmp(c, "DXBC", 4)) return 0;
    const uint32_t count = rd32(c + 28);
    for (uint32_t i = 0; i < count && 32 + 4ull * (i + 1) <= size; ++i) {
        const uint32_t off = rd32(c + 32 + 4 * i);
        if ((size_t)off + 8 > size || memcmp(c + off, "DXIL", 4)) continue;
        const uint32_t n = rd32(c + off + 4);
        if ((size_t)off + 8 + n > size || n < 24) return 0;
        const uint8_t *prog = c + off + 8;
        const uint32_t version = rd32(prog);
        /* DxilProgramHeader: version (minor 0-3, major 4-7, kind 16-31), size in dwords, then the bitcode header
         * 'DXIL', dxil version, bitcode offset (from the bitcode header), bitcode size */
        if (memcmp(prog + 8, "DXIL", 4)) return 0;
        const uint32_t bc_off = rd32(prog + 16), bc_size = rd32(prog + 20);
        if ((size_t)8 + bc_off + bc_size > n) return 0;
        *bitcode = prog + 8 + bc_off;
        *bitcode_size = bc_size;
        if (stage) *stage = version >> 16;
        if (sm_major) *sm_major = (version >> 4) & 0xf;
        if (sm_minor) *sm_minor = version & 0xf;
        return 1;
    }
    return 0;
}

const BscMd *bsc_md(const BscModule *m, uint32_t id)
{
    return id < m->md_count ? &m->md[id] : NULL;
}

int bsc_md_int(const BscModule *m, uint32_t id, uint64_t *out)
{
    const BscMd *d = bsc_md(m, id);
    if (!d || d->kind != BSC_MD_VALUE) return 0;
    const BscValue *v = bsc_value(m, NULL, d->value);
    if (!v) return 0;
    if (v->kind == BSC_V_INT) { *out = v->bits; return 1; }
    if (v->kind == BSC_V_NULL) { *out = 0; return 1; }
    return 0;
}

const char *bsc_md_str(const BscModule *m, uint32_t id)
{
    const BscMd *d = bsc_md(m, id);
    return d && d->kind == BSC_MD_STRING ? d->str : NULL;
}

static uint32_t md_u32(const BscModule *m, const BscMd *node, uint32_t i, uint32_t def)
{
    uint64_t v;
    if (!node || i >= node->count || !bsc_md_int(m, node->ops[i], &v)) return def;
    return (uint32_t)v;
}

static const BscMd *md_node(const BscModule *m, const BscMd *node, uint32_t i)
{
    if (!node || i >= node->count) return NULL;
    const BscMd *d = bsc_md(m, node->ops[i]);
    return d && d->kind == BSC_MD_NODE ? d : NULL;
}

static int read_signature(BscModule *m, const BscMd *list, BscSignature *sig)
{
    memset(sig, 0, sizeof(*sig));
    if (!list) return 1;
    sig->count = list->count;
    sig->e = bsc_alloc(&m->arena, (list->count ? list->count : 1) * sizeof(BscSigElement));
    if (!sig->e) return 0;
    for (uint32_t i = 0; i < list->count; ++i) {
        const BscMd *el = md_node(m, list, i);
        BscSigElement *e = &sig->e[i];
        if (!el || el->count < 10) return 0;
        /* !{id, name, comp type, semantic kind, !{indices}, interp, rows, cols, start row, start col, ...} */
        e->id = md_u32(m, el, 0, i);
        e->name = bsc_md_str(m, el->ops[1]);
        e->comp_type = md_u32(m, el, 2, 0);
        e->semantic_kind = md_u32(m, el, 3, 0);
        const BscMd *idx = md_node(m, el, 4);
        for (uint32_t k = 0; idx && k < idx->count && k < 32; ++k) e->semantic_index[k] = md_u32(m, idx, k, 0);
        e->interp = md_u32(m, el, 5, 0);
        e->rows = md_u32(m, el, 6, 1);
        e->cols = md_u32(m, el, 7, 1);
        e->start_row = md_u32(m, el, 8, ~0u);
        e->start_col = md_u32(m, el, 9, 0);
    }
    return 1;
}

static uint32_t md_global(const BscModule *m, const BscMd *node, uint32_t i)
{
    if (!node || i >= node->count) return BSC_NONE;
    const BscMd *d = bsc_md(m, node->ops[i]);
    if (!d || d->kind != BSC_MD_VALUE) return BSC_NONE;
    const BscValue *v = bsc_value(m, NULL, d->value);
    /* the operand may be a constant expression (bitcast) of the global */
    while (v && v->kind == BSC_V_CEXPR && v->count) v = bsc_value(m, NULL, v->elems[0]);
    return v && v->kind == BSC_V_GLOBAL ? m->globals[v->inst].value : BSC_NONE;
}

/* Extra resource properties: tag/value pairs. */
static void read_res_tags(const BscModule *m, const BscMd *tags, BscResource *r)
{
    for (uint32_t k = 0; tags && k + 1 < tags->count; k += 2) {
        const uint32_t tag = md_u32(m, tags, k, ~0u), val = md_u32(m, tags, k + 1, 0);
        if (tag == 0) r->comp_type = val;          /* TypedBufferElementType */
        else if (tag == 1) r->stride = val;        /* StructuredBufferElementStride */
    }
}

static int read_resources(BscModule *m, const BscMd *res, BscShaderInfo *info)
{
    uint32_t total = 0;
    for (uint32_t c = 0; c < 4; ++c) { const BscMd *l = md_node(m, res, c); total += l ? l->count : 0; }
    info->res = bsc_alloc(&m->arena, (total ? total : 1) * sizeof(BscResource));
    if (!info->res) return 0;
    for (uint32_t c = 0; c < 4; ++c) {
        const BscMd *list = md_node(m, res, c);
        for (uint32_t i = 0; list && i < list->count; ++i) {
            const BscMd *n = md_node(m, list, i);
            if (!n || n->count < 6) return 0;
            BscResource *r = &info->res[info->res_count++];
            r->cls = c;
            r->id = md_u32(m, n, 0, 0);
            r->global = md_global(m, n, 1);
            r->name = bsc_md_str(m, n->ops[2]);
            r->space = md_u32(m, n, 3, 0);
            r->lower = md_u32(m, n, 4, 0);
            r->size = md_u32(m, n, 5, 1);
            switch (c) {
            case BSC_RES_SRV:          /* shape, sample count, tags */
                r->kind = md_u32(m, n, 6, 0);
                r->sample_count = md_u32(m, n, 7, 0);
                read_res_tags(m, md_node(m, n, 8), r);
                break;
            case BSC_RES_UAV:          /* shape, globallycoherent, counter, ROV, tags */
                r->kind = md_u32(m, n, 6, 0);
                r->globally_coherent = (int)md_u32(m, n, 7, 0);
                r->has_counter = (int)md_u32(m, n, 8, 0);
                r->rov = (int)md_u32(m, n, 9, 0);
                read_res_tags(m, md_node(m, n, 10), r);
                break;
            case BSC_RES_CBV:          /* size in bytes */
                r->kind = BSC_RK_CBUFFER;
                r->cb_size = md_u32(m, n, 6, 0);
                break;
            case BSC_RES_SAMPLER:      /* sampler type: 0 default, 1 comparison */
                r->kind = BSC_RK_SAMPLER;
                r->sampler_cmp = md_u32(m, n, 6, 0) == 1;
                break;
            }
        }
    }
    return 1;
}

int bsc_dxil_describe(BscModule *m, uint32_t stage, BscShaderInfo *info)
{
    memset(info, 0, sizeof(*info));
    info->stage = stage;
    const BscNamedMd *eps = bsc_named_md(m, "dx.entryPoints");
    if (!eps || !eps->count) { snprintf(m->error, sizeof(m->error), "no dx.entryPoints"); return 0; }
    const BscMd *ep = bsc_md(m, eps->ops[0]);
    if (!ep || ep->kind != BSC_MD_NODE || ep->count < 5) {
        snprintf(m->error, sizeof(m->error), "bad entry point metadata");
        return 0;
    }
    const uint32_t fn = md_global(m, ep, 0);
    (void)fn;
    {   /* the entry function: operand 0 is the function value */
        const BscMd *d = bsc_md(m, ep->ops[0]);
        const BscValue *v = d && d->kind == BSC_MD_VALUE ? bsc_value(m, NULL, d->value) : NULL;
        if (v && v->kind == BSC_V_FUNCTION) info->entry = &m->functions[v->inst];
        if (!info->entry) info->entry = bsc_entry_function(m);
        if (!info->entry || info->entry->is_proto) {
            snprintf(m->error, sizeof(m->error), "entry function has no body");
            return 0;
        }
    }
    const BscMd *sigs = md_node(m, ep, 2);
    if (!read_signature(m, md_node(m, sigs, 0), &info->inputs) ||
        !read_signature(m, md_node(m, sigs, 1), &info->outputs) ||
        !read_signature(m, md_node(m, sigs, 2), &info->patch)) {
        snprintf(m->error, sizeof(m->error), "bad signature metadata");
        return 0;
    }
    if (!read_resources(m, md_node(m, ep, 3), info)) {
        snprintf(m->error, sizeof(m->error), "bad resource metadata");
        return 0;
    }
    const BscMd *props = md_node(m, ep, 4);
    for (uint32_t k = 0; props && k + 1 < props->count; k += 2) {
        const uint32_t tag = md_u32(m, props, k, ~0u);
        if (tag == 0) {                                /* shader flags (i64) */
            uint64_t v;
            if (bsc_md_int(m, props->ops[k + 1], &v)) info->flags = v;
        } else if (tag == 4) {                         /* numthreads */
            const BscMd *nt = md_node(m, props, k + 1);
            for (uint32_t i = 0; i < 3; ++i) info->numthreads[i] = md_u32(m, nt, i, 1);
        } else if (tag == 1) {                         /* GSState: input primitive, max vertices, streams, topology, instances */
            const BscMd *gs = md_node(m, props, k + 1);
            info->gs_input = md_u32(m, gs, 0, 0);
            info->gs_max_vertices = md_u32(m, gs, 1, 0);
            info->gs_stream_mask = md_u32(m, gs, 2, 1);
            info->gs_topology = md_u32(m, gs, 3, 0);
            info->gs_instances = md_u32(m, gs, 4, 1);
            info->has_gs_state = gs != NULL;
        } else if (tag == 2) {                         /* DSState: domain, input control points */
            const BscMd *ds = md_node(m, props, k + 1);
            info->ts_domain = md_u32(m, ds, 0, 0);
            info->ts_in_cp = md_u32(m, ds, 1, 0);
            info->has_ts_state = ds != NULL;
        } else if (tag == 3) {                         /* HSState: patch function, in / out cp, domain, partitioning, prim */
            const BscMd *hs = md_node(m, props, k + 1);
            const BscMd *pf = hs && hs->count ? bsc_md(m, hs->ops[0]) : NULL;
            const BscValue *pv = pf && pf->kind == BSC_MD_VALUE ? bsc_value(m, NULL, pf->value) : NULL;
            if (pv && pv->kind == BSC_V_FUNCTION && !m->functions[pv->inst].is_proto) info->patch_fn = &m->functions[pv->inst];
            info->ts_in_cp = md_u32(m, hs, 1, 0);
            info->ts_out_cp = md_u32(m, hs, 2, 0);
            info->ts_domain = md_u32(m, hs, 3, 0);
            info->ts_partitioning = md_u32(m, hs, 4, 0);
            info->ts_out_prim = md_u32(m, hs, 5, 0);
            info->has_ts_state = hs != NULL;
        } else if (tag == 9) {                         /* MSState: {numthreads}, max vertices, max primitives, topology, payload */
            const BscMd *ms = md_node(m, props, k + 1);
            const BscMd *nt = md_node(m, ms, 0);
            for (uint32_t i = 0; nt && i < 3; ++i) info->numthreads[i] = md_u32(m, nt, i, 1);
            info->ms_max_vertices = md_u32(m, ms, 1, 0);
            info->ms_max_primitives = md_u32(m, ms, 2, 0);
            info->ms_topology = md_u32(m, ms, 3, 0);
            info->ms_payload = md_u32(m, ms, 4, 0);
            info->has_ms_state = ms != NULL;
        }
    }
    info->early_depth = (info->flags & 0x8) != 0;      /* ForceEarlyDepthStencil */
    const BscNamedMd *smn = bsc_named_md(m, "dx.shaderModel");
    if (smn && smn->count) {
        const BscMd *sm = bsc_md(m, smn->ops[0]);
        info->sm_major = md_u32(m, sm, 1, 6);
        info->sm_minor = md_u32(m, sm, 2, 0);
    }
    return 1;
}

int bsc_dxil_op(const BscModule *m, const BscFunction *f, const BscInst *in)
{
    if (in->op != BSC_I_CALL || in->count < 2) return -1;
    const BscValue *callee = bsc_value(m, f, in->ops[0]);
    if (!callee || callee->kind != BSC_V_FUNCTION) return -1;
    const char *name = m->functions[callee->inst].name;
    if (!name || strncmp(name, "dx.op.", 6)) return -1;
    const BscValue *op = bsc_value(m, f, in->ops[1]);
    return op && op->kind == BSC_V_INT ? (int)op->bits : -1;
}

/* ---- mesh -> pixel linkage ---- */
static const uint8_t *container_chunk(const uint8_t *c, size_t size, const char fourcc[4], uint32_t *chunk_size)
{
    if (size < 32 || memcmp(c, "DXBC", 4)) return NULL;
    uint32_t count; memcpy(&count, c + 28, 4);
    for (uint32_t i = 0; i < count && 32 + 4ull * (i + 1) <= size; ++i) {
        uint32_t off; memcpy(&off, c + 32 + 4 * i, 4);
        if ((size_t)off + 8 > size || memcmp(c + off, fourcc, 4)) continue;
        uint32_t n; memcpy(&n, c + off + 4, 4);
        if ((size_t)off + 8 + n > size) return NULL;
        *chunk_size = n;
        return c + off + 8;
    }
    return NULL;
}
/* signature v1 elements (32 bytes): stream, name offset, semantic index, system value, component type, register, mask */
static void link_signature(BscStageLink *link, const uint8_t *chunk, uint32_t chunk_size, uint32_t row_offset,
                           int per_primitive, uint32_t *extent)
{
    if (!chunk || chunk_size < 8) return;
    uint32_t count, first; memcpy(&count, chunk, 4); memcpy(&first, chunk + 4, 4);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t at = (size_t)first + 32u * i;
        if (at + 32 > chunk_size) break;
        uint32_t name_off, index, sysval, reg; const uint8_t mask = chunk[at + 24];
        memcpy(&name_off, chunk + at + 4, 4); memcpy(&index, chunk + at + 8, 4);
        memcpy(&sysval, chunk + at + 12, 4); memcpy(&reg, chunk + at + 20, 4);
        if (reg == ~0u) continue;
        if (extent && reg + 1 > *extent) *extent = reg + 1;
        if (sysval || name_off >= chunk_size || link->count == BSC_LINK_MAX) continue;
        const char *name = (const char *)chunk + name_off;
        const size_t len = strnlen(name, chunk_size - name_off);
        if (len == chunk_size - name_off || len >= sizeof(link->e[0].name)) continue;
        uint32_t component = 0;
        while (component < 4 && mask && !(mask & (1u << component))) ++component;
        memcpy(link->e[link->count].name, name, len + 1);
        link->e[link->count].index = index;
        link->e[link->count].location = reg + row_offset;
        link->e[link->count].component = component & 3;
        link->e[link->count].per_primitive = per_primitive;
        ++link->count;
    }
}
int bsc_dxil_mesh_link(const uint8_t *ms, size_t ms_size, BscStageLink *link)
{
    memset(link, 0, sizeof(*link));
    uint32_t osg_size = 0, psg_size = 0, extent = 0;
    const uint8_t *osg = container_chunk(ms, ms_size, "OSG1", &osg_size);
    const uint8_t *psg = container_chunk(ms, ms_size, "PSG1", &psg_size);
    if (!osg) return 0;
    link_signature(link, osg, osg_size, 0, 0, &extent);
    link_signature(link, psg, psg_size, extent, 1, NULL);
    return 1;
}

/* ---- DXIL libraries ---- */
static void demangle(const char *name, char *out, size_t size)
{
    if (!size) return;
    out[0] = 0;
    if (!name) return;
    const char *p = name;
    if (p[0] == 1) ++p;                                 /* "\01" : no further mangling by LLVM */
    if (p[0] == '?') {
        ++p;
        size_t n = 0;
        while (p[n] && p[n] != '@' && n + 1 < size) ++n;
        memcpy(out, p, n);
        out[n] = 0;
        return;
    }
    snprintf(out, size, "%s", p);
}

static const BscFunction *md_function(const BscModule *m, const BscMd *node, uint32_t i)
{
    if (!node || i >= node->count) return NULL;
    const BscMd *d = bsc_md(m, node->ops[i]);
    const BscValue *v = d && d->kind == BSC_MD_VALUE ? bsc_value(m, NULL, d->value) : NULL;
    while (v && v->kind == BSC_V_CEXPR && v->count) v = bsc_value(m, NULL, v->elems[0]);
    return v && v->kind == BSC_V_FUNCTION ? &m->functions[v->inst] : NULL;
}

static uint32_t entry_kind(const BscModule *m, const BscMd *ep, uint32_t *payload, uint32_t *attrib)
{
    const BscMd *props = md_node(m, ep, 4);
    uint32_t kind = ~0u;
    for (uint32_t k = 0; props && k + 1 < props->count; k += 2) {
        const uint32_t tag = md_u32(m, props, k, ~0u);
        if (tag == 8) kind = md_u32(m, props, k + 1, ~0u);                 /* ShaderKind */
        else if (tag == 6 && payload) *payload = md_u32(m, props, k + 1, 0);   /* RayPayloadSize */
        else if (tag == 7 && attrib) *attrib = md_u32(m, props, k + 1, 0);     /* RayAttribSize */
    }
    return kind;
}

uint32_t bsc_dxil_library_entries(BscModule *m, BscLibEntry *out, uint32_t max)
{
    const BscNamedMd *eps = bsc_named_md(m, "dx.entryPoints");
    uint32_t n = 0;
    for (uint32_t i = 0; eps && i < eps->count; ++i) {
        const BscMd *ep = bsc_md(m, eps->ops[i]);
        if (!ep || ep->kind != BSC_MD_NODE || ep->count < 5) continue;
        const BscFunction *fn = md_function(m, ep, 0);
        if (!fn || fn->is_proto) continue;
        const uint32_t kind = entry_kind(m, ep, NULL, NULL);
        if (kind == ~0u) continue;
        if (n < max) {
            out[n].name = fn->name;
            demangle(fn->name, out[n].short_name, sizeof(out[n].short_name));
            out[n].kind = kind;
            out[n].fn = fn;
        }
        ++n;
    }
    return n;
}

int bsc_dxil_describe_export(BscModule *m, const char *name, BscShaderInfo *info)
{
    memset(info, 0, sizeof(*info));
    const BscNamedMd *eps = bsc_named_md(m, "dx.entryPoints");
    if (!eps || !eps->count) { snprintf(m->error, sizeof(m->error), "no dx.entryPoints"); return 0; }
    const BscMd *found = NULL, *res = NULL;
    char want[128], have[128];
    demangle(name, want, sizeof(want));
    for (uint32_t i = 0; i < eps->count; ++i) {
        const BscMd *ep = bsc_md(m, eps->ops[i]);
        if (!ep || ep->kind != BSC_MD_NODE || ep->count < 5) continue;
        if (!res) res = md_node(m, ep, 3);              /* the library's resources (the null-function entry) */
        const BscFunction *fn = md_function(m, ep, 0);
        if (!fn || fn->is_proto || !fn->name) continue;
        demangle(fn->name, have, sizeof(have));
        if (!found && (!strcmp(fn->name, name) || !strcmp(have, want))) {
            found = ep;
            info->entry = fn;
        }
    }
    if (!found) { snprintf(m->error, sizeof(m->error), "no library export %s", want); return 0; }
    info->stage = entry_kind(m, found, &info->payload_size, &info->attrib_size);
    if (info->stage < BSC_STAGE_RAYGEN || info->stage > BSC_STAGE_CALLABLE) {
        snprintf(m->error, sizeof(m->error), "library export %s: shader kind %u", want, info->stage);
        return 0;
    }
    if (!res) { const BscNamedMd *r = bsc_named_md(m, "dx.resources"); if (r && r->count) res = bsc_md(m, r->ops[0]); }
    if (res && res->kind == BSC_MD_NODE && !read_resources(m, res, info)) {
        snprintf(m->error, sizeof(m->error), "bad resource metadata");
        return 0;
    }
    const BscMd *props = md_node(m, found, 4);
    for (uint32_t k = 0; props && k + 1 < props->count; k += 2)
        if (md_u32(m, props, k, ~0u) == 0) { uint64_t v; if (bsc_md_int(m, props->ops[k + 1], &v)) info->flags = v; }
    const BscNamedMd *smn = bsc_named_md(m, "dx.shaderModel");
    if (smn && smn->count) {
        const BscMd *sm = bsc_md(m, smn->ops[0]);
        info->sm_major = md_u32(m, sm, 1, 6);
        info->sm_minor = md_u32(m, sm, 2, 0);
    }
    return 1;
}
