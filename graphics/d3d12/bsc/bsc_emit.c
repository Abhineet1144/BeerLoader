/* Beer shader compiler (BSC): DXIL -> SPIR-V emission.
 *
 * Binding ABI (BeerD3D12RootLayout, mutable heap model, bd12_rootpush.c / bd12_heapdb.c):
 *   push block    root descriptors (64-bit GPU addresses) first, then 32-bit words (table heap indices, root constants)
 *   set 0 / b0    the CBV/SRV/UAV heap: one mutable descriptor array, every resource class aliases it
 *   set 4 / b0    split raw/typed (ssbo_heap 4): raw/structured views as storage buffers
 *   set 3 / b0    per heap slot {byte offset, byte size} (uvec2 index 2*slot) for those storage buffers
 *   set 1 / b0    the sampler heap;  set 2 / b<i>: static sampler i
 * Raw/structured buffer bounds come from robustBufferAccess2 (the descriptor range ends with the view), so loads and
 * stores carry no explicit checks. Values: DXIL ints are 32-bit unsigned SPIR-V ints, i1 bool; min-precision
 * half/i16 are 32-bit (shader model < 6.2 has no native 16-bit types). */
#include "bsc.h"
#include "bsc_cfg.h"
#include "bsc_dxil.h"
#include "bsc_spirv.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { EV_NONE, EV_ID, EV_MULTI, EV_HANDLE, EV_PTR, EV_RQ };   /* EV_RQ: ray query object (id = its variable) */
enum { H_IMAGE, H_SAMPLER, H_SSBO, H_UBO_HEAP, H_UBO, H_BDA_CBV, H_BDA_RAW, H_PUSH, H_ACCEL,
       H_HEAP_PENDING,   /* createHandleFromHeap before its annotateHandle (index + flags only) */
       H_SBT };          /* DXR: local root constants in the shader record (word = SBT member, words = count) */   /* createHandleFromHeap before its annotateHandle (index + flags only) */

typedef struct Handle {
    const BscResource *res;
    uint8_t mode;
    uint8_t uav;
    uint32_t set, binding;
    uint32_t index;              /* heap array index id (BSC_NONE: not an array) */
    uint32_t ptr;                /* physical pointer (BDA) */
    uint32_t word;               /* push member index of the first root constant */
    uint32_t words;              /* root constant count */
    uint32_t meta_off;           /* SSBO heap: byte offset id */
    uint32_t meta_size;          /* SSBO heap: byte size id */
    int nonuniform;
    uint32_t img, img_type;      /* H_IMAGE: the descriptor loaded once at createHandle (default view) */
    uint32_t smp;                /* H_SAMPLER: the sampler loaded once at createHandle */
    uint32_t count;              /* descriptor variable: 0 runtime array (heaps), n > 1 array of n; index BSC_NONE: single */
} Handle;

typedef struct EVal {
    uint8_t kind;
    uint32_t id;
    uint32_t comps[8];
    uint32_t ncomps;
    Handle *h;
    uint32_t sc;                 /* EV_PTR: storage class */
    uint32_t elem;               /* EV_PTR: module type of the pointee (the real one, through pointer bitcasts) */
    uint8_t reserved;            /* EV_MULTI: component ids handed out before the definition (filled by set_multi) */
} EVal;

typedef struct IoVar {
    uint32_t var;
    uint32_t type;               /* SPIR-V scalar component type */
    uint32_t cols, rows;
    uint32_t builtin;            /* SpvBuiltIn or ~0u */
    uint32_t base;               /* ClipDistance/CullDistance: first array element of this signature element */
    uint8_t arrayed;             /* per vertex / control point (GS, HS, DS inputs; HS outputs; mesh outputs) */
    int is_int, is_signed;
} IoVar;

typedef struct HeapVar { uint32_t set, binding, elem, var, sc, count; uint8_t uav_image, read; } HeapVar;

typedef struct Emit {
    const BscModule *m;
    const BscFunction *f;
    const BscShaderInfo *info;
    const BeerD3D12RootLayout *rl;
    BscCfg *cfg;
    BscArena *arena;
    BscSpv b;
    BscWords code, vars;
    char *err;
    size_t err_size;
    int failed;
    /* types */
    uint32_t t_void, t_bool, t_u32, t_i32, t_f32, t_u64, t_f64, t_v2u32, t_v4u32, t_v4f32, t_v4i32;
    int native16;                /* -enable-16bit-types and the shader holds 16-bit values: half = f16, i16 = u16 */
    uint32_t t_f16_, t_u16_;     /* created on first use (Float16 / Int16 capabilities) */
    /* values */
    EVal *vals;                  /* local values (index - value_base) */
    EVal *mvals;                 /* module values */
    uint32_t *syn;               /* synthetic phi ids */
    uint32_t syn_count;
    uint32_t *ovr;               /* clone block overrides (local index -> id) */
    int in_clone;
    uint32_t *usage;             /* component masks of struct results (local index) */
    /* labels */
    uint32_t *label, *end_label;
    uint32_t cur_block;
    int no_rename;               /* emitting phis: operands are already per-predecessor (no SSA-repair rename) */
    uint32_t **syn_multi;        /* synthetic struct phis (SSA repair of ResRet/CBufRet values): component ids */
    /* state machine (cfg->flat): values used outside their DXIL block live in Function variables */
    uint32_t *dblk;              /* local value -> DXIL block of its definition */
    uint8_t *dmt;                /* local value -> kept in a variable */
    uint32_t *dvar;              /* local value -> variable (0: not created yet) */
    uint32_t **dvarm;            /* local struct value -> per-component variables */
    struct RematEntry { uint32_t block, vid; EVal v; } *remat_cache;   /* grows (arena); entries never move while used */
    uint32_t remat_count, remat_cap;
    /* phi patches: word offset of a parent-label operand -> predecessor block */
    uint32_t *patch_at, *patch_pred, patch_count, patch_cap;
    /* interface */
    IoVar *in, *out;
    IoVar *pout;                 /* mesh shaders: per-primitive outputs (the primitive signature) */
    uint32_t ms_index_var, prim_offset;
    IoVar *pin;                  /* domain shaders: patch constant inputs */
    uint32_t in_vertices;        /* arrayed inputs: vertices (GS) / control points (HS, DS) */
    uint32_t patch_offset;       /* tessellation: patch constant locations after the control point rows */
    uint32_t f_value_base_dummy;
    const BscStageLink *link;    /* pixel shader of a mesh pipeline: input locations from the mesh shader */
    uint32_t interface[128], interface_count;
    uint32_t builtin_var[64];    /* SpvBuiltIn (< 64 handled here) -> var, see builtin() */
    uint32_t builtin_ext[32][3];  /* builtin, variable, storage class (inputs and outputs of the same builtin differ) */
    uint32_t builtin_ext_count;
    /* resources */
    uint32_t push_var, push_struct;
    HeapVar heap[64];
    uint32_t heap_count;
    uint32_t meta_var;
    uint32_t static_sampler[64];
    uint32_t cbv_set_var[64];
    uint32_t cbv_struct, cbv_psb_ptr, raw_psb_ptr, raw_psb_struct;
    uint32_t glsl;
    int demote;
    uint32_t *struct_map;        /* module struct type -> SPIR-V struct */
    uint32_t decorated[64][2], decorated_count;
    uint32_t exec_model;
    /* DXR libraries */
    const BscLibContext *lib;    /* non-NULL: a library entry point (bindings through lib->resolve) */
    BeerD3D12RootLayout lib_rl;  /* stands in for e->rl: the push block of lib->push_words words */
    uint32_t sbt_var, sbt_struct;
    struct { uint32_t type, var; } trace_payload[16];   /* RayPayloadKHR variables, one per payload type */
    uint32_t trace_payload_count;
} Emit;

static int efail(Emit *e, const char *fmt, ...)
{
    if (!e->failed) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(e->err, e->err_size, fmt, ap);
        va_end(ap);
    }
    e->failed = 1;
    return 0;
}

/* ---- emission helpers ---- */
static uint32_t op(Emit *e, SpvOp opcode, uint32_t type, const uint32_t *ops, uint32_t n)
{
    const uint32_t id = bsc_spv_id(&e->b);
    uint32_t w[64];
    uint32_t k = 0;
    w[k++] = type;
    w[k++] = id;
    for (uint32_t i = 0; i < n && k < 64; ++i) w[k++] = ops[i];
    bsc_spv_words(&e->code, opcode, w, k);
    return id;
}
static uint32_t op1(Emit *e, SpvOp o, uint32_t t, uint32_t a) { return op(e, o, t, &a, 1); }
static uint32_t op2(Emit *e, SpvOp o, uint32_t t, uint32_t a, uint32_t b) { const uint32_t w[2] = { a, b }; return op(e, o, t, w, 2); }
static uint32_t op3(Emit *e, SpvOp o, uint32_t t, uint32_t a, uint32_t b, uint32_t c)
{
    const uint32_t w[3] = { a, b, c };
    return op(e, o, t, w, 3);
}
static void opv(Emit *e, SpvOp o, const uint32_t *ops, uint32_t n) { bsc_spv_words(&e->code, o, ops, n); }
static uint32_t ext(Emit *e, uint32_t type, uint32_t inst, const uint32_t *args, uint32_t n)
{
    uint32_t w[8] = { e->glsl, inst };
    for (uint32_t i = 0; i < n && i < 6; ++i) w[2 + i] = args[i];
    return op(e, SpvOpExtInst, type, w, 2 + n);
}
static uint32_t ext1(Emit *e, uint32_t t, uint32_t inst, uint32_t a) { return ext(e, t, inst, &a, 1); }
static uint32_t ext2(Emit *e, uint32_t t, uint32_t inst, uint32_t a, uint32_t b) { const uint32_t w[2] = { a, b }; return ext(e, t, inst, w, 2); }
static uint32_t ext3(Emit *e, uint32_t t, uint32_t inst, uint32_t a, uint32_t b, uint32_t c)
{
    const uint32_t w[3] = { a, b, c };
    return ext(e, t, inst, w, 3);
}
static uint32_t cu(Emit *e, uint32_t v) { return bsc_c_u32(&e->b, v); }
static uint32_t cf(Emit *e, uint32_t bits) { return bsc_c_f32(&e->b, bits); }
static uint32_t load(Emit *e, uint32_t type, uint32_t ptr) { return op1(e, SpvOpLoad, type, ptr); }
static uint32_t chain(Emit *e, uint32_t ptr_type, uint32_t base, const uint32_t *idx, uint32_t n)
{
    uint32_t w[16] = { base };
    for (uint32_t i = 0; i < n && i < 15; ++i) w[1 + i] = idx[i];
    return op(e, SpvOpAccessChain, ptr_type, w, 1 + n);
}
static void store(Emit *e, uint32_t ptr, uint32_t value) { const uint32_t w[2] = { ptr, value }; opv(e, SpvOpStore, w, 2); }
static uint32_t bitcast(Emit *e, uint32_t type, uint32_t v) { return op1(e, SpvOpBitcast, type, v); }

static uint32_t half_to_float_bits(uint32_t h)
{
    const uint32_t sign = (h & 0x8000u) << 16, exp = (h >> 10) & 0x1f;
    uint32_t mant = h & 0x3ff;
    if (exp == 0x1f) return sign | 0x7f800000u | (mant << 13);
    if (exp == 0) {
        if (!mant) return sign;
        int e = -1;
        do { ++e; mant <<= 1; } while (!(mant & 0x400));
        return sign | ((uint32_t)(127 - 15 - e) << 23) | ((mant & 0x3ff) << 13);
    }
    return sign | ((exp - 15 + 127) << 23) | (mant << 13);
}

/* ---- types ---- */
static const BscType *mty(const Emit *e, uint32_t t) { return t < e->m->type_count ? &e->m->types[t] : NULL; }

/* native 16-bit types (SM 6.2+ -enable-16bit-types): real f16 / u16 values, like dxil-spirv */
static uint32_t t_f16(Emit *e)
{
    if (!e->t_f16_) { e->t_f16_ = bsc_t_float(&e->b, 16); bsc_spv_cap(&e->b, SpvCapabilityFloat16); }
    return e->t_f16_;
}
static uint32_t t_u16(Emit *e)
{
    if (!e->t_u16_) { e->t_u16_ = bsc_t_int(&e->b, 16, 0); bsc_spv_cap(&e->b, SpvCapabilityInt16); }
    return e->t_u16_;
}
/* a w-bit integer that is a real 16-bit value (no 32-bit masking rules) */
static int real16(const Emit *e, int w) { return e->native16 && w == 16; }
static uint32_t c16(Emit *e, uint32_t type, uint32_t bits)
{
    const uint32_t w = bits & 0xffffu;
    return bsc_spv_typed_op(&e->b, SpvOpConstant, type, &w, 1);
}
/* IEEE f32 bits -> f16 bits, round to nearest even (constants) */
static uint32_t f32_to_f16_bits(uint32_t f)
{
    const uint32_t sign = (f >> 16) & 0x8000u;
    const int exp = (int)((f >> 23) & 0xff);
    uint32_t mant = f & 0x7fffffu;
    if (exp == 0xff) return sign | 0x7c00u | (mant ? 0x200u : 0);
    int e = exp - 127 + 15;
    if (e >= 0x1f) return sign | 0x7c00u;
    if (e <= 0) {
        if (e < -10) return sign;
        mant |= 0x800000u;
        const uint32_t shift = (uint32_t)(14 - e);
        uint32_t h = mant >> shift;
        const uint32_t rem = mant & ((1u << shift) - 1), half = 1u << (shift - 1);
        if (rem > half || (rem == half && (h & 1))) ++h;
        return sign | h;
    }
    uint32_t h = ((uint32_t)e << 10) | (mant >> 13);
    const uint32_t rem = mant & 0x1fffu;
    if (rem > 0x1000u || (rem == 0x1000u && (h & 1))) ++h;
    return sign | h;
}

static uint32_t ty(Emit *e, uint32_t t)
{
    const BscType *x = mty(e, t);
    if (!x) { efail(e, "bad type"); return e->t_u32; }
    switch (x->kind) {
    case BSC_TY_VOID: return e->t_void;
    case BSC_TY_HALF: return e->native16 ? t_f16(e) : e->t_f32;
    case BSC_TY_FLOAT: return e->t_f32;
    case BSC_TY_DOUBLE: return e->t_f64 ? e->t_f64 : (e->t_f64 = bsc_t_float(&e->b, 64));
    case BSC_TY_INT:
        if (x->width == 1) return e->t_bool;
        if (x->width == 16 && e->native16) return t_u16(e);
        if (x->width <= 32) return e->t_u32;
        if (x->width == 64) return e->t_u64 ? e->t_u64 : (e->t_u64 = bsc_t_int(&e->b, 64, 0));
        efail(e, "i%u", x->width);
        return e->t_u32;
    case BSC_TY_VECTOR: return bsc_t_vec(&e->b, ty(e, x->elem), x->count);
    case BSC_TY_ARRAY: return bsc_t_array(&e->b, ty(e, x->elem), x->count);
    case BSC_TY_STRUCT: {
        if (e->struct_map[t]) return e->struct_map[t];
        uint32_t members[64];
        if (x->count > 64) { efail(e, "struct too large"); return e->t_u32; }
        for (uint32_t i = 0; i < x->count; ++i) members[i] = ty(e, x->members[i]);
        return e->struct_map[t] = bsc_t_struct(&e->b, members, x->count);
    }
    default:
        efail(e, "unsupported type kind %u", x->kind);
        return e->t_u32;
    }
}

static int is_float_ty(const Emit *e, uint32_t t)
{
    const BscType *x = mty(e, t);
    if (x && x->kind == BSC_TY_VECTOR) x = mty(e, x->elem);
    return x && (x->kind == BSC_TY_HALF || x->kind == BSC_TY_FLOAT || x->kind == BSC_TY_DOUBLE);
}
static int int_width(const Emit *e, uint32_t t)
{
    const BscType *x = mty(e, t);
    if (x && x->kind == BSC_TY_VECTOR) x = mty(e, x->elem);
    return x && x->kind == BSC_TY_INT ? (int)x->width : 0;
}

/* a float constant of SPIR-V type `t` (f16 / f32 / f64) from f32 bits */
static uint32_t cft(Emit *e, uint32_t t, uint32_t f32bits)
{
    if (t && t == e->t_f16_) return c16(e, t, f32_to_f16_bits(f32bits));
    if (t && t == e->t_f64) {
        float f; double d; memcpy(&f, &f32bits, 4); d = f;
        uint64_t b; memcpy(&b, &d, 8);
        return bsc_c_f64(&e->b, b);
    }
    return cf(e, f32bits);
}
/* integer constant of SPIR-V type `t` */
static uint32_t cut(Emit *e, uint32_t t, uint32_t v)
{
    if (t && t == e->t_u16_) return c16(e, t, v);
    if (t && t == e->t_u64) return bsc_c_u64(&e->b, v);
    return cu(e, v);
}
static int spv_scalar(const Emit *e, uint32_t t, int *is_float, int *width)
{
    if (!t) return 0;
    if (t == e->t_f32) { *is_float = 1; *width = 32; return 1; }
    if (t == e->t_f16_) { *is_float = 1; *width = 16; return 1; }
    if (t == e->t_f64) { *is_float = 1; *width = 64; return 1; }
    if (t == e->t_u32 || t == e->t_i32) { *is_float = 0; *width = 32; return 1; }
    if (t == e->t_u16_) { *is_float = 0; *width = 16; return 1; }
    if (t == e->t_u64) { *is_float = 0; *width = 64; return 1; }
    return 0;
}
/* scalar value conversion between the 32-bit I/O / resource world and 16-bit values (and plain bitcasts) */
static uint32_t conv(Emit *e, uint32_t id, uint32_t from, uint32_t to, int is_signed)
{
    if (from == to) return id;
    int ff, fw, tf, tw;
    if (!spv_scalar(e, from, &ff, &fw) || !spv_scalar(e, to, &tf, &tw) || fw == tw) return bitcast(e, to, id);
    if (ff && tf) return op1(e, SpvOpFConvert, to, id);
    if (!ff && !tf) {
        if (is_signed) return op1(e, SpvOpSConvert, to, id);
        if (to == e->t_i32) return bitcast(e, to, op1(e, SpvOpUConvert, e->t_u32, id));
        return op1(e, SpvOpUConvert, to, id);
    }
    return efail(e, "conversion between %d-bit %s and %d-bit %s", fw, ff ? "float" : "int", tw, tf ? "float" : "int");
}

/* ---- values ---- */
static EVal *eval(Emit *e, uint32_t id)
{
    if (id < e->m->value_count) return &e->mvals[id];
    if (id >= e->f->value_base && id - e->f->value_base < e->f->value_count) return &e->vals[id - e->f->value_base];
    return NULL;
}

static uint32_t const_value(Emit *e, const BscValue *v);

static uint32_t const_elems(Emit *e, uint32_t type, const BscValue *v)
{
    const BscType *t = mty(e, type);
    if (!t) return efail(e, "bad constant");
    const uint32_t st = ty(e, type);
    uint32_t n = t->kind == BSC_TY_STRUCT ? t->count : t->count;
    uint32_t *ids = malloc((n ? n : 1) * sizeof(uint32_t));
    if (!ids) return efail(e, "out of memory");
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t et = t->kind == BSC_TY_STRUCT ? t->members[i] : t->elem;
        if (v->kind == BSC_V_AGGREGATE) {
            const BscValue *x = bsc_value(e->m, e->f, v->elems[i]);
            ids[i] = x ? const_value(e, x) : 0;
        } else {        /* DATA: raw elements */
            const BscType *x = mty(e, et);
            uint64_t d = i < v->count ? v->data[i] : 0;
            if (!x) ids[i] = 0;
            else if (x->kind == BSC_TY_FLOAT) ids[i] = cf(e, (uint32_t)d);
            else if (x->kind == BSC_TY_HALF) ids[i] = e->native16 ? c16(e, t_f16(e), (uint32_t)d) : cf(e, half_to_float_bits((uint32_t)d));
            else if (x->kind == BSC_TY_INT && x->width == 16 && e->native16) ids[i] = c16(e, t_u16(e), (uint32_t)d);
            else if (x->kind == BSC_TY_DOUBLE) ids[i] = bsc_c_f64(&e->b, d);
            else if (x->kind == BSC_TY_INT && x->width == 64) ids[i] = bsc_c_u64(&e->b, d);
            else if (x->kind == BSC_TY_INT && x->width == 1) ids[i] = bsc_c_bool(&e->b, (int)(d & 1));
            else ids[i] = cu(e, (uint32_t)d);
        }
        if (!ids[i]) { free(ids); return efail(e, "bad aggregate element"); }
    }
    const uint32_t id = bsc_c_composite(&e->b, st, ids, n);
    free(ids);
    return id;
}

static uint32_t const_value(Emit *e, const BscValue *v)
{
    const BscType *t = mty(e, v->type);
    if (!t) return efail(e, "bad constant type");
    switch (v->kind) {
    case BSC_V_UNDEF: return bsc_undef(&e->b, ty(e, v->type));
    case BSC_V_NULL: return bsc_c_null(&e->b, ty(e, v->type));
    case BSC_V_INT:
        if (t->kind != BSC_TY_INT) return efail(e, "int constant of non-int type");
        if (t->width == 1) return bsc_c_bool(&e->b, (int)(v->bits & 1));
        if (t->width == 64) return bsc_c_u64(&e->b, v->bits);
        if (t->width == 16) return e->native16 ? c16(e, t_u16(e), (uint32_t)v->bits) : cu(e, (uint32_t)v->bits & 0xffffu);
        if (t->width == 8) return cu(e, (uint32_t)v->bits & 0xffu);
        return cu(e, (uint32_t)v->bits);
    case BSC_V_FLOAT:
        if (t->kind == BSC_TY_HALF) return e->native16 ? c16(e, t_f16(e), (uint32_t)v->bits) : cf(e, half_to_float_bits((uint32_t)v->bits));
        if (t->kind == BSC_TY_FLOAT) return cf(e, (uint32_t)v->bits);
        if (t->kind == BSC_TY_DOUBLE) return bsc_c_f64(&e->b, v->bits);
        return efail(e, "float constant type");
    case BSC_V_AGGREGATE: case BSC_V_DATA:
        return const_elems(e, v->type, v);
    default:
        return efail(e, "constant expression used as a value");
    }
}


/* ---- state machine (flat) values ---- */
static int flat_local(const Emit *e, uint32_t vid)
{
    return e->cfg->flat && e->dmt && vid >= e->f->value_base && vid - e->f->value_base < e->f->value_count &&
           vid < BSC_SYN_BASE;
}
static uint32_t cur_owner(const Emit *e) { return e->cfg->b[e->cur_block].owner; }
/* the variable of demoted value `vid` (component `comp` of a struct value, ~0u: the value) */
static uint32_t flat_var(Emit *e, uint32_t vid, uint32_t comp, uint32_t type)
{
    const uint32_t k = vid - e->f->value_base;
    uint32_t *slot = &e->dvar[k];
    if (comp != ~0u) {
        if (!e->dvarm[k]) {
            e->dvarm[k] = bsc_alloc(e->arena, 9 * sizeof(uint32_t));
            if (!e->dvarm[k]) return efail(e, "out of memory");
        }
        if (comp >= 8) return efail(e, "struct value with %u components", comp + 1);
        slot = &e->dvarm[k][comp];
    }
    if (!*slot) {
        *slot = bsc_spv_id(&e->b);
        const uint32_t w[3] = { bsc_t_ptr(&e->b, SpvStorageClassFunction, type), *slot, SpvStorageClassFunction };
        bsc_spv_words(&e->vars, SpvOpVariable, w, 3);
    }
    return *slot;
}
/* demoted value read outside its DXIL block (block 0 dominates every case: read directly) */
static int flat_load_here(const Emit *e, uint32_t vid)
{
    if (!flat_local(e, vid)) return 0;
    const uint32_t k = vid - e->f->value_base;
    return e->dmt[k] && e->dblk[k] != cur_owner(e);
}
static int flat_remat_here(const Emit *e, uint32_t vid)
{
    if (!flat_local(e, vid)) return 0;
    const uint32_t k = vid - e->f->value_base;
    return e->dblk[k] != BSC_NONE && e->dblk[k] != 0 && e->dblk[k] != cur_owner(e);
}
static uint32_t member_type(Emit *e, uint32_t struct_type, uint32_t i);
static uint32_t vtype(Emit *e, uint32_t vid);

static uint32_t get(Emit *e, uint32_t vid)
{
    if (flat_load_here(e, vid)) {
        const uint32_t t = ty(e, vtype(e, vid));
        return load(e, t, flat_var(e, vid, ~0u, t));
    }
    if (e->cfg->nren && !e->no_rename && vid < BSC_SYN_BASE) {   /* SSA repair: this block reads a phi instead */
        const uint32_t r = bsc_cfg_rename(e->cfg, e->cur_block, vid);
        if (r != vid) return get(e, r);
    }
    if (vid >= BSC_SYN_UNDEF) return bsc_undef(&e->b, ty(e, vid - BSC_SYN_UNDEF));
    if (vid >= BSC_SYN_CONST) return cu(e, vid - BSC_SYN_CONST);
    if (vid >= BSC_SYN_BASE) {
        const uint32_t k = vid - BSC_SYN_BASE;
        if (k >= e->syn_count) return efail(e, "bad synthetic value");
        if (!e->syn[k]) e->syn[k] = bsc_spv_id(&e->b);
        return e->syn[k];
    }
    const BscValue *v = bsc_value(e->m, e->f, vid);
    if (!v) return efail(e, "unknown value %u", vid);
    switch (v->kind) {
    case BSC_V_UNDEF: case BSC_V_NULL: case BSC_V_INT: case BSC_V_FLOAT: case BSC_V_AGGREGATE: case BSC_V_DATA:
        return const_value(e, v);
    case BSC_V_INST: {
        if (e->in_clone && vid >= e->f->value_base && e->ovr[vid - e->f->value_base])
            return e->ovr[vid - e->f->value_base];
        EVal *x = eval(e, vid);
        if (x->kind == EV_PTR || x->kind == EV_HANDLE || x->kind == EV_MULTI || x->kind == EV_RQ) {
            if (x->kind == EV_PTR) return x->id;
            return efail(e, "aggregate value used as a scalar");
        }
        if (!x->id) x->id = bsc_spv_id(&e->b);
        return x->id;
    }
    case BSC_V_GLOBAL: return efail(e, "global used as a value");
    default:
        return efail(e, "unsupported value kind %u", v->kind);
    }
}

static uint32_t vtype(Emit *e, uint32_t vid)
{
    if (vid >= BSC_SYN_BASE) return BSC_NONE;
    const BscValue *v = bsc_value(e->m, e->f, vid);
    return v ? v->type : BSC_NONE;
}

static int const_int(Emit *e, uint32_t vid, uint64_t *out)
{
    const BscValue *v = vid < BSC_SYN_BASE ? bsc_value(e->m, e->f, vid) : NULL;
    if (!v) return 0;
    if (v->kind == BSC_V_INT) { *out = v->bits; return 1; }
    if (v->kind == BSC_V_NULL) { *out = 0; return 1; }
    return 0;
}
static int is_undef(Emit *e, uint32_t vid)
{
    const BscValue *v = vid < BSC_SYN_BASE ? bsc_value(e->m, e->f, vid) : NULL;
    return v && v->kind == BSC_V_UNDEF;
}

/* defines the result of instruction `in` */
static void set_result(Emit *e, const BscInst *in, uint32_t id)
{
    if (in->value == BSC_NONE) return;
    EVal *v = eval(e, in->value);
    if (e->in_clone) {
        e->ovr[in->value - e->f->value_base] = id;
        /* tail duplication: other blocks reach this copy through its alias (SSA repair phis) */
        const uint32_t a = e->cfg->nalias ? bsc_cfg_alias(e->cfg, e->cur_block, in->value) : BSC_NONE;
        if (a != BSC_NONE && a - BSC_SYN_BASE < e->syn_count) {
            uint32_t *slot = &e->syn[a - BSC_SYN_BASE];
            if (*slot && *slot != id) { op1(e, SpvOpCopyObject, ty(e, in->type), id); e->code.w[e->code.n - 2] = *slot; }
            else *slot = id;
        }
        return;
    }
    if (v->id && v->id != id) {
        /* forward-referenced: tie the pre-allocated id to the value with a copy */
        op1(e, SpvOpCopyObject, ty(e, in->type), id);
        /* (the copy's id is fresh; rewrite it to the reserved one) */
        e->code.w[e->code.n - 2] = v->id;
        v->kind = EV_ID;
        return;
    }
    v->id = id;
    v->kind = EV_ID;
    if (flat_local(e, in->value) && e->dmt[in->value - e->f->value_base] && in->op != BSC_I_PHI) {
        const uint32_t t = ty(e, in->type);
        store(e, flat_var(e, in->value, ~0u, t), id);
    }
}

/* ---- interface ---- */
static void add_interface(Emit *e, uint32_t var)
{
    if (e->interface_count < 128) e->interface[e->interface_count++] = var;
}

static uint32_t builtin_var(Emit *e, SpvBuiltIn bi, SpvStorageClass sc, uint32_t type)
{
    for (uint32_t i = 0; i < e->builtin_ext_count; ++i)
        if (e->builtin_ext[i][0] == (uint32_t)bi && e->builtin_ext[i][2] == (uint32_t)sc) return e->builtin_ext[i][1];
    if (e->builtin_ext_count == 32) return efail(e, "too many builtins");
    const uint32_t var = bsc_spv_id(&e->b);
    const uint32_t w[3] = { bsc_t_ptr(&e->b, sc, type), var, sc };
    bsc_spv_words(&e->b.types, SpvOpVariable, w, 3);
    bsc_spv_decorate1(&e->b, var, SpvDecorationBuiltIn, bi);
    if (bi == SpvBuiltInTessLevelOuter || bi == SpvBuiltInTessLevelInner) bsc_spv_decorate0(&e->b, var, SpvDecorationPatch);
    if (sc == SpvStorageClassInput && e->exec_model == SpvExecutionModelFragment &&
        (type == e->t_u32 || type == e->t_i32) && bi != SpvBuiltInSampleMask)
        bsc_spv_decorate0(&e->b, var, SpvDecorationFlat);
    add_interface(e, var);
    e->builtin_ext[e->builtin_ext_count][0] = bi;
    e->builtin_ext[e->builtin_ext_count][1] = var;
    e->builtin_ext[e->builtin_ext_count][2] = sc;
    ++e->builtin_ext_count;
    return var;
}

static uint32_t load_builtin(Emit *e, SpvBuiltIn bi, uint32_t type)
{
    return load(e, type, builtin_var(e, bi, SpvStorageClassInput, type));
}

static uint32_t comp_scalar_type(Emit *e, uint32_t ct, int *is_int, int *is_signed)
{
    *is_int = 0;
    *is_signed = 0;
    switch (ct) {
    case BSC_CT_I1: case BSC_CT_I16: case BSC_CT_I32: *is_int = 1; *is_signed = 1; return e->t_i32;
    case BSC_CT_U16: case BSC_CT_U32: *is_int = 1; return e->t_u32;
    case BSC_CT_I64: case BSC_CT_U64: case BSC_CT_F64: case BSC_CT_SNORMF64: case BSC_CT_UNORMF64:
        efail(e, "64-bit stage I/O");
        return e->t_f32;
    default: return e->t_f32;
    }
}

/* I/O kinds (setup_io): 0 plain; 1 mesh per-vertex outputs; 2 mesh per-primitive outputs; 3 arrayed inputs (GS
 * vertices, HS / DS control points); 4 HS control point outputs; 5 patch constants (HS outputs, DS inputs) */
static uint32_t mesh_count(const Emit *e, int mesh)
{
    const uint32_t n = mesh == 1 ? e->info->ms_max_vertices : mesh == 2 ? e->info->ms_max_primitives :
                       mesh == 3 ? e->in_vertices : e->info->ts_out_cp;
    return n ? n : 1;
}
static int io_arrayed(int kind) { return kind >= 1 && kind <= 4; }

