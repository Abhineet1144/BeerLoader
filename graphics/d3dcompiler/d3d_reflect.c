/* D3DReflect for DXBC shaders: ID3D11ShaderReflection (and ID3D12ShaderReflection, same method order).
 *
 * Beer has no d3dcompiler_47.dll, so a game that reflects its shaders at run time got NULL from
 * GetProcAddress. RDR2 in DX12 mode reflects every DXBC shader (signatures, resource bindings, constant
 * buffers with their variables and types, structured-buffer members) and showed ERR_GFX_INIT without it.
 *
 * Everything is parsed once in D3DReflect from a private copy of the bytecode; the methods only read the
 * parsed tables, so they are safe to call directly from guest code through the vtables. Layouts follow the
 * DXBC container format (RDEF/ISGN/OSGN/PCSG and their SM5.1 variants ISG1/OSG1/OSG5/PSG1, STAT, SHDR/SHEX).
 * DXIL containers carry no RDEF; they are refused with E_NOTIMPL. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdatomic.h>

#include "d3d_reflect.h"

#define MSABI __attribute__((ms_abi))
#define S_OK_ 0
#define E_FAIL_ ((int32_t)0x80004005)
#define E_INVALIDARG_ ((int32_t)0x80070057)
#define E_NOINTERFACE_ ((int32_t)0x80004002)
#define E_NOTIMPL_ ((int32_t)0x80004001)
#define E_OUTOFMEMORY_ ((int32_t)0x8007000e)

/* ---- Public structure layouts (d3d11shader.h / d3d12shader.h, Win64) ---- */
typedef struct {
    uint32_t Version; uint32_t pad0; const char *Creator; uint32_t Flags;
    uint32_t ConstantBuffers, BoundResources, InputParameters, OutputParameters;
    uint32_t InstructionCount, TempRegisterCount, TempArrayCount, DefCount, DclCount;
    uint32_t TextureNormalInstructions, TextureLoadInstructions, TextureCompInstructions;
    uint32_t TextureBiasInstructions, TextureGradientInstructions;
    uint32_t FloatInstructionCount, IntInstructionCount, UintInstructionCount;
    uint32_t StaticFlowControlCount, DynamicFlowControlCount, MacroInstructionCount;
    uint32_t ArrayInstructionCount, CutInstructionCount, EmitInstructionCount;
    uint32_t GSOutputTopology, GSMaxOutputVertexCount, InputPrimitive, PatchConstantParameters;
    uint32_t cGSInstanceCount, cControlPoints, HSOutputPrimitive, HSPartitioning, TessellatorDomain;
    uint32_t cBarrierInstructions, cInterlockedInstructions, cTextureStoreInstructions;
} ShaderDesc;
_Static_assert(__builtin_offsetof(ShaderDesc, InputParameters) == 0x1c, "D3D11_SHADER_DESC layout");

typedef struct {
    const char *Name; uint32_t Type, BindPoint, BindCount, uFlags, ReturnType, Dimension, NumSamples;
    uint32_t Space, uID;   /* D3D12_SHADER_INPUT_BIND_DESC only */
} BindDesc;
#define BIND_DESC_SIZE_11 0x24u   /* fields of D3D11_SHADER_INPUT_BIND_DESC (sizeof 0x28 with padding) */
#define BIND_DESC_SIZE_12 0x30u
_Static_assert(__builtin_offsetof(BindDesc, Space) == BIND_DESC_SIZE_11 && sizeof(BindDesc) == BIND_DESC_SIZE_12, "bind desc layout");

typedef struct {
    const char *SemanticName; uint32_t SemanticIndex, Register, SystemValueType, ComponentType;
    uint8_t Mask, ReadWriteMask, pad[2]; uint32_t Stream, MinPrecision;
} SigDesc;
_Static_assert(sizeof(SigDesc) == 0x28, "D3D11_SIGNATURE_PARAMETER_DESC layout");

typedef struct { const char *Name; uint32_t Type, Variables, Size, uFlags; } BufferDesc;
typedef struct {
    const char *Name; uint32_t StartOffset, Size, uFlags; uint32_t pad0; const void *DefaultValue;
    uint32_t StartTexture, TextureSize, StartSampler, SamplerSize;
} VarDesc;
_Static_assert(__builtin_offsetof(VarDesc, DefaultValue) == 0x18, "D3D11_SHADER_VARIABLE_DESC layout");
typedef struct {
    uint32_t Class, Type, Rows, Columns, Elements, Members, Offset; uint32_t pad0; const char *Name;
} TypeDesc;
_Static_assert(__builtin_offsetof(TypeDesc, Name) == 0x20, "D3D11_SHADER_TYPE_DESC layout");

/* ---- Parsed objects ---- */
typedef struct RType RType;
struct RType {
    void **vtbl;
    TypeDesc desc;
    uint32_t file_offset;   /* type entry offset inside RDEF, for sharing */
    RType **members;
    const char **member_names;
    RType *next_parsed;
};

typedef struct RCBuf RCBuf;
typedef struct RVar {
    void **vtbl;
    RCBuf *buffer;
    RType *type;
    VarDesc desc;
} RVar;

struct RCBuf {
    void **vtbl;
    BufferDesc desc;
    RVar *vars;
};

typedef struct ArenaBlock { struct ArenaBlock *next; } ArenaBlock;

typedef struct Refl {
    void **vtbl;
    _Atomic uint32_t refs;
    int is12;
    ArenaBlock *arena;
    const uint8_t *code;      /* private copy of the container */
    size_t code_size;
    ShaderDesc desc;
    RCBuf *cbufs; uint32_t ncbufs;
    BindDesc *binds; uint32_t nbinds;
    SigDesc *in, *out, *pc; uint32_t nin, nout, npc;
    RType *types;             /* parsed types, for sharing by offset */
    uint32_t interface_slots;
    uint32_t mov_count, movc_count, conversion_count, bitwise_count;
    uint32_t tg_x, tg_y, tg_z;
    int sample_frequency;
    uint64_t requires_flags;
} Refl;

static void *arena_alloc(Refl *r, size_t size)
{
    ArenaBlock *b = calloc(1, sizeof(*b) + size + 15);
    if (!b) return NULL;
    b->next = r->arena;
    r->arena = b;
    return (void *)(((uintptr_t)(b + 1) + 15) & ~(uintptr_t)15);
}