/* mesh: 0 ordinary I/O; 1 per-vertex mesh outputs (arrays of max vertices); 2 per-primitive mesh outputs */
static int setup_io(Emit *e, const BscSignature *sig, int output, IoVar **out_vars, int mesh)
{
    IoVar *vars = bsc_alloc(e->arena, (sig->count ? sig->count : 1) * sizeof(IoVar));
    if (!vars) return efail(e, "out of memory");
    *out_vars = vars;
    const SpvStorageClass sc = output ? SpvStorageClassOutput : SpvStorageClassInput;
    const int fragment = e->exec_model == SpvExecutionModelFragment;
    for (uint32_t i = 0; i < sig->count; ++i) {
        const BscSigElement *el = &sig->e[i];
        IoVar *v = &vars[i];
        v->builtin = ~0u;
        v->arrayed = (uint8_t)io_arrayed(mesh);
        v->cols = el->cols ? el->cols : 1;
        v->rows = el->rows ? el->rows : 1;
        v->type = comp_scalar_type(e, el->comp_type, &v->is_int, &v->is_signed);
        uint32_t bi = ~0u;
        switch (el->semantic_kind) {
        case BSC_SV_ARBITRARY: break;
        case BSC_SV_TARGET: if (!output || !fragment) return efail(e, "SV_Target outside pixel output"); break;
        case BSC_SV_POSITION:
            bi = fragment && !output ? SpvBuiltInFragCoord : SpvBuiltInPosition;
            v->type = e->t_f32; v->is_int = 0; v->cols = 4;
            break;
        case BSC_SV_VERTEXID: bi = SpvBuiltInVertexIndex; break;
        case BSC_SV_INSTANCEID: bi = SpvBuiltInInstanceIndex; break;
        case BSC_SV_ISFRONTFACE: bi = SpvBuiltInFrontFacing; break;
        case BSC_SV_SAMPLEINDEX:
            bi = SpvBuiltInSampleId;
            bsc_spv_cap(&e->b, SpvCapabilitySampleRateShading);
            break;
        case BSC_SV_PRIMITIVEID: bi = SpvBuiltInPrimitiveId; if (fragment) bsc_spv_cap(&e->b, SpvCapabilityGeometry); break;
        case BSC_SV_TESSFACTOR: case BSC_SV_INSIDETESSFACTOR: {
            if (mesh != 5) return efail(e, "tessellation factor outside patch constants");
            const int outer = el->semantic_kind == BSC_SV_TESSFACTOR;
            v->builtin = outer ? SpvBuiltInTessLevelOuter : SpvBuiltInTessLevelInner;
            v->type = e->t_f32; v->is_int = 0;
            v->var = builtin_var(e, (SpvBuiltIn)v->builtin, sc, bsc_t_array(&e->b, e->t_f32, outer ? 4 : 2));
            continue;
        }
        case BSC_SV_CULLPRIMITIVE: if (mesh != 2) return efail(e, "SV_CullPrimitive outside mesh primitives"); bi = SpvBuiltInCullPrimitiveEXT; break;
        case BSC_SV_RTINDEX: bi = SpvBuiltInLayer; break;
        case BSC_SV_VPINDEX: bi = SpvBuiltInViewportIndex; break;
        case BSC_SV_DEPTH: case BSC_SV_DEPTHGE: case BSC_SV_DEPTHLE: bi = SpvBuiltInFragDepth; break;
        case BSC_SV_COVERAGE: bi = SpvBuiltInSampleMask; break;
        case BSC_SV_STENCILREF: bi = SpvBuiltInFragStencilRefEXT; break;
        case BSC_SV_BARYCENTRICS:   /* SV_Barycentrics: the KHR builtin (dxil-spirv maps it directly too) */
            if (output || !fragment) return efail(e, "SV_Barycentrics outside pixel input");
            bi = el->interp == BSC_INTERP_LINEAR_NOPERSPECTIVE || el->interp == BSC_INTERP_LINEAR_NOPERSPECTIVE_CENTROID ||
                 el->interp == BSC_INTERP_LINEAR_NOPERSPECTIVE_SAMPLE ? SpvBuiltInBaryCoordNoPerspKHR : SpvBuiltInBaryCoordKHR;
            bsc_spv_cap(&e->b, SpvCapabilityFragmentBarycentricKHR);
            bsc_spv_ext(&e->b, "SPV_KHR_fragment_shader_barycentric");
            break;
        case BSC_SV_SHADINGRATE:   /* D3D12_SHADING_RATE and Vulkan's rate bits are the same encoding */
            if (output && e->exec_model != SpvExecutionModelVertex && e->exec_model != SpvExecutionModelGeometry &&
                mesh != 2)
                return efail(e, "SV_ShadingRate output in this stage");
            bi = output ? SpvBuiltInPrimitiveShadingRateKHR : SpvBuiltInShadingRateKHR;
            bsc_spv_cap(&e->b, SpvCapabilityFragmentShadingRateKHR);
            bsc_spv_ext(&e->b, "SPV_KHR_fragment_shading_rate");
            break;
        case BSC_SV_CLIPDIST: case BSC_SV_CULLDIST: {
            /* every element of the kind shares one builtin float array, in signature order */
            uint32_t total = 0;
            v->base = 0;
            for (uint32_t j = 0; j < sig->count; ++j) {
                if (sig->e[j].semantic_kind != el->semantic_kind) continue;
                if (j < i) v->base += (sig->e[j].rows ? sig->e[j].rows : 1) * (sig->e[j].cols ? sig->e[j].cols : 1);
                total += (sig->e[j].rows ? sig->e[j].rows : 1) * (sig->e[j].cols ? sig->e[j].cols : 1);
            }
            if (total > 8) return efail(e, "more than 8 clip/cull distances");
            const int clip = el->semantic_kind == BSC_SV_CLIPDIST;
            bsc_spv_cap(&e->b, clip ? SpvCapabilityClipDistance : SpvCapabilityCullDistance);
            v->builtin = clip ? SpvBuiltInClipDistance : SpvBuiltInCullDistance;
            v->type = e->t_f32; v->is_int = 0;
            uint32_t ct = bsc_t_array(&e->b, e->t_f32, total);
            if (io_arrayed(mesh)) ct = bsc_t_array(&e->b, ct, mesh_count(e, mesh));
            v->var = builtin_var(e, (SpvBuiltIn)v->builtin, sc, ct);
            continue;
        }
        default:
            return efail(e, "system value %u (%s)", el->semantic_kind, el->name ? el->name : "?");
        }
        if (bi != ~0u) {
            v->builtin = bi;
            uint32_t t;
            if (bi == SpvBuiltInFragCoord || bi == SpvBuiltInPosition) t = e->t_v4f32;
            else if (bi == SpvBuiltInFrontFacing) t = e->t_bool;
            else if (bi == SpvBuiltInFragDepth) t = e->t_f32;
            else if (bi == SpvBuiltInSampleMask) t = bsc_t_array(&e->b, e->t_u32, 1);
            else if (bi == SpvBuiltInFragStencilRefEXT) t = e->t_i32;
            else if (bi == SpvBuiltInBaryCoordKHR || bi == SpvBuiltInBaryCoordNoPerspKHR) t = bsc_t_vec(&e->b, e->t_f32, 3);
            else if (bi == SpvBuiltInCullPrimitiveEXT) t = e->t_bool;
            else t = e->t_u32;
            if (io_arrayed(mesh)) t = bsc_t_array(&e->b, t, mesh_count(e, mesh));   /* one per vertex / primitive */
            if (bi == SpvBuiltInLayer || bi == SpvBuiltInViewportIndex) {
                if (!fragment) {
                    bsc_spv_cap(&e->b, SpvCapabilityShaderViewportIndexLayerEXT);
                    bsc_spv_ext(&e->b, "SPV_EXT_shader_viewport_index_layer");
                } else {
                    bsc_spv_cap(&e->b, SpvCapabilityGeometry);
                }
            }
            if (bi == SpvBuiltInFragStencilRefEXT) {
                bsc_spv_cap(&e->b, SpvCapabilityStencilExportEXT);
                bsc_spv_ext(&e->b, "SPV_EXT_shader_stencil_export");
            }
            v->var = builtin_var(e, bi, sc, t);
            if (mesh == 2) bsc_spv_decorate0(&e->b, v->var, SpvDecorationPerPrimitiveEXT);
            if (bi == SpvBuiltInFragDepth) {
                const uint32_t mode = el->semantic_kind == BSC_SV_DEPTHGE ? SpvExecutionModeDepthGreater :
                                      el->semantic_kind == BSC_SV_DEPTHLE ? SpvExecutionModeDepthLess : 0;
                (void)mode;
            }
            continue;
        }
        if (el->start_row == ~0u) return efail(e, "unallocated signature element %s", el->name ? el->name : "?");
        uint32_t t = bsc_t_vec(&e->b, v->type, v->cols);
        if (v->rows > 1) t = bsc_t_array(&e->b, t, v->rows);
        if (io_arrayed(mesh)) t = bsc_t_array(&e->b, t, mesh_count(e, mesh));
        v->var = bsc_spv_id(&e->b);
        const uint32_t w[3] = { bsc_t_ptr(&e->b, sc, t), v->var, sc };
        bsc_spv_words(&e->b.types, SpvOpVariable, w, 3);
        if (el->name) {
            char name[64];
            if (el->semantic_index[0]) snprintf(name, sizeof(name), "%s_%u", el->name, el->semantic_index[0]);
            else snprintf(name, sizeof(name), "%s", el->name);
            bsc_spv_name(&e->b, v->var, name);
        }
        uint32_t location = el->semantic_kind == BSC_SV_TARGET ? el->semantic_index[0] : el->start_row;
        uint32_t component = el->semantic_kind == BSC_SV_TARGET ? 0 : el->start_col;
        int per_primitive = mesh == 2;
        if (mesh == 2) location += e->prim_offset;     /* as dxil-spirv and Beer's mesh -> pixel link */
        if (mesh == 5) location += e->patch_offset;    /* patch constants after the control point rows (dxil-spirv) */
        if (fragment && !output && e->link && el->name) {   /* mesh pipeline: where the mesh shader wrote it */
            for (uint32_t k = 0; k < e->link->count; ++k)
                if (e->link->e[k].index == el->semantic_index[0] && !strcasecmp(e->link->e[k].name, el->name)) {
                    location = e->link->e[k].location;
                    component = e->link->e[k].component;
                    per_primitive = e->link->e[k].per_primitive;
                    break;
                }
        }
        bsc_spv_decorate1(&e->b, v->var, SpvDecorationLocation, location);
        if (component) bsc_spv_decorate1(&e->b, v->var, SpvDecorationComponent, component);
        if (mesh == 5) bsc_spv_decorate0(&e->b, v->var, SpvDecorationPatch);
        if (per_primitive) {
            bsc_spv_decorate0(&e->b, v->var, SpvDecorationPerPrimitiveEXT);
            bsc_spv_cap(&e->b, SpvCapabilityMeshShadingEXT);
            bsc_spv_ext(&e->b, "SPV_EXT_mesh_shader");
            e->b.version = 0x00010400;
        }
        if (fragment && !output) {
            switch (el->interp) {
            case BSC_INTERP_CONSTANT: bsc_spv_decorate0(&e->b, v->var, SpvDecorationFlat); break;
            case BSC_INTERP_LINEAR_CENTROID: bsc_spv_decorate0(&e->b, v->var, SpvDecorationCentroid); break;
            case BSC_INTERP_LINEAR_NOPERSPECTIVE: bsc_spv_decorate0(&e->b, v->var, SpvDecorationNoPerspective); break;
            case BSC_INTERP_LINEAR_NOPERSPECTIVE_CENTROID:
                bsc_spv_decorate0(&e->b, v->var, SpvDecorationNoPerspective);
                bsc_spv_decorate0(&e->b, v->var, SpvDecorationCentroid);
                break;
            case BSC_INTERP_LINEAR_SAMPLE:
                bsc_spv_cap(&e->b, SpvCapabilitySampleRateShading);
                bsc_spv_decorate0(&e->b, v->var, SpvDecorationSample);
                break;
            case BSC_INTERP_LINEAR_NOPERSPECTIVE_SAMPLE:
                bsc_spv_cap(&e->b, SpvCapabilitySampleRateShading);
                bsc_spv_decorate0(&e->b, v->var, SpvDecorationNoPerspective);
                bsc_spv_decorate0(&e->b, v->var, SpvDecorationSample);
                break;
            default: break;
            }
            if (v->is_int && el->interp != BSC_INTERP_CONSTANT) bsc_spv_decorate0(&e->b, v->var, SpvDecorationFlat);
        }
        add_interface(e, v->var);
    }
    return 1;
}

/* value of DXIL overload type `want` (module type) from a SPIR-V scalar `id` of I/O type `io_type` */
static uint32_t from_io(Emit *e, uint32_t id, uint32_t io_type, uint32_t want)
{
    const uint32_t wt = ty(e, want);
    if (io_type == wt) return id;
    if (io_type == e->t_bool) {
        if (wt == e->t_u32) return op3(e, SpvOpSelect, e->t_u32, id, cu(e, ~0u), cu(e, 0));
        return efail(e, "bool input to %u", wt);
    }
    if (wt == e->t_bool) {
        const uint32_t u = io_type == e->t_u32 ? id : bitcast(e, e->t_u32, id);
        return op2(e, SpvOpINotEqual, e->t_bool, u, cu(e, 0));
    }
    return conv(e, id, io_type, wt, io_type == e->t_i32);   /* 16-bit values: I/O stays 32-bit */
}

static uint32_t to_io(Emit *e, uint32_t id, uint32_t from_type, uint32_t io_type)
{
    const uint32_t ft = ty(e, from_type);
    if (ft == io_type) return id;
    if (ft == e->t_bool) {
        const uint32_t one = io_type == e->t_f32 ? cf(e, 0x3f800000u) : io_type == e->t_i32 ? bsc_c_u32(&e->b, 1) : cu(e, 1);
        if (io_type == e->t_i32) return bitcast(e, e->t_i32, op3(e, SpvOpSelect, e->t_u32, id, cu(e, 1), cu(e, 0)));
        return op3(e, SpvOpSelect, io_type, id, one, io_type == e->t_f32 ? cf(e, 0) : cu(e, 0));
    }
    return conv(e, id, ft, io_type, io_type == e->t_i32);
}

/* ---- resources ---- */
static uint32_t push_member(Emit *e, uint32_t word)   /* member index of push word `word` */
{
    return e->rl->descriptor_count + word;
}

static void ensure_push(Emit *e)
{
    if (e->push_var) return;
    const uint32_t n = e->rl->descriptor_count + e->rl->word_count;
    if (!n || n > 128) { efail(e, "push block of %u members", n); return; }
    uint32_t members[128];
    for (uint32_t i = 0; i < n; ++i) members[i] = i < e->rl->descriptor_count ? e->t_v2u32 : e->t_u32;
    e->push_struct = bsc_t_struct(&e->b, members, n);
    bsc_spv_decorate0(&e->b, e->push_struct, SpvDecorationBlock);
    for (uint32_t i = 0; i < n; ++i)
        bsc_spv_member_decorate1(&e->b, e->push_struct, i, SpvDecorationOffset,
                                 i < e->rl->descriptor_count ? i * 8 : e->rl->descriptor_count * 8 + (i - e->rl->descriptor_count) * 4);
    bsc_spv_name(&e->b, e->push_struct, "RootConstants");
    e->push_var = bsc_spv_id(&e->b);
    const uint32_t w[3] = { bsc_t_ptr(&e->b, SpvStorageClassPushConstant, e->push_struct), e->push_var,
                            SpvStorageClassPushConstant };
    bsc_spv_words(&e->b.types, SpvOpVariable, w, 3);
}

static uint32_t push_load(Emit *e, uint32_t member, int descriptor)
{
    ensure_push(e);
    const uint32_t t = descriptor ? e->t_v2u32 : e->t_u32;
    const uint32_t idx = cu(e, member);
    return load(e, t, chain(e, bsc_t_ptr(&e->b, SpvStorageClassPushConstant, t), e->push_var, &idx, 1));
}

static void descriptor_indexing(Emit *e)
{
    bsc_spv_cap(&e->b, SpvCapabilityRuntimeDescriptorArray);
    bsc_spv_ext(&e->b, "SPV_EXT_descriptor_indexing");
}

/* `elem` at set/binding: count 1 a single descriptor, 0 a runtime array, n > 1 an array of n (DXR set-0 arrays) */
static uint32_t heap_var(Emit *e, uint32_t set, uint32_t binding, uint32_t elem, SpvStorageClass sc, uint32_t count)
{
    for (uint32_t i = 0; i < e->heap_count; ++i)
        if (e->heap[i].set == set && e->heap[i].binding == binding && e->heap[i].elem == elem && e->heap[i].sc == (uint32_t)sc &&
            e->heap[i].count == count)
            return e->heap[i].var;
    if (e->heap_count == 64) return efail(e, "too many descriptor variables");
    const uint32_t t = count == 1 ? elem : count ? bsc_t_array(&e->b, elem, count) : bsc_t_rtarray(&e->b, elem);
    if (!count) descriptor_indexing(e);
    const uint32_t var = bsc_spv_id(&e->b);
    const uint32_t w[3] = { bsc_t_ptr(&e->b, sc, t), var, sc };
    bsc_spv_words(&e->b.types, SpvOpVariable, w, 3);
    bsc_spv_decorate1(&e->b, var, SpvDecorationDescriptorSet, set);
    bsc_spv_decorate1(&e->b, var, SpvDecorationBinding, binding);
    HeapVar *h = &e->heap[e->heap_count++];
    h->set = set; h->binding = binding; h->elem = elem; h->var = var; h->sc = sc; h->count = count;
    return var;
}

/* Storage image access. A storage-image variable no instruction reads through is decorated NonReadable, as dxil-spirv
 * does per resource: on NVIDIA three RE8 compute shaders that only write their UAV textures ran 20-70% slower without
 * it. Variables are shared by every resource of one image type, so one reader keeps the whole variable readable.
 * BEER_BSC_UAV_ACCESS=0 turns the decoration off. */
static void heap_mark(Emit *e, uint32_t var, int uav_image, int read)
{
    for (uint32_t i = 0; i < e->heap_count; ++i)
        if (e->heap[i].var == var) { e->heap[i].uav_image |= uav_image; e->heap[i].read |= read; return; }
}

/* Scan a finished function body: OpImageRead of an image loaded from a storage-image variable marks it read. */
static void scan_image_reads(Emit *e)
{
    int any = 0;
    for (uint32_t i = 0; i < e->heap_count; ++i) any |= e->heap[i].uav_image && !e->heap[i].read;
    if (!any) return;
    const uint32_t bound = e->b.bound + 1;
    uint32_t *from = calloc(bound, sizeof(*from));      /* pointer or loaded image id -> its variable */
    if (!from) { for (uint32_t i = 0; i < e->heap_count; ++i) e->heap[i].read = 1; return; }
    for (uint32_t i = 0; i < e->heap_count; ++i) if (e->heap[i].uav_image && e->heap[i].var < bound) from[e->heap[i].var] = e->heap[i].var;
    for (int pass = 0; pass < 2; ++pass) {              /* blocks are not always emitted in dominance order */
        for (uint32_t at = 0; at < e->code.n;) {
            const uint32_t *w = &e->code.w[at];
            const uint32_t opc = w[0] & 0xffff, len = w[0] >> 16;
            if (!len) break;
            at += len;
            switch (opc) {
            case SpvOpAccessChain: case SpvOpInBoundsAccessChain: case SpvOpLoad: case SpvOpCopyObject:
                if (len >= 4 && w[3] < bound && w[2] < bound && from[w[3]]) from[w[2]] = from[w[3]];
                break;
            case SpvOpImageWrite: case SpvOpImageQuerySize: case SpvOpImageQuerySamples: case SpvOpName: case SpvOpDecorate:
                break;
            default:                                    /* any other use of such a pointer or image counts as a read */
                for (uint32_t k = 1; k < len; ++k)      /* a literal that equals a tracked id only costs the decoration */
                    if (w[k] < bound && from[w[k]]) heap_mark(e, from[w[k]], 0, 1);
            }
        }
    }
    free(from);
}

static void decorate_image_access(Emit *e)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("BEER_BSC_UAV_ACCESS"); on = !(v && !strcmp(v, "0")); }
    if (!on) return;
    for (uint32_t i = 0; i < e->heap_count; ++i)
        if (e->heap[i].uav_image && !e->heap[i].read) bsc_spv_decorate0(&e->b, e->heap[i].var, SpvDecorationNonReadable);
}

/* deduplicated types are shared: decorate each (id, decoration) once */
static void decorate_once(Emit *e, uint32_t id, SpvDecoration d, uint32_t arg)
{
    for (uint32_t i = 0; i < e->decorated_count; ++i)
        if (e->decorated[i][0] == id && e->decorated[i][1] == (uint32_t)d) return;
    if (e->decorated_count < 64) { e->decorated[e->decorated_count][0] = id; e->decorated[e->decorated_count++][1] = d; }
    bsc_spv_decorate1(&e->b, id, d, arg);
}

static int is_raw_kind(uint32_t kind) { return kind == BSC_RK_RAWBUFFER || kind == BSC_RK_STRUCTUREDBUFFER; }
static int is_buffer_kind(uint32_t kind) { return is_raw_kind(kind) || kind == BSC_RK_TYPEDBUFFER; }

#define TEXEL64 0x80000000u       /* e->usage flag of a handle value: its texels are 64-bit (see compute_usage) */
/* the resource of a handle whose texels are 64-bit: a copy typed uint64 */
static const BscResource *texel64_res(Emit *e, const BscInst *in, const BscResource *r)
{
    if (in->value == BSC_NONE || !(e->usage[in->value - e->f->value_base] & TEXEL64)) return r;
    if (r->kind == BSC_RK_INVALID || r->kind > BSC_RK_TEXCUBEARRAY) return r;      /* textures only */
    BscResource *c = bsc_alloc(e->arena, sizeof(*c));
    if (!c) { efail(e, "out of memory"); return r; }
    *c = *r;
    c->comp_type = BSC_CT_U64;
    return c;
}

static uint32_t u64_type(Emit *e)
{
    if (!e->t_u64) { e->t_u64 = bsc_t_int(&e->b, 64, 0); bsc_spv_cap(&e->b, SpvCapabilityInt64); }
    return e->t_u64;
}

static uint32_t res_sampled_type(Emit *e, const BscResource *r, int *is_int, int *is_signed)
{
    /* 64-bit texels (UE5 Nanite's visibility buffer is RWTexture2D<uint64_t>): a uint64 image, R64ui when storage.
     * DXIL loads and stores them as two 32-bit halves (x = low, y = high); atomics take the i64 directly. */
    if (r->comp_type == BSC_CT_I64 || r->comp_type == BSC_CT_U64) { *is_int = 1; *is_signed = 0; return u64_type(e); }
    return comp_scalar_type(e, r->comp_type ? r->comp_type : BSC_CT_F32, is_int, is_signed);
}

static uint32_t image_type_fmt(Emit *e, const BscResource *r, int uav, int depth, SpvImageFormat fmt);
static uint32_t image_type(Emit *e, const BscResource *r, int uav, int depth)
{
    return image_type_fmt(e, r, uav, depth, SpvImageFormatUnknown);
}
static uint32_t image_type_fmt(Emit *e, const BscResource *r, int uav, int depth, SpvImageFormat fmt)
{
    int is_int, is_signed;
    const uint32_t st = res_sampled_type(e, r, &is_int, &is_signed);
    SpvDim dim = SpvDim2D;
    uint32_t arrayed = 0, ms = 0;
    switch (r->kind) {
    case BSC_RK_TEX1D: dim = SpvDim1D; break;
    case BSC_RK_TEX1DARRAY: dim = SpvDim1D; arrayed = 1; break;
    case BSC_RK_TEX2D: break;
    case BSC_RK_TEX2DARRAY: arrayed = 1; break;
    case BSC_RK_TEX2DMS: ms = 1; break;
    case BSC_RK_TEX2DMSARRAY: ms = 1; arrayed = 1; break;
    case BSC_RK_TEX3D: dim = SpvDim3D; break;
    case BSC_RK_TEXCUBE: dim = SpvDimCube; break;
    case BSC_RK_TEXCUBEARRAY: dim = SpvDimCube; arrayed = 1; break;
    case BSC_RK_TYPEDBUFFER: dim = SpvDimBuffer; break;
    default: return efail(e, "image kind %u", r->kind);
    }
    if (dim == SpvDim1D) bsc_spv_cap(&e->b, uav ? SpvCapabilityImage1D : SpvCapabilitySampled1D);
    if (dim == SpvDimBuffer) bsc_spv_cap(&e->b, uav ? SpvCapabilityImageBuffer : SpvCapabilitySampledBuffer);
    if (dim == SpvDimCube && arrayed) bsc_spv_cap(&e->b, uav ? SpvCapabilityImageCubeArray : SpvCapabilitySampledCubeArray);
    if (ms && arrayed && uav) bsc_spv_cap(&e->b, SpvCapabilityImageMSArray);
    if (e->t_u64 && st == e->t_u64) {
        bsc_spv_cap(&e->b, SpvCapabilityInt64ImageEXT);
        bsc_spv_ext(&e->b, "SPV_EXT_shader_image_int64");
        if (uav) fmt = SpvImageFormatR64ui;
    }
    if (uav) {
        bsc_spv_cap(&e->b, SpvCapabilityStorageImageReadWithoutFormat);
        bsc_spv_cap(&e->b, SpvCapabilityStorageImageWriteWithoutFormat);
    }
    return bsc_t_image(&e->b, st, dim, depth ? 1 : 0, arrayed, ms, uav ? 2 : 1, fmt);
}

static int coord_count(uint32_t kind, int with_array)
{
    switch (kind) {
    case BSC_RK_TEX1D: case BSC_RK_TYPEDBUFFER: return 1;
    case BSC_RK_TEX1DARRAY: return with_array ? 2 : 1;
    case BSC_RK_TEX2D: case BSC_RK_TEX2DMS: return 2;
    case BSC_RK_TEX2DARRAY: case BSC_RK_TEX2DMSARRAY: return with_array ? 3 : 2;
    case BSC_RK_TEX3D: case BSC_RK_TEXCUBE: return 3;
    case BSC_RK_TEXCUBEARRAY: return with_array ? 4 : 3;
    default: return 1;
    }
}

static uint32_t ssbo_struct_n(Emit *e, int writable, uint32_t n)
{
    const uint32_t et = n == 1 ? e->t_u32 : bsc_t_vec(&e->b, e->t_u32, n);
    const uint32_t arr = bsc_t_rtarray(&e->b, et);
    decorate_once(e, arr, SpvDecorationArrayStride, 4 * n);
    const uint32_t s = bsc_t_struct(&e->b, &arr, 1);
    bsc_spv_decorate0(&e->b, s, SpvDecorationBlock);
    bsc_spv_member_decorate1(&e->b, s, 0, SpvDecorationOffset, 0);
    if (!writable) {
        const uint32_t w[3] = { s, 0, SpvDecorationNonWritable };
        bsc_spv_words(&e->b.annot, SpvOpMemberDecorate, w, 3);
    }
    return s;
}
static uint32_t ssbo_struct(Emit *e, int writable) { return ssbo_struct_n(e, writable, 1); }

/* SSBO block types (uint, uvec2 or uvec4 elements: vector views of the same binding for aligned accesses) are
 * created once per writability and width, and cached in the heap list. */
static uint32_t ssbo_type_n(Emit *e, int writable, uint32_t n)
{
    const uint32_t key = 0x7fff0000u | (n << 4) | (writable ? 2u : 1u);
    for (uint32_t i = 0; i < e->heap_count; ++i)
        if (e->heap[i].set == 0xffffffffu && e->heap[i].binding == key) return e->heap[i].var;
    const uint32_t s = ssbo_struct_n(e, writable, n);
    if (e->heap_count < 64) {
        HeapVar *h = &e->heap[e->heap_count++];
        h->set = 0xffffffffu; h->binding = key; h->var = s; h->elem = 0; h->sc = 0;
    }
    return s;
}
static uint32_t ssbo_type(Emit *e, int writable) { return ssbo_type_n(e, writable, 1); }

static uint32_t cbv_block(Emit *e)
{
    if (e->cbv_struct) return e->cbv_struct;
    const uint32_t arr = bsc_t_array(&e->b, e->t_v4u32, 4096);
    decorate_once(e, arr, SpvDecorationArrayStride, 16);
    e->cbv_struct = bsc_t_struct(&e->b, &arr, 1);
    bsc_spv_decorate0(&e->b, e->cbv_struct, SpvDecorationBlock);
    bsc_spv_member_decorate1(&e->b, e->cbv_struct, 0, SpvDecorationOffset, 0);
    return e->cbv_struct;
}

static void need_bda(Emit *e)
{
    bsc_spv_cap(&e->b, SpvCapabilityPhysicalStorageBufferAddresses);
    bsc_spv_ext(&e->b, "SPV_KHR_physical_storage_buffer");
}

/* the root parameter supplying a register (BeerD3D12RootLayout); *range for tables */
static const BeerD3D12RootParam *rs_find(Emit *e, uint32_t cls, const BscResource *r, const BeerD3D12RootRange **range)
{
    static const uint32_t vis_of_stage[16] = { 5, 1, 4, 2, 3, 0, 0, 0, 0, 0, 0, 0, 0, 7, 6, 0 };
    const uint32_t vis = vis_of_stage[e->info->stage & 15];
    const BeerD3D12RootLayout *rl = e->rl;
    *range = NULL;
    for (uint32_t i = 0; i < rl->param_count; ++i) {
        const BeerD3D12RootParam *p = &rl->params[i];
        if (p->visibility != 0 && p->visibility != vis) continue;
        if (p->type == BEER_ROOT_TABLE) {
            for (uint32_t k = 0; k < p->range_count; ++k) {
                const BeerD3D12RootRange *rr = &p->ranges[k];
                if (rr->type != cls || rr->space != r->space || r->lower < rr->base_register) continue;
                if (rr->count != UINT32_MAX && r->lower - rr->base_register >= rr->count) continue;
                *range = rr;
                return p;
            }
            continue;
        }
        const uint32_t want = p->type == BEER_ROOT_CBV || p->type == BEER_ROOT_CONSTANTS ? BEER_D3D12_SHADER_DESCRIPTOR_CBV :
                              p->type == BEER_ROOT_SRV ? BEER_D3D12_SHADER_DESCRIPTOR_SRV : BEER_D3D12_SHADER_DESCRIPTOR_UAV;
        if (want == cls && p->shader_register == r->lower && p->space == r->space) return p;
    }
    return NULL;
}


/* ---- DXR library bindings (BscLibContext) ---- */
static uint32_t sbt_member_offset(const Emit *e, uint32_t member)
{
    uint32_t off = 0;
    for (uint32_t i = 0; i < e->lib->local_count; ++i) {
        const BeerD3D12LocalParam *p = &e->lib->local[i];
        if (p->kind != 0) off = (off + 7) & ~7u;
        if (i == member) return off;
        off += p->kind == 0 ? 4 * p->words : 8;
    }
    return off;
}

/* the shader record block: the entry point's local root arguments in declaration order (as dxil-spirv lays it out) */
static uint32_t sbt_block(Emit *e)
{
    if (e->sbt_var) return e->sbt_var;
    const uint32_t n = e->lib->local_count;
    if (!n || n > 64) return efail(e, "shader record of %u arguments", n);
    uint32_t members[64];
    for (uint32_t i = 0; i < n; ++i) {
        const BeerD3D12LocalParam *p = &e->lib->local[i];
        if (p->kind == 0) {
            members[i] = bsc_t_array(&e->b, e->t_u32, p->words ? p->words : 1);
            decorate_once(e, members[i], SpvDecorationArrayStride, 4);
        } else {
            members[i] = e->t_v2u32;
        }
    }
    e->sbt_struct = bsc_t_struct(&e->b, members, n);
    bsc_spv_decorate0(&e->b, e->sbt_struct, SpvDecorationBlock);
    for (uint32_t i = 0; i < n; ++i)
        bsc_spv_member_decorate1(&e->b, e->sbt_struct, i, SpvDecorationOffset, sbt_member_offset(e, i));
    bsc_spv_name(&e->b, e->sbt_struct, "SBTBlock");
    e->sbt_var = bsc_spv_id(&e->b);
    const uint32_t w[3] = { bsc_t_ptr(&e->b, SpvStorageClassShaderRecordBufferKHR, e->sbt_struct), e->sbt_var,
                            SpvStorageClassShaderRecordBufferKHR };
    bsc_spv_words(&e->b.types, SpvOpVariable, w, 3);
    bsc_spv_name(&e->b, e->sbt_var, "SBT");
    return e->sbt_var;
}

/* word `word` of local root constants member `member` */
static uint32_t sbt_word(Emit *e, uint32_t member, uint32_t word)
{
    const uint32_t var = sbt_block(e);
    const uint32_t ci[2] = { cu(e, member), cu(e, word) };
    return load(e, e->t_u32, chain(e, bsc_t_ptr(&e->b, SpvStorageClassShaderRecordBufferKHR, e->t_u32), var, ci, 2));
}

/* the uvec2 (GPU address / descriptor handle) of root descriptor or table member `member` */
static uint32_t sbt_pair(Emit *e, uint32_t member)
{
    const uint32_t var = sbt_block(e);
    const uint32_t ci[1] = { cu(e, member) };
    return load(e, e->t_v2u32, chain(e, bsc_t_ptr(&e->b, SpvStorageClassShaderRecordBufferKHR, e->t_v2u32), var, ci, 1));
}

static uint32_t lib_cls_to_param(uint32_t cls)   /* BSC_RES_* -> BeerD3D12LocalParam resource_class / range class */
{
    return cls == BSC_RES_SRV ? BEER_D3D12_SHADER_DESCRIPTOR_SRV : cls == BSC_RES_UAV ? BEER_D3D12_SHADER_DESCRIPTOR_UAV :
           cls == BSC_RES_CBV ? BEER_D3D12_SHADER_DESCRIPTOR_CBV : BEER_D3D12_SHADER_DESCRIPTOR_SAMPLER;
}

static Handle *cbv_bda_handle(Emit *e, Handle *h, uint32_t addr)
{
    need_bda(e);
    h->mode = H_BDA_CBV;
    if (!e->cbv_psb_ptr) {
        const uint32_t arr = bsc_t_array(&e->b, e->t_v4u32, 4096);
        decorate_once(e, arr, SpvDecorationArrayStride, 16);
        const uint32_t s = bsc_t_struct(&e->b, &arr, 1);
        bsc_spv_decorate0(&e->b, s, SpvDecorationBlock);
        bsc_spv_member_decorate1(&e->b, s, 0, SpvDecorationOffset, 0);
        const uint32_t w[3] = { s, 0, SpvDecorationNonWritable };
        bsc_spv_words(&e->b.annot, SpvOpMemberDecorate, w, 3);
        e->cbv_psb_ptr = bsc_t_ptr(&e->b, SpvStorageClassPhysicalStorageBuffer, s);
    }
    h->ptr = bitcast(e, e->cbv_psb_ptr, addr);
    return h;
}

static Handle *raw_bda_handle(Emit *e, Handle *h, uint32_t addr)
{
    need_bda(e);
    h->mode = H_BDA_RAW;
    if (!e->raw_psb_ptr) {
        e->raw_psb_struct = ssbo_struct(e, 1);
        e->raw_psb_ptr = bsc_t_ptr(&e->b, SpvStorageClassPhysicalStorageBuffer, e->raw_psb_struct);
    }
    h->ptr = bitcast(e, e->raw_psb_ptr, addr);
    return h;
}

/* typed access mode for a resolved descriptor of resource r (set/binding/index already in h) */
static Handle *lib_typed(Emit *e, Handle *h, const BscResource *r, const BscLibBind *b, int heap)
{
    if (r->cls == BSC_RES_SAMPLER) { h->mode = H_SAMPLER; return h; }
    if (r->cls == BSC_RES_CBV) { h->mode = heap ? H_UBO_HEAP : H_UBO; return h; }
    if (r->kind == BSC_RK_RTACCEL) { h->mode = H_ACCEL; h->ptr = 0; return h; }
    if (is_raw_kind(r->kind)) {
        if (!b->ssbo) { efail(e, "raw buffer as a texel buffer"); return NULL; }
        h->mode = H_SSBO;
        return h;
    }
    h->mode = H_IMAGE;
    return h;
}

/* resolves resource r (dynamic element `rel`, BSC_NONE with rel_const) for a library entry point: the local root
 * signature first (as dxil-spirv matches it), then the pipeline's assignment through lib->resolve */
static Handle *lib_handle(Emit *e, Handle *h, const BscResource *r, uint32_t rel, uint64_t rel_const, int heap_index_given)
{
    const BscLibContext *L = e->lib;
    const uint32_t pcls = lib_cls_to_param(r->cls);
    if (!heap_index_given) {
        for (uint32_t i = 0; i < L->local_count; ++i) {
            const BeerD3D12LocalParam *p = &L->local[i];
            if (p->kind == 0 && r->cls == BSC_RES_CBV && p->space == r->space && p->reg == r->lower) {
                if (rel != BSC_NONE || rel_const) { efail(e, "local root constants array"); return NULL; }
                h->mode = H_SBT; h->word = i; h->words = p->words;
                return h;
            }
            if (p->kind == 1 && p->resource_class == pcls && p->space == r->space && p->reg == r->lower) {
                if (rel != BSC_NONE || rel_const) { efail(e, "local root descriptor array"); return NULL; }
                const uint32_t addr = sbt_pair(e, i);
                if (r->cls == BSC_RES_CBV) return cbv_bda_handle(e, h, addr);
                if (r->kind == BSC_RK_RTACCEL) { h->mode = H_ACCEL; h->ptr = addr; return h; }
                if (!is_raw_kind(r->kind)) { efail(e, "typed local root descriptor"); return NULL; }
                return raw_bda_handle(e, h, addr);
            }
            if (p->kind != 2) continue;
            for (uint32_t k = 0; k < p->range_count; ++k) {
                const BeerD3D12LocalRange *rr = &p->ranges[k];
                if (rr->resource_class != pcls || rr->space != r->space || r->lower < rr->base_register ||
                    (rr->count != UINT32_MAX && r->lower - rr->base_register >= rr->count))
                    continue;
                BscLibQuery q = { r->cls, r->kind, r->space, r->lower, r->size, 0, 1 };
                BscLibBind b;
                memset(&b, 0, sizeof(b));
                if (!L->resolve(L->user, &q, &b) || b.mode != BSC_LB_HEAP) { efail(e, "local table register %u space %u", r->lower, r->space); return NULL; }
                /* heap index: the table handle's low word >> sbt_log2, plus the register's place in the table */
                const uint32_t handle_lo = op2(e, SpvOpCompositeExtract, e->t_u32, sbt_pair(e, i), 0);
                e->code.w[e->code.n - 1] = 0;
                uint32_t idx = op2(e, SpvOpShiftRightLogical, e->t_u32, handle_lo, cu(e, L->sbt_log2));
                idx = op2(e, SpvOpIAdd, e->t_u32, idx, cu(e, rr->offset + (r->lower - rr->base_register) + (uint32_t)rel_const));
                if (rel != BSC_NONE) idx = op2(e, SpvOpIAdd, e->t_u32, idx, rel);
                if (h->nonuniform) { idx = op1(e, SpvOpCopyObject, e->t_u32, idx); bsc_spv_decorate0(&e->b, idx, SpvDecorationNonUniform); bsc_spv_cap(&e->b, SpvCapabilityShaderNonUniform); }
                h->set = b.set; h->binding = b.binding; h->index = idx; h->count = 0;
                return lib_typed(e, h, r, &b, 1);
            }
        }
    }
    BscLibQuery q = { r->cls, r->kind, heap_index_given ? UINT32_MAX : r->space, heap_index_given ? UINT32_MAX : r->lower,
                      heap_index_given ? UINT32_MAX : r->size, heap_index_given, 0 };
    BscLibBind b;
    memset(&b, 0, sizeof(b));
    if (!L->resolve(L->user, &q, &b)) {
        efail(e, "no binding for class %u kind %u register %u space %u", r->cls, r->kind, r->lower, r->space);
        return NULL;
    }
    h->set = b.set;
    h->binding = b.binding;
    if (b.mode == BSC_LB_SET) {
        if (b.count <= 1) {
            if (rel != BSC_NONE || rel_const) { efail(e, "dynamic index into a single descriptor"); return NULL; }
            h->index = BSC_NONE;
        } else {
            uint32_t idx = rel != BSC_NONE ? rel : cu(e, (uint32_t)rel_const);
            if (rel != BSC_NONE && rel_const) idx = op2(e, SpvOpIAdd, e->t_u32, idx, cu(e, (uint32_t)rel_const));
            if (h->nonuniform) { idx = op1(e, SpvOpCopyObject, e->t_u32, idx); bsc_spv_decorate0(&e->b, idx, SpvDecorationNonUniform); bsc_spv_cap(&e->b, SpvCapabilityShaderNonUniform); }
            h->index = idx;
            h->count = b.count;
        }
        return lib_typed(e, h, r, &b, 0);
    }
    if (b.mode != BSC_LB_HEAP) { efail(e, "binding mode %u", b.mode); return NULL; }
    /* element: push[word] + offset + the shader's index (heap accesses: the index itself; arrays: the element) */
    uint32_t idx = b.push_word != UINT32_MAX ? push_load(e, push_member(e, b.push_word), 0) : 0;
    const uint32_t add = b.offset + (uint32_t)rel_const;
    if (idx && add) idx = op2(e, SpvOpIAdd, e->t_u32, idx, cu(e, add));
    else if (!idx) idx = cu(e, add);
    if (rel != BSC_NONE) idx = op2(e, SpvOpIAdd, e->t_u32, idx, rel);
    if (h->nonuniform) { idx = op1(e, SpvOpCopyObject, e->t_u32, idx); bsc_spv_decorate0(&e->b, idx, SpvDecorationNonUniform); bsc_spv_cap(&e->b, SpvCapabilityShaderNonUniform); }
    h->index = idx;
    h->count = 0;
    return lib_typed(e, h, r, &b, 1);
}