static void refl_free(Refl *r)
{
    ArenaBlock *b = r->arena;
    while (b) { ArenaBlock *n = b->next; free(b); b = n; }
    free(r);
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

/* A NUL-terminated string at offset inside [base, base+size), or "" when it runs off the end. */
static const char *chunk_string(const uint8_t *base, uint32_t size, uint32_t offset)
{
    if (offset >= size) return "";
    if (!memchr(base + offset, 0, size - offset)) return "";
    return (const char *)(base + offset);
}

/* ---- Null objects (what d3dcompiler returns for an index or name that does not exist) ---- */
extern void *g_refl_null_type_vtbl[];
extern void *g_refl_null_var_vtbl[];
extern void *g_refl_null_cb_vtbl[];
static RType g_null_type = { .vtbl = g_refl_null_type_vtbl };
static RVar g_null_var = { .vtbl = g_refl_null_var_vtbl, .type = &g_null_type };
static RCBuf g_null_cb = { .vtbl = g_refl_null_cb_vtbl };

static MSABI int32_t null_GetDesc(void *self, void *desc) { (void)self; (void)desc; return E_FAIL_; }
static MSABI void *null_type_Member(void *self, uintptr_t arg) { (void)self; (void)arg; return &g_null_type; }
static MSABI const char *null_type_MemberName(void *self, uint32_t i) { (void)self; (void)i; return NULL; }
static MSABI int32_t null_type_IsEqual(void *self, void *other) { (void)self; (void)other; return E_FAIL_; }
static MSABI void *null_type_Sub(void *self) { (void)self; return &g_null_type; }
static MSABI uint32_t null_type_NumIf(void *self) { (void)self; return 0; }
static MSABI void *null_type_IfByIndex(void *self, uint32_t i) { (void)self; (void)i; return &g_null_type; }
static MSABI int32_t null_type_IsOf(void *self, void *t) { (void)self; (void)t; return E_FAIL_; }
static MSABI void *null_var_Type(void *self) { (void)self; return &g_null_type; }
static MSABI void *null_var_Buffer(void *self) { (void)self; return &g_null_cb; }
static MSABI uint32_t null_var_Slot(void *self, uint32_t i) { (void)self; (void)i; return 0xffffffffu; }
static MSABI void *null_cb_Var(void *self, uintptr_t arg) { (void)self; (void)arg; return &g_null_var; }

void *g_refl_null_type_vtbl[] = {
    (void *)null_GetDesc, (void *)null_type_Member, (void *)null_type_Member, (void *)null_type_MemberName,
    (void *)null_type_IsEqual, (void *)null_type_Sub, (void *)null_type_Sub, (void *)null_type_NumIf,
    (void *)null_type_IfByIndex, (void *)null_type_IsOf, (void *)null_type_IsOf,
};
void *g_refl_null_var_vtbl[] = {
    (void *)null_GetDesc, (void *)null_var_Type, (void *)null_var_Buffer, (void *)null_var_Slot,
};
void *g_refl_null_cb_vtbl[] = { (void *)null_GetDesc, (void *)null_cb_Var, (void *)null_cb_Var };

/* ---- ID3D11ShaderReflectionType ---- */
static MSABI int32_t type_GetDesc(RType *t, TypeDesc *desc)
{
    if (!desc) return E_FAIL_;
    *desc = t->desc;
    return S_OK_;
}

static MSABI RType *type_GetMemberTypeByIndex(RType *t, uint32_t index)
{
    return index < t->desc.Members ? t->members[index] : &g_null_type;
}

static MSABI RType *type_GetMemberTypeByName(RType *t, const char *name)
{
    if (!name) return &g_null_type;
    for (uint32_t i = 0; i < t->desc.Members; ++i)
        if (!strcmp(t->member_names[i], name)) return t->members[i];
    return &g_null_type;
}

static MSABI const char *type_GetMemberTypeName(RType *t, uint32_t index)
{
    return index < t->desc.Members ? t->member_names[index] : NULL;
}

static MSABI int32_t type_IsEqual(RType *t, RType *other)
{
    if (!other || other == &g_null_type) return E_INVALIDARG_;
    return t == other ? S_OK_ : 1 /* S_FALSE */;
}

static MSABI RType *type_GetSubType(RType *t) { (void)t; return &g_null_type; }
static MSABI RType *type_GetBaseClass(RType *t) { (void)t; return &g_null_type; }
static MSABI uint32_t type_GetNumInterfaces(RType *t) { (void)t; return 0; }
static MSABI RType *type_GetInterfaceByIndex(RType *t, uint32_t i) { (void)t; (void)i; return &g_null_type; }
static MSABI int32_t type_IsOfType(RType *t, RType *other)
{
    if (!other || other == &g_null_type) return E_INVALIDARG_;
    return t == other ? S_OK_ : 1;
}
static MSABI int32_t type_ImplementsInterface(RType *t, RType *base) { (void)t; (void)base; return 1; }

static void *g_type_vtbl[] = {
    (void *)type_GetDesc, (void *)type_GetMemberTypeByIndex, (void *)type_GetMemberTypeByName,
    (void *)type_GetMemberTypeName, (void *)type_IsEqual, (void *)type_GetSubType, (void *)type_GetBaseClass,
    (void *)type_GetNumInterfaces, (void *)type_GetInterfaceByIndex, (void *)type_IsOfType,
    (void *)type_ImplementsInterface,
};

/* ---- ID3D11ShaderReflectionVariable ---- */
static MSABI int32_t var_GetDesc(RVar *v, VarDesc *desc)
{
    if (!desc) return E_FAIL_;
    *desc = v->desc;
    return S_OK_;
}
static MSABI RType *var_GetType(RVar *v) { return v->type ? v->type : &g_null_type; }
static MSABI RCBuf *var_GetBuffer(RVar *v) { return v->buffer ? v->buffer : &g_null_cb; }
static MSABI uint32_t var_GetInterfaceSlot(RVar *v, uint32_t i) { (void)v; (void)i; return 0xffffffffu; }

static void *g_var_vtbl[] = {
    (void *)var_GetDesc, (void *)var_GetType, (void *)var_GetBuffer, (void *)var_GetInterfaceSlot,
};

/* ---- ID3D11ShaderReflectionConstantBuffer ---- */
static MSABI int32_t cb_GetDesc(RCBuf *cb, BufferDesc *desc)
{
    if (!desc) return E_FAIL_;
    *desc = cb->desc;
    return S_OK_;
}
static MSABI RVar *cb_GetVariableByIndex(RCBuf *cb, uint32_t index)
{
    return index < cb->desc.Variables ? &cb->vars[index] : &g_null_var;
}
static MSABI RVar *cb_GetVariableByName(RCBuf *cb, const char *name)
{
    if (!name) return &g_null_var;
    for (uint32_t i = 0; i < cb->desc.Variables; ++i)
        if (!strcmp(cb->vars[i].desc.Name, name)) return &cb->vars[i];
    return &g_null_var;
}

static void *g_cb_vtbl[] = { (void *)cb_GetDesc, (void *)cb_GetVariableByIndex, (void *)cb_GetVariableByName };

/* ---- ID3D11ShaderReflection / ID3D12ShaderReflection ---- */
static const uint8_t IID_IUnknown_[16] =
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xc0,0x00,0x00,0x00,0x00,0x00,0x00,0x46};
/* {8d536ca1-0cca-4956-a837-786963755584} */
static const uint8_t IID_ID3D11ShaderReflection_[16] =
    {0xa1,0x6c,0x53,0x8d,0xca,0x0c,0x56,0x49,0xa8,0x37,0x78,0x69,0x63,0x75,0x55,0x84};
/* {5a58797d-a72c-478d-8ba2-efc6b0efe88e} */
static const uint8_t IID_ID3D12ShaderReflection_[16] =
    {0x7d,0x79,0x58,0x5a,0x2c,0xa7,0x8d,0x47,0x8b,0xa2,0xef,0xc6,0xb0,0xef,0xe8,0x8e};

static MSABI int32_t refl_QueryInterface(Refl *r, const uint8_t *iid, void **out)
{
    if (!out) return E_INVALIDARG_;
    *out = NULL;
    if (!iid) return E_INVALIDARG_;
    if (!memcmp(iid, IID_IUnknown_, 16) ||
        !memcmp(iid, r->is12 ? IID_ID3D12ShaderReflection_ : IID_ID3D11ShaderReflection_, 16)) {
        atomic_fetch_add(&r->refs, 1);
        *out = r;
        return S_OK_;
    }
    return E_NOINTERFACE_;
}
static MSABI uint32_t refl_AddRef(Refl *r) { return atomic_fetch_add(&r->refs, 1) + 1; }
static MSABI uint32_t refl_Release(Refl *r)
{
    uint32_t old = atomic_fetch_sub(&r->refs, 1);
    if (old == 1) { refl_free(r); return 0; }
    return old - 1;
}
static MSABI int32_t refl_GetDesc(Refl *r, ShaderDesc *desc)
{
    if (!desc) return E_FAIL_;
    *desc = r->desc;
    return S_OK_;
}
static MSABI RCBuf *refl_GetConstantBufferByIndex(Refl *r, uint32_t index)
{
    return index < r->ncbufs ? &r->cbufs[index] : &g_null_cb;
}
static MSABI RCBuf *refl_GetConstantBufferByName(Refl *r, const char *name)
{
    if (!name) return &g_null_cb;
    for (uint32_t i = 0; i < r->ncbufs; ++i)
        if (!strcmp(r->cbufs[i].desc.Name, name)) return &r->cbufs[i];
    return &g_null_cb;
}
static void copy_bind(const Refl *r, const BindDesc *src, void *dst)
{
    memcpy(dst, src, r->is12 ? BIND_DESC_SIZE_12 : BIND_DESC_SIZE_11);
}
static MSABI int32_t refl_GetResourceBindingDesc(Refl *r, uint32_t index, void *desc)
{
    if (!desc || index >= r->nbinds) return E_INVALIDARG_;
    copy_bind(r, &r->binds[index], desc);
    return S_OK_;
}
static int32_t get_sig(const SigDesc *sig, uint32_t count, uint32_t index, SigDesc *desc)
{
    if (!desc || index >= count) return E_INVALIDARG_;
    *desc = sig[index];
    return S_OK_;
}
static MSABI int32_t refl_GetInputParameterDesc(Refl *r, uint32_t i, SigDesc *d) { return get_sig(r->in, r->nin, i, d); }
static MSABI int32_t refl_GetOutputParameterDesc(Refl *r, uint32_t i, SigDesc *d) { return get_sig(r->out, r->nout, i, d); }
static MSABI int32_t refl_GetPatchConstantParameterDesc(Refl *r, uint32_t i, SigDesc *d) { return get_sig(r->pc, r->npc, i, d); }
static MSABI RVar *refl_GetVariableByName(Refl *r, const char *name)
{
    if (!name) return &g_null_var;
    for (uint32_t c = 0; c < r->ncbufs; ++c)
        for (uint32_t v = 0; v < r->cbufs[c].desc.Variables; ++v)
            if (!strcmp(r->cbufs[c].vars[v].desc.Name, name)) return &r->cbufs[c].vars[v];
    return &g_null_var;
}
static MSABI int32_t refl_GetResourceBindingDescByName(Refl *r, const char *name, void *desc)
{
    if (!name || !desc) return E_INVALIDARG_;
    for (uint32_t i = 0; i < r->nbinds; ++i)
        if (!strcmp(r->binds[i].Name, name)) { copy_bind(r, &r->binds[i], desc); return S_OK_; }
    return E_INVALIDARG_;
}
static MSABI uint32_t refl_GetMovInstructionCount(Refl *r) { return r->mov_count; }
static MSABI uint32_t refl_GetMovcInstructionCount(Refl *r) { return r->movc_count; }
static MSABI uint32_t refl_GetConversionInstructionCount(Refl *r) { return r->conversion_count; }
static MSABI uint32_t refl_GetBitwiseInstructionCount(Refl *r) { return r->bitwise_count; }
static MSABI uint32_t refl_GetGSInputPrimitive(Refl *r) { return r->desc.InputPrimitive; }
static MSABI int32_t refl_IsSampleFrequencyShader(Refl *r) { return r->sample_frequency; }
static MSABI uint32_t refl_GetNumInterfaceSlots(Refl *r) { return r->interface_slots; }
static MSABI int32_t refl_GetMinFeatureLevel(Refl *r, uint32_t *level)
{
    if (!level) return E_INVALIDARG_;
    const uint32_t major = (r->desc.Version >> 4) & 0xf;
    *level = major >= 5 ? 0xb000 : major == 4 ? 0xa000 : 0x9100;
    return S_OK_;
}
static MSABI uint32_t refl_GetThreadGroupSize(Refl *r, uint32_t *x, uint32_t *y, uint32_t *z)
{
    if (x) *x = r->tg_x;
    if (y) *y = r->tg_y;
    if (z) *z = r->tg_z;
    return r->tg_x * r->tg_y * r->tg_z;
}
static MSABI uint64_t refl_GetRequiresFlags(Refl *r) { return r->requires_flags; }