/* a handle on descriptor-heap slot `idx` (a root table range, or SM 6.6 ResourceDescriptorHeap /
 * SamplerDescriptorHeap): the set-0 mutable heap (set 1 for samplers, set 4 + set-3 metadata for raw buffers) */
static Handle *heap_slot_handle(Emit *e, Handle *h, const BscResource *r, uint32_t idx, int nonuniform)
{
    if (e->lib) { h->nonuniform = nonuniform; return lib_handle(e, h, r, idx, 0, 1); }
    /* the index may be a shader value shared by several handles (SM 6.6 heap indices): decorate a private copy */
    if (nonuniform) idx = op1(e, SpvOpCopyObject, e->t_u32, idx);
    h->index = idx;
    if (nonuniform) {
        bsc_spv_decorate0(&e->b, idx, SpvDecorationNonUniform);
        bsc_spv_cap(&e->b, SpvCapabilityShaderNonUniform);
    }
    if (r->cls == BSC_RES_SAMPLER) { h->mode = H_SAMPLER; h->set = 1; h->binding = 0; return h; }
    if (r->cls == BSC_RES_CBV) { h->mode = H_UBO_HEAP; h->set = 0; h->binding = 0; return h; }
    if (r->kind == BSC_RK_RTACCEL) {
        /* the mutable heap holds TLAS descriptors too: an acceleration structure array aliasing set 0 */
        if (!e->rl->accel_in_heap) { efail(e, "acceleration structure outside the descriptor heap"); return NULL; }
        h->mode = H_ACCEL; h->set = 0; h->binding = 0;
        return h;
    }
    if (is_raw_kind(r->kind)) {
        if (!e->rl->ssbo_heap) { efail(e, "raw buffers as texel buffers (BEER_BD12_SSBO=0)"); return NULL; }
        h->mode = H_SSBO;
        h->set = e->rl->ssbo_heap >= 4 ? 4 : 0;
        h->binding = 0;
        /* {offset, size} of the slot */
        if (!e->meta_var) {
            const uint32_t arr = bsc_t_rtarray(&e->b, e->t_v2u32);
            decorate_once(e, arr, SpvDecorationArrayStride, 8);
            const uint32_t s = bsc_t_struct(&e->b, &arr, 1);
            bsc_spv_decorate0(&e->b, s, SpvDecorationBlock);
            bsc_spv_member_decorate1(&e->b, s, 0, SpvDecorationOffset, 0);
            const uint32_t w[3] = { s, 0, SpvDecorationNonWritable };
            bsc_spv_words(&e->b.annot, SpvOpMemberDecorate, w, 3);
            e->meta_var = heap_var(e, 3, 0, s, SpvStorageClassStorageBuffer, 1);
        }
        const uint32_t two = op2(e, SpvOpIMul, e->t_u32, idx, cu(e, 2));
        const uint32_t ci[2] = { cu(e, 0), two };
        const uint32_t meta = load(e, e->t_v2u32, chain(e, bsc_t_ptr(&e->b, SpvStorageClassStorageBuffer, e->t_v2u32),
                                                        e->meta_var, ci, 2));
        h->meta_off = op2(e, SpvOpCompositeExtract, e->t_u32, meta, 0);
        {   /* (CompositeExtract takes a literal index) */
            e->code.w[e->code.n - 1] = 0;
        }
        h->meta_size = op2(e, SpvOpCompositeExtract, e->t_u32, meta, 1);
        e->code.w[e->code.n - 1] = 1;
        return h;
    }
    h->mode = H_IMAGE;
    h->set = 0;
    h->binding = 0;
    return h;
}

/* createHandle: the resource's descriptor access for dynamic register `reg` */
static Handle *make_handle(Emit *e, const BscResource *r, uint32_t reg_id, uint64_t reg_const, int reg_is_const,
                           int nonuniform)
{
    Handle *h = bsc_alloc(e->arena, sizeof(Handle));
    if (!h) { efail(e, "out of memory"); return NULL; }
    h->res = r;
    h->uav = r->cls == BSC_RES_UAV;
    h->nonuniform = nonuniform;
    h->index = BSC_NONE;
    const BeerD3D12RootRange *range = NULL;
    const uint32_t cls = r->cls == BSC_RES_SRV ? BEER_D3D12_SHADER_DESCRIPTOR_SRV :
                         r->cls == BSC_RES_UAV ? BEER_D3D12_SHADER_DESCRIPTOR_UAV :
                         r->cls == BSC_RES_CBV ? BEER_D3D12_SHADER_DESCRIPTOR_CBV : BEER_D3D12_SHADER_DESCRIPTOR_SAMPLER;
    if (r->cls == BSC_RES_UAV && r->has_counter) { efail(e, "UAV counter"); return NULL; }
    if (e->lib) {   /* library resources are variables: the register is the element of the resource's array */
        uint32_t rel = BSC_NONE;
        uint64_t rel_const = 0;
        if (reg_is_const) rel_const = reg_const;
        else rel = reg_id;
        return lib_handle(e, h, r, rel, rel_const, 0);
    }
    if (r->cls == BSC_RES_SAMPLER) {
        for (uint32_t i = 0; i < e->rl->static_count; ++i)
            if (e->rl->static_register[i] == r->lower && e->rl->static_space[i] == r->space) {
                if (r->size != 1) { efail(e, "static sampler array"); return NULL; }
                h->mode = H_SAMPLER;
                h->set = 2;
                h->binding = i;
                return h;
            }
    }
    const BeerD3D12RootParam *p = rs_find(e, cls, r, &range);
    if (!p) { efail(e, "register %u space %u class %u not in the root signature", r->lower, r->space, cls); return NULL; }
    if (r->cls == BSC_RES_SAMPLER && p->type == BEER_ROOT_TABLE && r->size == 1) {
        /* its table is a set of its own, placed at the table's start: a fixed binding (BeerD3D12RootLayout
         * sampler_table_set; a computed sampler index costs ~2.4 us of GPU time per dispatch on NVIDIA) */
        const int ordinal = beer_root_sampler_table_ordinal(e->rl, (uint32_t)(p - e->rl->params));
        const uint32_t slot = range->offset + (r->lower - range->base_register);
        if (ordinal >= 0 && slot < BEER_SAMPLER_TABLE_SLOTS) {
            h->mode = H_SAMPLER;
            h->set = e->rl->sampler_table_set + (uint32_t)ordinal;
            h->binding = slot;
            return h;
        }
    }
    /* register offset from the resource's first register */
    uint32_t rel = BSC_NONE;
    uint64_t rel_const = 0;
    if (reg_is_const) rel_const = reg_const - r->lower;
    else rel = op2(e, SpvOpISub, e->t_u32, reg_id, cu(e, r->lower));
    if (p->type == BEER_ROOT_TABLE) {
        const uint32_t base = range->offset + (r->lower - range->base_register);
        uint32_t idx = op2(e, SpvOpIAdd, e->t_u32, push_load(e, push_member(e, p->push_index), 0),
                           cu(e, base + (uint32_t)rel_const));
        if (rel != BSC_NONE) idx = op2(e, SpvOpIAdd, e->t_u32, idx, rel);
        return heap_slot_handle(e, h, r, idx, nonuniform);
    }
    if (rel != BSC_NONE || rel_const) { efail(e, "dynamic index into a root descriptor"); return NULL; }
    if (r->kind == BSC_RK_RTACCEL) {
        if (p->type != BEER_ROOT_SRV) { efail(e, "acceleration structure in root parameter type %u", p->type); return NULL; }
        h->mode = H_ACCEL;   /* root SRV: the TLAS GPU address (converted at the trace) */
        h->ptr = push_load(e, p->push_index, 1);
        return h;
    }
    if (p->type == BEER_ROOT_CONSTANTS) {
        h->mode = H_PUSH;
        h->word = push_member(e, p->push_index);
        h->words = p->dword_count;
        return h;
    }
    if (p->type == BEER_ROOT_CBV && e->rl->cbv_push_set) {
        h->mode = H_UBO;
        h->set = e->rl->cbv_push_set;
        h->binding = p->push_index;
        return h;
    }
    need_bda(e);
    const uint32_t addr = push_load(e, p->push_index, 1);
    if (p->type == BEER_ROOT_CBV) {
        h->mode = H_BDA_CBV;
        if (!e->cbv_psb_ptr) {
            /* a separate block type: physical storage buffer blocks take NonWritable (UBO ones need not) */
            const uint32_t arr = bsc_t_array(&e->b, e->t_v4u32, 4096);
            decorate_once(e, arr, SpvDecorationArrayStride, 16);
            const uint32_t s = bsc_t_struct(&e->b, &arr, 1);
            bsc_spv_decorate0(&e->b, s, SpvDecorationBlock);
            bsc_spv_member_decorate1(&e->b, s, 0, SpvDecorationOffset, 0);
            const uint32_t w[3] = { s, 0, SpvDecorationNonWritable };
            bsc_spv_words(&e->b.annot, SpvOpMemberDecorate, w, 3);
            e->cbv_psb_ptr = bsc_t_ptr(&e->b, SpvStorageClassPhysicalStorageBuffer, s);
        }
        h->ptr = bitcast(e, e->cbv_psb_ptr, addr);
        return h;
    }
    if (!is_raw_kind(r->kind)) { efail(e, "typed root descriptor"); return NULL; }
    h->mode = H_BDA_RAW;
    if (!e->raw_psb_ptr) {
        e->raw_psb_struct = ssbo_struct(e, 1);
        e->raw_psb_ptr = bsc_t_ptr(&e->b, SpvStorageClassPhysicalStorageBuffer, e->raw_psb_struct);
    }
    h->ptr = bitcast(e, e->raw_psb_ptr, addr);
    return h;
}

static void nonuniform(Emit *e, const Handle *h, uint32_t id)
{
    if (h->nonuniform) bsc_spv_decorate0(&e->b, id, SpvDecorationNonUniform);
}

/* pointer to `ptr_elem` inside the handle's descriptor: var[index] (or the single variable), then `more` indices */
static uint32_t desc_ptr(Emit *e, const Handle *h, uint32_t var_elem, SpvStorageClass sc, uint32_t ptr_elem,
                         const uint32_t *more, uint32_t nmore)
{
    const int single = h->index == BSC_NONE;
    const uint32_t var = heap_var(e, h->set, h->binding, var_elem, sc, single ? 1 : h->count);
    uint32_t ci[8], n = 0;
    if (!single) ci[n++] = h->index;
    for (uint32_t i = 0; i < nmore && n < 8; ++i) ci[n++] = more[i];
    if (!n) return var;
    const uint32_t p = chain(e, bsc_t_ptr(&e->b, sc, ptr_elem), var, ci, n);
    if (!single) nonuniform(e, h, p);
    return p;
}

/* the loaded image (depth: the comparison view) */
static uint32_t handle_image(Emit *e, const Handle *h, int depth, uint32_t *type_out)
{
    if (h->mode != H_IMAGE) return efail(e, "handle is not an image");
    if (!depth && h->img) { if (type_out) *type_out = h->img_type; return h->img; }
    const uint32_t it = image_type(e, h->res, h->uav, depth);
    if (type_out) *type_out = it;
    const uint32_t p = desc_ptr(e, h, it, SpvStorageClassUniformConstant, it, NULL, 0);
    if (h->uav) heap_mark(e, heap_var(e, h->set, h->binding, it, SpvStorageClassUniformConstant, h->index == BSC_NONE ? 1 : h->count), 1, depth);
    const uint32_t img = load(e, it, p);
    nonuniform(e, h, img);
    if (h->nonuniform) {
        bsc_spv_cap(&e->b, h->uav ? (h->res->kind == BSC_RK_TYPEDBUFFER ? SpvCapabilityStorageTexelBufferArrayNonUniformIndexing
                                                                       : SpvCapabilityStorageImageArrayNonUniformIndexing)
                                  : (h->res->kind == BSC_RK_TYPEDBUFFER ? SpvCapabilityUniformTexelBufferArrayNonUniformIndexing
                                                                        : SpvCapabilitySampledImageArrayNonUniformIndexing));
    }
    return img;
}

static uint32_t handle_image_ptr(Emit *e, const Handle *h)
{
    int is_int, is_signed;
    res_sampled_type(e, h->res, &is_int, &is_signed);
    const uint32_t it = image_type_fmt(e, h->res, h->uav, 0, is_signed ? SpvImageFormatR32i : SpvImageFormatR32ui);
    const uint32_t p = desc_ptr(e, h, it, SpvStorageClassUniformConstant, it, NULL, 0);
    heap_mark(e, heap_var(e, h->set, h->binding, it, SpvStorageClassUniformConstant, h->index == BSC_NONE ? 1 : h->count), 1, 1);
    return p;                                            /* (atomics read and write) */
}

static uint32_t handle_sampler(Emit *e, const Handle *h)
{
    if (h->mode != H_SAMPLER) return efail(e, "handle is not a sampler");
    if (h->smp) return h->smp;
    const uint32_t st = bsc_t_sampler(&e->b);
    if (h->index == BSC_NONE) {
        const uint32_t var = heap_var(e, h->set, h->binding, st, SpvStorageClassUniformConstant, 1);
        return load(e, st, var);
    }
    const uint32_t p = desc_ptr(e, h, st, SpvStorageClassUniformConstant, st, NULL, 0);
    const uint32_t s = load(e, st, p);
    nonuniform(e, h, s);
    if (h->nonuniform) bsc_spv_cap(&e->b, SpvCapabilitySampledImageArrayNonUniformIndexing);
    return s;
}

/* pointer to 32-bit word `word_index` of a raw/structured buffer handle */
static uint32_t raw_word_ptr(Emit *e, const Handle *h, uint32_t word_index)
{
    if (h->mode == H_BDA_RAW) {
        const uint32_t ci[2] = { cu(e, 0), word_index };
        return chain(e, bsc_t_ptr(&e->b, SpvStorageClassPhysicalStorageBuffer, e->t_u32), h->ptr, ci, 2);
    }
    if (h->mode != H_SSBO) return efail(e, "handle is not a raw buffer");
    const uint32_t s = ssbo_type(e, h->uav);
    const uint32_t ci[2] = { cu(e, 0), word_index };
    const uint32_t p = desc_ptr(e, h, s, SpvStorageClassStorageBuffer, e->t_u32, ci, 2);
    if (h->nonuniform) bsc_spv_cap(&e->b, SpvCapabilityStorageBufferArrayNonUniformIndexing);
    return p;
}

/* The SSBO heap aligns each descriptor down to ssbo_alignment and passes the remainder in the metadata. D3D views
 * are aligned (raw: 16 bytes; structured: the stride's lowest set bit), so when that alignment is a multiple of
 * ssbo_alignment the remainder is always 0 and is not added (dxil-spirv's rule). */
static int view_offset_zero(Emit *e, const Handle *h)
{
    if (h->mode != H_SSBO) return 1;
    const uint32_t a = e->rl->ssbo_alignment ? e->rl->ssbo_alignment : 16;
    const uint32_t st = h->res->stride;
    const uint32_t va = h->res->kind == BSC_RK_STRUCTUREDBUFFER ? (st ? (st & (0u - st)) : 0) : 16;
    return va && va % a == 0;
}

/* provable power-of-two alignment (1..64) of a 32-bit integer value */
static uint32_t known_align(Emit *e, uint32_t vid, int depth)
{
    if (vid >= BSC_SYN_BASE) return 1;
    const BscValue *v = bsc_value(e->m, e->f, vid);
    if (!v) return 1;
    if (v->kind == BSC_V_INT || v->kind == BSC_V_NULL) {
        const uint32_t c = v->kind == BSC_V_INT ? (uint32_t)v->bits : 0;
        if (!c) return 64;
        const uint32_t a = c & (0u - c);
        return a > 64 ? 64 : a;
    }
    if (v->kind != BSC_V_INST || depth > 12 || v->inst >= e->f->inst_count) return 1;
    const BscInst *in = &e->f->insts[v->inst];
    if (in->op != BSC_I_BINOP || in->count < 2) return 1;
    const uint32_t a = known_align(e, in->ops[0], depth + 1), b = known_align(e, in->ops[1], depth + 1);
    uint64_t c;
    switch (in->sub) {
    case BSC_BIN_ADD: case BSC_BIN_SUB: case BSC_BIN_OR: case BSC_BIN_XOR: return a < b ? a : b;
    case BSC_BIN_AND: return a > b ? a : b;              /* the result's bits are a subset of each operand's */
    case BSC_BIN_MUL: { const uint64_t m = (uint64_t)a * b; return m > 64 ? 64 : (uint32_t)m; }
    case BSC_BIN_SHL:
        if (!const_int(e, in->ops[1], &c) || (c & 31) > 6) return const_int(e, in->ops[1], &c) ? 64 : a;
        { const uint64_t m = (uint64_t)a << (c & 31); return m > 64 ? 64 : (uint32_t)m; }
    default: return 1;
    }
}

/* provable byte alignment of a raw/structured access address (before the view offset) */
static uint32_t raw_align(Emit *e, const Handle *h, uint32_t index_vid, uint32_t offset_vid)
{
    if (h->res->kind != BSC_RK_STRUCTUREDBUFFER) return known_align(e, index_vid, 0);
    const uint32_t st = h->res->stride;
    uint64_t ia = (uint64_t)known_align(e, index_vid, 0) * (st ? (st & (0u - st)) : 1);
    if (ia > 64) ia = 64;
    const uint32_t oa = is_undef(e, offset_vid) ? 64 : known_align(e, offset_vid, 0);
    return (uint32_t)ia < oa ? (uint32_t)ia : oa;
}

/* byte address of a raw (offset) / structured (index * stride + offset) access, view offset included */
static uint32_t raw_address(Emit *e, const Handle *h, uint32_t index_vid, uint32_t offset_vid)
{
    uint32_t addr;
    if (h->res->kind == BSC_RK_STRUCTUREDBUFFER) {
        addr = op2(e, SpvOpIMul, e->t_u32, get(e, index_vid), cu(e, h->res->stride));
        if (!is_undef(e, offset_vid)) {
            uint64_t c;
            if (!const_int(e, offset_vid, &c) || c) addr = op2(e, SpvOpIAdd, e->t_u32, addr, get(e, offset_vid));
        }
    } else {
        addr = get(e, index_vid);
    }
    if (h->mode == H_SSBO && !view_offset_zero(e, h)) addr = op2(e, SpvOpIAdd, e->t_u32, addr, h->meta_off);
    return addr;
}

static uint32_t raw_elem_ptr(Emit *e, const Handle *h, uint32_t index, uint32_t et, uint32_t bytes);
/* pointer to 16-bit element `index` (byte address / 2) of an SSBO-heap raw buffer (native 16-bit loads/stores) */
static uint32_t raw_u16_ptr(Emit *e, const Handle *h, uint32_t index) { return raw_elem_ptr(e, h, index, t_u16(e), 2); }
/* pointer to element `index` (byte address / bytes) of an `et` view of an SSBO-heap raw buffer */
static uint32_t raw_elem_ptr(Emit *e, const Handle *h, uint32_t index, uint32_t et, uint32_t bytes)
{
    const uint32_t key = 0x7ffd0000u | (bytes << 4) | (h->uav ? 2u : 1u);
    uint32_t s = 0;
    for (uint32_t i = 0; i < e->heap_count; ++i)
        if (e->heap[i].set == 0xffffffffu && e->heap[i].binding == key) s = e->heap[i].var;
    if (!s) {
        const uint32_t arr = bsc_t_rtarray(&e->b, et);
        decorate_once(e, arr, SpvDecorationArrayStride, bytes);
        s = bsc_t_struct(&e->b, &arr, 1);
        bsc_spv_decorate0(&e->b, s, SpvDecorationBlock);
        bsc_spv_member_decorate1(&e->b, s, 0, SpvDecorationOffset, 0);
        if (!h->uav) {
            const uint32_t w[3] = { s, 0, SpvDecorationNonWritable };
            bsc_spv_words(&e->b.annot, SpvOpMemberDecorate, w, 3);
        }
        if (e->heap_count < 64) {
            HeapVar *hv = &e->heap[e->heap_count++];
            hv->set = 0xffffffffu; hv->binding = key; hv->var = s; hv->elem = 0; hv->sc = 0;
        }
    }
    if (bytes == 2) bsc_spv_cap(&e->b, SpvCapabilityStorageBuffer16BitAccess);
    const uint32_t ci[2] = { cu(e, 0), index };
    const uint32_t p = desc_ptr(e, h, s, SpvStorageClassStorageBuffer, et, ci, 2);
    if (h->nonuniform) bsc_spv_cap(&e->b, SpvCapabilityStorageBufferArrayNonUniformIndexing);
    return p;
}

static int is16_type(const Emit *e, uint32_t t)
{
    const BscType *x = mty(e, t);
    if (x && x->kind == BSC_TY_VECTOR) x = mty(e, x->elem);
    return e->native16 && x && (x->kind == BSC_TY_HALF || (x->kind == BSC_TY_INT && x->width == 16));
}

/* pointer to element `index` of the uvec`n` view of an SSBO-heap raw buffer */
static uint32_t raw_vec_ptr(Emit *e, const Handle *h, uint32_t n, uint32_t index)
{
    const uint32_t s = ssbo_type_n(e, h->uav, n);
    const uint32_t vt = bsc_t_vec(&e->b, e->t_u32, n);
    const uint32_t ci[2] = { cu(e, 0), index };
    const uint32_t p = desc_ptr(e, h, s, SpvStorageClassStorageBuffer, vt, ci, 2);
    if (h->nonuniform) bsc_spv_cap(&e->b, SpvCapabilityStorageBufferArrayNonUniformIndexing);
    return p;
}

static int emit_inst(Emit *e, const BscInst *in);
static uint32_t member_type(Emit *e, uint32_t struct_type, uint32_t i);

/* SSA repair: a handle / pointer re-created in the current block (same instruction, operands as seen here) */
static EVal *remat(Emit *e, uint32_t vid)
{
    for (uint32_t i = 0; i < e->remat_count; ++i)
        if (e->remat_cache[i].block == e->cur_block && e->remat_cache[i].vid == vid) return &e->remat_cache[i].v;
    const BscValue *bv = bsc_value(e->m, e->f, vid);
    if (!bv || bv->kind != BSC_V_INST || bv->inst >= e->f->inst_count) { efail(e, "rematerialize %u", vid); return NULL; }
    EVal *v = eval(e, vid);
    const EVal saved = *v;
    memset(v, 0, sizeof(*v));
    const int ok = emit_inst(e, &e->f->insts[bv->inst]);
    const EVal made = *v;
    *v = saved;
    if (!ok) return NULL;
    /* (the nested re-creations above may have added entries: grow after them; pointers handed out earlier stay valid
     * because old blocks are not freed: they live in the arena) */
    if (e->remat_count == e->remat_cap) {
        const uint32_t cap = e->remat_cap ? e->remat_cap * 2 : 64;
        struct RematEntry *n = bsc_alloc(e->arena, cap * sizeof(*n));
        if (!n) { efail(e, "out of memory"); return NULL; }
        if (e->remat_count) memcpy(n, e->remat_cache, e->remat_count * sizeof(*n));
        e->remat_cache = n;
        e->remat_cap = cap;
    }
    e->remat_cache[e->remat_count].block = e->cur_block;
    e->remat_cache[e->remat_count].vid = vid;
    e->remat_cache[e->remat_count].v = made;
    return &e->remat_cache[e->remat_count++].v;
}

/* component i of a struct (multi-value) result, through SSA-repair renames, synthetic struct phis and undef */
static uint32_t get_comp(Emit *e, uint32_t vid, uint32_t i, uint32_t struct_type)
{
    if (e->cfg->nren && !e->no_rename && vid < BSC_SYN_BASE) vid = bsc_cfg_rename(e->cfg, e->cur_block, vid);
    const uint32_t mt = member_type(e, struct_type, i);
    if (flat_load_here(e, vid)) return load(e, mt, flat_var(e, vid, i, mt));
    const BscType *st = mty(e, struct_type);
    const uint32_t n = st ? st->count : 0;
    if (vid >= BSC_SYN_UNDEF) return bsc_undef(&e->b, mt);
    if (vid >= BSC_SYN_BASE) {
        const uint32_t k = vid - BSC_SYN_BASE;
        if (k >= e->syn_count || i >= n) return efail(e, "bad synthetic struct value");
        if (!e->syn_multi[k]) {
            e->syn_multi[k] = bsc_alloc(e->arena, (n + 1) * sizeof(uint32_t));
            if (!e->syn_multi[k]) return efail(e, "out of memory");
            for (uint32_t j = 0; j < n; ++j) e->syn_multi[k][j] = bsc_spv_id(&e->b);
        }
        return e->syn_multi[k][i];
    }
    EVal *x = eval(e, vid);
    if (!x) return efail(e, "struct value %u", vid);
    if (x->kind == EV_NONE && i < n && n <= 8) {   /* not defined yet: hand out ids, set_multi fills them */
        x->kind = EV_MULTI; x->reserved = 1; x->ncomps = n;
        for (uint32_t j = 0; j < n; ++j) x->comps[j] = bsc_spv_id(&e->b);
    }
    if (x->kind != EV_MULTI || i >= x->ncomps) return efail(e, "struct value %u component %u", vid, i);
    return x->comps[i];
}

static Handle *get_handle(Emit *e, uint32_t vid)
{
    if ((e->cfg->nremat && vid < BSC_SYN_BASE && bsc_cfg_remat(e->cfg, e->cur_block, vid)) || flat_remat_here(e, vid)) {
        EVal *r = remat(e, vid);
        if (!r || r->kind != EV_HANDLE || !r->h) { efail(e, "rematerialized handle"); return NULL; }
        return r->h;
    }
    EVal *v = vid < BSC_SYN_BASE ? eval(e, vid) : NULL;
    if (!v || v->kind != EV_HANDLE || !v->h) { efail(e, "not a resource handle"); return NULL; }
    return v->h;
}

/* ---- struct results (ResRet / CBufRet / Dimensions) ---- */
static uint32_t member_type(Emit *e, uint32_t struct_type, uint32_t i)
{
    const BscType *t = mty(e, struct_type);
    if (!t || t->kind != BSC_TY_STRUCT || i >= t->count) return e->t_u32;
    return ty(e, t->members[i]);
}

static void set_multi(Emit *e, const BscInst *in, const uint32_t *comps, uint32_t n)
{
    if (in->value == BSC_NONE) return;
    EVal *v = eval(e, in->value);
    if (v->kind == EV_MULTI && v->reserved) {   /* referenced earlier (repair phis): copy into the handed-out ids */
        for (uint32_t i = 0; i < n && i < v->ncomps; ++i) {
            op1(e, SpvOpCopyObject, member_type(e, in->type, i), comps[i]);
            e->code.w[e->code.n - 2] = v->comps[i];
        }
        v->reserved = 0;
        return;
    }
    v->kind = EV_MULTI;
    v->ncomps = n;
    for (uint32_t i = 0; i < n && i < 8; ++i) v->comps[i] = comps[i];
    if (flat_local(e, in->value) && e->dmt[in->value - e->f->value_base])
        for (uint32_t i = 0; i < n && i < 8; ++i) {
            const uint32_t mt = member_type(e, in->type, i);
            store(e, flat_var(e, in->value, i, mt), comps[i]);
        }
}

static uint32_t used_mask(Emit *e, const BscInst *in)
{
    return in->value == BSC_NONE ? 0 : e->usage[in->value - e->f->value_base];
}

/* scalar type of a struct result's components (module type of member 0) */
static uint32_t multi_elem_type(Emit *e, const BscInst *in)
{
    const BscType *t = mty(e, in->type);
    if (!t || t->kind != BSC_TY_STRUCT || !t->count) return BSC_NONE;
    return t->members[0];
}

static void split_vec4(Emit *e, const BscInst *in, uint32_t vec, uint32_t vec_type, uint32_t ncomp)
{
    const uint32_t et = multi_elem_type(e, in);
    const uint32_t want = et == BSC_NONE ? e->t_f32 : ty(e, et);
    const uint32_t mask = used_mask(e, in);
    uint32_t comps[8] = { 0 };
    uint32_t scalar = vec_type == e->t_v4f32 ? e->t_f32 : vec_type == e->t_v4i32 ? e->t_i32 : e->t_u32;
    for (uint32_t i = 0; i < ncomp && i < 4; ++i) {
        if (!(mask & (1u << i))) { comps[i] = bsc_undef(&e->b, want); continue; }
        uint32_t c = ncomp == 1 ? vec : op2(e, SpvOpCompositeExtract, scalar, vec, i);
        if (ncomp != 1) e->code.w[e->code.n - 1] = i;
        if (scalar != want) c = conv(e, c, scalar, want, scalar == e->t_i32);
        comps[i] = c;
    }
    for (uint32_t i = ncomp; i < 4; ++i) comps[i] = bsc_undef(&e->b, want);
    comps[4] = cu(e, 0);   /* status: CheckAccessFullyMapped -> fully mapped */
    set_multi(e, in, comps, 5);
}

static uint32_t value_as(Emit *e, uint32_t vid, uint32_t want);
/* a 64-bit texel read: x of the uint64 vector, returned as two 32-bit halves in components 0 and 1 */
static void split_u64(Emit *e, const BscInst *in, uint32_t vec)
{
    const uint32_t et = multi_elem_type(e, in);
    const uint32_t want = et == BSC_NONE ? e->t_u32 : ty(e, et);
    const uint32_t x = op2(e, SpvOpCompositeExtract, e->t_u64, vec, 0);
    const uint32_t pair = bitcast(e, e->t_v2u32, x);
    uint32_t comps[8] = { 0 };
    for (uint32_t i = 0; i < 4; ++i) {
        uint32_t c = i < 2 ? op2(e, SpvOpCompositeExtract, e->t_u32, pair, i) : cu(e, 0);
        if (want != e->t_u32) c = conv(e, c, e->t_u32, want, 0);
        comps[i] = c;
    }
    comps[4] = cu(e, 0);
    set_multi(e, in, comps, 5);
}

/* the uint64 vector to write for a 64-bit texel given as two 32-bit halves (DXIL value operands at `first`) */
static uint32_t join_u64(Emit *e, const BscInst *in, uint32_t first)
{
    const uint32_t h[2] = { is_undef(e, in->ops[2 + first]) ? cu(e, 0) : value_as(e, in->ops[2 + first], e->t_u32),
                            is_undef(e, in->ops[3 + first]) ? cu(e, 0) : value_as(e, in->ops[3 + first], e->t_u32) };
    const uint32_t x = bitcast(e, e->t_u64, op(e, SpvOpCompositeConstruct, e->t_v2u32, h, 2));
    const uint32_t z = bsc_c_null(&e->b, e->t_u64);
    const uint32_t c[4] = { x, z, z, z };
    return op(e, SpvOpCompositeConstruct, bsc_t_vec(&e->b, e->t_u64, 4), c, 4);
}

/* ---- DXIL operations ---- */
#define ARG(k) (in->ops[2 + (k)])

static uint32_t call_ret_type(Emit *e, const BscInst *in) { (void)e; return in->type; }

static uint32_t value_as(Emit *e, uint32_t vid, uint32_t want)
{
    const uint32_t id = get(e, vid);
    const uint32_t have = ty(e, vtype(e, vid));
    return have == want ? id : conv(e, id, have, want, want == e->t_i32);
}

static int image_coord(Emit *e, const BscInst *in, uint32_t first, uint32_t count, uint32_t comp_type, uint32_t *out)
{
    if (count == 1) { *out = value_as(e, ARG(first), comp_type); return 1; }
    uint32_t c[4];
    for (uint32_t i = 0; i < count; ++i) c[i] = value_as(e, ARG(first + i), comp_type);
    *out = op(e, SpvOpCompositeConstruct, bsc_t_vec(&e->b, comp_type, count), c, count);
    return 1;
}

/* constant offsets: 0 when none (all zero / undef); fails for non-constant offsets */
static uint32_t const_offsets(Emit *e, const BscInst *in, uint32_t first, uint32_t count)
{
    int32_t v[3] = { 0, 0, 0 };
    int any = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t c;
        if (is_undef(e, ARG(first + i))) continue;
        if (!const_int(e, ARG(first + i), &c)) { efail(e, "non-constant texel offset"); return 0; }
        v[i] = (int32_t)(uint32_t)c;
        if (v[i]) any = 1;
    }
    if (!any) return 0;
    if (count == 1) return bsc_spv_typed_op(&e->b, SpvOpConstant, e->t_i32, (const uint32_t *)&v[0], 1);
    uint32_t ids[3];
    for (uint32_t i = 0; i < count; ++i) ids[i] = bsc_spv_typed_op(&e->b, SpvOpConstant, e->t_i32, (const uint32_t *)&v[i], 1);
    return bsc_c_composite(&e->b, bsc_t_vec(&e->b, e->t_i32, count), ids, count);
}

static int offset_count(uint32_t kind)
{
    switch (kind) {
    case BSC_RK_TEX1D: case BSC_RK_TEX1DARRAY: return 1;
    case BSC_RK_TEX3D: return 3;
    case BSC_RK_TEXCUBE: case BSC_RK_TEXCUBEARRAY: return 0;
    default: return 2;
    }
}

static uint32_t result_vec_type(Emit *e, const BscResource *r)
{
    int is_int, is_signed;
    const uint32_t st = res_sampled_type(e, r, &is_int, &is_signed);
    return bsc_t_vec(&e->b, st, 4);
}