static void *g_refl_vtbl[] = {
    (void *)refl_QueryInterface, (void *)refl_AddRef, (void *)refl_Release, (void *)refl_GetDesc,
    (void *)refl_GetConstantBufferByIndex, (void *)refl_GetConstantBufferByName,
    (void *)refl_GetResourceBindingDesc, (void *)refl_GetInputParameterDesc,
    (void *)refl_GetOutputParameterDesc, (void *)refl_GetPatchConstantParameterDesc,
    (void *)refl_GetVariableByName, (void *)refl_GetResourceBindingDescByName,
    (void *)refl_GetMovInstructionCount, (void *)refl_GetMovcInstructionCount,
    (void *)refl_GetConversionInstructionCount, (void *)refl_GetBitwiseInstructionCount,
    (void *)refl_GetGSInputPrimitive, (void *)refl_IsSampleFrequencyShader, (void *)refl_GetNumInterfaceSlots,
    (void *)refl_GetMinFeatureLevel, (void *)refl_GetThreadGroupSize, (void *)refl_GetRequiresFlags,
};

/* ---- Parsing ---- */
typedef struct { const uint8_t *data; uint32_t size; } Chunk;

static int find_chunk(const uint8_t *code, size_t size, const char tag[4], Chunk *out)
{
    const uint32_t count = rd32(code + 28);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t offset = rd32(code + 32 + 4 * i);
        if (offset > size - 8) return 0;
        const uint32_t chunk_size = rd32(code + offset + 4);
        if (chunk_size > size - offset - 8) return 0;
        if (!memcmp(code + offset, tag, 4)) {
            out->data = code + offset + 8;
            out->size = chunk_size;
            return 1;
        }
    }
    return 0;
}

/* entry: 24 bytes (ISGN/OSGN/PCSG), 28 (OSG5: stream first) or 32 (ISG1/OSG1/PSG1: stream first, min
 * precision last). Offsets of the semantic names are relative to the chunk data. */
static int parse_signature(Refl *r, const Chunk *c, int entry_size, SigDesc **out, uint32_t *count)
{
    if (c->size < 8) return 0;
    const uint32_t n = rd32(c->data);
    if (n > (c->size - 8) / (uint32_t)entry_size) return 0;
    SigDesc *d = n ? arena_alloc(r, n * sizeof(*d)) : NULL;
    if (n && !d) return 0;
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t *e = c->data + 8 + i * entry_size;
        if (entry_size != 24) { d[i].Stream = rd32(e); e += 4; }
        d[i].SemanticName = chunk_string(c->data, c->size, rd32(e));
        d[i].SemanticIndex = rd32(e + 4);
        d[i].SystemValueType = rd32(e + 8);
        d[i].ComponentType = rd32(e + 12);
        d[i].Register = rd32(e + 16);
        d[i].Mask = e[20];
        d[i].ReadWriteMask = e[21];
        if (entry_size == 32) d[i].MinPrecision = rd32(e + 24);
    }
    *out = d;
    *count = n;
    return 1;
}

/* Pixel-shader outputs store system value 0; d3dcompiler reports it from the semantic name. */
static void name_pixel_outputs(SigDesc *d, uint32_t n)
{
    static const struct { const char *name; uint32_t value; } names[] = {
        { "SV_Target", 64 }, { "SV_Depth", 65 }, { "SV_Coverage", 66 }, { "SV_DepthGreaterEqual", 67 },
        { "SV_DepthLessEqual", 68 }, { "SV_StencilRef", 69 }, { "SV_InnerCoverage", 70 },
    };
    for (uint32_t i = 0; i < n; ++i) {
        if (d[i].SystemValueType) continue;
        for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); ++k)
            if (!strcasecmp(d[i].SemanticName, names[k].name)) { d[i].SystemValueType = names[k].value; break; }
    }
}

static int load_signature(Refl *r, const char *t24, const char *t28, const char *t32, SigDesc **out, uint32_t *count)
{
    Chunk c;
    if (find_chunk(r->code, r->code_size, t32, &c)) return parse_signature(r, &c, 32, out, count);
    if (t28 && find_chunk(r->code, r->code_size, t28, &c)) return parse_signature(r, &c, 28, out, count);
    if (find_chunk(r->code, r->code_size, t24, &c)) return parse_signature(r, &c, 24, out, count);
    return 1;   /* absent: no parameters */
}

/* Type entry (SM5): u16 class, type, rows, columns, elements, member count; u32 member offset; then four
 * reserved u32 and the type-name offset. Members: {name offset, type offset, byte offset}. */
static RType *parse_type(Refl *r, const Chunk *rdef, uint32_t offset, uint32_t member_offset, int sm5, int depth)
{
    const uint32_t entry = sm5 ? 36 : 16;
    if (depth > 32 || offset > rdef->size || rdef->size - offset < entry) return &g_null_type;
    for (RType *t = r->types; t; t = t->next_parsed)
        if (t->file_offset == offset && t->desc.Offset == member_offset) return t;
    RType *t = arena_alloc(r, sizeof(*t));
    if (!t) return &g_null_type;
    const uint8_t *p = rdef->data + offset;
    t->vtbl = g_type_vtbl;
    t->file_offset = offset;
    t->desc.Class = rd16(p);
    t->desc.Type = rd16(p + 2);
    t->desc.Rows = rd16(p + 4);
    t->desc.Columns = rd16(p + 6);
    t->desc.Elements = rd16(p + 8);
    t->desc.Offset = member_offset;
    t->desc.Name = sm5 ? chunk_string(rdef->data, rdef->size, rd32(p + 32)) : NULL;
    t->next_parsed = r->types;
    r->types = t;
    uint32_t members = rd16(p + 10);
    const uint32_t members_at = rd32(p + 12);
    if (members && (members_at > rdef->size || (rdef->size - members_at) / 12 < members)) members = 0;
    if (members) {
        t->members = arena_alloc(r, members * sizeof(*t->members));
        t->member_names = arena_alloc(r, members * sizeof(*t->member_names));
        if (!t->members || !t->member_names) members = 0;
    }
    t->desc.Members = members;
    for (uint32_t i = 0; i < members; ++i) {
        const uint8_t *m = rdef->data + members_at + 12 * i;
        t->member_names[i] = chunk_string(rdef->data, rdef->size, rd32(m));
        t->members[i] = parse_type(r, rdef, rd32(m + 4), rd32(m + 8), sm5, depth + 1);
    }
    return t;
}

static int parse_rdef(Refl *r, const Chunk *rdef, uint32_t shader_version)
{
    if (rdef->size < 28) return 0;
    const uint8_t *d = rdef->data;
    const uint32_t ncb = rd32(d), cb_at = rd32(d + 4), nres = rd32(d + 8), res_at = rd32(d + 12);
    const uint32_t target = ((uint32_t)d[17] << 8) | d[16];   /* major.minor in the low 16 bits */
    r->desc.Flags = rd32(d + 20);
    r->desc.Creator = chunk_string(d, rdef->size, rd32(d + 24));
    const int sm5 = (target >> 8) >= 5;
    if (sm5 && rdef->size >= 60) r->interface_slots = rd32(d + 56);
    (void)shader_version;
    const int sm51 = target >= 0x501;
    const uint32_t res_size = sm51 ? 40 : 32;

    if (nres && (res_at > rdef->size || (rdef->size - res_at) / res_size < nres)) return 0;
    if (ncb && (cb_at > rdef->size || (rdef->size - cb_at) / 24 < ncb)) return 0;
    r->binds = nres ? arena_alloc(r, nres * sizeof(*r->binds)) : NULL;
    r->cbufs = ncb ? arena_alloc(r, ncb * sizeof(*r->cbufs)) : NULL;
    if ((nres && !r->binds) || (ncb && !r->cbufs)) return 0;
    r->nbinds = nres;
    r->ncbufs = ncb;

    for (uint32_t i = 0; i < nres; ++i) {
        const uint8_t *e = d + res_at + res_size * i;
        BindDesc *b = &r->binds[i];
        b->Name = chunk_string(d, rdef->size, rd32(e));
        b->Type = rd32(e + 4);
        b->ReturnType = rd32(e + 8);
        b->Dimension = rd32(e + 12);
        b->NumSamples = rd32(e + 16);
        b->BindPoint = rd32(e + 20);
        b->BindCount = rd32(e + 24);
        b->uFlags = rd32(e + 28);
        if (sm51) { b->Space = rd32(e + 32); b->uID = rd32(e + 36); }
        else b->uID = b->BindPoint;
    }

    const uint32_t var_size = sm5 ? 40 : 24;
    for (uint32_t i = 0; i < ncb; ++i) {
        const uint8_t *e = d + cb_at + 24 * i;
        RCBuf *cb = &r->cbufs[i];
        cb->vtbl = g_cb_vtbl;
        cb->desc.Name = chunk_string(d, rdef->size, rd32(e));
        uint32_t nvars = rd32(e + 4);
        const uint32_t vars_at = rd32(e + 8);
        cb->desc.Size = rd32(e + 12);
        cb->desc.uFlags = rd32(e + 16);
        cb->desc.Type = rd32(e + 20);
        if (nvars && (vars_at > rdef->size || (rdef->size - vars_at) / var_size < nvars)) nvars = 0;
        cb->vars = nvars ? arena_alloc(r, nvars * sizeof(*cb->vars)) : NULL;
        if (nvars && !cb->vars) nvars = 0;
        cb->desc.Variables = nvars;
        for (uint32_t v = 0; v < nvars; ++v) {
            const uint8_t *ve = d + vars_at + var_size * v;
            RVar *var = &cb->vars[v];
            var->vtbl = g_var_vtbl;
            var->buffer = cb;
            var->desc.Name = chunk_string(d, rdef->size, rd32(ve));
            var->desc.StartOffset = rd32(ve + 4);
            var->desc.Size = rd32(ve + 8);
            var->desc.uFlags = rd32(ve + 12);
            var->type = parse_type(r, rdef, rd32(ve + 16), 0, sm5, 0);
            const uint32_t def_at = rd32(ve + 20);
            if (def_at && def_at < rdef->size && rdef->size - def_at >= var->desc.Size)
                var->desc.DefaultValue = d + def_at;
            if (sm5) {
                var->desc.StartTexture = rd32(ve + 24);
                var->desc.TextureSize = rd32(ve + 28);
                var->desc.StartSampler = rd32(ve + 32);
                var->desc.SamplerSize = rd32(ve + 36);
            } else {
                var->desc.StartTexture = var->desc.StartSampler = 0xffffffffu;
            }
        }
    }
    return 1;
}

/* STAT: the instruction statistics fxc records (layout as Wine's d3dcompiler reads it). */
static void parse_stat(Refl *r, const Chunk *c)
{
    const uint32_t n = c->size / 4;
    uint32_t s[64] = {0};
    for (uint32_t i = 0; i < n && i < 64; ++i) s[i] = rd32(c->data + 4 * i);
    ShaderDesc *d = &r->desc;
    d->InstructionCount = s[0];
    d->TempRegisterCount = s[1];
    d->DefCount = s[2];
    d->DclCount = s[3];
    d->FloatInstructionCount = s[4];
    d->IntInstructionCount = s[5];
    d->UintInstructionCount = s[6];
    d->StaticFlowControlCount = s[7];
    d->DynamicFlowControlCount = s[8];
    d->MacroInstructionCount = s[9];
    d->TempArrayCount = s[10];
    d->ArrayInstructionCount = s[11];
    d->CutInstructionCount = s[12];
    d->EmitInstructionCount = s[13];
    d->TextureNormalInstructions = s[14];
    d->TextureLoadInstructions = s[15];
    d->TextureCompInstructions = s[16];
    d->TextureBiasInstructions = s[17];
    d->TextureGradientInstructions = s[18];
    r->mov_count = s[19];
    r->conversion_count = s[21];   /* slots 20 and 22 are not identified; movc/bitwise counts stay 0 */
    d->InputPrimitive = s[23];
    d->GSOutputTopology = s[24];
    d->GSMaxOutputVertexCount = s[25];
}

/* SHDR/SHEX: version token, length, then instructions. Only dcl_thread_group (opcode 155) and the
 * sample-frequency input interpolation (dcl_input_ps*, interpolation mode 4..7 in bits 11-14) are read. */
static void parse_program(Refl *r, const Chunk *c)
{
    if (c->size < 8) return;
    r->desc.Version = rd32(c->data);
    uint32_t words = rd32(c->data + 4);
    if (words > c->size / 4) words = c->size / 4;
    uint32_t i = 2;
    while (i < words) {
        const uint32_t tok = rd32(c->data + 4 * i);
        const uint32_t opcode = tok & 0x7ff;
        uint32_t len = (tok >> 24) & 0x7f;
        if (opcode == 0x35 /* customdata */) len = i + 1 < words ? rd32(c->data + 4 * (i + 1)) : 0;
        if (!len) break;
        if (opcode == 155 && i + 3 < words) {
            r->tg_x = rd32(c->data + 4 * (i + 1));
            r->tg_y = rd32(c->data + 4 * (i + 2));
            r->tg_z = rd32(c->data + 4 * (i + 3));
        }
        if (opcode == 106 /* dcl_global_flags */ && (tok & (1u << 13)) /* forceEarlyDepthStencil */)
            r->requires_flags |= 0x2;   /* D3D_SHADER_REQUIRES_EARLY_DEPTH_STENCIL */
        if (opcode >= 98 && opcode <= 100 /* dcl_input_ps, _sgv, _siv */) {
            const uint32_t mode = (tok >> 11) & 0xf;
            if (mode == 6 || mode == 7) r->sample_frequency = 1;   /* linear_sample / linear_noperspective_sample */
        }
        i += len;
    }
}