static int emit_sample(Emit *e, const BscInst *in, int dxop)
{
    Handle *h = get_handle(e, ARG(0));
    Handle *sh = get_handle(e, ARG(1));
    if (!h || !sh) return 0;
    const int cmp = dxop == 64 || dxop == 65 || dxop == 74;
    uint32_t it = 0;
    const uint32_t img = handle_image(e, h, cmp, &it);
    const uint32_t smp = handle_sampler(e, sh);
    const uint32_t si = op2(e, SpvOpSampledImage, bsc_t_sampled_image(&e->b, it), img, smp);
    nonuniform(e, h, si);
    const uint32_t nc = coord_count(h->res->kind, 1);
    uint32_t coord;
    image_coord(e, in, 2, nc, e->t_f32, &coord);
    const uint32_t vt = result_vec_type(e, h->res);
    uint32_t w[16], n = 0, mask = 0, extra[8], ne = 0;
    w[n++] = si;
    w[n++] = coord;
    const uint32_t noff = (uint32_t)offset_count(h->res->kind);
    uint32_t offs = 0;
    if (dxop != 73 && dxop != 74) offs = noff ? const_offsets(e, in, 6, noff) : 0;
    if (e->failed) return 0;
    uint32_t res = 0;
    switch (dxop) {
    case 60: case 61: {          /* sample(srv, s, c0-3, o0-2, [bias], clamp) */
        const uint32_t clamp_arg = dxop == 60 ? 9 : 10;
        if (dxop == 61) { mask |= SpvImageOperandsBiasMask; extra[ne++] = get(e, ARG(9)); }
        if (offs) { mask |= SpvImageOperandsConstOffsetMask; extra[ne++] = offs; }
        if (!is_undef(e, ARG(clamp_arg))) {
            mask |= SpvImageOperandsMinLodMask;
            extra[ne++] = get(e, ARG(clamp_arg));
            bsc_spv_cap(&e->b, SpvCapabilityMinLod);
        }
        if (mask) { w[n++] = mask; for (uint32_t i = 0; i < ne; ++i) w[n++] = extra[i]; }
        res = op(e, SpvOpImageSampleImplicitLod, vt, w + 0, n);
        break;
    }
    case 62:                     /* sampleLevel(..., lod) */
        mask = SpvImageOperandsLodMask;
        extra[ne++] = get(e, ARG(9));
        if (offs) { mask |= SpvImageOperandsConstOffsetMask; extra[ne++] = offs; }
        w[n++] = mask; for (uint32_t i = 0; i < ne; ++i) w[n++] = extra[i];
        res = op(e, SpvOpImageSampleExplicitLod, vt, w, n);
        break;
    case 63: {                   /* sampleGrad(..., ddx0-2, ddy0-2, clamp) */
        const uint32_t gc = coord_count(h->res->kind, 0);
        uint32_t dx, dy;
        image_coord(e, in, 9, gc, e->t_f32, &dx);
        image_coord(e, in, 12, gc, e->t_f32, &dy);
        mask = SpvImageOperandsGradMask;
        extra[ne++] = dx;
        extra[ne++] = dy;
        if (offs) { mask |= SpvImageOperandsConstOffsetMask; extra[ne++] = offs; }
        if (!is_undef(e, ARG(15))) {
            mask |= SpvImageOperandsMinLodMask;
            extra[ne++] = get(e, ARG(15));
            bsc_spv_cap(&e->b, SpvCapabilityMinLod);
        }
        w[n++] = mask; for (uint32_t i = 0; i < ne; ++i) w[n++] = extra[i];
        res = op(e, SpvOpImageSampleExplicitLod, vt, w, n);
        break;
    }
    case 64: case 65: {          /* sampleCmp(..., compare, clamp) / sampleCmpLevelZero(..., compare) */
        w[n++] = get(e, ARG(9));
        if (dxop == 65) { mask |= SpvImageOperandsLodMask; extra[ne++] = cf(e, 0); }
        if (offs) { mask |= SpvImageOperandsConstOffsetMask; extra[ne++] = offs; }
        if (dxop == 64 && !is_undef(e, ARG(10))) {
            mask |= SpvImageOperandsMinLodMask;
            extra[ne++] = get(e, ARG(10));
            bsc_spv_cap(&e->b, SpvCapabilityMinLod);
        }
        if (mask) { w[n++] = mask; for (uint32_t i = 0; i < ne; ++i) w[n++] = extra[i]; }
        res = op(e, dxop == 65 ? SpvOpImageSampleDrefExplicitLod : SpvOpImageSampleDrefImplicitLod, e->t_f32, w, n);
        nonuniform(e, h, res);
        split_vec4(e, in, res, e->t_f32, 1);
        return !e->failed;
    }
    case 73: case 74: {          /* textureGather(srv, s, c0-3, o0, o1, channel[, compare]) */
        if (dxop == 74) w[n++] = get(e, ARG(9));
        else {
            uint64_t ch = 0;
            if (!const_int(e, ARG(8), &ch)) return efail(e, "gather channel");
            w[n++] = cu(e, (uint32_t)ch);
        }
        uint32_t o = 0;
        if (h->res->kind != BSC_RK_TEXCUBE && h->res->kind != BSC_RK_TEXCUBEARRAY) {
            int dyn = 0;
            for (int i = 0; i < 2; ++i) {
                uint64_t c;
                if (!is_undef(e, ARG(6 + i)) && !const_int(e, ARG(6 + i), &c)) dyn = 1;
            }
            if (dyn) {
                uint32_t ov;
                image_coord(e, in, 6, 2, e->t_u32, &ov);
                o = bitcast(e, bsc_t_vec(&e->b, e->t_i32, 2), ov);
                bsc_spv_cap(&e->b, SpvCapabilityImageGatherExtended);
                w[n++] = SpvImageOperandsOffsetMask;
                w[n++] = o;
            } else if ((o = const_offsets(e, in, 6, 2))) {
                w[n++] = SpvImageOperandsConstOffsetMask;
                w[n++] = o;
            }
        }
        res = op(e, dxop == 74 ? SpvOpImageDrefGather : SpvOpImageGather, vt, w, n);
        break;
    }
    default:
        return efail(e, "sample op %d", dxop);
    }
    nonuniform(e, h, res);
    split_vec4(e, in, res, vt, 4);
    return !e->failed;
}

static int emit_texture_load(Emit *e, const BscInst *in)
{
    Handle *h = get_handle(e, ARG(0));
    if (!h) return 0;
    if (is_buffer_kind(h->res->kind)) return efail(e, "textureLoad on a buffer");
    uint32_t it;
    const uint32_t img = handle_image(e, h, 0, &it);
    const uint32_t nc = coord_count(h->res->kind, 1);
    uint32_t coord;
    image_coord(e, in, 2, nc, e->t_u32, &coord);
    if (nc > 1) coord = bitcast(e, bsc_t_vec(&e->b, e->t_i32, nc), coord);
    else coord = bitcast(e, e->t_i32, coord);
    const uint32_t vt = result_vec_type(e, h->res);
    uint32_t w[10], n = 0;
    w[n++] = img;
    w[n++] = coord;
    uint32_t mask = 0, extra[4], ne = 0;
    const int ms = h->res->kind == BSC_RK_TEX2DMS || h->res->kind == BSC_RK_TEX2DMSARRAY;
    if (!h->uav) {
        if (ms) { mask |= SpvImageOperandsSampleMask; }
        else { mask |= SpvImageOperandsLodMask; }
        const uint32_t lod = is_undef(e, ARG(1)) ? cu(e, 0) : get(e, ARG(1));
        const uint32_t offs = const_offsets(e, in, 5, (uint32_t)offset_count(h->res->kind));
        if (e->failed) return 0;
        if (offs) { mask |= SpvImageOperandsConstOffsetMask; }
        extra[ne++] = lod;
        if (offs) extra[ne++] = offs;
        w[n++] = mask;
        for (uint32_t i = 0; i < ne; ++i) w[n++] = extra[i];
        const uint32_t res = op(e, SpvOpImageFetch, vt, w, n);
        nonuniform(e, h, res);
        split_vec4(e, in, res, vt, 4);
    } else {
        if (ms) { w[n++] = SpvImageOperandsSampleMask; w[n++] = get(e, ARG(1)); }
        const uint32_t res = op(e, SpvOpImageRead, vt, w, n);
        nonuniform(e, h, res);
        if (e->t_u64 && vt == bsc_t_vec(&e->b, e->t_u64, 4)) split_u64(e, in, res);
        else split_vec4(e, in, res, vt, 4);
    }
    return !e->failed;
}

static int emit_texture_store(Emit *e, const BscInst *in)
{
    Handle *h = get_handle(e, ARG(0));
    if (!h) return 0;
    if (!h->uav || h->res->kind == BSC_RK_TEX2DMS || h->res->kind == BSC_RK_TEX2DMSARRAY) return efail(e, "textureStore target");
    uint32_t it;
    const uint32_t img = handle_image(e, h, 0, &it);
    const uint32_t nc = coord_count(h->res->kind, 1);
    uint32_t coord;
    image_coord(e, in, 1, nc, e->t_u32, &coord);
    coord = bitcast(e, nc > 1 ? bsc_t_vec(&e->b, e->t_i32, nc) : e->t_i32, coord);
    const uint32_t vt = result_vec_type(e, h->res);
    if (e->t_u64 && vt == bsc_t_vec(&e->b, e->t_u64, 4)) {
        const uint32_t w[3] = { img, coord, join_u64(e, in, 4) };
        opv(e, SpvOpImageWrite, w, 3);
        return !e->failed;
    }
    const uint32_t st = vt == e->t_v4f32 ? e->t_f32 : vt == e->t_v4i32 ? e->t_i32 : e->t_u32;
    uint32_t c[4];
    for (int i = 0; i < 4; ++i) c[i] = is_undef(e, ARG(4 + i)) ? bsc_c_null(&e->b, st) : value_as(e, ARG(4 + i), st);
    const uint32_t v = op(e, SpvOpCompositeConstruct, vt, c, 4);
    const uint32_t w[3] = { img, coord, v };
    opv(e, SpvOpImageWrite, w, 3);
    return !e->failed;
}

static int emit_buffer_load(Emit *e, const BscInst *in)
{
    Handle *h = get_handle(e, ARG(0));
    if (!h) return 0;
    if (h->res->kind == BSC_RK_TYPEDBUFFER) {
        uint32_t it;
        const uint32_t img = handle_image(e, h, 0, &it);
        const uint32_t coord = bitcast(e, e->t_i32, get(e, ARG(1)));
        const uint32_t vt = result_vec_type(e, h->res);
        const uint32_t w[2] = { img, coord };
        const uint32_t res = op(e, h->uav ? SpvOpImageRead : SpvOpImageFetch, vt, w, 2);
        nonuniform(e, h, res);
        split_vec4(e, in, res, vt, 4);
        return !e->failed;
    }
    if (!is_raw_kind(h->res->kind)) return efail(e, "bufferLoad kind %u", h->res->kind);
    const uint32_t et = multi_elem_type(e, in);
    if (et != BSC_NONE && is16_type(e, et)) {   /* native 16-bit: 2-byte elements through a uint16 view */
        if (h->mode != H_SSBO) return efail(e, "16-bit load from a root buffer");
        const uint32_t want = ty(e, et);
        const uint32_t mask = used_mask(e, in);
        const uint32_t idx = op2(e, SpvOpShiftRightLogical, e->t_u32, raw_address(e, h, ARG(1), ARG(2)), cu(e, 1));
        uint32_t comps[5];
        for (uint32_t i = 0; i < 4; ++i) {
            if (!(mask & (1u << i))) { comps[i] = bsc_undef(&e->b, want); continue; }
            const uint32_t ix = i ? op2(e, SpvOpIAdd, e->t_u32, idx, cu(e, i)) : idx;
            const uint32_t v = load(e, t_u16(e), raw_u16_ptr(e, h, ix));
            nonuniform(e, h, v);
            comps[i] = want == e->t_u16_ ? v : bitcast(e, want, v);
        }
        comps[4] = cu(e, 0);
        set_multi(e, in, comps, 5);
        return !e->failed;
    }
    if (et == BSC_NONE || int_width(e, et) == 16) return efail(e, "16-bit raw load");
    const int wide = int_width(e, et) == 64 || (mty(e, et) && mty(e, et)->kind == BSC_TY_DOUBLE);
    const uint32_t want = ty(e, et);
    const uint32_t addr = raw_address(e, h, ARG(1), ARG(2));
    const uint32_t mask = used_mask(e, in);
    /* Aligned accesses read uvec4 / uvec2 elements of a vector view (one wide load instead of several scalar ones:
     * RE8's G-buffer pixel shaders were twice as slow with scalar loads). Only with no view offset, whose remainder
     * would break the alignment. */
    const uint32_t align = h->mode == H_SSBO && view_offset_zero(e, h) ? raw_align(e, h, ARG(1), ARG(2)) : 4;
    uint32_t last = 0;
    for (uint32_t i = 0; i < 4; ++i) if (mask & (1u << i)) last = i + 1;
    const uint32_t nwords = last * (wide ? 2u : 1u);
    if (align >= 8 && nwords >= 2) {
        uint32_t words[8] = { 0 };
        const uint32_t vn = align >= 16 && nwords >= 3 ? 4 : 2;
        const uint32_t vidx = op2(e, SpvOpShiftRightLogical, e->t_u32, addr, cu(e, vn == 4 ? 4 : 3));
        for (uint32_t base = 0; base < nwords; base += vn) {
            const uint32_t ix = base ? op2(e, SpvOpIAdd, e->t_u32, vidx, cu(e, base / vn)) : vidx;
            const uint32_t vv = load(e, bsc_t_vec(&e->b, e->t_u32, vn), raw_vec_ptr(e, h, vn, ix));
            nonuniform(e, h, vv);
            for (uint32_t k = 0; k < vn && base + k < nwords; ++k) {
                words[base + k] = op2(e, SpvOpCompositeExtract, e->t_u32, vv, 0);
                e->code.w[e->code.n - 1] = k;
            }
        }
        uint32_t comps[5];
        for (uint32_t i = 0; i < 4; ++i) {
            if (!(mask & (1u << i))) { comps[i] = bsc_undef(&e->b, want); continue; }
            if (wide) {
                const uint32_t pair[2] = { words[2 * i], words[2 * i + 1] };
                comps[i] = bitcast(e, want, op(e, SpvOpCompositeConstruct, bsc_t_vec(&e->b, e->t_u32, 2), pair, 2));
            } else {
                comps[i] = want == e->t_u32 ? words[i] : bitcast(e, want, words[i]);
            }
        }
        comps[4] = cu(e, 0);
        set_multi(e, in, comps, 5);
        return !e->failed;
    }
    const uint32_t word = op2(e, SpvOpShiftRightLogical, e->t_u32, addr, cu(e, 2));
    uint32_t comps[5];
    for (uint32_t i = 0; i < 4; ++i) {
        if (!(mask & (1u << i))) { comps[i] = bsc_undef(&e->b, want); continue; }
        uint32_t v[2];
        for (uint32_t half = 0; half < (wide ? 2u : 1u); ++half) {   /* 64-bit components take two words */
            const uint32_t k = wide ? 2 * i + half : i;
            const uint32_t wi = k ? op2(e, SpvOpIAdd, e->t_u32, word, cu(e, k)) : word;
            if (h->mode == H_BDA_RAW) {
                const uint32_t p = raw_word_ptr(e, h, wi);
                const uint32_t lw[4] = { p, SpvMemoryAccessAlignedMask, 4 };
                v[half] = op(e, SpvOpLoad, e->t_u32, lw, 3);
            } else {
                v[half] = load(e, e->t_u32, raw_word_ptr(e, h, wi));
            }
            nonuniform(e, h, v[half]);
        }
        if (wide) comps[i] = bitcast(e, want, op(e, SpvOpCompositeConstruct, bsc_t_vec(&e->b, e->t_u32, 2), v, 2));
        else comps[i] = want == e->t_u32 ? v[0] : bitcast(e, want, v[0]);
    }
    comps[4] = cu(e, 0);
    set_multi(e, in, comps, 5);
    return !e->failed;
}

static int emit_buffer_store(Emit *e, const BscInst *in)
{
    Handle *h = get_handle(e, ARG(0));
    if (!h) return 0;
    uint64_t mask = 0xf;
    if (!const_int(e, ARG(7), &mask)) return efail(e, "store mask");
    if (h->res->kind == BSC_RK_TYPEDBUFFER) {
        uint32_t it;
        const uint32_t img = handle_image(e, h, 0, &it);
        const uint32_t coord = bitcast(e, e->t_i32, get(e, ARG(1)));
        const uint32_t vt = result_vec_type(e, h->res);
        const uint32_t st = vt == e->t_v4f32 ? e->t_f32 : vt == e->t_v4i32 ? e->t_i32 : e->t_u32;
        uint32_t c[4];
        for (int i = 0; i < 4; ++i) c[i] = is_undef(e, ARG(3 + i)) ? bsc_c_null(&e->b, st) : value_as(e, ARG(3 + i), st);
        const uint32_t v = op(e, SpvOpCompositeConstruct, vt, c, 4);
        const uint32_t w[3] = { img, coord, v };
        opv(e, SpvOpImageWrite, w, 3);
        return !e->failed;
    }
    if (!is_raw_kind(h->res->kind)) return efail(e, "bufferStore kind");
    const uint32_t vt = vtype(e, ARG(3));
    if (is16_type(e, vt)) {   /* native 16-bit: 2-byte elements through a uint16 view */
        if (h->mode != H_SSBO) return efail(e, "16-bit store to a root buffer");
        const uint32_t idx = op2(e, SpvOpShiftRightLogical, e->t_u32, raw_address(e, h, ARG(1), ARG(2)), cu(e, 1));
        for (uint32_t i = 0; i < 4; ++i) {
            if (!(mask & (1u << i))) continue;
            const uint32_t ix = i ? op2(e, SpvOpIAdd, e->t_u32, idx, cu(e, i)) : idx;
            store(e, raw_u16_ptr(e, h, ix), value_as(e, ARG(3 + i), t_u16(e)));
        }
        return !e->failed;
    }
    if (int_width(e, vt) == 16) return efail(e, "16-bit raw store");
    const int wide = int_width(e, vt) == 64 || (mty(e, vt) && mty(e, vt)->kind == BSC_TY_DOUBLE);
    const uint32_t addr = raw_address(e, h, ARG(1), ARG(2));
    const uint32_t word = op2(e, SpvOpShiftRightLogical, e->t_u32, addr, cu(e, 2));
    for (uint32_t i = 0; i < 4; ++i) {
        if (!(mask & (1u << i))) continue;
        uint32_t v[2];
        if (wide) {                                        /* 64-bit components take two words */
            const uint32_t pair = bitcast(e, bsc_t_vec(&e->b, e->t_u32, 2), get(e, ARG(3 + i)));
            v[0] = op2(e, SpvOpCompositeExtract, e->t_u32, pair, 0);
            v[1] = op2(e, SpvOpCompositeExtract, e->t_u32, pair, 1);
        } else {
            v[0] = value_as(e, ARG(3 + i), e->t_u32);
        }
        for (uint32_t half = 0; half < (wide ? 2u : 1u); ++half) {
            const uint32_t k = wide ? 2 * i + half : i;
            const uint32_t wi = k ? op2(e, SpvOpIAdd, e->t_u32, word, cu(e, k)) : word;
            const uint32_t p = raw_word_ptr(e, h, wi);
            if (h->mode == H_BDA_RAW) {
                const uint32_t w[4] = { p, v[half], SpvMemoryAccessAlignedMask, 4 };
                opv(e, SpvOpStore, w, 4);
            } else {
                store(e, p, v[half]);
            }
        }
    }
    return !e->failed;
}

static int emit_cbuffer_load(Emit *e, const BscInst *in)
{
    Handle *h = get_handle(e, ARG(0));
    if (!h) return 0;
    const uint32_t et = multi_elem_type(e, in);
    const BscType *ett = mty(e, et);
    /* native 16-bit: CBufRet.f16 / .i16 hold 8 halves of the 16-byte row, two per 32-bit word */
    const int h16 = e->native16 && ett && (ett->kind == BSC_TY_HALF || (ett->kind == BSC_TY_INT && ett->width == 16));
    if (!ett || (!h16 && ((ett->kind == BSC_TY_INT && ett->width != 32) || ett->kind == BSC_TY_DOUBLE ||
                          (ett->kind == BSC_TY_HALF && mty(e, in->type)->count != 4))))
        return efail(e, "cbuffer load of non-32-bit type");
    if (h16 && mty(e, in->type)->count != 8) return efail(e, "16-bit cbuffer load of %u components", mty(e, in->type)->count);
    const uint32_t want = ty(e, et);
    const uint32_t mask = used_mask(e, in);
    const uint32_t ncomp = h16 ? 8 : 4;
    uint32_t comps[9] = { 0 };
    if (h->mode == H_PUSH || h->mode == H_SBT) {
        uint64_t reg = 0;
        if (!const_int(e, ARG(1), &reg)) return efail(e, "dynamic root constant index");
        for (uint32_t i = 0; i < ncomp; ++i) {
            const uint32_t word = (uint32_t)reg * 4 + (h16 ? i >> 1 : i);
            if (!(mask & (1u << i)) || word >= h->words) { comps[i] = bsc_c_null(&e->b, want); continue; }
            uint32_t v = h->mode == H_SBT ? sbt_word(e, h->word, word) : push_load(e, h->word + word, 0);
            if (h16) {
                if (i & 1) v = op2(e, SpvOpShiftRightLogical, e->t_u32, v, cu(e, 16));
                v = op1(e, SpvOpUConvert, t_u16(e), v);
                comps[i] = want == e->t_u16_ ? v : bitcast(e, want, v);
                continue;
            }
            comps[i] = want == e->t_u32 ? v : bitcast(e, want, v);
        }
        set_multi(e, in, comps, ncomp);
        return !e->failed;
    }
    uint32_t vec;
    const uint32_t reg = get(e, ARG(1));
    if (h->mode == H_BDA_CBV) {
        const uint32_t ci[2] = { cu(e, 0), reg };
        const uint32_t p = op(e, SpvOpInBoundsAccessChain, bsc_t_ptr(&e->b, SpvStorageClassPhysicalStorageBuffer, e->t_v4u32),
                              (const uint32_t[]){ h->ptr, ci[0], ci[1] }, 3);
        const uint32_t lw[3] = { p, SpvMemoryAccessAlignedMask, 16 };
        vec = op(e, SpvOpLoad, e->t_v4u32, lw, 3);
    } else if (h->mode == H_UBO_HEAP || h->mode == H_UBO) {
        const uint32_t s = cbv_block(e);
        const uint32_t ci[2] = { cu(e, 0), reg };
        const uint32_t p = desc_ptr(e, h, s, SpvStorageClassUniform, e->t_v4u32, ci, 2);
        vec = load(e, e->t_v4u32, p);
        nonuniform(e, h, vec);
        if (h->nonuniform) bsc_spv_cap(&e->b, SpvCapabilityUniformBufferArrayNonUniformIndexing);
    } else {
        return efail(e, "cbufferLoad on a non-CBV handle");
    }
    for (uint32_t i = 0; i < ncomp; ++i) {
        if (!(mask & (1u << i))) { comps[i] = bsc_undef(&e->b, want); continue; }
        uint32_t c = op2(e, SpvOpCompositeExtract, e->t_u32, vec, 0);
        e->code.w[e->code.n - 1] = h16 ? i >> 1 : i;
        if (h16) {
            if (i & 1) c = op2(e, SpvOpShiftRightLogical, e->t_u32, c, cu(e, 16));
            c = op1(e, SpvOpUConvert, t_u16(e), c);
            comps[i] = want == e->t_u16_ ? c : bitcast(e, want, c);
            continue;
        }
        comps[i] = want == e->t_u32 ? c : bitcast(e, want, c);
    }
    set_multi(e, in, comps, ncomp);
    return !e->failed;
}

static int emit_get_dimensions(Emit *e, const BscInst *in)
{
    Handle *h = get_handle(e, ARG(0));
    if (!h) return 0;
    uint32_t comps[5];
    for (int i = 0; i < 4; ++i) comps[i] = cu(e, 0);
    comps[4] = cu(e, 0);
    if (is_raw_kind(h->res->kind) && e->lib) {   /* exact-view storage buffers: the runtime array's length */
        if (h->mode != H_SSBO) return efail(e, "GetDimensions on a root buffer");
        const uint32_t s = ssbo_type(e, h->uav);
        const uint32_t sp = desc_ptr(e, h, s, SpvStorageClassStorageBuffer, s, NULL, 0);
        const uint32_t words = op2(e, SpvOpArrayLength, e->t_u32, sp, 0);
        e->code.w[e->code.n - 1] = 0;
        const uint32_t bytes = op2(e, SpvOpIMul, e->t_u32, words, cu(e, 4));
        comps[0] = h->res->kind == BSC_RK_STRUCTUREDBUFFER && h->res->stride ?
                   op2(e, SpvOpUDiv, e->t_u32, bytes, cu(e, h->res->stride)) : bytes;
        set_multi(e, in, comps, 5);
        return !e->failed;
    }
    if (is_raw_kind(h->res->kind)) {
        if (h->mode != H_SSBO) return efail(e, "GetDimensions on a root buffer");
        comps[0] = h->res->kind == BSC_RK_STRUCTUREDBUFFER && h->res->stride ?
                   op2(e, SpvOpUDiv, e->t_u32, h->meta_size, cu(e, h->res->stride)) : h->meta_size;
        set_multi(e, in, comps, 5);
        return 1;
    }
    uint32_t it;
    const uint32_t img = handle_image(e, h, 0, &it);
    bsc_spv_cap(&e->b, SpvCapabilityImageQuery);
    const uint32_t nc = h->res->kind == BSC_RK_TEXCUBE ? 2 : h->res->kind == BSC_RK_TEXCUBEARRAY ? 3 :
                        (uint32_t)coord_count(h->res->kind, 1);
    const uint32_t vt = bsc_t_vec(&e->b, e->t_u32, nc);
    const int ms = h->res->kind == BSC_RK_TEX2DMS || h->res->kind == BSC_RK_TEX2DMSARRAY;
    const int lod = !h->uav && !ms && h->res->kind != BSC_RK_TYPEDBUFFER;
    const uint32_t size = lod ? op2(e, SpvOpImageQuerySizeLod, vt, img, get(e, ARG(1))) : op1(e, SpvOpImageQuerySize, vt, img);
    for (uint32_t i = 0; i < nc; ++i) {
        if (nc == 1) { comps[0] = size; break; }
        comps[i] = op2(e, SpvOpCompositeExtract, e->t_u32, size, i);
        e->code.w[e->code.n - 1] = i;
    }
    if (used_mask(e, in) & 8) {   /* mip levels / sample count only when the shader reads them */
        if (lod) comps[3] = op1(e, SpvOpImageQueryLevels, e->t_u32, img);
        else if (ms) comps[3] = op1(e, SpvOpImageQuerySamples, e->t_u32, img);
    }
    set_multi(e, in, comps, 5);
    return !e->failed;
}

static uint32_t atomic_op(int dxil_op, int *ok)
{
    *ok = 1;
    switch (dxil_op) {
    case 0: return SpvOpAtomicIAdd;
    case 1: return SpvOpAtomicAnd;
    case 2: return SpvOpAtomicOr;
    case 3: return SpvOpAtomicXor;
    case 4: return SpvOpAtomicSMin;
    case 5: return SpvOpAtomicSMax;
    case 6: return SpvOpAtomicUMin;
    case 7: return SpvOpAtomicUMax;
    case 8: return SpvOpAtomicExchange;
    default: *ok = 0; return 0;
    }
}

static int emit_atomic(Emit *e, const BscInst *in, int cmpxchg)
{
    Handle *h = get_handle(e, ARG(0));
    if (!h) return 0;
    uint32_t ptr;
    const uint32_t scope = cu(e, SpvScopeDevice), sem = cu(e, 0);
    if (h->res->kind == BSC_RK_TYPEDBUFFER || !is_buffer_kind(h->res->kind)) {
        if (!h->uav) return efail(e, "atomic on SRV");
        const uint32_t base = cmpxchg ? 1 : 2;
        const uint32_t nc = coord_count(h->res->kind, 1);
        uint32_t coord;
        image_coord(e, in, base, nc, e->t_u32, &coord);
        int is_int, is_signed;
        const uint32_t st = res_sampled_type(e, h->res, &is_int, &is_signed);
        if (!is_int) return efail(e, "float image atomic");
        const uint32_t ip = handle_image_ptr(e, h);
        const uint32_t w[3] = { ip, coord, cu(e, 0) };
        ptr = op(e, SpvOpImageTexelPointer, bsc_t_ptr(&e->b, SpvStorageClassImage, st), w, 3);
        nonuniform(e, h, ptr);
        const int texel64 = e->t_u64 && st == e->t_u64;
        if (texel64) bsc_spv_cap(&e->b, SpvCapabilityInt64Atomics);
        if ((int_width(e, in->type) == 64) != texel64) return efail(e, "%d-bit atomic on a %d-bit image (comp %c kind %c)", int_width(e, in->type), texel64 ? 64 : 32, (int)(97 + h->res->comp_type), (int)(97 + h->res->kind));
        if (st == e->t_i32) {     /* SINT image: the atomic works on int texels */
            uint32_t res;
            if (cmpxchg) {
                const uint32_t w[6] = { ptr, scope, sem, sem, value_as(e, ARG(5), e->t_i32), value_as(e, ARG(4), e->t_i32) };
                res = op(e, SpvOpAtomicCompareExchange, e->t_i32, w, 6);
            } else {
                uint64_t a = 0;
                int ok;
                if (!const_int(e, ARG(1), &a)) return efail(e, "atomic op");
                const uint32_t o = atomic_op((int)a, &ok);
                if (!ok) return efail(e, "atomic op %u", (unsigned)a);
                const uint32_t w[4] = { ptr, scope, sem, value_as(e, ARG(5), e->t_i32) };
                res = op(e, o, e->t_i32, w, 4);
            }
            set_result(e, in, bitcast(e, e->t_u32, res));
            return !e->failed;
        }
        if (st != e->t_u32 && !texel64) return efail(e, "image atomic on %u", st);
    } else {
        if (h->mode == H_BDA_RAW && int_width(e, in->type) != 32) return efail(e, "64-bit atomic on a root buffer");
        const uint32_t addr = raw_address(e, h, ARG(cmpxchg ? 1 : 2), ARG(cmpxchg ? 2 : 3));
        if (int_width(e, in->type) == 64) {        /* 64-bit: a uint64 view (Int64Atomics) */
            bsc_spv_cap(&e->b, SpvCapabilityInt64Atomics);
            ty(e, in->type);
            ptr = raw_elem_ptr(e, h, op2(e, SpvOpShiftRightLogical, e->t_u32, addr, cu(e, 3)), e->t_u64, 8);
        } else {
            ptr = raw_word_ptr(e, h, op2(e, SpvOpShiftRightLogical, e->t_u32, addr, cu(e, 2)));
        }
    }
    const int w64 = int_width(e, in->type) == 64;
    if (int_width(e, in->type) != 32 && !w64) return efail(e, "%d-bit atomic", int_width(e, in->type));
    const uint32_t rt = w64 ? e->t_u64 : e->t_u32;
    uint32_t res;
    if (cmpxchg) {
        const uint32_t w[6] = { ptr, scope, sem, sem, get(e, ARG(5)), get(e, ARG(4)) };
        res = op(e, SpvOpAtomicCompareExchange, rt, w, 6);
    } else {
        uint64_t a = 0;
        int ok;
        if (!const_int(e, ARG(1), &a)) return efail(e, "atomic op");
        const uint32_t o = atomic_op((int)a, &ok);
        if (!ok) return efail(e, "atomic op %u", (unsigned)a);
        const uint32_t w[4] = { ptr, scope, sem, get(e, ARG(5)) };
        res = op(e, o, rt, w, 4);
    }
    set_result(e, in, res);
    return !e->failed;
}

static uint32_t emit_wave_builtin(Emit *e, SpvBuiltIn bi)
{
    bsc_spv_cap(&e->b, SpvCapabilityGroupNonUniform);
    return load_builtin(e, bi, e->t_u32);
}

static uint32_t scope_subgroup(Emit *e) { return cu(e, SpvScopeSubgroup); }

/* loadInput / storeOutput element pointer */
static uint32_t io_ptr(Emit *e, IoVar *v, uint32_t row_vid, uint32_t col_vid, SpvStorageClass sc)
{
    uint32_t idx[2], n = 0;
    uint64_t c;
    if (v->rows > 1) idx[n++] = get(e, row_vid);
    if (v->cols > 1) {
        if (const_int(e, col_vid, &c)) idx[n++] = cu(e, (uint32_t)c);
        else idx[n++] = get(e, col_vid);
    }
    if (!n) return v->var;
    return chain(e, bsc_t_ptr(&e->b, sc, v->type), v->var, idx, n);
}

/* ClipDistance/CullDistance: element base + row * cols + col of the shared array */
static uint32_t clip_ptr(Emit *e, IoVar *v, uint32_t row_vid, uint32_t col_vid, SpvStorageClass sc)
{
    uint64_t r = 0, c = 0;
    uint32_t idx;
    if (const_int(e, row_vid, &r) && const_int(e, col_vid, &c)) idx = cu(e, v->base + (uint32_t)r * v->cols + (uint32_t)c);
    else {
        const uint32_t row = const_int(e, row_vid, &r) ? cu(e, (uint32_t)r) : get(e, row_vid);
        const uint32_t col = const_int(e, col_vid, &c) ? cu(e, (uint32_t)c) : get(e, col_vid);
        idx = op2(e, SpvOpIAdd, e->t_u32, op2(e, SpvOpIMul, e->t_u32, row, cu(e, v->cols)), col);
        if (v->base) idx = op2(e, SpvOpIAdd, e->t_u32, idx, cu(e, v->base));
    }
    return chain(e, bsc_t_ptr(&e->b, sc, e->t_f32), v->var, &idx, 1);
}

/* pointer to scalar (row, col) of I/O variable `v` (arrayed: element `arr`); *st gets the scalar type */
static uint32_t io_elem_ptr(Emit *e, IoVar *v, uint32_t arr, uint32_t row_vid, uint32_t col_vid, SpvStorageClass sc,
                            uint32_t *st)
{
    uint32_t idx[4], n = 0;
    uint64_t r = 0, c = 0;
    const int rc = const_int(e, row_vid, &r) || is_undef(e, row_vid), cc = const_int(e, col_vid, &c) || is_undef(e, col_vid);
    if (arr != BSC_NONE) idx[n++] = arr;
    if (v->builtin == SpvBuiltInClipDistance || v->builtin == SpvBuiltInCullDistance) {
        if (rc && cc) idx[n++] = cu(e, v->base + (uint32_t)r * v->cols + (uint32_t)c);
        else {
            const uint32_t row = rc ? cu(e, (uint32_t)r) : get(e, row_vid), col = cc ? cu(e, (uint32_t)c) : get(e, col_vid);
            uint32_t i = op2(e, SpvOpIAdd, e->t_u32, op2(e, SpvOpIMul, e->t_u32, row, cu(e, v->cols)), col);
            if (v->base) i = op2(e, SpvOpIAdd, e->t_u32, i, cu(e, v->base));
            idx[n++] = i;
        }
        *st = e->t_f32;
    } else if (v->builtin == SpvBuiltInPosition || v->builtin == SpvBuiltInTessCoord) {
        idx[n++] = cc ? cu(e, (uint32_t)c) : get(e, col_vid);
        *st = e->t_f32;
    } else if (v->builtin == SpvBuiltInTessLevelOuter || v->builtin == SpvBuiltInTessLevelInner) {
        /* SV_TessFactor / SV_InsideTessFactor: element (row + col) of the level array */
        if (rc && cc) idx[n++] = cu(e, (uint32_t)(r + c));
        else idx[n++] = op2(e, SpvOpIAdd, e->t_u32, rc ? cu(e, (uint32_t)r) : get(e, row_vid), cc ? cu(e, (uint32_t)c) : get(e, col_vid));
        *st = e->t_f32;
    } else if (v->builtin != ~0u) {
        *st = v->builtin == SpvBuiltInCullPrimitiveEXT ? e->t_bool : e->t_u32;
    } else {
        if (v->rows > 1) idx[n++] = rc ? cu(e, (uint32_t)r) : get(e, row_vid);
        if (v->cols > 1) idx[n++] = cc ? cu(e, (uint32_t)c) : get(e, col_vid);
        *st = v->type;
    }
    return n ? chain(e, bsc_t_ptr(&e->b, sc, *st), v->var, idx, n) : v->var;
}

static uint32_t invocation_id(Emit *e)
{
    return load(e, e->t_u32, builtin_var(e, SpvBuiltInInvocationId, SpvStorageClassInput, e->t_u32));
}