static int warned_dxil;

int32_t MSABI beer_d3d_reflect(const void *code, size_t size, const uint8_t *iid, void **out)
{
    if (!out) return E_INVALIDARG_;
    *out = NULL;
    if (!code || !iid || size < 32 || memcmp(code, "DXBC", 4)) return E_INVALIDARG_;
    const uint32_t declared = rd32((const uint8_t *)code + 24);
    if (declared < 32 || declared > size) return E_INVALIDARG_;
    size = declared;
    const uint32_t chunks = rd32((const uint8_t *)code + 28);
    if (chunks > (size - 32) / 4) return E_INVALIDARG_;

    int is12;
    if (!memcmp(iid, IID_ID3D11ShaderReflection_, 16)) is12 = 0;
    else if (!memcmp(iid, IID_ID3D12ShaderReflection_, 16)) is12 = 1;
    else return E_NOINTERFACE_;

    Refl *r = calloc(1, sizeof(*r));
    if (!r) return E_OUTOFMEMORY_;
    r->vtbl = g_refl_vtbl;
    atomic_init(&r->refs, 1);
    r->is12 = is12;
    uint8_t *copy = arena_alloc(r, size);
    if (!copy) { refl_free(r); return E_OUTOFMEMORY_; }
    memcpy(copy, code, size);
    r->code = copy;
    r->code_size = size;

    Chunk c;
    if (find_chunk(copy, size, "SHEX", &c) || find_chunk(copy, size, "SHDR", &c)) parse_program(r, &c);
    else if (find_chunk(copy, size, "DXIL", &c)) {
        if (!warned_dxil++) fprintf(stderr, "[D3DREFLECT] DXIL container: reflection not implemented\n");
        refl_free(r);
        return E_NOTIMPL_;
    }
    if (find_chunk(copy, size, "RDEF", &c) && !parse_rdef(r, &c, r->desc.Version)) goto bad;
    if (find_chunk(copy, size, "STAT", &c)) parse_stat(r, &c);
    /* SFI0 feature bits line up with D3D_SHADER_REQUIRES_* except bit 1 (raw/structured buffers on 4.x
     * compute), which is not a requirement flag; that position is early depth-stencil, from the global flags. */
    if (find_chunk(copy, size, "SFI0", &c) && c.size >= 4) r->requires_flags |= rd32(c.data) & ~0x2u;
    if (!load_signature(r, "ISGN", NULL, "ISG1", &r->in, &r->nin)) goto bad;
    if (!load_signature(r, "OSGN", "OSG5", "OSG1", &r->out, &r->nout)) goto bad;
    if (!load_signature(r, "PCSG", NULL, "PSG1", &r->pc, &r->npc)) goto bad;
    if ((r->desc.Version >> 16) == 0 /* pixel shader */) name_pixel_outputs(r->out, r->nout);
    r->desc.ConstantBuffers = r->ncbufs;
    r->desc.BoundResources = r->nbinds;
    r->desc.InputParameters = r->nin;
    r->desc.OutputParameters = r->nout;
    r->desc.PatchConstantParameters = r->npc;
    *out = r;
    return S_OK_;
bad:
    {
        static int warned_bad;
        if (!warned_bad++) fprintf(stderr, "[D3DREFLECT] malformed reflection data in a %zu-byte shader\n", size);
    }
    refl_free(r);
    return E_FAIL_;
}

/* ---- BEER_D3DREFLECT_COMPARE=1 (diagnostics): with Microsoft's d3dcompiler_47.dll on BEER_DLL_PATH, every
 * D3DReflect call runs both implementations, walks both objects through their vtables and logs each field that
 * differs. The caller gets Microsoft's object, so the game behaves as it does with the real DLL. ---- */
typedef int32_t MSABI (*ReflectFn)(const void *, size_t, const uint8_t *, void **);
typedef void **Obj;   /* any of the reflection objects: first word is the vtable */
#define VT(o, i) ((*(void ***)(o))[i])

static uint64_t g_cmp_real;
static uint64_t g_cmp_shaders, g_cmp_bad_shaders, g_cmp_diffs;
static int g_cmp_shader_bad;

/* Up to 4 examples of each kind of difference (keyed by the field name literal), so a common one does not
 * hide the rest. */
static int cmp_should_log(const char *what)
{
    static const char *kinds[128];
    static int counts[128];
    for (int i = 0; i < 128; ++i) {
        if (!kinds[i]) kinds[i] = what;
        if (kinds[i] == what || !strcmp(kinds[i], what)) return ++counts[i] <= 4;
    }
    return 0;
}

static void cmp_report(const char *what, const char *where, uint64_t real, uint64_t mine)
{
    ++g_cmp_diffs;
    g_cmp_shader_bad = 1;
    if (cmp_should_log(what))
        fprintf(stderr, "[D3DREFLECT] diff shader#%llu %s %s: real=%#llx beer=%#llx\n",
                (unsigned long long)g_cmp_shaders, where, what, (unsigned long long)real, (unsigned long long)mine);
}

static void cmp_str(const char *what, const char *where, const char *real, const char *mine)
{
    if ((!real) != (!mine) || (real && strcmp(real, mine))) {
        ++g_cmp_diffs;
        g_cmp_shader_bad = 1;
        if (cmp_should_log(what))
            fprintf(stderr, "[D3DREFLECT] diff shader#%llu %s %s: real=\"%s\" beer=\"%s\"\n",
                    (unsigned long long)g_cmp_shaders, where, what, real ? real : "(null)", mine ? mine : "(null)");
    }
}

#define CMPF(field) do { if (a.field != b.field) cmp_report(#field, where, a.field, b.field); } while (0)