static int emit_load_input(Emit *e, const BscInst *in)
{
    uint64_t sig;
    if (!const_int(e, ARG(0), &sig) || sig >= e->info->inputs.count) return efail(e, "loadInput signature id");
    IoVar *v = &e->in[sig];
    const BscSigElement *el = &e->info->inputs.e[sig];
    const uint32_t want = call_ret_type(e, in);
    uint32_t res;
    if (v->arrayed) {   /* GS vertices / HS, DS control points: loadInput(sig, row, col, vertex) */
        uint32_t st;
        const uint32_t p = io_elem_ptr(e, v, get(e, ARG(3)), ARG(1), ARG(2), SpvStorageClassInput, &st);
        set_result(e, in, from_io(e, load(e, st, p), st, want));
        return !e->failed;
    }
    if (v->builtin != ~0u) {
        switch (v->builtin) {
        case SpvBuiltInFragCoord: {
            uint64_t col = 0;
            if (!const_int(e, ARG(2), &col)) return efail(e, "dynamic SV_Position component");
            const uint32_t ci = cu(e, (uint32_t)col);
            res = load(e, e->t_f32, chain(e, bsc_t_ptr(&e->b, SpvStorageClassInput, e->t_f32), v->var, &ci, 1));
            if (col == 3) res = op2(e, SpvOpFDiv, e->t_f32, cf(e, 0x3f800000u), res);   /* D3D: w, Vulkan: 1/w */
            break;
        }
        case SpvBuiltInVertexIndex: case SpvBuiltInInstanceIndex: {
            const uint32_t idx = load(e, e->t_u32, v->var);
            bsc_spv_cap(&e->b, SpvCapabilityDrawParameters);
            const uint32_t base = load_builtin(e, v->builtin == SpvBuiltInVertexIndex ? SpvBuiltInBaseVertex
                                                                                      : SpvBuiltInBaseInstance, e->t_u32);
            res = op2(e, SpvOpISub, e->t_u32, idx, base);
            break;
        }
        case SpvBuiltInFrontFacing: res = load(e, e->t_bool, v->var); return set_result(e, in, from_io(e, res, e->t_bool, want)), 1;
        case SpvBuiltInBaryCoordKHR: case SpvBuiltInBaryCoordNoPerspKHR: {
            uint64_t col = 0;
            if (!const_int(e, ARG(2), &col) || col > 2) return efail(e, "dynamic SV_Barycentrics component");
            const uint32_t ci = cu(e, (uint32_t)col);
            res = load(e, e->t_f32, chain(e, bsc_t_ptr(&e->b, SpvStorageClassInput, e->t_f32), v->var, &ci, 1));
            set_result(e, in, from_io(e, res, e->t_f32, want));
            return !e->failed;
        }
        case SpvBuiltInClipDistance: case SpvBuiltInCullDistance:
            res = load(e, e->t_f32, clip_ptr(e, v, ARG(1), ARG(2), SpvStorageClassInput));
            set_result(e, in, from_io(e, res, e->t_f32, want));
            return !e->failed;
        case SpvBuiltInSampleMask: {
            const uint32_t ci = cu(e, 0);
            res = load(e, e->t_u32, chain(e, bsc_t_ptr(&e->b, SpvStorageClassInput, e->t_u32), v->var, &ci, 1));
            break;
        }
        default:
            res = load(e, e->t_u32, v->var);
            break;
        }
        const uint32_t io_t = v->builtin == SpvBuiltInFragCoord ? e->t_f32 : e->t_u32;
        set_result(e, in, from_io(e, res, io_t, want));
        return !e->failed;
    }
    (void)el;
    res = load(e, v->type, io_ptr(e, v, ARG(1), ARG(2), SpvStorageClassInput));
    set_result(e, in, from_io(e, res, v->type, want));
    return !e->failed;
}

static int emit_store_output(Emit *e, const BscInst *in)
{
    uint64_t sig;
    if (!const_int(e, ARG(0), &sig) || sig >= e->info->outputs.count) return efail(e, "storeOutput signature id");
    IoVar *v = &e->out[sig];
    const uint32_t value_vid = ARG(3);
    const uint32_t vt = vtype(e, value_vid);
    if (v->arrayed) {   /* hull: this invocation's control point */
        uint32_t st;
        const uint32_t p = io_elem_ptr(e, v, invocation_id(e), ARG(1), ARG(2), SpvStorageClassOutput, &st);
        store(e, p, to_io(e, get(e, value_vid), vt, st));
        return !e->failed;
    }
    if (v->builtin != ~0u) {
        uint32_t p = v->var, t = e->t_u32;
        switch (v->builtin) {
        case SpvBuiltInPosition: {
            uint64_t col = 0;
            if (!const_int(e, ARG(2), &col)) return efail(e, "dynamic SV_Position component");
            const uint32_t ci = cu(e, (uint32_t)col);
            t = e->t_f32;
            p = chain(e, bsc_t_ptr(&e->b, SpvStorageClassOutput, t), v->var, &ci, 1);
            break;
        }
        case SpvBuiltInFragDepth: t = e->t_f32; break;
        case SpvBuiltInSampleMask: {
            const uint32_t ci = cu(e, 0);
            p = chain(e, bsc_t_ptr(&e->b, SpvStorageClassOutput, t), v->var, &ci, 1);
            break;
        }
        case SpvBuiltInFragStencilRefEXT: t = e->t_i32; break;
        case SpvBuiltInClipDistance: case SpvBuiltInCullDistance:
            t = e->t_f32;
            p = clip_ptr(e, v, ARG(1), ARG(2), SpvStorageClassOutput);
            break;
        default: break;
        }
        store(e, p, to_io(e, get(e, value_vid), vt, t));
        return !e->failed;
    }
    store(e, io_ptr(e, v, ARG(1), ARG(2), SpvStorageClassOutput), to_io(e, get(e, value_vid), vt, v->type));
    return !e->failed;
}

/* element `k` of a constant struct operand (zeroinitializer: 0) */
static int const_elem(Emit *e, uint32_t vid, uint32_t k, uint64_t *out)
{
    const BscValue *v = vid < BSC_SYN_BASE ? bsc_value(e->m, e->f, vid) : NULL;
    if (!v) return 0;
    if (v->kind == BSC_V_NULL) { *out = 0; return 1; }
    if (v->kind != BSC_V_AGGREGATE || k >= v->count) return 0;
    return const_int(e, v->elems[k], out);
}

/* binds a created handle to the instruction's result; image and sampler descriptors are loaded once, here (this
 * dominates every use) instead of at each sample/fetch (dxil-spirv does the same; per-use reloads cost ~17% in an
 * RE8 gather-heavy compute shader). Depth-compare and atomic views are still loaded where used. */
static int finish_handle(Emit *e, const BscInst *in, Handle *h)
{
    if (!h) return 0;
    if (h->mode == H_IMAGE) {
        uint32_t it;
        const uint32_t img = handle_image(e, h, 0, &it);
        if (e->failed) return 0;
        h->img = img; h->img_type = it;
    } else if (h->mode == H_SAMPLER) {
        const uint32_t smp = handle_sampler(e, h);
        if (e->failed) return 0;
        h->smp = smp;
    }
    EVal *v = eval(e, in->value);
    v->kind = EV_HANDLE;
    v->h = h;
    return 1;
}

/* ---- inline ray tracing (SM 6.5 RayQuery) -> SPV_KHR_ray_query ----
 * AllocateRayQuery's i32 handle becomes a Function variable of OpTypeRayQueryKHR; its constant ray flags are OR'd
 * into TraceRayInline's.  D3D and Vulkan agree on ray flag bits, candidate types (triangle 0, procedural 1) and
 * committed status (nothing 0, triangle 1, procedural 2). */
static void need_ray_query(Emit *e)
{
    bsc_spv_cap(&e->b, SpvCapabilityRayQueryKHR);
    bsc_spv_ext(&e->b, "SPV_KHR_ray_query");
}

/* the ray query object of AllocateRayQuery value `vid`: a Function variable, created on first reference (a state-machine
 * case may use it before the case that allocates it is emitted) */
static EVal *get_rq(Emit *e, uint32_t vid)
{
    EVal *v = vid < BSC_SYN_BASE ? eval(e, vid) : NULL;
    if (v && v->kind == EV_NONE) {
        const BscValue *bv = bsc_value(e->m, e->f, vid);
        const BscInst *in = bv && bv->kind == BSC_V_INST && bv->inst < e->f->inst_count ? &e->f->insts[bv->inst] : NULL;
        uint64_t op = 0, flags = 0;
        if (in && in->op == BSC_I_CALL && in->count >= 3 && const_int(e, in->ops[1], &op) && op == 178 &&
            const_int(e, in->ops[2], &flags)) {
            const uint32_t rqt = bsc_spv_type_op(&e->b, SpvOpTypeRayQueryKHR, NULL, 0);
            const uint32_t var = bsc_spv_id(&e->b);
            const uint32_t w[3] = { bsc_t_ptr(&e->b, SpvStorageClassFunction, rqt), var, SpvStorageClassFunction };
            bsc_spv_words(&e->vars, SpvOpVariable, w, 3);
            v->kind = EV_RQ;
            v->id = var;
            v->comps[0] = (uint32_t)flags;
        }
    }
    if (!v || v->kind != EV_RQ) { efail(e, "not a ray query object"); return NULL; }
    return v;
}

static uint32_t handle_accel(Emit *e, const Handle *h)
{
    const uint32_t at = bsc_spv_type_op(&e->b, SpvOpTypeAccelerationStructureKHR, NULL, 0);
    if (h->mode != H_ACCEL) return efail(e, "handle is not an acceleration structure");
    if (h->index == BSC_NONE && h->ptr) return op1(e, SpvOpConvertUToAccelerationStructureKHR, at, h->ptr);
    const uint32_t p = desc_ptr(e, h, at, SpvStorageClassUniformConstant, at, NULL, 0);
    const uint32_t a = load(e, at, p);
    nonuniform(e, h, a);
    return a;
}

/* a 32-bit float constant (null = 0) */
static int const_f32(Emit *e, uint32_t vid, float *out)
{
    const BscValue *v = vid < BSC_SYN_BASE ? bsc_value(e->m, e->f, vid) : NULL;
    const BscType *t = v ? mty(e, v->type) : NULL;
    if (!t || t->kind != BSC_TY_FLOAT) return 0;
    if (v->kind == BSC_V_NULL) { *out = 0.0f; return 1; }
    if (v->kind != BSC_V_FLOAT) return 0;
    const uint32_t bits = (uint32_t)v->bits;
    memcpy(out, &bits, 4);
    return 1;
}

/* component `k` (constant) of a vector query result */
static uint32_t rq_component(Emit *e, uint32_t vec, uint32_t scalar, uint32_t k_vid, uint32_t n)
{
    uint64_t k;
    if (!const_int(e, k_vid, &k) || k >= n) return efail(e, "dynamic ray query component");
    const uint32_t r = op2(e, SpvOpCompositeExtract, scalar, vec, 0);
    e->code.w[e->code.n - 1] = (uint32_t)k;
    return r;
}

static int emit_ray_query(Emit *e, const BscInst *in, int dxop)
{
    need_ray_query(e);
    if (dxop == 178) {           /* AllocateRayQuery(constRayFlags) */
        uint64_t flags = 0;
        if (!const_int(e, ARG(0), &flags)) return efail(e, "AllocateRayQuery flags");
        if (e->in_clone) return efail(e, "AllocateRayQuery in a cloned block");
        if (eval(e, in->value)->kind == EV_RQ) return 1;   /* already created by an earlier reference */
        const uint32_t rqt = bsc_spv_type_op(&e->b, SpvOpTypeRayQueryKHR, NULL, 0);
        const uint32_t var = bsc_spv_id(&e->b);
        const uint32_t w[3] = { bsc_t_ptr(&e->b, SpvStorageClassFunction, rqt), var, SpvStorageClassFunction };
        bsc_spv_words(&e->vars, SpvOpVariable, w, 3);
        EVal *v = eval(e, in->value);
        v->kind = EV_RQ;
        v->id = var;
        v->comps[0] = (uint32_t)flags;
        return 1;
    }
    const EVal *q = get_rq(e, ARG(0));
    if (!q) return 0;
    const uint32_t rq = q->id;
    const uint32_t f = e->t_f32;
    const uint32_t v2 = bsc_t_vec(&e->b, f, 2), v3 = bsc_t_vec(&e->b, f, 3);
    const uint32_t cand = cu(e, 0), comm = cu(e, 1);
    switch (dxop) {
    case 179: {                  /* TraceRayInline(rq, accel, flags, mask, origin xyz, tmin, dir xyz, tmax) */
        const Handle *h = get_handle(e, ARG(1));
        if (!h) return 0;
        const uint32_t as = handle_accel(e, h);
        uint64_t cf_ = 0;
        uint32_t flags;
        if (const_int(e, ARG(2), &cf_)) flags = cu(e, (uint32_t)cf_ | q->comps[0]);
        else flags = op2(e, SpvOpBitwiseOr, e->t_u32, get(e, ARG(2)), cu(e, q->comps[0]));
        if (((uint32_t)cf_ | q->comps[0]) & 0x300u || !const_int(e, ARG(2), &cf_))
            bsc_spv_cap(&e->b, SpvCapabilityRayTraversalPrimitiveCullingKHR);   /* skip triangles / AABBs */
        const uint32_t o[3] = { get(e, ARG(4)), get(e, ARG(5)), get(e, ARG(6)) };
        const uint32_t d[3] = { get(e, ARG(8)), get(e, ARG(9)), get(e, ARG(10)) };
        const uint32_t origin = op(e, SpvOpCompositeConstruct, v3, o, 3);
        const uint32_t dir = op(e, SpvOpCompositeConstruct, v3, d, 3);
        /* constant tMin > tMax (RE8 has some): undefined in Vulkan, no hit in D3D; an empty interval [tMin, tMin]
         * keeps it defined and hit-free */
        float tmin_c, tmax_c;
        const uint32_t tmax = const_f32(e, ARG(7), &tmin_c) && const_f32(e, ARG(11), &tmax_c) && tmin_c > tmax_c
                                  ? get(e, ARG(7)) : get(e, ARG(11));
        const uint32_t w[8] = { rq, as, flags, get(e, ARG(3)), origin, get(e, ARG(7)), dir, tmax };
        opv(e, SpvOpRayQueryInitializeKHR, w, 8);
        return !e->failed;
    }
    case 180: set_result(e, in, op1(e, SpvOpRayQueryProceedKHR, e->t_bool, rq)); return 1;
    case 181: opv(e, SpvOpRayQueryTerminateKHR, &rq, 1); return 1;
    case 182: opv(e, SpvOpRayQueryConfirmIntersectionKHR, &rq, 1); return 1;
    case 183: { const uint32_t w[2] = { rq, get(e, ARG(1)) }; opv(e, SpvOpRayQueryGenerateIntersectionKHR, w, 2); return 1; }
    case 184: set_result(e, in, op2(e, SpvOpRayQueryGetIntersectionTypeKHR, e->t_u32, rq, comm)); return 1;
    case 185: set_result(e, in, op2(e, SpvOpRayQueryGetIntersectionTypeKHR, e->t_u32, rq, cand)); return 1;
    case 186: case 187: case 188: case 189: {   /* 3x4 matrix element (row, col); Vulkan: 4 columns of vec3 */
        uint64_t r, c;
        if (!const_int(e, ARG(1), &r) || !const_int(e, ARG(2), &c) || r > 2 || c > 3)
            return efail(e, "dynamic ray query matrix element");
        const uint32_t cols[2] = { v3, 4 };
        const uint32_t mt = bsc_spv_type_op(&e->b, SpvOpTypeMatrix, cols, 2);
        const SpvOp o = dxop == 186 || dxop == 188 ? SpvOpRayQueryGetIntersectionObjectToWorldKHR
                                                   : SpvOpRayQueryGetIntersectionWorldToObjectKHR;
        const uint32_t m = op2(e, o, mt, rq, dxop <= 187 ? cand : comm);
        const uint32_t w[3] = { m, (uint32_t)c, (uint32_t)r };
        set_result(e, in, op(e, SpvOpCompositeExtract, f, w, 3));
        return 1;
    }
    case 190: {
        const uint32_t opaque = op1(e, SpvOpRayQueryGetIntersectionCandidateAABBOpaqueKHR, e->t_bool, rq);
        set_result(e, in, op1(e, SpvOpLogicalNot, e->t_bool, opaque));
        return 1;
    }
    case 191: case 192:
        set_result(e, in, op2(e, SpvOpRayQueryGetIntersectionFrontFaceKHR, e->t_bool, rq, dxop == 191 ? cand : comm));
        return 1;
    case 193: case 194:
        set_result(e, in, rq_component(e, op2(e, SpvOpRayQueryGetIntersectionBarycentricsKHR, v2, rq, dxop == 193 ? cand : comm),
                                       f, ARG(1), 2));
        return !e->failed;
    case 195: set_result(e, in, op1(e, SpvOpRayQueryGetRayFlagsKHR, e->t_u32, rq)); return 1;
    case 196: case 197:
        set_result(e, in, rq_component(e, op1(e, dxop == 196 ? SpvOpRayQueryGetWorldRayOriginKHR : SpvOpRayQueryGetWorldRayDirectionKHR,
                                              v3, rq), f, ARG(1), 3));
        return !e->failed;
    case 198: set_result(e, in, op1(e, SpvOpRayQueryGetRayTMinKHR, f, rq)); return 1;
    case 199: case 200:
        set_result(e, in, op2(e, SpvOpRayQueryGetIntersectionTKHR, f, rq, dxop == 199 ? cand : comm));
        return 1;
    case 205: case 206: case 211: case 212: {
        const SpvOp o = dxop == 205 || dxop == 211 ? SpvOpRayQueryGetIntersectionObjectRayOriginKHR
                                                   : SpvOpRayQueryGetIntersectionObjectRayDirectionKHR;
        set_result(e, in, rq_component(e, op2(e, o, v3, rq, dxop <= 206 ? cand : comm), f, ARG(1), 3));
        return !e->failed;
    }
    case 201: case 202: case 203: case 204: case 207: case 208: case 209: case 210: case 214: case 215: {
        static const SpvOp ops[4] = { SpvOpRayQueryGetIntersectionInstanceIdKHR,          /* D3D InstanceIndex */
                                      SpvOpRayQueryGetIntersectionInstanceCustomIndexKHR, /* D3D InstanceID */
                                      SpvOpRayQueryGetIntersectionGeometryIndexKHR,
                                      SpvOpRayQueryGetIntersectionPrimitiveIndexKHR };
        SpvOp o;
        uint32_t which;
        if (dxop <= 204) { o = ops[dxop - 201]; which = cand; }
        else if (dxop <= 210) { o = ops[dxop - 207]; which = comm; }
        else { o = SpvOpRayQueryGetIntersectionInstanceShaderBindingTableRecordOffsetKHR; which = dxop == 214 ? cand : comm; }
        set_result(e, in, op2(e, o, e->t_u32, rq, which));
        return 1;
    }
    }
    return efail(e, "ray query op %d", dxop);
}

/* StoreVertexOutput / StorePrimitiveOutput(signature id, row, column, value, vertex or primitive index) */
static int emit_mesh_store(Emit *e, const BscInst *in, int per_primitive)
{
    if (!(per_primitive ? e->info->ms_max_primitives : e->info->ms_max_vertices)) return 1;
    uint64_t sig;
    const BscSignature *sg = per_primitive ? &e->info->patch : &e->info->outputs;
    if (!const_int(e, ARG(0), &sig) || sig >= sg->count) return efail(e, "mesh output signature id");
    IoVar *v = per_primitive ? &e->pout[sig] : &e->out[sig];
    const uint32_t vi = get(e, ARG(4));
    const uint32_t value = ARG(3);
    if (v->builtin == SpvBuiltInClipDistance || v->builtin == SpvBuiltInCullDistance) {
        uint64_t r = 0, c = 0;
        uint32_t idx;
        if (const_int(e, ARG(1), &r) && const_int(e, ARG(2), &c)) idx = cu(e, v->base + (uint32_t)r * v->cols + (uint32_t)c);
        else return efail(e, "dynamic clip/cull distance index");
        const uint32_t ci[2] = { vi, idx };
        store(e, chain(e, bsc_t_ptr(&e->b, SpvStorageClassOutput, e->t_f32), v->var, ci, 2), to_io(e, get(e, value), vtype(e, value), e->t_f32));
        return !e->failed;
    }
    if (v->builtin == SpvBuiltInCullPrimitiveEXT) {
        const uint32_t x = get(e, value);
        const uint32_t b = vtype(e, value) != BSC_NONE && int_width(e, vtype(e, value)) == 1 ? x
                         : op2(e, SpvOpINotEqual, e->t_bool, to_io(e, x, vtype(e, value), e->t_u32), cu(e, 0));
        store(e, chain(e, bsc_t_ptr(&e->b, SpvStorageClassOutput, e->t_bool), v->var, &vi, 1), b);
        return !e->failed;
    }
    uint32_t idx[3], n = 0;
    idx[n++] = vi;
    uint32_t st = v->type;
    if (v->builtin == SpvBuiltInPosition) st = e->t_f32;
    uint64_t c;
    if (v->builtin != ~0u && v->builtin != SpvBuiltInPosition) {
        st = e->t_u32;   /* scalar builtins (PrimitiveId, Layer, ViewportIndex, shading rate) */
    } else {
        if (v->rows > 1) idx[n++] = get(e, ARG(1));
        if (v->cols > 1 || v->builtin == SpvBuiltInPosition)
            idx[n++] = const_int(e, ARG(2), &c) ? cu(e, (uint32_t)c) : get(e, ARG(2));
    }
    store(e, chain(e, bsc_t_ptr(&e->b, SpvStorageClassOutput, st), v->var, idx, n), to_io(e, get(e, value), vtype(e, value), st));
    return !e->failed;
}


/* ---- DXR (lib_6_x entry points) -> SPV_KHR_ray_tracing ---- */
static uint32_t get_ptr(Emit *e, uint32_t vid, uint32_t *sc, uint32_t *elem);
static int is_rt_model(uint32_t em)
{
    return em == SpvExecutionModelRayGenerationKHR || em == SpvExecutionModelIntersectionKHR ||
           em == SpvExecutionModelAnyHitKHR || em == SpvExecutionModelClosestHitKHR || em == SpvExecutionModelMissKHR ||
           em == SpvExecutionModelCallableKHR;
}

/* component k (constant or dynamic) of a 3-vector builtin */
static uint32_t rt_vec3(Emit *e, SpvBuiltIn bi, uint32_t scalar, uint32_t k_vid)
{
    const uint32_t vt = bsc_t_vec(&e->b, scalar, 3);
    const uint32_t v = load_builtin(e, bi, vt);
    uint64_t k;
    if (const_int(e, k_vid, &k)) {
        if (k > 2) return bsc_c_null(&e->b, scalar);
        const uint32_t r = op2(e, SpvOpCompositeExtract, scalar, v, 0);
        e->code.w[e->code.n - 1] = (uint32_t)k;
        return r;
    }
    return op2(e, SpvOpVectorExtractDynamic, scalar, v, get(e, k_vid));
}

/* element [row][col] of a 3x4 transform builtin (SPIR-V: 4 columns of vec3, so column col, component row) */
static uint32_t rt_mat34(Emit *e, SpvBuiltIn bi, uint32_t row_vid, uint32_t col_vid)
{
    uint64_t r, c;
    if (!const_int(e, row_vid, &r) || !const_int(e, col_vid, &c) || r > 2 || c > 3) return efail(e, "dynamic transform element");
    const uint32_t v3 = bsc_t_vec(&e->b, e->t_f32, 3);
    const uint32_t mo[2] = { v3, 4 };
    const uint32_t mt = bsc_spv_type_op(&e->b, SpvOpTypeMatrix, mo, 2);
    const uint32_t m = load_builtin(e, bi, mt);
    const uint32_t w[3] = { m, (uint32_t)c, (uint32_t)r };   /* (literal indices) */
    return op(e, SpvOpCompositeExtract, e->t_f32, w, 3);
}

/* the RayPayloadKHR variable of payload type `type` (module type), created on first use */
static uint32_t trace_payload_var(Emit *e, uint32_t type)
{
    for (uint32_t i = 0; i < e->trace_payload_count; ++i)
        if (e->trace_payload[i].type == type) return e->trace_payload[i].var;
    if (e->trace_payload_count == 16) return efail(e, "too many payload types");
    const uint32_t t = ty(e, type);
    const uint32_t var = bsc_spv_id(&e->b);
    const uint32_t w[3] = { bsc_t_ptr(&e->b, SpvStorageClassRayPayloadKHR, t), var, SpvStorageClassRayPayloadKHR };
    bsc_spv_words(&e->b.types, SpvOpVariable, w, 3);
    bsc_spv_decorate1(&e->b, var, SpvDecorationLocation, e->trace_payload_count);
    bsc_spv_name(&e->b, var, "payload_out");
    e->trace_payload[e->trace_payload_count].type = type;
    e->trace_payload[e->trace_payload_count].var = var;
    ++e->trace_payload_count;
    return var;
}

/* TraceRay(AS, flags, mask, hit group offset, geometry multiplier, miss index, origin xyz, tmin, direction xyz, tmax,
 * payload*): the payload is copied into a RayPayloadKHR variable around the trace */
static int emit_trace_ray(Emit *e, const BscInst *in)
{
    Handle *h = get_handle(e, ARG(0));
    if (!h) return 0;
    const uint32_t accel = handle_accel(e, h);
    const uint32_t v3 = bsc_t_vec(&e->b, e->t_f32, 3);
    const uint32_t o[3] = { get(e, ARG(6)), get(e, ARG(7)), get(e, ARG(8)) };
    const uint32_t d[3] = { get(e, ARG(10)), get(e, ARG(11)), get(e, ARG(12)) };
    const uint32_t origin = op(e, SpvOpCompositeConstruct, v3, o, 3), dir = op(e, SpvOpCompositeConstruct, v3, d, 3);
    uint32_t sc, elem;
    const uint32_t p = get_ptr(e, ARG(14), &sc, &elem);
    if (e->failed) return 0;
    const uint32_t pv = trace_payload_var(e, elem);
    if (e->failed) return 0;
    const uint32_t t = ty(e, elem);
    store(e, pv, load(e, t, p));
    const uint32_t w[11] = { accel, get(e, ARG(1)), get(e, ARG(2)), get(e, ARG(3)), get(e, ARG(4)), get(e, ARG(5)),
                             origin, get(e, ARG(9)), dir, get(e, ARG(13)), pv };
    opv(e, SpvOpTraceRayKHR, w, 11);
    store(e, p, load(e, t, pv));
    return !e->failed;
}

static int emit_rt_op(Emit *e, const BscInst *in, int dxop)
{
    if (!is_rt_model(e->exec_model)) return efail(e, "ray tracing op %d outside a ray tracing stage", dxop);
    switch (dxop) {
    case 141: set_result(e, in, load_builtin(e, SpvBuiltInInstanceCustomIndexKHR, e->t_u32)); return 1;   /* InstanceID */
    case 142: set_result(e, in, load_builtin(e, SpvBuiltInInstanceId, e->t_u32)); return 1;               /* InstanceIndex */
    case 143: set_result(e, in, load_builtin(e, SpvBuiltInHitKindKHR, e->t_u32)); return 1;
    case 144: set_result(e, in, load_builtin(e, SpvBuiltInIncomingRayFlagsKHR, e->t_u32)); return 1;
    case 145: set_result(e, in, rt_vec3(e, SpvBuiltInLaunchIdKHR, e->t_u32, ARG(0))); return !e->failed;
    case 146: set_result(e, in, rt_vec3(e, SpvBuiltInLaunchSizeKHR, e->t_u32, ARG(0))); return !e->failed;
    case 147: set_result(e, in, rt_vec3(e, SpvBuiltInWorldRayOriginKHR, e->t_f32, ARG(0))); return !e->failed;
    case 148: set_result(e, in, rt_vec3(e, SpvBuiltInWorldRayDirectionKHR, e->t_f32, ARG(0))); return !e->failed;
    case 149: set_result(e, in, rt_vec3(e, SpvBuiltInObjectRayOriginKHR, e->t_f32, ARG(0))); return !e->failed;
    case 150: set_result(e, in, rt_vec3(e, SpvBuiltInObjectRayDirectionKHR, e->t_f32, ARG(0))); return !e->failed;
    case 151: set_result(e, in, rt_mat34(e, SpvBuiltInObjectToWorldKHR, ARG(0), ARG(1))); return !e->failed;
    case 152: set_result(e, in, rt_mat34(e, SpvBuiltInWorldToObjectKHR, ARG(0), ARG(1))); return !e->failed;
    case 153: set_result(e, in, load_builtin(e, SpvBuiltInRayTminKHR, e->t_f32)); return 1;
    case 154: set_result(e, in, load_builtin(e, SpvBuiltInRayTmaxKHR, e->t_f32)); return 1;               /* RayTCurrent */
    case 155: case 156: {        /* IgnoreHit / AcceptHitAndEndSearch: terminators in SPIR-V; the rest of the DXIL block
                                  * (its ret) continues in a new unreachable block, as glslang emits them */
        if (e->exec_model != SpvExecutionModelAnyHitKHR) return efail(e, "op %d outside an any-hit shader", dxop);
        opv(e, dxop == 155 ? SpvOpIgnoreIntersectionKHR : SpvOpTerminateRayKHR, NULL, 0);
        const uint32_t after = bsc_spv_id(&e->b);
        opv(e, SpvOpLabel, &after, 1);
        e->end_label[e->cur_block] = after;
        return 1;
    }
    case 157: return emit_trace_ray(e, in);
    case 161: set_result(e, in, load_builtin(e, SpvBuiltInPrimitiveId, e->t_u32)); return 1;
    case 213: set_result(e, in, load_builtin(e, SpvBuiltInRayGeometryIndexKHR, e->t_u32)); return 1;
    default: return efail(e, "ray tracing op %d", dxop);
    }
}

static int emit_dxop(Emit *e, const BscInst *in, int dxop)
{
    const BscType *rtt = mty(e, in->type);
    const uint32_t rt = in->value != BSC_NONE && rtt && rtt->kind != BSC_TY_STRUCT ? ty(e, in->type) : 0;
    if (in->count > 1) {   /* 8/16-bit integer overloads: values are zero-extended 32-bit (see BSC_I_BINOP) */
        const uint32_t w = int_width(e, vtype(e, ARG(0)));
        if (real16(e, (int)w) && dxop >= 30 && dxop <= 34)   /* Vulkan: bit count / reverse / find MSB/LSB are 32-bit */
            return efail(e, "DXIL op %d on 16-bit integers", dxop);
        if (w > 1 && w < 32 && !real16(e, (int)w)) {
            if (dxop == 37 || dxop == 38) {   /* IMax / IMin: compare sign-extended, keep the width */
                const uint32_t a = op3(e, SpvOpBitFieldSExtract, e->t_u32, get(e, ARG(0)), cu(e, 0), cu(e, w));
                const uint32_t b = op3(e, SpvOpBitFieldSExtract, e->t_u32, get(e, ARG(1)), cu(e, 0), cu(e, w));
                const uint32_t r = ext2(e, e->t_u32, dxop == 37 ? GLSLstd450SMax : GLSLstd450SMin, a, b);
                set_result(e, in, op2(e, SpvOpBitwiseAnd, e->t_u32, r, cu(e, (1u << w) - 1)));
                return !e->failed;
            }
            if (dxop == 30 || dxop == 33 || dxop == 34 || dxop == 119 || dxop == 121 || dxop == 48 || dxop == 49)
                return efail(e, "DXIL op %d on %u-bit integers", dxop, w);
        }
    }
    switch (dxop) {
    case 4: return emit_load_input(e, in);
    case 5: return emit_store_output(e, in);
    case 6: set_result(e, in, ext1(e, rt, GLSLstd450FAbs, get(e, ARG(0)))); return 1;
    case 7:   /* saturate: NaN -> 0 in D3D; NClamp returns the other operand for NaN */
        set_result(e, in, ext3(e, rt, GLSLstd450NClamp, get(e, ARG(0)), cft(e, rt, 0), cft(e, rt, 0x3f800000u))); return 1;
    case 8: set_result(e, in, op1(e, SpvOpIsNan, e->t_bool, get(e, ARG(0)))); return 1;
    case 9: set_result(e, in, op1(e, SpvOpIsInf, e->t_bool, get(e, ARG(0)))); return 1;
    case 10: {
        const uint32_t x = get(e, ARG(0));
        const uint32_t bad = op2(e, SpvOpLogicalOr, e->t_bool, op1(e, SpvOpIsNan, e->t_bool, x), op1(e, SpvOpIsInf, e->t_bool, x));
        set_result(e, in, op1(e, SpvOpLogicalNot, e->t_bool, bad));
        return 1;
    }
    case 11: {                   /* IsNormal: exponent field neither 0 nor all ones */
        const int h = ty(e, vtype(e, ARG(0))) == e->t_f16_ && e->t_f16_;   /* f16: 5-bit exponent at bit 10 */
        const uint32_t bits = h ? op1(e, SpvOpUConvert, e->t_u32, bitcast(e, t_u16(e), get(e, ARG(0))))
                                : bitcast(e, e->t_u32, get(e, ARG(0)));
        const uint32_t ex = op3(e, SpvOpBitFieldUExtract, e->t_u32, bits, cu(e, h ? 10 : 23), cu(e, h ? 5 : 8));
        const uint32_t m1 = op2(e, SpvOpISub, e->t_u32, ex, cu(e, 1));
        set_result(e, in, op2(e, SpvOpULessThan, e->t_bool, m1, cu(e, h ? 0x1e : 0xfe)));
        return 1;
    }
    case 12: case 13: case 14: case 15: case 16: case 17: case 18: case 19: case 20: case 21: case 22: case 23:
    case 24: case 25: case 26: case 27: case 28: case 29: {
        static const uint32_t map[] = { GLSLstd450Cos, GLSLstd450Sin, GLSLstd450Tan, GLSLstd450Acos, GLSLstd450Asin,
            GLSLstd450Atan, GLSLstd450Cosh, GLSLstd450Sinh, GLSLstd450Tanh, GLSLstd450Exp2, GLSLstd450Fract,
            GLSLstd450Log2, GLSLstd450Sqrt, GLSLstd450InverseSqrt, GLSLstd450RoundEven, GLSLstd450Floor,
            GLSLstd450Ceil, GLSLstd450Trunc };
        set_result(e, in, ext1(e, rt, map[dxop - 12], get(e, ARG(0))));
        return 1;
    }
    case 30: set_result(e, in, op1(e, SpvOpBitReverse, rt, get(e, ARG(0)))); return 1;
    case 31: set_result(e, in, op1(e, SpvOpBitCount, e->t_u32, get(e, ARG(0)))); return 1;
    case 32: set_result(e, in, ext1(e, e->t_u32, GLSLstd450FindILsb, get(e, ARG(0)))); return 1;
    case 33: case 34: {          /* count of leading zeros (from the MSB), -1 when no bit is found */
        const uint32_t msb = ext1(e, e->t_u32, dxop == 33 ? GLSLstd450FindUMsb : GLSLstd450FindSMsb, get(e, ARG(0)));
        const uint32_t none = op2(e, SpvOpIEqual, e->t_bool, msb, cu(e, ~0u));
        const uint32_t clz = op2(e, SpvOpISub, e->t_u32, cu(e, 31), msb);
        set_result(e, in, op3(e, SpvOpSelect, e->t_u32, none, cu(e, ~0u), clz));
        return 1;
    }
    case 35: set_result(e, in, ext2(e, rt, GLSLstd450NMax, get(e, ARG(0)), get(e, ARG(1)))); return 1;
    case 36: set_result(e, in, ext2(e, rt, GLSLstd450NMin, get(e, ARG(0)), get(e, ARG(1)))); return 1;
    case 37: set_result(e, in, ext2(e, rt, GLSLstd450SMax, get(e, ARG(0)), get(e, ARG(1)))); return 1;
    case 38: set_result(e, in, ext2(e, rt, GLSLstd450SMin, get(e, ARG(0)), get(e, ARG(1)))); return 1;
    case 39: set_result(e, in, ext2(e, rt, GLSLstd450UMax, get(e, ARG(0)), get(e, ARG(1)))); return 1;
    case 40: set_result(e, in, ext2(e, rt, GLSLstd450UMin, get(e, ARG(0)), get(e, ARG(1)))); return 1;
    case 46: {
        /* mad: always a real fma, like dxil-spirv.  Must be deterministic across shaders: a depth-prepass VS and the
         * main-pass VS (either translator) have to produce bit-identical positions for EQUAL depth tests; an
         * unconstrained FMul+FAdd is fused in one shader and not in another (RE8 foliage flickered / turned white).
         * precise: unfused multiply + add, no contraction (dxil-spirv does the same). */
        if (in->precise) {
            const uint32_t mul = op2(e, SpvOpFMul, rt, get(e, ARG(0)), get(e, ARG(1)));
            const uint32_t add = op2(e, SpvOpFAdd, rt, mul, get(e, ARG(2)));
            bsc_spv_decorate0(&e->b, mul, SpvDecorationNoContraction);
            bsc_spv_decorate0(&e->b, add, SpvDecorationNoContraction);
            set_result(e, in, add);
        } else {
            set_result(e, in, ext3(e, rt, GLSLstd450Fma, get(e, ARG(0)), get(e, ARG(1)), get(e, ARG(2))));
        }
        return 1;
    }
    case 47: set_result(e, in, ext3(e, rt, GLSLstd450Fma, get(e, ARG(0)), get(e, ARG(1)), get(e, ARG(2)))); return 1;
    case 48: case 49: {
        const uint32_t mul = op2(e, SpvOpIMul, rt, get(e, ARG(0)), get(e, ARG(1)));
        set_result(e, in, op2(e, SpvOpIAdd, rt, mul, get(e, ARG(2))));
        return 1;
    }
    case 54: case 55: case 56: {
        const uint32_t n = (uint32_t)(dxop - 52);
        uint32_t a[4], b[4];
        for (uint32_t i = 0; i < n; ++i) { a[i] = get(e, ARG(i)); b[i] = get(e, ARG(n + i)); }
        const uint32_t vt = bsc_t_vec(&e->b, rt, n);   /* f32, or f16 (native 16-bit) */
        const uint32_t va = op(e, SpvOpCompositeConstruct, vt, a, n), vb = op(e, SpvOpCompositeConstruct, vt, b, n);
        const uint32_t d = op2(e, SpvOpDot, rt, va, vb);
        if (in->precise) bsc_spv_decorate0(&e->b, d, SpvDecorationNoContraction);
        set_result(e, in, d);
        return 1;
    }
    case 57: {                   /* createHandle(class, range id, index, non-uniform) */
        uint64_t cls, rid, nu = 0;
        if (!const_int(e, ARG(0), &cls) || !const_int(e, ARG(1), &rid)) return efail(e, "createHandle operands");
        const_int(e, ARG(3), &nu);
        const BscResource *r = NULL;
        for (uint32_t i = 0; i < e->info->res_count; ++i)
            if (e->info->res[i].cls == cls && e->info->res[i].id == rid) r = &e->info->res[i];
        if (!r) return efail(e, "createHandle: no resource %u/%u", (unsigned)cls, (unsigned)rid);
        uint64_t reg = 0;
        const int is_const = const_int(e, ARG(2), &reg);
        r = texel64_res(e, in, r);
        return finish_handle(e, in, make_handle(e, r, is_const ? 0 : get(e, ARG(2)), reg, is_const, (int)nu));
    }
    case 217: {                  /* SM 6.6 createHandleFromBinding(ResBind {lo, hi, space, class}, index, non-uniform) */
        uint64_t lo = 0, hi = 0, space = 0, cls = 0, nu = 0;
        if (!const_elem(e, ARG(0), 0, &lo) || !const_elem(e, ARG(0), 1, &hi) || !const_elem(e, ARG(0), 2, &space) ||
            !const_elem(e, ARG(0), 3, &cls))
            return efail(e, "createHandleFromBinding operands");
        const_int(e, ARG(2), &nu);
        const BscResource *r = NULL;
        for (uint32_t i = 0; i < e->info->res_count && !r; ++i) {
            const BscResource *x = &e->info->res[i];
            if (x->cls == cls && x->space == space && x->lower == lo) r = x;
        }
        if (!r) return efail(e, "createHandleFromBinding: no resource class %u space %u register %u", (unsigned)cls,
                             (unsigned)space, (unsigned)lo);
        (void)hi;
        uint64_t reg = 0;
        const int is_const = const_int(e, ARG(1), &reg);
        r = texel64_res(e, in, r);
        return finish_handle(e, in, make_handle(e, r, is_const ? 0 : get(e, ARG(1)), reg, is_const, (int)nu));
    }
    case 218: {                  /* SM 6.6 createHandleFromHeap(index, sampler heap, non-uniform): typed by annotateHandle */
        uint64_t smp = 0, nu = 0;
        if (!const_int(e, ARG(1), &smp)) return efail(e, "createHandleFromHeap operands");
        const_int(e, ARG(2), &nu);
        Handle *h = bsc_alloc(e->arena, sizeof(Handle));
        if (!h) return efail(e, "out of memory");
        memset(h, 0, sizeof(*h));
        h->mode = H_HEAP_PENDING;
        h->index = get(e, ARG(0));
        h->nonuniform = (int)nu;
        h->set = (uint32_t)smp;   /* (pending: sampler-heap flag) */
        EVal *v = eval(e, in->value);
        v->kind = EV_HANDLE;
        v->h = h;
        return !e->failed;
    }
    case 216: {                  /* SM 6.6 annotateHandle(handle, ResourceProperties {type bits, params}) */
        Handle *src = get_handle(e, ARG(0));
        if (!src) return 0;
        if (src->mode != H_HEAP_PENDING) {   /* bound resource: already typed by its binding */
            EVal *v = eval(e, in->value);
            v->kind = EV_HANDLE;
            v->h = src;
            return 1;
        }
        uint64_t type = 0, params = 0;
        if (!const_elem(e, ARG(1), 0, &type) || !const_elem(e, ARG(1), 1, &params)) return efail(e, "annotateHandle properties");
        BscResource *r = bsc_alloc(e->arena, sizeof(BscResource));
        if (!r) return efail(e, "out of memory");
        memset(r, 0, sizeof(*r));
        r->kind = (uint32_t)(type & 0xff);
        r->cls = r->kind == BSC_RK_CBUFFER ? BSC_RES_CBV : r->kind == BSC_RK_SAMPLER ? BSC_RES_SAMPLER :
                 (type & (1u << 12)) ? BSC_RES_UAV : BSC_RES_SRV;
        r->rov = (type >> 13) & 1;
        r->globally_coherent = (type >> 14) & 1;
        r->has_counter = (type >> 15) & 1;
        if (r->kind == BSC_RK_STRUCTUREDBUFFER) r->stride = (uint32_t)params;
        else if (r->kind != BSC_RK_RAWBUFFER && r->kind != BSC_RK_CBUFFER) r->comp_type = (uint32_t)(params & 0xff);
        if ((e->usage[in->value - e->f->value_base] & TEXEL64) && r->kind <= BSC_RK_TEXCUBEARRAY) r->comp_type = BSC_CT_U64;
        r->size = UINT32_MAX;
        r->global = BSC_NONE;
        r->name = "ResourceDescriptorHeap";
        if ((src->set != 0) != (r->cls == BSC_RES_SAMPLER)) return efail(e, "heap handle class does not match its heap");
        if (r->kind == BSC_RK_INVALID || r->kind == BSC_RK_TBUFFER || r->kind > BSC_RK_RTACCEL)
            return efail(e, "heap resource kind %u", r->kind);
        if (r->cls == BSC_RES_UAV && r->has_counter) return efail(e, "UAV counter");
        Handle *h = bsc_alloc(e->arena, sizeof(Handle));
        if (!h) return efail(e, "out of memory");
        memset(h, 0, sizeof(*h));
        h->res = r;
        h->uav = r->cls == BSC_RES_UAV;
        h->nonuniform = src->nonuniform;
        return finish_handle(e, in, heap_slot_handle(e, h, r, src->index, src->nonuniform));
    }
    case 160: {                  /* createHandleForLib(resource): the resource variable load already made the handle */
        Handle *src = get_handle(e, ARG(0));
        if (!src) return 0;
        EVal *v = eval(e, in->value);
        v->kind = EV_HANDLE;
        v->h = src;
        return 1;
    }
    case 141: case 142: case 143: case 144: case 145: case 146: case 147: case 148: case 149: case 150: case 151:
    case 152: case 153: case 154: case 155: case 156: case 157: case 158: case 159: case 161: case 213:
        return emit_rt_op(e, in, dxop);
    case 59: return emit_cbuffer_load(e, in);
    case 60: case 61: case 62: case 63: case 64: case 65: case 73: case 74: return emit_sample(e, in, dxop);
    case 66: return emit_texture_load(e, in);
    case 67: return emit_texture_store(e, in);
    case 178: case 179: case 180: case 181: case 182: case 183: case 184: case 185: case 186: case 187: case 188:
    case 189: case 190: case 191: case 192: case 193: case 194: case 195: case 196: case 197: case 198: case 199:
    case 200: case 201: case 202: case 203: case 204: case 205: case 206: case 207: case 208: case 209: case 210:
    case 211: case 212: case 214: case 215:
        return emit_ray_query(e, in, dxop);
    case 68: case 139: return emit_buffer_load(e, in);     /* BufferLoad, RawBufferLoad (+mask, alignment) */
    case 69: case 140: return emit_buffer_store(e, in);    /* BufferStore, RawBufferStore (+alignment) */
    case 71: set_result(e, in, bsc_c_bool(&e->b, 1)); return 1;     /* CheckAccessFullyMapped */
    case 72: return emit_get_dimensions(e, in);
    case 78: return emit_atomic(e, in, 0);
    case 79: return emit_atomic(e, in, 1);
    case 80: {                   /* barrier(flags) */
        uint64_t flags;
        if (!const_int(e, ARG(0), &flags)) return efail(e, "barrier flags");
        uint32_t sem = SpvMemorySemanticsAcquireReleaseMask;
        if (flags & 8) sem |= SpvMemorySemanticsWorkgroupMemoryMask;
        if (flags & 6) sem |= SpvMemorySemanticsUniformMemoryMask | SpvMemorySemanticsImageMemoryMask;
        const uint32_t mscope = cu(e, (flags & 2) ? SpvScopeDevice : SpvScopeWorkgroup);
        if (flags & 1) {
            const uint32_t w[3] = { cu(e, SpvScopeWorkgroup), mscope, cu(e, sem) };
            opv(e, SpvOpControlBarrier, w, 3);
        } else {
            const uint32_t w[2] = { mscope, cu(e, sem) };
            opv(e, SpvOpMemoryBarrier, w, 2);
        }
        return 1;
    }
    case 82: {                   /* discard(cond): demote to helper invocation */
        if (e->exec_model != SpvExecutionModelFragment) return efail(e, "discard outside pixel shader");
        e->demote = 1;
        uint64_t c;
        if (const_int(e, ARG(0), &c)) {
            if (c & 1) opv(e, SpvOpDemoteToHelperInvocationEXT, NULL, 0);
            return 1;
        }
        const uint32_t then = bsc_spv_id(&e->b), after = bsc_spv_id(&e->b);
        const uint32_t m[2] = { after, SpvSelectionControlMaskNone };
        opv(e, SpvOpSelectionMerge, m, 2);
        const uint32_t br[3] = { get(e, ARG(0)), then, after };
        opv(e, SpvOpBranchConditional, br, 3);
        opv(e, SpvOpLabel, &then, 1);
        opv(e, SpvOpDemoteToHelperInvocationEXT, NULL, 0);
        opv(e, SpvOpBranch, &after, 1);
        opv(e, SpvOpLabel, &after, 1);
        e->end_label[e->cur_block] = after;
        return 1;
    }
    case 83: case 84: case 85: case 86: {
        static const SpvOp map[] = { SpvOpDPdxCoarse, SpvOpDPdyCoarse, SpvOpDPdxFine, SpvOpDPdyFine };
        bsc_spv_cap(&e->b, SpvCapabilityDerivativeControl);
        if (rt != e->t_f32) {   /* Vulkan derivatives are 32-bit: widen f16, derive, narrow (as dxil-spirv) */
            const uint32_t w = op1(e, SpvOpFConvert, e->t_f32, get(e, ARG(0)));
            set_result(e, in, op1(e, SpvOpFConvert, rt, op1(e, map[dxop - 83], e->t_f32, w)));
            return 1;
        }
        set_result(e, in, op1(e, map[dxop - 83], rt, get(e, ARG(0))));
        return 1;
    }
    case 93: case 94: case 95: {
        static const SpvBuiltIn map[] = { SpvBuiltInGlobalInvocationId, SpvBuiltInWorkgroupId, SpvBuiltInLocalInvocationId };
        uint64_t comp;
        if (!const_int(e, ARG(0), &comp) || comp > 2) return efail(e, "thread id component");
        const uint32_t v3 = bsc_t_vec(&e->b, e->t_u32, 3);
        const uint32_t var = builtin_var(e, map[dxop - 93], SpvStorageClassInput, v3);
        const uint32_t ci = cu(e, (uint32_t)comp);
        set_result(e, in, load(e, e->t_u32, chain(e, bsc_t_ptr(&e->b, SpvStorageClassInput, e->t_u32), var, &ci, 1)));
        return 1;
    }
    case 96: set_result(e, in, load_builtin(e, SpvBuiltInLocalInvocationIndex, e->t_u32)); return 1;
    case 111: set_result(e, in, emit_wave_builtin(e, SpvBuiltInSubgroupLocalInvocationId)); return 1;
    case 112: set_result(e, in, emit_wave_builtin(e, SpvBuiltInSubgroupSize)); return 1;
    case 110: {
        bsc_spv_cap(&e->b, SpvCapabilityGroupNonUniform);
        set_result(e, in, op1(e, SpvOpGroupNonUniformElect, e->t_bool, scope_subgroup(e)));
        return 1;
    }
    case 113: case 114: {
        bsc_spv_cap(&e->b, SpvCapabilityGroupNonUniformVote);
        set_result(e, in, op2(e, dxop == 113 ? SpvOpGroupNonUniformAny : SpvOpGroupNonUniformAll, e->t_bool,
                              scope_subgroup(e), get(e, ARG(0))));
        return 1;
    }
    case 116: {
        bsc_spv_cap(&e->b, SpvCapabilityGroupNonUniformBallot);
        const uint32_t b = op2(e, SpvOpGroupNonUniformBallot, e->t_v4u32, scope_subgroup(e), get(e, ARG(0)));
        uint32_t comps[4];
        for (uint32_t i = 0; i < 4; ++i) { comps[i] = op2(e, SpvOpCompositeExtract, e->t_u32, b, i); e->code.w[e->code.n - 1] = i; }
        set_multi(e, in, comps, 4);
        return 1;
    }
    case 117: {                  /* WaveReadLaneAt */
        uint64_t lane;
        if (const_int(e, ARG(1), &lane)) {
            bsc_spv_cap(&e->b, SpvCapabilityGroupNonUniformBallot);
            set_result(e, in, op3(e, SpvOpGroupNonUniformBroadcast, rt, scope_subgroup(e), get(e, ARG(0)), cu(e, (uint32_t)lane)));
        } else {
            bsc_spv_cap(&e->b, SpvCapabilityGroupNonUniformShuffle);
            set_result(e, in, op3(e, SpvOpGroupNonUniformShuffle, rt, scope_subgroup(e), get(e, ARG(0)), get(e, ARG(1))));
        }
        return 1;
    }
    case 118:
        bsc_spv_cap(&e->b, SpvCapabilityGroupNonUniformBallot);
        set_result(e, in, op2(e, SpvOpGroupNonUniformBroadcastFirst, rt, scope_subgroup(e), get(e, ARG(0))));
        return 1;
    case 119: case 120: case 121: {  /* WaveActiveOp / WaveActiveBit / WavePrefixOp */
        uint64_t o = 0, sign = 0;
        if (!const_int(e, ARG(1), &o)) return efail(e, "wave op");
        if (dxop != 120) const_int(e, ARG(2), &sign);
        const int fl = is_float_ty(e, in->type);
        SpvOp sop;
        if (dxop == 120) {
            sop = o == 0 ? SpvOpGroupNonUniformBitwiseAnd : o == 1 ? SpvOpGroupNonUniformBitwiseOr : SpvOpGroupNonUniformBitwiseXor;
        } else {
            switch (o) {
            case 0: sop = fl ? SpvOpGroupNonUniformFAdd : SpvOpGroupNonUniformIAdd; break;
            case 1: sop = fl ? SpvOpGroupNonUniformFMul : SpvOpGroupNonUniformIMul; break;
            case 2: sop = fl ? SpvOpGroupNonUniformFMin : sign ? SpvOpGroupNonUniformUMin : SpvOpGroupNonUniformSMin; break;
            case 3: sop = fl ? SpvOpGroupNonUniformFMax : sign ? SpvOpGroupNonUniformUMax : SpvOpGroupNonUniformSMax; break;
            default: return efail(e, "wave op %u", (unsigned)o);
            }
        }
        if (int_width(e, in->type) == 1) return efail(e, "boolean wave op");
        bsc_spv_cap(&e->b, SpvCapabilityGroupNonUniformArithmetic);
        const uint32_t w[3] = { scope_subgroup(e), dxop == 121 ? SpvGroupOperationExclusiveScan : SpvGroupOperationReduce,
                                get(e, ARG(0)) };
        set_result(e, in, op(e, sop, rt, w, 3));
        return 1;
    }
    case 122: {
        bsc_spv_cap(&e->b, SpvCapabilityGroupNonUniformQuad);
        set_result(e, in, op3(e, SpvOpGroupNonUniformQuadBroadcast, rt, scope_subgroup(e), get(e, ARG(0)), get(e, ARG(1))));
        return 1;
    }
    case 123: {
        uint64_t dir;
        if (!const_int(e, ARG(1), &dir) || dir > 2) return efail(e, "quad op");
        bsc_spv_cap(&e->b, SpvCapabilityGroupNonUniformQuad);
        set_result(e, in, op3(e, SpvOpGroupNonUniformQuadSwap, rt, scope_subgroup(e), get(e, ARG(0)), cu(e, (uint32_t)dir)));
        return 1;
    }
    case 135: case 136: {        /* WaveAllBitCount / WavePrefixBitCount */
        bsc_spv_cap(&e->b, SpvCapabilityGroupNonUniformBallot);
        const uint32_t b = op2(e, SpvOpGroupNonUniformBallot, e->t_v4u32, scope_subgroup(e), get(e, ARG(0)));
        const uint32_t w[3] = { scope_subgroup(e), dxop == 135 ? SpvGroupOperationReduce : SpvGroupOperationExclusiveScan, b };
        set_result(e, in, op(e, SpvOpGroupNonUniformBallotBitCount, e->t_u32, w, 3));
        return 1;
    }
    case 130: {                  /* f32 -> half bits */
        const uint32_t v2 = bsc_t_vec(&e->b, e->t_f32, 2);
        const uint32_t pair = op2(e, SpvOpCompositeConstruct, v2, get(e, ARG(0)), cf(e, 0));
        set_result(e, in, ext1(e, e->t_u32, GLSLstd450PackHalf2x16, pair));
        return 1;
    }
    case 131: {                  /* half bits -> f32 */
        const uint32_t v2 = bsc_t_vec(&e->b, e->t_f32, 2);
        const uint32_t pair = ext1(e, v2, GLSLstd450UnpackHalf2x16, get(e, ARG(0)));
        uint32_t x = op2(e, SpvOpCompositeExtract, e->t_f32, pair, 0);
        e->code.w[e->code.n - 1] = 0;
        set_result(e, in, x);
        return 1;
    }
    case 90: {                   /* SampleIndex: SV_SampleIndex (runs the pixel shader per sample, as in D3D) */
        bsc_spv_cap(&e->b, SpvCapabilitySampleRateShading);
        const uint32_t var = builtin_var(e, SpvBuiltInSampleId, SpvStorageClassInput, e->t_u32);
        set_result(e, in, load(e, e->t_u32, var));
        return !e->failed;
    }
    case 91: {                   /* Coverage: SV_Coverage input (not in the signature, like SampleIndex) */
        const uint32_t var = builtin_var(e, SpvBuiltInSampleMask, SpvStorageClassInput, bsc_t_array(&e->b, e->t_u32, 1));
        const uint32_t ci = cu(e, 0);
        set_result(e, in, load(e, e->t_u32, chain(e, bsc_t_ptr(&e->b, SpvStorageClassInput, e->t_u32), var, &ci, 1)));
        return !e->failed;
    }
    case 97: case 98: case 99: {   /* EmitStream / CutStream / EmitThenCutStream(stream) */
        uint64_t stream = 0;
        if (!const_int(e, ARG(0), &stream)) return efail(e, "dynamic geometry stream");
        if (stream) {
            bsc_spv_cap(&e->b, SpvCapabilityGeometryStreams);
            const uint32_t sid = cu(e, (uint32_t)stream);
            if (dxop != 98) opv(e, SpvOpEmitStreamVertex, &sid, 1);
            if (dxop != 97) opv(e, SpvOpEndStreamPrimitive, &sid, 1);
        } else {
            if (dxop != 98) opv(e, SpvOpEmitVertex, NULL, 0);
            if (dxop != 97) opv(e, SpvOpEndPrimitive, NULL, 0);
        }
        return 1;
    }
    case 100: case 107:          /* GSInstanceID, OutputControlPointID */
        set_result(e, in, invocation_id(e));
        return !e->failed;
    case 108:                    /* PrimitiveID */
        set_result(e, in, load(e, e->t_u32, builtin_var(e, SpvBuiltInPrimitiveId, SpvStorageClassInput, e->t_u32)));
        return !e->failed;
    case 105: {                  /* DomainLocation(component) */
        uint64_t comp = 0;
        if (!const_int(e, ARG(0), &comp) || comp > 2) return efail(e, "DomainLocation component");
        const uint32_t var = builtin_var(e, SpvBuiltInTessCoord, SpvStorageClassInput, bsc_t_vec(&e->b, e->t_f32, 3));
        const uint32_t ci = cu(e, (uint32_t)comp);
        set_result(e, in, load(e, e->t_f32, chain(e, bsc_t_ptr(&e->b, SpvStorageClassInput, e->t_f32), var, &ci, 1)));
        return !e->failed;
    }
    case 103: {                  /* LoadOutputControlPoint(sig, row, col, control point) */
        uint64_t sig;
        if (!const_int(e, ARG(0), &sig) || sig >= e->info->outputs.count) return efail(e, "loadOutputControlPoint signature");
        IoVar *v = &e->out[sig];
        uint32_t st;
        const uint32_t p = io_elem_ptr(e, v, v->arrayed ? get(e, ARG(3)) : BSC_NONE, ARG(1), ARG(2), SpvStorageClassOutput, &st);
        set_result(e, in, from_io(e, load(e, st, p), st, in->type));
        return !e->failed;
    }
    case 104: case 106: {        /* LoadPatchConstant(sig, row, col) / StorePatchConstant(sig, row, col, value) */
        const int hull = e->exec_model == SpvExecutionModelTessellationControl;
        IoVar *pv = hull ? e->pout : e->pin;
        uint64_t sig;
        if (!pv || !const_int(e, ARG(0), &sig) || sig >= e->info->patch.count) return efail(e, "patch constant signature");
        IoVar *v = &pv[sig];
        uint32_t st;
        const uint32_t p = io_elem_ptr(e, v, BSC_NONE, ARG(1), ARG(2), hull ? SpvStorageClassOutput : SpvStorageClassInput, &st);
        if (dxop == 104) set_result(e, in, from_io(e, load(e, st, p), st, in->type));
        else store(e, p, to_io(e, get(e, ARG(3)), vtype(e, ARG(3)), st));
        return !e->failed;
    }
    case 168: {                  /* SetMeshOutputCounts(vertices, primitives) */
        const uint32_t w[2] = { e->info->ms_max_vertices ? get(e, ARG(0)) : cu(e, 0),
                                e->info->ms_max_primitives ? get(e, ARG(1)) : cu(e, 0) };
        opv(e, SpvOpSetMeshOutputsEXT, w, 2);
        return !e->failed;
    }
    case 169: {                  /* EmitIndices(primitive, v0, v1[, v2]) */
        if (!e->ms_index_var || !e->info->ms_max_primitives) return 1;
        const uint32_t dim = e->info->ms_topology == 1 ? 2 : 3;
        const uint32_t vt = bsc_t_vec(&e->b, e->t_u32, dim);
        uint32_t c[3];
        for (uint32_t i = 0; i < dim; ++i) c[i] = get(e, ARG(1 + i));
        const uint32_t v = op(e, SpvOpCompositeConstruct, vt, c, dim);
        const uint32_t pi = get(e, ARG(0));
        store(e, chain(e, bsc_t_ptr(&e->b, SpvStorageClassOutput, vt), e->ms_index_var, &pi, 1), v);
        return !e->failed;
    }
    case 171: case 172: return emit_mesh_store(e, in, dxop == 172);
    case 170: return efail(e, "mesh payload (amplification shaders)");
    case 126: case 127:
        set_result(e, in, bitcast(e, rt, get(e, ARG(0))));
        return 1;
    case 220: {                  /* Pack4x8(mode, x, y, z, w): 0 truncate, 1 clamp to [0, 255], 2 clamp to [-128, 127] */
        uint64_t mode = 0;
        if (!const_int(e, ARG(0), &mode) || mode > 2) return efail(e, "pack4x8 mode");
        if (int_width(e, vtype(e, ARG(1))) != 32) return efail(e, "pack4x8 of %d-bit values", int_width(e, vtype(e, ARG(1))));
        uint32_t r = 0;
        for (uint32_t k = 0; k < 4; ++k) {
            uint32_t v = value_as(e, ARG(1 + k), e->t_u32);
            if (mode) {
                const uint32_t lo = bitcast(e, e->t_i32, cu(e, mode == 1 ? 0 : (uint32_t)-128));
                const uint32_t hi = bitcast(e, e->t_i32, cu(e, mode == 1 ? 255 : 127));
                v = bitcast(e, e->t_u32, ext3(e, e->t_i32, GLSLstd450SClamp, bitcast(e, e->t_i32, v), lo, hi));
            }
            v = op2(e, SpvOpBitwiseAnd, e->t_u32, v, cu(e, 255));
            if (k) v = op2(e, SpvOpShiftLeftLogical, e->t_u32, v, cu(e, 8 * k));
            r = k ? op2(e, SpvOpBitwiseOr, e->t_u32, r, v) : v;
        }
        set_result(e, in, r);
        return !e->failed;
    }
    case 219: {                  /* Unpack4x8(mode, packed): 0 unsigned bytes, 1 signed bytes */
        uint64_t mode = 0;
        if (!const_int(e, ARG(0), &mode) || mode > 1) return efail(e, "unpack4x8 mode");
        const uint32_t et = multi_elem_type(e, in);
        if (et == BSC_NONE || int_width(e, et) != 32) return efail(e, "unpack4x8 to non-32-bit values");
        const uint32_t t = mode ? e->t_i32 : e->t_u32;
        const uint32_t pk = value_as(e, ARG(1), t);
        uint32_t comps[4];
        for (uint32_t k = 0; k < 4; ++k) {
            const uint32_t w[3] = { pk, cu(e, 8 * k), cu(e, 8) };
            const uint32_t c = op(e, mode ? SpvOpBitFieldSExtract : SpvOpBitFieldUExtract, t, w, 3);
            comps[k] = mode ? bitcast(e, e->t_u32, c) : c;
        }
        set_multi(e, in, comps, 4);
        return !e->failed;
    }
    case 163: case 164: {        /* Dot4AddI8Packed / Dot4AddU8Packed(acc, a, b): acc + sum of the four byte products */
        const int sgn = dxop == 163;
        const uint32_t t = sgn ? e->t_i32 : e->t_u32;
        const uint32_t a = value_as(e, ARG(1), t), b = value_as(e, ARG(2), t);
        uint32_t acc = value_as(e, ARG(0), t);
        for (uint32_t k = 0; k < 4; ++k) {
            const uint32_t wa[3] = { a, cu(e, 8 * k), cu(e, 8) }, wb[3] = { b, cu(e, 8 * k), cu(e, 8) };
            const uint32_t x = op(e, sgn ? SpvOpBitFieldSExtract : SpvOpBitFieldUExtract, t, wa, 3);
            const uint32_t y = op(e, sgn ? SpvOpBitFieldSExtract : SpvOpBitFieldUExtract, t, wb, 3);
            acc = op2(e, SpvOpIAdd, t, acc, op2(e, SpvOpIMul, t, x, y));
        }
        set_result(e, in, sgn ? bitcast(e, e->t_u32, acc) : acc);
        return !e->failed;
    }
    default:
        return efail(e, "DXIL op %d", dxop);
    }
}

/* ---- LLVM instructions ---- */
static SpvOp binop(Emit *e, const BscInst *in, int *ok)
{
    const int fl = is_float_ty(e, in->type);
    const int b1 = int_width(e, in->type) == 1;
    *ok = 1;
    switch (in->sub) {
    case BSC_BIN_ADD: return fl ? SpvOpFAdd : SpvOpIAdd;
    case BSC_BIN_SUB: return fl ? SpvOpFSub : SpvOpISub;
    case BSC_BIN_MUL: return fl ? SpvOpFMul : SpvOpIMul;
    case BSC_BIN_UDIV: return SpvOpUDiv;
    case BSC_BIN_SDIV: return fl ? SpvOpFDiv : SpvOpSDiv;
    case BSC_BIN_UREM: return SpvOpUMod;
    case BSC_BIN_SREM: return fl ? SpvOpFRem : SpvOpSRem;
    case BSC_BIN_SHL: return SpvOpShiftLeftLogical;
    case BSC_BIN_LSHR: return SpvOpShiftRightLogical;
    case BSC_BIN_ASHR: return SpvOpShiftRightArithmetic;
    case BSC_BIN_AND: return b1 ? SpvOpLogicalAnd : SpvOpBitwiseAnd;
    case BSC_BIN_OR: return b1 ? SpvOpLogicalOr : SpvOpBitwiseOr;
    case BSC_BIN_XOR: return b1 ? SpvOpLogicalNotEqual : SpvOpBitwiseXor;
    default: *ok = 0; return SpvOpNop;
    }
}

static SpvOp cmp_op(uint32_t pred, int *ok)
{
    *ok = 1;
    switch (pred) {
    case BSC_FCMP_OEQ: return SpvOpFOrdEqual;
    case BSC_FCMP_OGT: return SpvOpFOrdGreaterThan;
    case BSC_FCMP_OGE: return SpvOpFOrdGreaterThanEqual;
    case BSC_FCMP_OLT: return SpvOpFOrdLessThan;
    case BSC_FCMP_OLE: return SpvOpFOrdLessThanEqual;
    case BSC_FCMP_ONE: return SpvOpFOrdNotEqual;
    case BSC_FCMP_UEQ: return SpvOpFUnordEqual;
    case BSC_FCMP_UGT: return SpvOpFUnordGreaterThan;
    case BSC_FCMP_UGE: return SpvOpFUnordGreaterThanEqual;
    case BSC_FCMP_ULT: return SpvOpFUnordLessThan;
    case BSC_FCMP_ULE: return SpvOpFUnordLessThanEqual;
    case BSC_FCMP_UNE: return SpvOpFUnordNotEqual;
    case BSC_ICMP_EQ: return SpvOpIEqual;
    case BSC_ICMP_NE: return SpvOpINotEqual;
    case BSC_ICMP_UGT: return SpvOpUGreaterThan;
    case BSC_ICMP_UGE: return SpvOpUGreaterThanEqual;
    case BSC_ICMP_ULT: return SpvOpULessThan;
    case BSC_ICMP_ULE: return SpvOpULessThanEqual;
    case BSC_ICMP_SGT: return SpvOpSGreaterThan;
    case BSC_ICMP_SGE: return SpvOpSGreaterThanEqual;
    case BSC_ICMP_SLT: return SpvOpSLessThan;
    case BSC_ICMP_SLE: return SpvOpSLessThanEqual;
    default: *ok = 0; return SpvOpNop;
    }
}

static uint32_t storage_class_of(Emit *e, uint32_t addrspace)
{
    if (addrspace == 3) return SpvStorageClassWorkgroup;
    if (addrspace == 0) return SpvStorageClassPrivate;
    efail(e, "address space %u", addrspace);
    return SpvStorageClassPrivate;
}

/* pointer value (alloca, global, GEP instruction or constant GEP expression) */
static uint32_t get_ptr(Emit *e, uint32_t vid, uint32_t *sc, uint32_t *elem);

static uint32_t gep(Emit *e, uint32_t base_vid, const uint32_t *idx, uint32_t nidx, uint32_t result_type, uint32_t *sc_out,
                    uint32_t *elem_out)
{
    uint32_t sc, elem;
    const uint32_t base = get_ptr(e, base_vid, &sc, &elem);
    if (e->failed) return 0;
    uint64_t first;
    if (!nidx || !const_int(e, idx[0], &first) || first != 0) return efail(e, "GEP with a non-zero first index");
    (void)result_type;
    if (nidx == 1) { *sc_out = sc; *elem_out = elem; return base; }
    uint32_t ids[16];
    if (nidx - 1 > 16) return efail(e, "deep GEP");
    uint32_t mt = elem;                                  /* walk the real pointee type (the base may be bitcast) */
    for (uint32_t i = 1; i < nidx; ++i) {
        uint64_t c;
        const int is_const = const_int(e, idx[i], &c);
        ids[i - 1] = is_const ? cu(e, (uint32_t)c) : get(e, idx[i]);
        const BscType *t = mty(e, mt);
        if (!t) return efail(e, "GEP type");
        if (t->kind == BSC_TY_ARRAY || t->kind == BSC_TY_VECTOR) mt = t->elem;
        else if (t->kind == BSC_TY_STRUCT && is_const && c < t->count) mt = t->members[c];
        else return efail(e, "GEP into type kind %u", t->kind);
    }
    *sc_out = sc;
    *elem_out = mt;
    return chain(e, bsc_t_ptr(&e->b, (SpvStorageClass)sc, ty(e, mt)), base, ids, nidx - 1);
}

/* variable of a module global (static array: Private with its initializer; groupshared: Workgroup), on first use */
static uint32_t global_var(Emit *e, const BscValue *v, uint32_t vid)
{
    EVal *x = &e->mvals[vid];
    if (x->kind == EV_PTR) return x->id;
    const BscGlobal *g = &e->m->globals[v->inst];
    const uint32_t sc = storage_class_of(e, g->addrspace);
    const uint32_t t = ty(e, g->type);
    if (e->failed) return 0;
    const uint32_t var = bsc_spv_id(&e->b);
    uint32_t w[4] = { bsc_t_ptr(&e->b, sc, t), var, sc, 0 };
    uint32_t n = 3;
    if (sc == SpvStorageClassPrivate && g->init != BSC_NONE) {
        const BscValue *iv = bsc_value(e->m, NULL, g->init);
        if (iv && iv->kind != BSC_V_UNDEF) { w[3] = const_value(e, iv); n = 4; }
    }
    bsc_spv_words(&e->b.types, SpvOpVariable, w, n);
    if (g->name) bsc_spv_name(&e->b, var, g->name);
    x->kind = EV_PTR;
    x->id = var;
    x->sc = sc;
    x->elem = g->type;
    return var;
}

static uint32_t get_ptr(Emit *e, uint32_t vid, uint32_t *sc, uint32_t *elem)
{
    const BscValue *v = bsc_value(e->m, e->f, vid);
    if (!v) return efail(e, "bad pointer");
    if (v->kind == BSC_V_GLOBAL) {
        const uint32_t var = global_var(e, v, vid);
        *sc = e->mvals[vid].sc;
        *elem = e->mvals[vid].elem;
        return var;
    }
    if (v->kind == BSC_V_CEXPR) {
        if (v->ce_op == BSC_I_GEP) return gep(e, v->elems[0], v->elems + 1, v->count - 1, v->type, sc, elem);
        if (v->ce_op == BSC_I_CAST && v->count == 1) return get_ptr(e, v->elems[0], sc, elem);
        return efail(e, "constant expression pointer");
    }
    EVal *x = eval(e, vid);
    if ((e->cfg->nremat && bsc_cfg_remat(e->cfg, e->cur_block, vid)) || (flat_remat_here(e, vid) &&
        e->f->insts[v->inst].op != BSC_I_ALLOCA))
        x = remat(e, vid);
    if (!x || x->kind != EV_PTR) return efail(e, "not a pointer");
    *sc = x->sc;
    *elem = x->elem;
    if (e->in_clone && vid >= e->f->value_base && e->ovr[vid - e->f->value_base]) return e->ovr[vid - e->f->value_base];
    return x->id;
}

static void set_ptr(Emit *e, const BscInst *in, uint32_t id, uint32_t sc, uint32_t elem)
{
    EVal *v = eval(e, in->value);
    if (e->in_clone) e->ovr[in->value - e->f->value_base] = id;
    else v->id = id;
    v->kind = EV_PTR;
    v->sc = sc;
    v->elem = elem;
}

/* scalars or vectors of the same total width (as SPIR-V sees them: min precision is 32-bit) */
static int same_bits(Emit *e, uint32_t a, uint32_t b)
{
    const BscType *x = mty(e, a), *y = mty(e, b);
    if (!x || !y) return 0;
    uint32_t nx = 1, ny = 1;
    if (x->kind == BSC_TY_VECTOR) { nx = x->count; x = mty(e, x->elem); }
    if (y->kind == BSC_TY_VECTOR) { ny = y->count; y = mty(e, y->elem); }
    if (!x || !y) return 0;
    const uint32_t wx = x->kind == BSC_TY_INT ? (x->width == 64 ? 64 : 32) : x->kind == BSC_TY_DOUBLE ? 64 :
                        x->kind == BSC_TY_FLOAT || x->kind == BSC_TY_HALF ? 32 : 0;
    const uint32_t wy = y->kind == BSC_TY_INT ? (y->width == 64 ? 64 : 32) : y->kind == BSC_TY_DOUBLE ? 64 :
                        y->kind == BSC_TY_FLOAT || y->kind == BSC_TY_HALF ? 32 : 0;
    if ((x->kind == BSC_TY_INT && x->width == 1) || (y->kind == BSC_TY_INT && y->width == 1)) return 0;
    return wx && wy && wx * nx == wy * ny;
}