static void cmp_type(Obj ra, Obj rb, const char *where, int depth)
{
    TypeDesc a, b;
    memset(&a, 0, sizeof(a)); memset(&b, 0, sizeof(b));
    const int32_t ha = ((int32_t MSABI (*)(Obj, TypeDesc *))VT(ra, 0))(ra, &a);
    const int32_t hb = ((int32_t MSABI (*)(Obj, TypeDesc *))VT(rb, 0))(rb, &b);
    if (ha != hb) { cmp_report("type GetDesc hr", where, (uint32_t)ha, (uint32_t)hb); return; }
    if (ha < 0) return;
    CMPF(Class); CMPF(Type); CMPF(Rows); CMPF(Columns); CMPF(Elements); CMPF(Members); CMPF(Offset);
    cmp_str("type Name", where, a.Name, b.Name);
    if (depth > 16 || a.Members != b.Members) return;
    for (uint32_t i = 0; i < a.Members; ++i) {
        char w[160];
        snprintf(w, sizeof(w), "%s.m%u", where, i);
        cmp_str("member name", w, ((const char *MSABI (*)(Obj, uint32_t))VT(ra, 3))(ra, i),
                ((const char *MSABI (*)(Obj, uint32_t))VT(rb, 3))(rb, i));
        cmp_type(((Obj MSABI (*)(Obj, uint32_t))VT(ra, 1))(ra, i), ((Obj MSABI (*)(Obj, uint32_t))VT(rb, 1))(rb, i),
                 w, depth + 1);
    }
}

static void cmp_cbuffer(Obj ca, Obj cb, const char *where)
{
    BufferDesc a, b;
    memset(&a, 0, sizeof(a)); memset(&b, 0, sizeof(b));
    const int32_t ha = ((int32_t MSABI (*)(Obj, BufferDesc *))VT(ca, 0))(ca, &a);
    const int32_t hb = ((int32_t MSABI (*)(Obj, BufferDesc *))VT(cb, 0))(cb, &b);
    if (ha != hb) { cmp_report("cbuffer GetDesc hr", where, (uint32_t)ha, (uint32_t)hb); return; }
    if (ha < 0) return;
    cmp_str("cbuffer Name", where, a.Name, b.Name);
    CMPF(Type); CMPF(Variables); CMPF(Size); CMPF(uFlags);
    if (a.Variables != b.Variables) return;
    for (uint32_t i = 0; i < a.Variables; ++i) {
        char w[160];
        snprintf(w, sizeof(w), "%s.v%u", where, i);
        Obj va = ((Obj MSABI (*)(Obj, uint32_t))VT(ca, 1))(ca, i);
        Obj vb = ((Obj MSABI (*)(Obj, uint32_t))VT(cb, 1))(cb, i);
        VarDesc x, y;
        memset(&x, 0, sizeof(x)); memset(&y, 0, sizeof(y));
        const int32_t hx = ((int32_t MSABI (*)(Obj, VarDesc *))VT(va, 0))(va, &x);
        const int32_t hy = ((int32_t MSABI (*)(Obj, VarDesc *))VT(vb, 0))(vb, &y);
        if (hx != hy) { cmp_report("var GetDesc hr", w, (uint32_t)hx, (uint32_t)hy); continue; }
        if (hx < 0) continue;
        {
            const VarDesc a = x, b = y;
            const char *where = w;
            cmp_str("var Name", where, a.Name, b.Name);
            CMPF(StartOffset); CMPF(Size); CMPF(uFlags); CMPF(StartTexture); CMPF(TextureSize);
            CMPF(StartSampler); CMPF(SamplerSize);
            if ((!a.DefaultValue) != (!b.DefaultValue))
                cmp_report("var DefaultValue present", where, a.DefaultValue != NULL, b.DefaultValue != NULL);
            else if (a.DefaultValue && a.Size == b.Size && memcmp(a.DefaultValue, b.DefaultValue, a.Size))
                cmp_report("var DefaultValue bytes", where, 0, 1);
        }
        cmp_type(((Obj MSABI (*)(Obj))VT(va, 1))(va), ((Obj MSABI (*)(Obj))VT(vb, 1))(vb), w, 0);
    }
}

static void cmp_sigs(Obj ra, Obj rb, int slot, uint32_t count, const char *kind)
{
    for (uint32_t i = 0; i < count; ++i) {
        SigDesc a, b;
        char where[64];
        snprintf(where, sizeof(where), "%s[%u]", kind, i);
        memset(&a, 0, sizeof(a)); memset(&b, 0, sizeof(b));
        const int32_t ha = ((int32_t MSABI (*)(Obj, uint32_t, SigDesc *))VT(ra, slot))(ra, i, &a);
        const int32_t hb = ((int32_t MSABI (*)(Obj, uint32_t, SigDesc *))VT(rb, slot))(rb, i, &b);
        if (ha != hb) { cmp_report("hr", where, (uint32_t)ha, (uint32_t)hb); continue; }
        if (ha < 0) continue;
        cmp_str("SemanticName", where, a.SemanticName, b.SemanticName);
        CMPF(SemanticIndex); CMPF(Register); CMPF(SystemValueType); CMPF(ComponentType);
        CMPF(Mask); CMPF(ReadWriteMask); CMPF(Stream); CMPF(MinPrecision);
    }
}