static int emit_cast(Emit *e, const BscInst *in)
{
    const uint32_t src_t = vtype(e, in->ops[0]);
    {   /* pointer bitcast: the same pointer; loads, stores and GEPs go by the real pointee type */
        const BscType *st = mty(e, src_t);
        if (st && st->kind == BSC_TY_POINTER && in->sub == BSC_CAST_BITCAST) {
            uint32_t sc, elem;
            const uint32_t p = get_ptr(e, in->ops[0], &sc, &elem);
            if (e->failed) return 0;
            set_ptr(e, in, p, sc, elem);
            return 1;
        }
    }
    const uint32_t x = get(e, in->ops[0]);
    const uint32_t rt = ty(e, in->type);
    const int sw = int_width(e, src_t), dw = int_width(e, in->type);
    uint32_t r = 0;
    switch (in->sub) {
    case BSC_CAST_TRUNC: {
        const uint32_t st = ty(e, src_t);
        if (dw == 1) r = op2(e, SpvOpINotEqual, e->t_bool, op2(e, SpvOpBitwiseAnd, st, x, cut(e, st, 1)), cut(e, st, 0));
        else if (real16(e, dw)) r = op1(e, SpvOpUConvert, rt, x);                    /* 32/64 -> real 16 */
        else if (sw == 64) r = op1(e, SpvOpUConvert, rt, x);
        else if (real16(e, sw)) r = op2(e, SpvOpBitwiseAnd, rt, op1(e, SpvOpUConvert, e->t_u32, x), cu(e, (1u << dw) - 1));
        else if (dw < 32) r = op2(e, SpvOpBitwiseAnd, rt, x, cu(e, (1u << dw) - 1));
        else r = x;
        break;
    }
    case BSC_CAST_ZEXT: case BSC_CAST_SEXT:
        if (sw == 1 && real16(e, dw)) {
            r = op3(e, SpvOpSelect, rt, x, c16(e, rt, in->sub == BSC_CAST_SEXT ? 0xffffu : 1u), c16(e, rt, 0));
        } else if (real16(e, sw)) {          /* real 16 -> 32/64: a real sign or zero extension */
            r = op1(e, in->sub == BSC_CAST_SEXT ? SpvOpSConvert : SpvOpUConvert, rt, x);
        } else if (real16(e, dw)) {          /* i8 (zero-extended in 32 bits) -> real 16 */
            const uint32_t v = in->sub == BSC_CAST_SEXT && sw < 32 ? op3(e, SpvOpBitFieldSExtract, e->t_u32, x, cu(e, 0), cu(e, (uint32_t)sw)) : x;
            r = op1(e, SpvOpUConvert, rt, v);
        } else if (sw == 1) {
            const int wide = dw == 64;
            const uint32_t one = in->sub == BSC_CAST_SEXT ? (wide ? bsc_c_u64(&e->b, ~0ull) : cu(e, dw < 32 ? (1u << dw) - 1 : ~0u))
                                                        : (wide ? bsc_c_u64(&e->b, 1) : cu(e, 1));
            r = op3(e, SpvOpSelect, rt, x, one, wide ? bsc_c_u64(&e->b, 0) : cu(e, 0));
        } else if (dw == 64) {
            uint32_t v = x;
            if (in->sub == BSC_CAST_SEXT && sw < 32) v = op3(e, SpvOpBitFieldSExtract, e->t_u32, x, cu(e, 0), cu(e, sw));
            r = op1(e, in->sub == BSC_CAST_SEXT ? SpvOpSConvert : SpvOpUConvert, rt, v);
        } else if (in->sub == BSC_CAST_SEXT && sw < 32) {
            r = op3(e, SpvOpBitFieldSExtract, e->t_u32, x, cu(e, 0), cu(e, sw));
            if (dw < 32) r = op2(e, SpvOpBitwiseAnd, rt, r, cu(e, (1u << dw) - 1));
        } else if (in->sub == BSC_CAST_ZEXT && sw < 32) {
            r = op2(e, SpvOpBitwiseAnd, rt, x, cu(e, (1u << sw) - 1));
        } else {
            r = x;
        }
        break;
    case BSC_CAST_FPTOUI: case BSC_CAST_FPTOSI:
        if (dw == 1) { r = op2(e, SpvOpFUnordNotEqual, e->t_bool, x, cft(e, ty(e, src_t), 0)); break; }
        r = op1(e, in->sub == BSC_CAST_FPTOUI ? SpvOpConvertFToU : SpvOpConvertFToS, rt, x);
        break;
    case BSC_CAST_UITOFP: case BSC_CAST_SITOFP:
        if (sw == 1) {
            const uint32_t one = cft(e, rt, 0x3f800000u), mone = cft(e, rt, 0xbf800000u);
            r = op3(e, SpvOpSelect, rt, x, in->sub == BSC_CAST_SITOFP ? mone : one, bsc_c_null(&e->b, rt));
            break;
        }
        {
            uint32_t v = x;
            if (in->sub == BSC_CAST_SITOFP && sw < 32 && !real16(e, sw)) v = op3(e, SpvOpBitFieldSExtract, e->t_u32, x, cu(e, 0), cu(e, sw));
            r = op1(e, in->sub == BSC_CAST_UITOFP ? SpvOpConvertUToF : SpvOpConvertSToF, rt, v);
        }
        break;
    case BSC_CAST_FPTRUNC: case BSC_CAST_FPEXT:
        r = ty(e, src_t) == rt ? x : op1(e, SpvOpFConvert, rt, x);
        break;
    case BSC_CAST_BITCAST:
        r = ty(e, src_t) == rt ? x : bitcast(e, rt, x);
        break;
    default:
        return efail(e, "cast %u", in->sub);
    }
    if (e->failed) return 0;
    if (r == x) {          /* identity: the result is the operand */
        op1(e, SpvOpCopyObject, rt, x);
        set_result(e, in, e->code.w[e->code.n - 2]);
        return 1;
    }
    set_result(e, in, r);
    return 1;
}

static int emit_inst(Emit *e, const BscInst *in)
{
    switch (in->op) {
    case BSC_I_PHI: return 1;                    /* emitted with the block */
    case BSC_I_RET: case BSC_I_BR: case BSC_I_SWITCH: case BSC_I_UNREACHABLE: return 1;   /* terminators: CFG */
    case BSC_I_BINOP: {
        int ok;
        const SpvOp o = binop(e, in, &ok);
        if (!ok) return efail(e, "binop %u", in->sub);
        const int w = is_float_ty(e, in->type) ? 32 : int_width(e, in->type);
        if (w > 1 && w < 32 && !real16(e, w)) {
            /* 8/16-bit integers live zero-extended in 32-bit registers: D3D wraps at the type's width (a 16-bit
             * loop counter counting from 0xffff wraps to 0), so results that can leave the range are masked and
             * signed operations see sign-extended operands */
            if (mty(e, in->type)->kind != BSC_TY_INT) return efail(e, "%d-bit vector arithmetic", w);
            uint32_t a = get(e, in->ops[0]), b = get(e, in->ops[1]);
            const int sgn = in->sub == BSC_BIN_SDIV || in->sub == BSC_BIN_SREM || in->sub == BSC_BIN_ASHR;
            if (sgn) {
                a = op3(e, SpvOpBitFieldSExtract, e->t_u32, a, cu(e, 0), cu(e, (uint32_t)w));
                if (in->sub != BSC_BIN_ASHR) b = op3(e, SpvOpBitFieldSExtract, e->t_u32, b, cu(e, 0), cu(e, (uint32_t)w));
            }
            uint32_t r = op2(e, o, e->t_u32, a, b);
            if (sgn || in->sub == BSC_BIN_ADD || in->sub == BSC_BIN_SUB || in->sub == BSC_BIN_MUL || in->sub == BSC_BIN_SHL)
                r = op2(e, SpvOpBitwiseAnd, e->t_u32, r, cu(e, (1u << w) - 1));
            set_result(e, in, r);
            return !e->failed;
        }
        uint32_t r = op2(e, o, ty(e, in->type), get(e, in->ops[0]), get(e, in->ops[1]));
        if (in->precise && is_float_ty(e, in->type)) bsc_spv_decorate0(&e->b, r, SpvDecorationNoContraction);
        set_result(e, in, r);
        return !e->failed;
    }
    case BSC_I_CMP: {
        int ok;
        const SpvOp o = cmp_op(in->sub, &ok);
        if (in->sub == BSC_FCMP_FALSE || in->sub == BSC_FCMP_TRUE) {
            set_result(e, in, op1(e, SpvOpCopyObject, e->t_bool, bsc_c_bool(&e->b, in->sub == BSC_FCMP_TRUE)));
            return 1;
        }
        if (in->sub == BSC_FCMP_ORD || in->sub == BSC_FCMP_UNO) {
            const uint32_t a = get(e, in->ops[0]), b = get(e, in->ops[1]);
            const uint32_t nan = op2(e, SpvOpLogicalOr, e->t_bool, op1(e, SpvOpIsNan, e->t_bool, a), op1(e, SpvOpIsNan, e->t_bool, b));
            set_result(e, in, in->sub == BSC_FCMP_UNO ? nan : op1(e, SpvOpLogicalNot, e->t_bool, nan));
            return 1;
        }
        if (!ok) return efail(e, "predicate %u", in->sub);
        SpvOp oo = o;
        if (int_width(e, vtype(e, in->ops[0])) == 1) {   /* bool comparisons */
            if (o == SpvOpIEqual) oo = SpvOpLogicalEqual;
            else if (o == SpvOpINotEqual) oo = SpvOpLogicalNotEqual;
            else return efail(e, "ordered compare of i1");
        }
        uint32_t a = get(e, in->ops[0]), b = get(e, in->ops[1]);
        const int w = int_width(e, vtype(e, in->ops[0]));
        if (w > 1 && w < 32 && !real16(e, w) && (oo == SpvOpSGreaterThan || oo == SpvOpSGreaterThanEqual || oo == SpvOpSLessThan ||
                                oo == SpvOpSLessThanEqual)) {   /* narrow signed compare: sign-extend */
            if (mty(e, vtype(e, in->ops[0]))->kind != BSC_TY_INT) return efail(e, "%d-bit vector compare", w);
            a = op3(e, SpvOpBitFieldSExtract, e->t_u32, a, cu(e, 0), cu(e, (uint32_t)w));
            b = op3(e, SpvOpBitFieldSExtract, e->t_u32, b, cu(e, 0), cu(e, (uint32_t)w));
        }
        set_result(e, in, op2(e, oo, ty(e, in->type), a, b));
        return !e->failed;
    }
    case BSC_I_CAST: return emit_cast(e, in);
    case BSC_I_SELECT: {
        const uint32_t r = op3(e, SpvOpSelect, ty(e, in->type), get(e, in->ops[2]), get(e, in->ops[0]), get(e, in->ops[1]));
        set_result(e, in, r);
        return !e->failed;
    }
    case BSC_I_EXTRACTVAL: {
        if (in->count != 2) return efail(e, "nested extractvalue");
        const uint32_t idx = in->ops[1];
        if ((e->cfg->nren && !e->no_rename && bsc_cfg_rename(e->cfg, e->cur_block, in->ops[0]) != in->ops[0]) ||
            flat_load_here(e, in->ops[0])) {
            /* SSA repair: the aggregate reaches this block through a struct phi */
            op1(e, SpvOpCopyObject, ty(e, in->type), get_comp(e, in->ops[0], idx, vtype(e, in->ops[0])));
            set_result(e, in, e->code.w[e->code.n - 2]);
            return !e->failed;
        }
        const EVal *agg = eval(e, in->ops[0]);
        if (!agg) return efail(e, "extractvalue operand");
        if (agg->kind == EV_MULTI) {
            if (idx >= agg->ncomps) return efail(e, "extractvalue index %u", idx);
            op1(e, SpvOpCopyObject, ty(e, in->type), agg->comps[idx]);
            set_result(e, in, e->code.w[e->code.n - 2]);
            return 1;
        }
        const uint32_t r = op2(e, SpvOpCompositeExtract, ty(e, in->type), get(e, in->ops[0]), idx);
        e->code.w[e->code.n - 1] = idx;
        set_result(e, in, r);
        return !e->failed;
    }
    case BSC_I_EXTRACTELT: {
        uint64_t c;
        if (const_int(e, in->ops[1], &c)) {
            const uint32_t r = op2(e, SpvOpCompositeExtract, ty(e, in->type), get(e, in->ops[0]), 0);
            e->code.w[e->code.n - 1] = (uint32_t)c;
            set_result(e, in, r);
        } else {
            set_result(e, in, op2(e, SpvOpVectorExtractDynamic, ty(e, in->type), get(e, in->ops[0]), get(e, in->ops[1])));
        }
        return !e->failed;
    }
    case BSC_I_INSERTELT: {
        set_result(e, in, op3(e, SpvOpVectorInsertDynamic, ty(e, in->type), get(e, in->ops[0]), get(e, in->ops[1]),
                              get(e, in->ops[2])));
        return !e->failed;
    }
    case BSC_I_ALLOCA: {
        uint64_t n = 1;
        if (in->count && !const_int(e, in->ops[0], &n)) return efail(e, "dynamic alloca");
        if (n != 1) return efail(e, "alloca count %u", (unsigned)n);
        const uint32_t et = ty(e, in->aux);
        const uint32_t var = bsc_spv_id(&e->b);
        const uint32_t w[3] = { bsc_t_ptr(&e->b, SpvStorageClassFunction, et), var, SpvStorageClassFunction };
        bsc_spv_words(&e->vars, SpvOpVariable, w, 3);
        set_ptr(e, in, var, SpvStorageClassFunction, in->aux);
        return !e->failed;
    }
    case BSC_I_GEP: {
        uint32_t sc, elem;
        const uint32_t p = gep(e, in->ops[0], in->ops + 1, in->count - 1, in->type, &sc, &elem);
        if (e->failed) return 0;
        set_ptr(e, in, p, sc, elem);
        return 1;
    }
    case BSC_I_LOAD: {
        uint32_t element;
        const uint32_t rg = e->lib ? bsc_resource_load(e->m, e->f, in, &element) : BSC_NONE;
        if (rg != BSC_NONE) {   /* DXR library resource variable: its handle (createHandleForLib passes it on) */
            const BscResource *r = NULL;
            for (uint32_t i = 0; i < e->info->res_count && !r; ++i)
                if (e->info->res[i].global == rg) r = &e->info->res[i];
            if (!r) return efail(e, "load of an undeclared resource variable");
            uint64_t idx = 0;
            const int is_const = element == BSC_NONE || const_int(e, element, &idx);
            return finish_handle(e, in, make_handle(e, r, is_const ? 0 : get(e, element), idx, is_const, 0));
        }
        uint32_t sc, elem;
        const uint32_t p = get_ptr(e, in->ops[0], &sc, &elem);
        if (e->failed) return 0;
        const uint32_t have = ty(e, elem), want = ty(e, in->type);
        if (have == want) { set_result(e, in, load(e, want, p)); return !e->failed; }
        if (!same_bits(e, elem, in->type)) return efail(e, "load through a pointer cast");
        set_result(e, in, bitcast(e, want, load(e, have, p)));   /* through a bitcast pointer */
        return !e->failed;
    }
    case BSC_I_STORE: {
        uint32_t sc, elem;
        const uint32_t p = get_ptr(e, in->ops[0], &sc, &elem);
        if (e->failed) return 0;
        const uint32_t vt = vtype(e, in->ops[1]), have = ty(e, elem);
        uint32_t v = get(e, in->ops[1]);
        if (ty(e, vt) != have) {
            if (!same_bits(e, elem, vt)) return efail(e, "store through a pointer cast");
            v = bitcast(e, have, v);
        }
        store(e, p, v);
        return !e->failed;
    }
    case BSC_I_ATOMICRMW: {
        uint32_t sc, elem;
        const uint32_t p = get_ptr(e, in->ops[0], &sc, &elem);
        if (e->failed) return 0;
        static const SpvOp map[] = { SpvOpAtomicExchange, SpvOpAtomicIAdd, SpvOpAtomicISub, SpvOpAtomicAnd, SpvOpNop,
                                     SpvOpAtomicOr, SpvOpAtomicXor, SpvOpAtomicSMax, SpvOpAtomicSMin, SpvOpAtomicUMax,
                                     SpvOpAtomicUMin };
        if (in->sub >= 11 || map[in->sub] == SpvOpNop) return efail(e, "atomicrmw op %u", in->sub);
        const int aw = int_width(e, in->type);
        if (aw != 32 && aw != 64) return efail(e, "%d-bit atomicrmw", aw);
        if (aw == 64) bsc_spv_cap(&e->b, SpvCapabilityInt64Atomics);
        const uint32_t scope = cu(e, sc == SpvStorageClassWorkgroup ? SpvScopeWorkgroup : SpvScopeInvocation);
        const uint32_t w[4] = { p, scope, cu(e, 0), get(e, in->ops[1]) };
        set_result(e, in, op(e, map[in->sub], ty(e, in->type), w, 4));
        return !e->failed;
    }
    case BSC_I_CMPXCHG: {         /* groupshared compare-exchange: {old value, success} */
        uint32_t sc, elem;
        const uint32_t p = get_ptr(e, in->ops[0], &sc, &elem);
        if (e->failed) return 0;
        const uint32_t vt = member_type(e, in->type, 0);
        if (vt == e->t_u64) bsc_spv_cap(&e->b, SpvCapabilityInt64Atomics);
        else if (vt != e->t_u32) return efail(e, "cmpxchg on a non-32/64-bit value");
        const uint32_t scope = cu(e, sc == SpvStorageClassWorkgroup ? SpvScopeWorkgroup : SpvScopeInvocation);
        const uint32_t cmp = get(e, in->ops[1]);
        const uint32_t w[6] = { p, scope, cu(e, 0), cu(e, 0), get(e, in->ops[2]), cmp };
        const uint32_t old = op(e, SpvOpAtomicCompareExchange, vt, w, 6);
        const uint32_t comps[2] = { old, op2(e, SpvOpIEqual, e->t_bool, old, cmp) };
        set_multi(e, in, comps, 2);
        return !e->failed;
    }
    case BSC_I_CALL: {
        const int dxop = bsc_dxil_op(e->m, e->f, in);
        if (dxop < 0) {
            const BscValue *c = bsc_value(e->m, e->f, in->ops[0]);
            const char *name = c && c->kind == BSC_V_FUNCTION ? e->m->functions[c->inst].name : NULL;
            if (name && !strncmp(name, "llvm.", 5)) return 1;     /* lifetime markers, dbg */
            return efail(e, "call to %s", name ? name : "?");
        }
        return emit_dxop(e, in, dxop);
    }
    default:
        return efail(e, "instruction %u", in->op);
    }
}

/* ---- blocks ---- */
static void add_patch(Emit *e, uint32_t at, uint32_t pred)
{
    if (e->patch_count == e->patch_cap) {
        const uint32_t cap = e->patch_cap ? e->patch_cap * 2 : 256;
        uint32_t *a = realloc(e->patch_at, cap * 4), *p = realloc(e->patch_pred, cap * 4);
        if (!a || !p) { free(a ? a : e->patch_at); free(p ? p : e->patch_pred); e->patch_at = e->patch_pred = NULL; efail(e, "out of memory"); return; }
        e->patch_at = a; e->patch_pred = p; e->patch_cap = cap;
    }
    e->patch_at[e->patch_count] = at;
    e->patch_pred[e->patch_count++] = pred;
}

static int emit_block(Emit *e, uint32_t bi)
{
    const BscCBlock *cb = &e->cfg->b[bi];
    e->cur_block = bi;
    e->end_label[bi] = e->label[bi];
    if (bi == e->cfg->entry) {
        /* the function's first block: variables are inserted here later */
        const uint32_t br = e->label[cb->succ[0]];
        opv(e, SpvOpBranch, &br, 1);
        return 1;
    }
    opv(e, SpvOpLabel, &e->label[bi], 1);
    e->in_clone = cb->clone;
    for (uint32_t p = 0; p < cb->nphi; ++p) {
        const BscPhi *phi = &cb->phis[p];
        const BscType *pt = mty(e, phi->type);
        if (pt && pt->kind == BSC_TY_STRUCT && phi->result >= BSC_SYN_BASE && phi->result < BSC_SYN_CONST &&
            pt->name && !strstr(pt->name, "dx.types.Handle") && pt->count <= 8) {
            /* SSA repair of a multi-value result: one phi per component */
            if (!phi->count) return efail(e, "phi without incoming values");
            for (uint32_t mi = 0; mi < pt->count; ++mi) {
                const uint32_t res = get_comp(e, phi->result, mi, phi->type);
                uint32_t *w = malloc((2 + 2 * phi->count) * sizeof(uint32_t));
                if (!w) return efail(e, "out of memory");
                w[0] = member_type(e, phi->type, mi);
                w[1] = res;
                e->no_rename = 1;
                for (uint32_t k = 0; k < phi->count; ++k) { w[2 + 2 * k] = get_comp(e, phi->in[k].value, mi, phi->type); w[3 + 2 * k] = 0; }
                e->no_rename = 0;
                const uint32_t start = e->code.n;
                opv(e, SpvOpPhi, w, 2 + 2 * phi->count);
                for (uint32_t k = 0; k < phi->count; ++k) add_patch(e, start + 1 + 3 + 2 * k, phi->in[k].pred);
                free(w);
            }
            continue;
        }
        if (!pt || pt->kind == BSC_TY_STRUCT || pt->kind == BSC_TY_POINTER) return efail(e, "phi of type kind %u", pt ? pt->kind : 99);
        const uint32_t t = ty(e, phi->type);
        uint32_t id;
        if (phi->result >= BSC_SYN_BASE) id = get(e, phi->result);
        else if (cb->clone) {
            const uint32_t a = e->cfg->nalias ? bsc_cfg_alias(e->cfg, bi, phi->result) : BSC_NONE;
            uint32_t *slot = a != BSC_NONE && a - BSC_SYN_BASE < e->syn_count ? &e->syn[a - BSC_SYN_BASE] : NULL;
            id = slot && *slot ? *slot : bsc_spv_id(&e->b);   /* an alias referenced earlier: define that id */
            if (slot) *slot = id;
            e->ovr[phi->result - e->f->value_base] = id;
        }
        else { EVal *v = eval(e, phi->result); if (!v->id) v->id = bsc_spv_id(&e->b); v->kind = EV_ID; id = v->id; }
        if (!phi->count) return efail(e, "phi without incoming values");
        uint32_t *w = malloc((2 + 2 * phi->count) * sizeof(uint32_t));
        if (!w) return efail(e, "out of memory");
        w[0] = t;
        w[1] = id;
        e->no_rename = 1;
        for (uint32_t k = 0; k < phi->count; ++k) { w[2 + 2 * k] = get(e, phi->in[k].value); w[3 + 2 * k] = 0; }
        e->no_rename = 0;
        const uint32_t start = e->code.n;
        opv(e, SpvOpPhi, w, 2 + 2 * phi->count);
        for (uint32_t k = 0; k < phi->count; ++k) add_patch(e, start + 1 + 3 + 2 * k, phi->in[k].pred);
        free(w);
    }
    if (e->cfg->flat && cb->body && cb->src != BSC_NONE) {   /* state machine: the block's DXIL phis from their variables */
        const BscBlock *blk = &e->f->blocks[cb->src];
        for (uint32_t i = 0; i < blk->count; ++i) {
            const BscInst *in = &e->f->insts[blk->first + i];
            if (in->op != BSC_I_PHI) continue;
            const BscType *pt = mty(e, in->type);
            if (!pt || pt->kind == BSC_TY_STRUCT || pt->kind == BSC_TY_POINTER) return efail(e, "phi of type kind %u", pt ? pt->kind : 99);
            const uint32_t t = ty(e, in->type);
            const uint32_t id = load(e, t, flat_var(e, in->value, ~0u, t));
            EVal *v = eval(e, in->value);
            if (v->id && v->id != id) { op1(e, SpvOpCopyObject, t, id); e->code.w[e->code.n - 2] = v->id; }
            else v->id = id;
            v->kind = EV_ID;
        }
    }
    if (cb->body && cb->src != BSC_NONE) {
        const BscBlock *blk = &e->f->blocks[cb->src];
        for (uint32_t i = 0; i < blk->count; ++i) {
            const BscInst *in = &e->f->insts[blk->first + i];
            if (!emit_inst(e, in)) { e->in_clone = 0; return 0; }
        }
    }
    if (cb->ncopies) {   /* state machine: DXIL phi copies on leaving (all values read first, then stored) */
        uint32_t *vals = malloc(cb->ncopies * sizeof(uint32_t));
        if (!vals) return efail(e, "out of memory");
        for (uint32_t i = 0; i < cb->ncopies; ++i)
            vals[i] = cb->copies[i].value >= BSC_SYN_UNDEF ? 0 : get(e, cb->copies[i].value);
        for (uint32_t i = 0; i < cb->ncopies; ++i) {
            if (!vals[i]) continue;
            const uint32_t t = ty(e, vtype(e, cb->copies[i].phi));
            store(e, flat_var(e, cb->copies[i].phi, ~0u, t), vals[i]);
        }
        free(vals);
    }
    /* state machine (BSC_T_COND without term_inst): the compare goes before the merge instruction */
    uint32_t pre_cond = 0, pre_sel = 0;
    if (cb->term == BSC_T_COND && cb->term_inst == BSC_NONE)
        pre_cond = op2(e, SpvOpIEqual, e->t_bool, get(e, cb->selector), cu(e, cb->cond_value));
    /* terminator operands before the merge instruction (a state machine may load them from variables) */
    if (cb->term == BSC_T_COND && cb->term_inst != BSC_NONE) pre_cond = get(e, e->f->insts[cb->term_inst].ops[2]);
    if (cb->term == BSC_T_SWITCH) pre_sel = get(e, cb->term_inst == BSC_NONE ? cb->selector : e->f->insts[cb->term_inst].ops[0]);
    /* merge + terminator */
    if (cb->merge_kind == BSC_MERGE_LOOP) {
        const uint32_t w[3] = { e->label[cb->merge], e->label[cb->cont], SpvLoopControlMaskNone };
        opv(e, SpvOpLoopMerge, w, 3);
    } else if (cb->merge_kind == BSC_MERGE_SELECTION) {
        const uint32_t w[2] = { e->label[cb->merge], SpvSelectionControlMaskNone };
        opv(e, SpvOpSelectionMerge, w, 2);
    }
    switch (cb->term) {
    case BSC_T_BRANCH: opv(e, SpvOpBranch, &e->label[cb->succ[0]], 1); break;
    case BSC_T_COND: {
        if (cb->term_inst == BSC_NONE) {             /* state machine: selector == value */
            const uint32_t w[3] = { pre_cond, e->label[cb->succ[0]], e->label[cb->succ[1]] };
            opv(e, SpvOpBranchConditional, w, 3);
            break;
        }
        const uint32_t w[3] = { pre_cond, e->label[cb->succ[0]], e->label[cb->succ[1]] };
        opv(e, SpvOpBranchConditional, w, 3);
        break;
    }
    case BSC_T_SWITCH: {
        if (cb->term_inst == BSC_NONE) {             /* dispatch on a selector */
            uint32_t *w = malloc((2 + 2 * cb->nsucc) * sizeof(uint32_t));
            if (!w) return efail(e, "out of memory");
            w[0] = pre_sel;
            w[1] = e->label[cb->succ[0]];
            for (uint32_t k = 1; k < cb->nsucc; ++k) { w[2 * k] = k; w[2 * k + 1] = e->label[cb->succ[k]]; }
            opv(e, SpvOpSwitch, w, 2 * cb->nsucc);
            free(w);
            break;
        }
        const BscInst *t = &e->f->insts[cb->term_inst];
        const uint32_t cases = cb->nsucc - 1;
        uint32_t *w = malloc((2 + 2 * cases) * sizeof(uint32_t));
        if (!w) return efail(e, "out of memory");
        w[0] = pre_sel;
        w[1] = e->label[cb->succ[0]];
        for (uint32_t k = 0; k < cases; ++k) {
            uint64_t c;
            if (!const_int(e, t->ops[2 + 2 * k], &c)) { free(w); return efail(e, "switch case value"); }
            if (int_width(e, vtype(e, t->ops[0])) != 32) { free(w); return efail(e, "switch on non-32-bit value"); }
            w[2 + 2 * k] = (uint32_t)c;
            w[3 + 2 * k] = e->label[cb->succ[1 + k]];
        }
        opv(e, SpvOpSwitch, w, 2 + 2 * cases);
        free(w);
        break;
    }
    case BSC_T_RET: opv(e, SpvOpReturn, NULL, 0); break;
    case BSC_T_UNREACHABLE: opv(e, SpvOpUnreachable, NULL, 0); break;
    }
    if (cb->clone) {
        /* values of a clone are only used inside it */
        if (cb->body && cb->src != BSC_NONE) {
            const BscBlock *blk = &e->f->blocks[cb->src];
            for (uint32_t i = 0; i < blk->count; ++i) {
                const BscInst *in = &e->f->insts[blk->first + i];
                if (in->value != BSC_NONE) e->ovr[in->value - e->f->value_base] = 0;
            }
        }
        for (uint32_t p = 0; p < cb->nphi; ++p)
            if (cb->phis[p].result < BSC_SYN_BASE) e->ovr[cb->phis[p].result - e->f->value_base] = 0;
    }
    e->in_clone = 0;
    return !e->failed;
}

/* ---- setup ---- */
static int compute_usage(Emit *e)
{
    for (uint32_t i = 0; i < e->f->inst_count; ++i) {
        const BscInst *in = &e->f->insts[i];
        if (in->op != BSC_I_EXTRACTVAL || in->count < 2) continue;
        const uint32_t agg = in->ops[0];
        if (agg < e->f->value_base || agg - e->f->value_base >= e->f->value_count) continue;
        if (in->ops[1] < 32) e->usage[agg - e->f->value_base] |= 1u << in->ops[1];
    }
    /* 64-bit texels: DXIL declares RWTexture2D<uint64_t> with a 32-bit component type; only a 64-bit atomic on it shows
     * the real texel size (as dxil-spirv infers it). Mark the handle value, and through annotateHandle its source. */
    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t i = e->f->inst_count; i-- > 0;) {
            const BscInst *in = &e->f->insts[i];
            if (in->op != BSC_I_CALL || in->count < 3) continue;
            const int dxop = bsc_dxil_op(e->m, e->f, in);
            const uint32_t hv = in->ops[2];
            if (hv < e->f->value_base || hv - e->f->value_base >= e->f->value_count) continue;
            if ((dxop == 78 || dxop == 79) && int_width(e, in->type) == 64) e->usage[hv - e->f->value_base] |= TEXEL64;
            else if (dxop == 216 && in->value != BSC_NONE && (e->usage[in->value - e->f->value_base] & TEXEL64))
                e->usage[hv - e->f->value_base] |= TEXEL64;
        }
    }
    return 1;
}

static uint32_t exec_model_of(uint32_t stage)
{
    switch (stage) {
    case BSC_STAGE_VERTEX: return SpvExecutionModelVertex;
    case BSC_STAGE_PIXEL: return SpvExecutionModelFragment;
    case BSC_STAGE_COMPUTE: return SpvExecutionModelGLCompute;
    case BSC_STAGE_MESH: return SpvExecutionModelMeshEXT;
    case BSC_STAGE_GEOMETRY: return SpvExecutionModelGeometry;
    case BSC_STAGE_HULL: return SpvExecutionModelTessellationControl;
    case BSC_STAGE_DOMAIN: return SpvExecutionModelTessellationEvaluation;
    case BSC_STAGE_RAYGEN: return SpvExecutionModelRayGenerationKHR;
    case BSC_STAGE_INTERSECTION: return SpvExecutionModelIntersectionKHR;
    case BSC_STAGE_ANYHIT: return SpvExecutionModelAnyHitKHR;
    case BSC_STAGE_CLOSESTHIT: return SpvExecutionModelClosestHitKHR;
    case BSC_STAGE_MISS: return SpvExecutionModelMissKHR;
    case BSC_STAGE_CALLABLE: return SpvExecutionModelCallableKHR;
    default: return ~0u;
    }
}

/* Native 16-bit (-enable-16bit-types) is a module-wide flag: DXC sets it on every shader built with it, whether or
 * not the shader holds a 16-bit value. Shaders with no half / i16 value or signature element translate as usual. */
static int type_16bit(Emit *e, uint32_t type, int depth)
{
    const BscType *t = mty(e, type);
    if (!t || depth > 8) return 0;
    switch (t->kind) {
    case BSC_TY_HALF: return 1;
    case BSC_TY_INT: return t->width == 16;
    case BSC_TY_VECTOR: case BSC_TY_ARRAY: case BSC_TY_POINTER: return type_16bit(e, t->elem, depth + 1);
    case BSC_TY_STRUCT:
        for (uint32_t i = 0; i < t->count; ++i) if (type_16bit(e, t->members[i], depth + 1)) return 1;
        return 0;
    default: return 0;
    }
}
static int sig_16bit(const BscSignature *sig)
{
    for (uint32_t i = 0; i < sig->count; ++i) {
        const uint32_t c = sig->e[i].comp_type;
        if (c == 2 || c == 3 || c == 8 || c == 11 || c == 12) return 1;   /* I16, U16, F16, SNormF16, UNormF16 */
    }
    return 0;
}
static int uses_16bit(Emit *e)
{
    if (sig_16bit(&e->info->inputs) || sig_16bit(&e->info->outputs) || sig_16bit(&e->info->patch)) return 1;
    for (uint32_t i = 0; i < e->f->inst_count; ++i) {
        const BscInst *in = &e->f->insts[i];
        if (in->value != BSC_NONE && type_16bit(e, in->type, 0)) return 1;
        if (in->op == BSC_I_BR || in->op == BSC_I_SWITCH || in->op == BSC_I_PHI) continue;
        if (in->op == BSC_I_ALLOCA && type_16bit(e, in->aux, 0)) return 1;
        for (uint32_t k = 0; k < in->count; ++k) {
            if (in->op == BSC_I_CALL && k == 0) continue;
            if (type_16bit(e, vtype(e, in->ops[k]), 0)) return 1;
        }
    }
    return 0;
}

/* the function words use implicit derivatives (implicit-LOD sampling, LOD queries, OpDPdx...) */
static int uses_derivatives(const BscWords *w)
{
    for (size_t at = 0; at < w->n; ) {
        const uint32_t len = w->w[at] >> 16, op = w->w[at] & 0xffffu;
        if (!len) break;
        if (op == SpvOpImageSampleImplicitLod || op == SpvOpImageSampleDrefImplicitLod || op == SpvOpImageSampleProjImplicitLod ||
            op == SpvOpImageSampleProjDrefImplicitLod || op == SpvOpImageQueryLod ||
            (op >= SpvOpDPdx && op <= SpvOpFwidthCoarse))
            return 1;
        at += len;
    }
    return 0;
}

/* state machine: which values are used outside the DXIL block defining them (they live in variables) */
static int flat_analyze(Emit *e)
{
    const BscFunction *f = e->f;
    const uint32_t nv = f->value_count, base = f->value_base;
    e->dblk = bsc_alloc(e->arena, (nv + 1) * sizeof(uint32_t));
    e->dmt = bsc_alloc(e->arena, nv + 1);
    e->dvar = bsc_alloc(e->arena, (nv + 1) * sizeof(uint32_t));
    e->dvarm = bsc_alloc(e->arena, (nv + 1) * sizeof(uint32_t *));
    if (!e->dblk || !e->dmt || !e->dvar || !e->dvarm) return efail(e, "out of memory");
    for (uint32_t i = 0; i < nv; ++i) e->dblk[i] = BSC_NONE;
    for (uint32_t i = 0; i < f->inst_count; ++i) {
        const BscInst *in = &f->insts[i];
        if (in->value != BSC_NONE && in->value >= base && in->value - base < nv) e->dblk[in->value - base] = in->block;
    }
    #define FLAT_USE(vid, at) do { \
        const uint32_t _v = (vid); \
        if (_v >= base && _v - base < nv && _v < BSC_SYN_BASE && e->dblk[_v - base] != BSC_NONE && \
            e->dblk[_v - base] != 0 && e->dblk[_v - base] != (at)) e->dmt[_v - base] = 1; } while (0)
    for (uint32_t i = 0; i < f->inst_count; ++i) {
        const BscInst *in = &f->insts[i];
        uint32_t from = 0, to = in->count;
        switch (in->op) {
        case BSC_I_PHI:                                 /* read at the end of each predecessor (the edge copy) */
            if (in->value >= base && in->value - base < nv) e->dmt[in->value - base] = 1;
            for (uint32_t k = 0; k + 1 < in->count; k += 2) FLAT_USE(in->ops[k], in->ops[k + 1]);
            continue;
        case BSC_I_BR: if (in->count != 3) continue; from = 2; break;
        case BSC_I_SWITCH: to = in->count ? 1 : 0; break;
        case BSC_I_CALL: from = 1; break;
        case BSC_I_EXTRACTVAL: to = in->count ? 1 : 0; break;
        case BSC_I_INSERTVAL: to = in->count < 2 ? in->count : 2; break;
        default: break;
        }
        for (uint32_t k = from; k < to; ++k) FLAT_USE(in->ops[k], in->block);
    }
    #undef FLAT_USE
    /* handles and pointers used outside their block are re-created where used: their operands are read there too,
     * so they must live in variables as well (to a fixed point: annotateHandle -> createHandleFromHeap -> index) */
    for (int changed = 1, guard = 0; changed && guard < 64; ++guard) {
        changed = 0;
        for (uint32_t i = 0; i < nv; ++i) {
            if (!e->dmt[i]) continue;
            const BscValue *v = bsc_value(e->m, f, base + i);
            const BscType *t = v ? mty(e, v->type) : NULL;
            const int remat_kind = t && (t->kind == BSC_TY_POINTER || (t->kind == BSC_TY_STRUCT && t->name && strstr(t->name, "dx.types.Handle")) ||
                                         (v->kind == BSC_V_INST && v->inst < f->inst_count && bsc_resource_load(e->m, f, &f->insts[v->inst], NULL) != BSC_NONE));
            if (!remat_kind || v->kind != BSC_V_INST || v->inst >= f->inst_count) continue;
            const BscInst *in = &f->insts[v->inst];
            if (in->op == BSC_I_ALLOCA) continue;
            for (uint32_t k = in->op == BSC_I_CALL ? 1 : 0; k < in->count; ++k) {
                const uint32_t o = in->ops[k];
                if (o >= base && o - base < nv && o < BSC_SYN_BASE && e->dblk[o - base] != BSC_NONE && e->dblk[o - base] != 0 &&
                    !e->dmt[o - base]) { e->dmt[o - base] = 1; changed = 1; }
            }
        }
    }
    /* handles, pointers and ray query objects are re-created (or function-wide), not stored */
    for (uint32_t i = 0; i < nv; ++i) {
        if (!e->dmt[i]) continue;
        const BscValue *v = bsc_value(e->m, f, base + i);
        const BscType *t = v ? mty(e, v->type) : NULL;
        if (!t || t->kind == BSC_TY_POINTER || (t->kind == BSC_TY_STRUCT && t->name && strstr(t->name, "dx.types.Handle")))
            e->dmt[i] = 0;
        else if (v->kind == BSC_V_INST && v->inst < f->inst_count && bsc_resource_load(e->m, f, &f->insts[v->inst], NULL) != BSC_NONE)
            e->dmt[i] = 0;
        else if (v->kind == BSC_V_INST && v->inst < f->inst_count && f->insts[v->inst].op == BSC_I_CALL &&
                 bsc_dxil_op(e->m, f, &f->insts[v->inst]) == 178)
            e->dmt[i] = 0;
    }
    return 1;
}

/* per-function tables for e->f / e->cfg (value maps, synthetic values, labels) */
static int function_tables(Emit *e)
{
    const uint32_t nv = e->f->value_count;
    e->vals = bsc_alloc(e->arena, (nv ? nv : 1) * sizeof(EVal));
    e->ovr = bsc_alloc(e->arena, (nv ? nv : 1) * sizeof(uint32_t));
    e->usage = bsc_alloc(e->arena, (nv ? nv : 1) * sizeof(uint32_t));
    e->syn_count = e->cfg->syn_next - BSC_SYN_BASE;
    e->syn = bsc_alloc(e->arena, (e->syn_count ? e->syn_count : 1) * sizeof(uint32_t));
    e->syn_multi = bsc_alloc(e->arena, (e->syn_count ? e->syn_count : 1) * sizeof(uint32_t *));
    e->label = bsc_alloc(e->arena, (e->cfg->count + 1) * sizeof(uint32_t));
    e->end_label = bsc_alloc(e->arena, (e->cfg->count + 1) * sizeof(uint32_t));
    if (!e->vals || !e->ovr || !e->usage || !e->syn || !e->syn_multi || !e->label || !e->end_label) return efail(e, "out of memory");
    for (uint32_t i = 0; i < e->cfg->count; ++i) e->label[i] = bsc_spv_id(&e->b);
    e->remat_count = 0;
    e->patch_count = 0;
    e->code.n = 0;
    e->vars.n = 0;
    e->dblk = NULL; e->dmt = NULL; e->dvar = NULL; e->dvarm = NULL;
    if (e->cfg->flat && !flat_analyze(e)) return 0;
    compute_usage(e);
    return 1;
}

/* emits e->f (with e->cfg) as a void function; returns its id (0 on failure) */
static uint32_t emit_function(Emit *e)
{
    BscSpv *b = &e->b;
    for (uint32_t i = 0; i < e->cfg->order_count; ++i)
        if (!emit_block(e, e->cfg->order[i])) return 0;
    for (uint32_t i = 0; i < e->patch_count; ++i) e->code.w[e->patch_at[i]] = e->end_label[e->patch_pred[i]];
    const uint32_t fn = bsc_spv_id(b), fty = bsc_t_func(b, e->t_void, NULL, 0);
    const uint32_t w[4] = { e->t_void, fn, SpvFunctionControlMaskNone, fty };
    bsc_spv_words(&b->funcs, SpvOpFunction, w, 4);
    bsc_spv_words(&b->funcs, SpvOpLabel, &e->label[e->cfg->entry], 1);
    scan_image_reads(e);
    bsc_words_append(&b->funcs, e->vars.w, e->vars.n);
    bsc_words_append(&b->funcs, e->code.w, e->code.n);
    bsc_spv_words(&b->funcs, SpvOpFunctionEnd, NULL, 0);
    return e->failed ? 0 : fn;
}

static int emit_module(Emit *e, uint32_t **spirv, size_t *bytes)
{
    BscSpv *b = &e->b;
    e->exec_model = exec_model_of(e->info->stage);
    if (e->exec_model == ~0u) return efail(e, "shader stage %u", e->info->stage);
    e->native16 = (e->info->flags & (1ull << 23)) && uses_16bit(e);   /* real f16 / u16 values */
    if (e->rl->heap_model != BEER_HEAP_MODEL_MUTABLE) return efail(e, "per-class heap model");
    bsc_spv_cap(b, SpvCapabilityShader);
    e->t_void = bsc_t_void(b);
    e->t_bool = bsc_t_bool(b);
    e->t_u32 = bsc_t_int(b, 32, 0);
    e->t_i32 = bsc_t_int(b, 32, 1);
    e->t_f32 = bsc_t_float(b, 32);
    e->t_v2u32 = bsc_t_vec(b, e->t_u32, 2);
    e->t_v4u32 = bsc_t_vec(b, e->t_u32, 4);
    e->t_v4f32 = bsc_t_vec(b, e->t_f32, 4);
    e->t_v4i32 = bsc_t_vec(b, e->t_i32, 4);
    {
        e->glsl = bsc_spv_id(b);
        uint32_t w[8] = { e->glsl };
        const uint32_t n = bsc_spv_string(w + 1, 7, "GLSL.std.450");
        bsc_spv_words(&b->imports, SpvOpExtInstImport, w, 1 + n);
    }
    need_bda(e);
    {
        const uint32_t w[2] = { SpvAddressingModelPhysicalStorageBuffer64, SpvMemoryModelGLSL450 };
        bsc_spv_words(&b->memmodel, SpvOpMemoryModel, w, 2);
    }
    e->mvals = bsc_alloc(e->arena, (e->m->value_count ? e->m->value_count : 1) * sizeof(EVal));
    e->struct_map = bsc_alloc(e->arena, (e->m->type_count + 1) * sizeof(uint32_t));
    if (!e->struct_map || !e->mvals) return efail(e, "out of memory");
    if (!function_tables(e)) return 0;
    if (is_rt_model(e->exec_model)) {
        if (!e->lib) return efail(e, "ray tracing stage outside a library");
        b->version = 0x00010400;                      /* SPV_KHR_ray_tracing needs SPIR-V 1.4 */
        bsc_spv_cap(b, SpvCapabilityRayTracingKHR);
        bsc_spv_ext(b, "SPV_KHR_ray_tracing");
        /* entry arguments: the incoming payload (miss, hits) / callable data, then the hit attributes */
        const BscType *ft = mty(e, e->f->type);
        const uint32_t nargs = ft ? ft->count : 0;
        for (uint32_t a = 0; a < nargs; ++a) {
            const BscType *pt = mty(e, ft->members[a]);
            if (!pt || pt->kind != BSC_TY_POINTER) return efail(e, "entry argument %u is not a pointer", a);
            uint32_t sc;
            const char *name;
            if (e->exec_model == SpvExecutionModelCallableKHR && a == 0) { sc = SpvStorageClassIncomingCallableDataKHR; name = "callable"; }
            else if ((e->exec_model == SpvExecutionModelAnyHitKHR || e->exec_model == SpvExecutionModelClosestHitKHR ||
                      e->exec_model == SpvExecutionModelMissKHR) && a == 0) { sc = SpvStorageClassIncomingRayPayloadKHR; name = "payload"; }
            else if ((e->exec_model == SpvExecutionModelAnyHitKHR || e->exec_model == SpvExecutionModelClosestHitKHR) && a == 1) {
                sc = SpvStorageClassHitAttributeKHR; name = "hit";
            } else {
                return efail(e, "entry argument %u of stage %u", a, e->info->stage);
            }
            const uint32_t t = ty(e, pt->elem);
            if (e->failed) return 0;
            const uint32_t var = bsc_spv_id(b);
            const uint32_t w[3] = { bsc_t_ptr(b, sc, t), var, sc };
            bsc_spv_words(&b->types, SpvOpVariable, w, 3);
            bsc_spv_name(b, var, name);
            EVal *x = &e->vals[a];                    /* arguments are the function's first local values */
            x->kind = EV_PTR;
            x->id = var;
            x->sc = sc;
            x->elem = pt->elem;
        }
    }
    /* stage I/O */
    const SpvExecutionModel em = (SpvExecutionModel)e->exec_model;
    const int tess = em == SpvExecutionModelTessellationControl || em == SpvExecutionModelTessellationEvaluation;
    if (em == SpvExecutionModelGeometry) {
        if (!e->info->has_gs_state) return efail(e, "geometry shader without GSState");
        static const uint32_t verts[8] = { 0, 1, 2, 3, 0, 0, 4, 6 };   /* point, line, triangle, -, -, line adj, tri adj */
        if (e->info->gs_input >= 8 || !verts[e->info->gs_input]) return efail(e, "geometry input primitive %u", e->info->gs_input);
        e->in_vertices = verts[e->info->gs_input];
        if (e->info->gs_stream_mask & ~1u) return efail(e, "geometry streams other than 0");
        bsc_spv_cap(b, SpvCapabilityGeometry);
    } else if (tess) {
        if (!e->info->has_ts_state) return efail(e, "tessellation shader without its state");
        e->in_vertices = e->info->ts_in_cp ? e->info->ts_in_cp : 1;
        bsc_spv_cap(b, SpvCapabilityTessellation);
        /* patch constants go after the control point rows (dxil-spirv: HS outputs, DS inputs) */
        const BscSignature *cps = em == SpvExecutionModelTessellationControl ? &e->info->outputs : &e->info->inputs;
        for (uint32_t i = 0; i < cps->count; ++i) {
            const BscSigElement *el = &cps->e[i];
            if (el->start_row != ~0u && el->start_row + (el->rows ? el->rows : 1) > e->patch_offset)
                e->patch_offset = el->start_row + (el->rows ? el->rows : 1);
        }
    }
    const int in_kind = em == SpvExecutionModelGeometry || tess ? 3 : 0;
    const int out_kind = em == SpvExecutionModelMeshEXT ? 1 : em == SpvExecutionModelTessellationControl ? 4 : 0;
    if (!setup_io(e, &e->info->inputs, 0, &e->in, in_kind) || !setup_io(e, &e->info->outputs, 1, &e->out, out_kind)) return 0;
    if (em == SpvExecutionModelTessellationControl && !setup_io(e, &e->info->patch, 1, &e->pout, 5)) return 0;
    if (em == SpvExecutionModelTessellationEvaluation && !setup_io(e, &e->info->patch, 0, &e->pin, 5)) return 0;
    if (e->exec_model == SpvExecutionModelMeshEXT) {
        if (!e->info->has_ms_state) return efail(e, "mesh shader without MSState");
        bsc_spv_cap(b, SpvCapabilityMeshShadingEXT);
        bsc_spv_ext(b, "SPV_EXT_mesh_shader");
        b->version = 0x00010400;                      /* SPV_EXT_mesh_shader needs SPIR-V 1.4 */
        if (e->info->ms_topology != 1 && e->info->ms_topology != 2) return efail(e, "mesh topology %u", e->info->ms_topology);
        /* per-primitive user outputs go after every per-vertex row (dxil-spirv's layout) */
        for (uint32_t i = 0; i < e->info->outputs.count; ++i) {
            const BscSigElement *el = &e->info->outputs.e[i];
            if (el->start_row != ~0u && el->start_row + (el->rows ? el->rows : 1) > e->prim_offset)
                e->prim_offset = el->start_row + (el->rows ? el->rows : 1);
        }
        if (!setup_io(e, &e->info->patch, 1, &e->pout, 2)) return 0;
        const uint32_t dim = e->info->ms_topology == 1 ? 2 : 3;
        const uint32_t at = bsc_t_array(b, bsc_t_vec(b, e->t_u32, dim), mesh_count(e, 2));
        e->ms_index_var = builtin_var(e, dim == 2 ? SpvBuiltInPrimitiveLineIndicesEXT : SpvBuiltInPrimitiveTriangleIndicesEXT,
                                      SpvStorageClassOutput, at);
    } else if (e->info->patch.count && !tess) {
        return efail(e, "patch constants");
    }
    /* body */
    uint32_t fn = emit_function(e);
    if (!fn) return 0;
    if (em == SpvExecutionModelTessellationControl) {
        /* hull: main calls the control point phase, then (after a barrier) invocation 0 runs the patch constant
         * function, as dxil-spirv does */
        if (!e->info->patch_fn) return efail(e, "hull shader without a patch constant function");
        BscCfg pcfg;
        memset(&pcfg, 0, sizeof(pcfg));
        if (!bsc_cfg_build(&pcfg, e->arena, e->m, e->info->patch_fn)) {
            efail(e, "patch constant function cfg: %s", pcfg.error);
            bsc_cfg_free(&pcfg);
            return 0;
        }
        BscCfg *main_cfg = e->cfg;
        const BscFunction *main_f = e->f;
        e->f = e->info->patch_fn;
        e->cfg = &pcfg;
        const uint32_t pfn = function_tables(e) ? emit_function(e) : 0;
        e->f = main_f;
        e->cfg = main_cfg;
        bsc_cfg_free(&pcfg);
        if (!pfn) return 0;
        const uint32_t mfn = bsc_spv_id(b), fty = bsc_t_func(b, e->t_void, NULL, 0);
        const uint32_t l0 = bsc_spv_id(b), l1 = bsc_spv_id(b), l2 = bsc_spv_id(b);
        const uint32_t fw[4] = { e->t_void, mfn, SpvFunctionControlMaskNone, fty };
        bsc_spv_words(&b->funcs, SpvOpFunction, fw, 4);
        bsc_spv_words(&b->funcs, SpvOpLabel, &l0, 1);
        uint32_t cw[3] = { e->t_void, bsc_spv_id(b), fn };
        bsc_spv_words(&b->funcs, SpvOpFunctionCall, cw, 3);
        if (e->info->ts_out_cp > 1) {
            const uint32_t bw[3] = { cu(e, SpvScopeWorkgroup), cu(e, SpvScopeInvocation), cu(e, 0) };
            bsc_spv_words(&b->funcs, SpvOpControlBarrier, bw, 3);
            const uint32_t iv = builtin_var(e, SpvBuiltInInvocationId, SpvStorageClassInput, e->t_u32);
            const uint32_t id = bsc_spv_id(b), eq = bsc_spv_id(b);
            const uint32_t lw[3] = { e->t_u32, id, iv };
            bsc_spv_words(&b->funcs, SpvOpLoad, lw, 3);
            const uint32_t ew[4] = { e->t_bool, eq, id, cu(e, 0) };
            bsc_spv_words(&b->funcs, SpvOpIEqual, ew, 4);
            const uint32_t sm[2] = { l2, SpvSelectionControlMaskNone };
            bsc_spv_words(&b->funcs, SpvOpSelectionMerge, sm, 2);
            const uint32_t br[3] = { eq, l1, l2 };
            bsc_spv_words(&b->funcs, SpvOpBranchConditional, br, 3);
            bsc_spv_words(&b->funcs, SpvOpLabel, &l1, 1);
            cw[1] = bsc_spv_id(b); cw[2] = pfn;
            bsc_spv_words(&b->funcs, SpvOpFunctionCall, cw, 3);
            bsc_spv_words(&b->funcs, SpvOpBranch, &l2, 1);
            bsc_spv_words(&b->funcs, SpvOpLabel, &l2, 1);
        } else {
            cw[1] = bsc_spv_id(b); cw[2] = pfn;
            bsc_spv_words(&b->funcs, SpvOpFunctionCall, cw, 3);
        }
        bsc_spv_words(&b->funcs, SpvOpReturn, NULL, 0);
        bsc_spv_words(&b->funcs, SpvOpFunctionEnd, NULL, 0);
        fn = mfn;
    }
    if (e->demote) {
        bsc_spv_cap(b, SpvCapabilityDemoteToHelperInvocationEXT);
        bsc_spv_ext(b, "SPV_EXT_demote_to_helper_invocation");
    }
    /* entry point */
    {
        uint32_t w[512] = { e->exec_model, fn };
        uint32_t n = 2 + bsc_spv_string(w + 2, 4, "main");
        if (b->version >= 0x00010400) {
            /* SPIR-V 1.4: the interface lists every module-scope variable the entry point uses (all of them here) */
            for (size_t at = 0; at < b->types.n; ) {
                const uint32_t len = b->types.w[at] >> 16, op = b->types.w[at] & 0xffffu;
                if (!len) break;
                if (op == SpvOpVariable && len >= 4 && b->types.w[at + 3] != SpvStorageClassFunction && n < 512) {
                    int dup = 0;
                    for (uint32_t k = 2; k < n; ++k) if (w[k] == b->types.w[at + 2]) dup = 1;
                    if (!dup) w[n++] = b->types.w[at + 2];
                }
                at += len;
            }
        } else {
            for (uint32_t i = 0; i < e->interface_count && n < 512; ++i) w[n++] = e->interface[i];
        }
        bsc_spv_words(&b->entry, SpvOpEntryPoint, w, n);
        if (em == SpvExecutionModelGeometry) {
            const uint32_t g0[3] = { fn, SpvExecutionModeInvocations, e->info->gs_instances ? e->info->gs_instances : 1 };
            bsc_spv_words(&b->exec, SpvOpExecutionMode, g0, 3);
            const uint32_t g1[3] = { fn, SpvExecutionModeOutputVertices, e->info->gs_max_vertices };
            bsc_spv_words(&b->exec, SpvOpExecutionMode, g1, 3);
            static const uint32_t in_mode[8] = { 0, SpvExecutionModeInputPoints, SpvExecutionModeInputLines, SpvExecutionModeTriangles,
                                                 0, 0, SpvExecutionModeInputLinesAdjacency, SpvExecutionModeInputTrianglesAdjacency };
            const uint32_t g2[2] = { fn, in_mode[e->info->gs_input] };
            bsc_spv_words(&b->exec, SpvOpExecutionMode, g2, 2);
            const uint32_t top = e->info->gs_topology;
            const uint32_t om = top == 1 ? SpvExecutionModeOutputPoints : top == 3 ? SpvExecutionModeOutputLineStrip : SpvExecutionModeOutputTriangleStrip;
            if (top != 1 && top != 3 && top != 5) return efail(e, "geometry output topology %u", top);
            const uint32_t g3[2] = { fn, om };
            bsc_spv_words(&b->exec, SpvOpExecutionMode, g3, 2);
        }
        if (tess) {
            const uint32_t dom = e->info->ts_domain;
            const uint32_t dm = dom == 1 ? SpvExecutionModeIsolines : dom == 2 ? SpvExecutionModeTriangles : SpvExecutionModeQuads;
            if (dom < 1 || dom > 3) return efail(e, "tessellator domain %u", dom);
            const uint32_t t0[2] = { fn, dm };
            bsc_spv_words(&b->exec, SpvOpExecutionMode, t0, 2);
            if (em == SpvExecutionModelTessellationControl) {
                const uint32_t part = e->info->ts_partitioning;
                const uint32_t sp = part == 3 ? SpvExecutionModeSpacingFractionalOdd : part == 4 ? SpvExecutionModeSpacingFractionalEven
                                                                                     : SpvExecutionModeSpacingEqual;   /* integer; pow2 as integer */
                const uint32_t t1[2] = { fn, sp };
                bsc_spv_words(&b->exec, SpvOpExecutionMode, t1, 2);
                const uint32_t prim = e->info->ts_out_prim;
                if (prim == 1) { const uint32_t t2[2] = { fn, SpvExecutionModePointMode }; bsc_spv_words(&b->exec, SpvOpExecutionMode, t2, 2); }
                else if (prim == 3 || prim == 4) {
                    const uint32_t t2[2] = { fn, prim == 3 ? SpvExecutionModeVertexOrderCw : SpvExecutionModeVertexOrderCcw };
                    bsc_spv_words(&b->exec, SpvOpExecutionMode, t2, 2);
                }
                const uint32_t t3[3] = { fn, SpvExecutionModeOutputVertices, e->info->ts_out_cp ? e->info->ts_out_cp : 1 };
                bsc_spv_words(&b->exec, SpvOpExecutionMode, t3, 3);
            }
        }
        if (e->exec_model == SpvExecutionModelMeshEXT) {
            const uint32_t t0 = e->info->numthreads[0] ? e->info->numthreads[0] : 1;
            const uint32_t t1 = e->info->numthreads[1] ? e->info->numthreads[1] : 1;
            const uint32_t t2 = e->info->numthreads[2] ? e->info->numthreads[2] : 1;
            const uint32_t m0[5] = { fn, SpvExecutionModeLocalSize, t0, t1, t2 };
            bsc_spv_words(&b->exec, SpvOpExecutionMode, m0, 5);
            const uint32_t m1[3] = { fn, SpvExecutionModeOutputVertices, mesh_count(e, 1) };
            bsc_spv_words(&b->exec, SpvOpExecutionMode, m1, 3);
            const uint32_t m2[3] = { fn, SpvExecutionModeOutputPrimitivesEXT, mesh_count(e, 2) };
            bsc_spv_words(&b->exec, SpvOpExecutionMode, m2, 3);
            const uint32_t m3[2] = { fn, e->info->ms_topology == 1 ? SpvExecutionModeOutputLinesEXT : SpvExecutionModeOutputTrianglesEXT };
            bsc_spv_words(&b->exec, SpvOpExecutionMode, m3, 2);
        }
        if (e->exec_model == SpvExecutionModelFragment) {
            const uint32_t m[2] = { fn, SpvExecutionModeOriginUpperLeft };
            bsc_spv_words(&b->exec, SpvOpExecutionMode, m, 2);
            if (e->info->early_depth) {
                const uint32_t m2[2] = { fn, SpvExecutionModeEarlyFragmentTests };
                bsc_spv_words(&b->exec, SpvOpExecutionMode, m2, 2);
            }
            for (uint32_t i = 0; i < e->info->outputs.count; ++i) {
                const uint32_t sk = e->info->outputs.e[i].semantic_kind;
                if (sk != BSC_SV_DEPTH && sk != BSC_SV_DEPTHGE && sk != BSC_SV_DEPTHLE) continue;
                const uint32_t m3[2] = { fn, SpvExecutionModeDepthReplacing };
                bsc_spv_words(&b->exec, SpvOpExecutionMode, m3, 2);
                if (sk != BSC_SV_DEPTH) {
                    const uint32_t m4[2] = { fn, sk == BSC_SV_DEPTHGE ? SpvExecutionModeDepthGreater : SpvExecutionModeDepthLess };
                    bsc_spv_words(&b->exec, SpvOpExecutionMode, m4, 2);
                }
            }
            for (uint32_t i = 0; i < e->info->outputs.count; ++i)
                if (e->info->outputs.e[i].semantic_kind == BSC_SV_STENCILREF) {
                    const uint32_t m5[2] = { fn, SpvExecutionModeStencilRefReplacingEXT };
                    bsc_spv_words(&b->exec, SpvOpExecutionMode, m5, 2);
                }
        }
        if (e->exec_model == SpvExecutionModelGLCompute) {
            const uint32_t t0 = e->info->numthreads[0] ? e->info->numthreads[0] : 1;
            const uint32_t t1 = e->info->numthreads[1] ? e->info->numthreads[1] : 1;
            const uint32_t t2 = e->info->numthreads[2] ? e->info->numthreads[2] : 1;
            const uint32_t m[5] = { fn, SpvExecutionModeLocalSize, t0, t1, t2 };
            bsc_spv_words(&b->exec, SpvOpExecutionMode, m, 5);
            if (uses_derivatives(&b->funcs)) {
                /* SM 6.6 compute derivatives: D3D quads of a 1D group are 4 consecutive threads = the linear
                 * derivative group (dxil-spirv's default, NV extension). A 2D-even group needs a reshaped dispatch
                 * (dxil-spirv's synthesized 2D quads): not done here. */
                if ((t0 * t1 * t2) % 4) return efail(e, "compute derivatives with %u threads", t0 * t1 * t2);
                if (t0 % 2 == 0 && t1 % 2 == 0) return efail(e, "2D compute derivatives (%ux%u)", t0, t1);
                bsc_spv_ext(b, "SPV_NV_compute_shader_derivatives");
                bsc_spv_cap(b, SpvCapabilityComputeDerivativeGroupLinearKHR);
                const uint32_t md[2] = { fn, SpvExecutionModeDerivativeGroupLinearKHR };
                bsc_spv_words(&b->exec, SpvOpExecutionMode, md, 2);
            }
        }
    }
    if (e->failed) return 0;
    decorate_image_access(e);
    *spirv = bsc_spv_finish(b, bytes);
    return *spirv ? 1 : efail(e, "out of memory");
}

__thread int bsc_last_flat;   /* the last translation used the state-machine fallback (bsc_log_translated) */
static int translate(const uint8_t *container, size_t size, const BeerD3D12RootLayout *layout,
                     BeerD3D12TranslatedShader *out, char *error, size_t error_size, const BscStageLink *link);
/* Translations run on a thread of their own with a large stack: shaders are translated on game threads (PSO creation,
 * warm-ups) whose stacks can be small and unguarded, and the structurizer / SSA repair recurse with the CFG size
 * (a Pragmata run overflowed one: heap corruption in add_patch). */
typedef struct BigStackCall {
    const uint8_t *container; size_t size; const BeerD3D12RootLayout *layout; BeerD3D12TranslatedShader *out;
    char *error; size_t error_size; const BscStageLink *link; int result, flat;
} BigStackCall;
static void *big_stack_main(void *p)
{
    BigStackCall *c = p;
    c->result = translate(c->container, c->size, c->layout, c->out, c->error, c->error_size, c->link);
    c->flat = bsc_last_flat;
    return NULL;
}
static int translate_big_stack(const uint8_t *container, size_t size, const BeerD3D12RootLayout *layout,
                               BeerD3D12TranslatedShader *out, char *error, size_t error_size, const BscStageLink *link)
{
    BigStackCall c = { container, size, layout, out, error, error_size, link, 0, 0 };
    pthread_attr_t attr;
    pthread_t th;
    int started = 0;
    if (!pthread_attr_init(&attr)) {
        if (!pthread_attr_setstacksize(&attr, 64u << 20) && !pthread_create(&th, &attr, big_stack_main, &c)) started = 1;
        pthread_attr_destroy(&attr);
    }
    if (!started) {
        snprintf(error, error_size, "could not start the translation thread");
        return 0;
    }
    pthread_join(th, NULL);
    bsc_last_flat = c.flat;
    return c.result;
}

int bsc_translate_rs(const uint8_t *container, size_t size, const BeerD3D12RootLayout *layout,
                     BeerD3D12TranslatedShader *out, char *error, size_t error_size)
{
    return translate_big_stack(container, size, layout, out, error, error_size, NULL);
}
/* a mesh pipeline's pixel shader: inputs placed where the mesh shader writes them (per-primitive ones decorated) */
int bsc_translate_rs_linked(const uint8_t *container, size_t size, const BeerD3D12RootLayout *layout,
                            const uint8_t *mesh_shader, size_t mesh_shader_size, BeerD3D12TranslatedShader *out,
                            char *error, size_t error_size)
{
    BscStageLink link;
    if (!mesh_shader || !bsc_dxil_mesh_link(mesh_shader, mesh_shader_size, &link))
        return translate_big_stack(container, size, layout, out, error, error_size, NULL);
    return translate_big_stack(container, size, layout, out, error, error_size, &link);
}
static int translate(const uint8_t *container, size_t size, const BeerD3D12RootLayout *layout,
                     BeerD3D12TranslatedShader *out, char *error, size_t error_size, const BscStageLink *link)
{
    const uint8_t *bc;
    size_t bc_size;
    uint32_t stage, maj, min;
    if (error_size) error[0] = 0;
    if (!layout || !bsc_dxil_find_program(container, size, &bc, &bc_size, &stage, &maj, &min)) {
        snprintf(error, error_size, "no DXIL program");
        return 0;
    }
    BscModule m;
    if (!bsc_module_parse(&m, bc, bc_size)) {
        snprintf(error, error_size, "parse: %s", m.error);
        bsc_module_free(&m);
        return 0;
    }
    BscShaderInfo info;
    int ok = 0;
    BscArena arena = { 0 };
    BscCfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    Emit *e = NULL;
    if (!bsc_dxil_describe(&m, stage, &info)) { snprintf(error, error_size, "%s", m.error); goto done; }
    if (!bsc_cfg_build(&cfg, &arena, &m, info.entry)) { snprintf(error, error_size, "cfg: %s", cfg.error); goto done; }
    e = calloc(1, sizeof(*e));
    if (!e) goto done;
    e->m = &m;
    e->f = info.entry;
    e->info = &info;
    e->rl = layout;
    e->cfg = &cfg;
    e->arena = &arena;
    e->link = link;
    e->err = error;
    e->err_size = error_size;
    bsc_spv_init(&e->b);
    uint32_t *spirv = NULL;
    size_t bytes = 0;
    bsc_last_flat = cfg.flat;
    if (emit_module(e, &spirv, &bytes)) {
        out->spirv = (uint8_t *)spirv;
        out->spirv_size = bytes;
        out->descriptor_count = 0;
        ok = 1;
    }
    bsc_spv_free(&e->b);
    free(e->code.w);
    free(e->vars.w);
    free(e->patch_at);
    free(e->patch_pred);
done:
    free(e);
    bsc_cfg_free(&cfg);
    bsc_arena_free(&arena);
    bsc_module_free(&m);
    return ok;
}

/* ---- DXR libraries ---- */
uint32_t bsc_library_exports(const uint8_t *container, size_t size, char (*names)[128], uint32_t *kinds, uint32_t max)
{
    const uint8_t *bc;
    size_t bc_size;
    uint32_t stage, maj, min;
    if (!bsc_dxil_find_program(container, size, &bc, &bc_size, &stage, &maj, &min) || stage != BSC_STAGE_LIBRARY) return 0;
    BscModule m;
    if (!bsc_module_parse(&m, bc, bc_size)) { bsc_module_free(&m); return 0; }
    BscLibEntry ents[256];
    const uint32_t n = bsc_dxil_library_entries(&m, ents, 256);
    for (uint32_t i = 0; i < n && i < max && i < 256; ++i) {
        if (names) snprintf(names[i], 128, "%s", ents[i].short_name);
        if (kinds) kinds[i] = ents[i].kind;
    }
    bsc_module_free(&m);
    return n;
}

static int translate_lib(const uint8_t *container, size_t size, const char *name, const BscLibContext *ctx,
                         uint8_t **spirv_out, size_t *spirv_size, char *error, size_t error_size)
{
    const uint8_t *bc;
    size_t bc_size;
    uint32_t stage, maj, min;
    if (error_size) error[0] = 0;
    if (!ctx || !ctx->resolve || !bsc_dxil_find_program(container, size, &bc, &bc_size, &stage, &maj, &min) ||
        stage != BSC_STAGE_LIBRARY) {
        snprintf(error, error_size, "no DXIL library");
        return 0;
    }
    BscModule m;
    if (!bsc_module_parse(&m, bc, bc_size)) {
        snprintf(error, error_size, "parse: %s", m.error);
        bsc_module_free(&m);
        return 0;
    }
    BscShaderInfo info;
    int ok = 0;
    BscArena arena = { 0 };
    BscCfg cfg;
    memset(&cfg, 0, sizeof(cfg));
    Emit *e = NULL;
    if (!bsc_dxil_describe_export(&m, name, &info)) { snprintf(error, error_size, "%s", m.error); goto done; }
    for (uint32_t i = 0; i < info.entry->inst_count; ++i) {   /* library calls (non-inlined functions) */
        const BscInst *in = &info.entry->insts[i];
        if (in->op != BSC_I_CALL || !in->count) continue;
        const BscValue *cv = bsc_value(&m, info.entry, in->ops[0]);
        const BscFunction *callee = cv && cv->kind == BSC_V_FUNCTION ? &m.functions[cv->inst] : NULL;
        if (callee && !callee->is_proto) { snprintf(error, error_size, "call to library function %s", callee->name ? callee->name : "?"); goto done; }
    }
    if (!bsc_cfg_build(&cfg, &arena, &m, info.entry)) { snprintf(error, error_size, "cfg: %s", cfg.error); goto done; }
    e = calloc(1, sizeof(*e));
    if (!e) goto done;
    e->m = &m;
    e->f = info.entry;
    e->info = &info;
    e->lib = ctx;
    e->lib_rl.heap_model = BEER_HEAP_MODEL_MUTABLE;
    e->lib_rl.word_count = ctx->push_words;
    e->lib_rl.ssbo_alignment = 1;                     /* storage-buffer descriptors start at the view */
    e->rl = &e->lib_rl;
    e->cfg = &cfg;
    e->arena = &arena;
    e->err = error;
    e->err_size = error_size;
    bsc_spv_init(&e->b);
    uint32_t *spirv = NULL;
    size_t bytes = 0;
    bsc_last_flat = cfg.flat;
    if (emit_module(e, &spirv, &bytes)) {
        *spirv_out = (uint8_t *)spirv;
        *spirv_size = bytes;
        ok = 1;
    }
    bsc_spv_free(&e->b);
    free(e->code.w);
    free(e->vars.w);
    free(e->patch_at);
    free(e->patch_pred);
done:
    free(e);
    bsc_cfg_free(&cfg);
    bsc_arena_free(&arena);
    bsc_module_free(&m);
    return ok;
}

typedef struct BigStackLib {
    const uint8_t *container; size_t size; const char *name; const BscLibContext *ctx;
    uint8_t **spirv; size_t *spirv_size; char *error; size_t error_size; int result, flat;
} BigStackLib;
static void *big_stack_lib(void *p)
{
    BigStackLib *c = p;
    c->result = translate_lib(c->container, c->size, c->name, c->ctx, c->spirv, c->spirv_size, c->error, c->error_size);
    c->flat = bsc_last_flat;
    return NULL;
}
int bsc_translate_library_entry(const uint8_t *container, size_t size, const char *name, const BscLibContext *ctx,
                                uint8_t **spirv, size_t *spirv_size, char *error, size_t error_size)
{
    BigStackLib c = { container, size, name, ctx, spirv, spirv_size, error, error_size, 0, 0 };
    pthread_attr_t attr;
    pthread_t th;
    int started = 0;
    if (!pthread_attr_init(&attr)) {
        if (!pthread_attr_setstacksize(&attr, 64u << 20) && !pthread_create(&th, &attr, big_stack_lib, &c)) started = 1;
        pthread_attr_destroy(&attr);
    }
    if (!started) {
        snprintf(error, error_size, "could not start the translation thread");
        return 0;
    }
    pthread_join(th, NULL);
    bsc_last_flat = c.flat;
    return c.result;
}