static void cmp_reflection(Obj ra, Obj rb)
{
    ShaderDesc a, b;
    const char *where = "desc";
    memset(&a, 0, sizeof(a)); memset(&b, 0, sizeof(b));
    ((int32_t MSABI (*)(Obj, ShaderDesc *))VT(ra, 3))(ra, &a);
    ((int32_t MSABI (*)(Obj, ShaderDesc *))VT(rb, 3))(rb, &b);
    cmp_str("Creator", where, a.Creator, b.Creator);
    CMPF(Version); CMPF(Flags); CMPF(ConstantBuffers); CMPF(BoundResources); CMPF(InputParameters);
    CMPF(OutputParameters); CMPF(InstructionCount); CMPF(TempRegisterCount); CMPF(TempArrayCount); CMPF(DefCount);
    CMPF(DclCount); CMPF(TextureNormalInstructions); CMPF(TextureLoadInstructions); CMPF(TextureCompInstructions);
    CMPF(TextureBiasInstructions); CMPF(TextureGradientInstructions); CMPF(FloatInstructionCount);
    CMPF(IntInstructionCount); CMPF(UintInstructionCount); CMPF(StaticFlowControlCount);
    CMPF(DynamicFlowControlCount); CMPF(MacroInstructionCount); CMPF(ArrayInstructionCount);
    CMPF(CutInstructionCount); CMPF(EmitInstructionCount); CMPF(GSOutputTopology); CMPF(GSMaxOutputVertexCount);
    CMPF(InputPrimitive); CMPF(PatchConstantParameters); CMPF(cGSInstanceCount); CMPF(cControlPoints);
    CMPF(HSOutputPrimitive); CMPF(HSPartitioning); CMPF(TessellatorDomain); CMPF(cBarrierInstructions);
    CMPF(cInterlockedInstructions); CMPF(cTextureStoreInstructions);

    if (a.InputParameters == b.InputParameters) cmp_sigs(ra, rb, 7, a.InputParameters, "input");
    if (a.OutputParameters == b.OutputParameters) cmp_sigs(ra, rb, 8, a.OutputParameters, "output");
    if (a.PatchConstantParameters == b.PatchConstantParameters)
        cmp_sigs(ra, rb, 9, a.PatchConstantParameters, "patch");
    if (a.BoundResources == b.BoundResources)
        for (uint32_t i = 0; i < a.BoundResources; ++i) {
            BindDesc x, y;
            char w[160];
            memset(&x, 0, sizeof(x)); memset(&y, 0, sizeof(y));
            ((int32_t MSABI (*)(Obj, uint32_t, BindDesc *))VT(ra, 6))(ra, i, &x);
            ((int32_t MSABI (*)(Obj, uint32_t, BindDesc *))VT(rb, 6))(rb, i, &y);
            snprintf(w, sizeof(w), "bind[%u]", i);
            {
                const BindDesc a = x, b = y;
                const char *where = w;
                cmp_str("Name", where, a.Name, b.Name);
                CMPF(Type); CMPF(BindPoint); CMPF(BindCount); CMPF(uFlags); CMPF(ReturnType); CMPF(Dimension);
                CMPF(NumSamples); CMPF(Space); CMPF(uID);
            }
            /* RDR2 looks resources up by name: compare the by-name constant buffer for each binding too. */
            if (x.Name && y.Name && !strcmp(x.Name, y.Name)) {
                snprintf(w, sizeof(w), "cbuffer(\"%s\")", x.Name);
                cmp_cbuffer(((Obj MSABI (*)(Obj, const char *))VT(ra, 5))(ra, x.Name),
                            ((Obj MSABI (*)(Obj, const char *))VT(rb, 5))(rb, x.Name), w);
            }
        }
    if (a.ConstantBuffers == b.ConstantBuffers)
        for (uint32_t i = 0; i < a.ConstantBuffers; ++i) {
            char w[64];
            snprintf(w, sizeof(w), "cbuffer[%u]", i);
            cmp_cbuffer(((Obj MSABI (*)(Obj, uint32_t))VT(ra, 4))(ra, i),
                        ((Obj MSABI (*)(Obj, uint32_t))VT(rb, 4))(rb, i), w);
        }
    where = "method";
    for (int slot = 12; slot <= 17; ++slot) {   /* 18, GetNumInterfaceSlots: d3dcompiler returns garbage without RDEF */
        static const char *const names[] = { "GetMovInstructionCount", "GetMovcInstructionCount",
            "GetConversionInstructionCount", "GetBitwiseInstructionCount", "GetGSInputPrimitive",
            "IsSampleFrequencyShader", "GetNumInterfaceSlots" };
        const uint32_t x = ((uint32_t MSABI (*)(Obj))VT(ra, slot))(ra);
        const uint32_t y = ((uint32_t MSABI (*)(Obj))VT(rb, slot))(rb);
        if (x != y) cmp_report(names[slot - 12], where, x, y);
    }
    uint32_t fa = 0, fb = 0, xa[3] = {0}, xb[3] = {0};
    ((int32_t MSABI (*)(Obj, uint32_t *))VT(ra, 19))(ra, &fa);
    ((int32_t MSABI (*)(Obj, uint32_t *))VT(rb, 19))(rb, &fb);
    if (fa != fb) cmp_report("GetMinFeatureLevel", where, fa, fb);
    ((uint32_t MSABI (*)(Obj, uint32_t *, uint32_t *, uint32_t *))VT(ra, 20))(ra, &xa[0], &xa[1], &xa[2]);
    ((uint32_t MSABI (*)(Obj, uint32_t *, uint32_t *, uint32_t *))VT(rb, 20))(rb, &xb[0], &xb[1], &xb[2]);
    if (memcmp(xa, xb, sizeof(xa)))
        cmp_report("GetThreadGroupSize xyz", where, ((uint64_t)xa[0] << 32) | xa[1] << 16 | xa[2],
                   ((uint64_t)xb[0] << 32) | xb[1] << 16 | xb[2]);
    const uint64_t qa = ((uint64_t MSABI (*)(Obj))VT(ra, 21))(ra), qb = ((uint64_t MSABI (*)(Obj))VT(rb, 21))(rb);
    if (qa != qb) cmp_report("GetRequiresFlags", where, qa, qb);
}

static int32_t MSABI d3d_reflect_compare(const void *code, size_t size, const uint8_t *iid, void **out)
{
    const int32_t hr = ((ReflectFn)(uintptr_t)g_cmp_real)(code, size, iid, out);
    void *mine = NULL;
    const int32_t mhr = beer_d3d_reflect(code, size, iid, &mine);
    ++g_cmp_shaders;
    g_cmp_shader_bad = 0;
    if ((hr < 0) != (mhr < 0)) cmp_report("D3DReflect hr", "call", (uint32_t)hr, (uint32_t)mhr);
    else if (hr >= 0 && out && *out && mine) cmp_reflection((Obj)*out, (Obj)mine);
    if (mine) refl_Release((Refl *)mine);
    if (g_cmp_shader_bad) ++g_cmp_bad_shaders;
    if (g_cmp_shaders == 1 || g_cmp_shaders % 500 == 0)
        fprintf(stderr, "[D3DREFLECT] compare: %llu shaders, %llu differ, %llu field diffs\n",
                (unsigned long long)g_cmp_shaders, (unsigned long long)g_cmp_bad_shaders,
                (unsigned long long)g_cmp_diffs);
    return hr;
}

void *beer_d3d_reflect_compare_wrapper(uint64_t real)
{
    if (!real || (g_cmp_real && g_cmp_real != real)) return NULL;
    g_cmp_real = real;
    fprintf(stderr, "[D3DREFLECT] comparing Beer's D3DReflect against d3dcompiler_47.dll at %#llx\n",
            (unsigned long long)real);
    return (void *)d3d_reflect_compare;
}

/* Each new pipeline shader BD12 sees (bd12_pso.c shader_intern) is compared as well once the real DLL's
 * D3DReflect has been resolved, so the comparison covers every DXBC shader the game uses. */
void beer_d3d_reflect_compare_shader(const void *code, size_t size)
{
    if (!g_cmp_real || !code || size < 32 || memcmp(code, "DXBC", 4)) return;
    Chunk c;
    if (!find_chunk(code, size, "SHEX", &c) && !find_chunk(code, size, "SHDR", &c)) return;   /* DXIL */
    void *real = NULL;
    d3d_reflect_compare(code, size, IID_ID3D11ShaderReflection_, &real);
    if (real) ((uint32_t MSABI (*)(void *))VT(real, 2))(real);
}
