/* Beer shader compiler (BSC): LLVM 3.7 bitcode -> BscModule. See bsc_ir.h.
 * Record layouts follow LLVM 3.7's BitcodeReader (relative value ids, explicit types), the version DXC writes. */
#include "bsc_ir.h"
#include "bsc_bitcode.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- arena ---- */
struct BscArenaChunk { BscArenaChunk *next; size_t used, size; uint8_t data[]; };

void *bsc_alloc(BscArena *a, size_t size)
{
    size = (size + 15) & ~(size_t)15;
    if (!size) size = 16;
    BscArenaChunk *c = a->head;
    if (!c || c->used + size > c->size) {
        const size_t cap = size > (1u << 20) ? size : (1u << 20);
        c = malloc(sizeof(*c) + cap);
        if (!c) return NULL;
        c->next = a->head;
        c->used = 0;
        c->size = cap;
        a->head = c;
    }
    void *p = c->data + c->used;
    c->used += size;
    memset(p, 0, size);
    return p;
}

char *bsc_strdup_n(BscArena *a, const char *s, size_t n)
{
    char *d = bsc_alloc(a, n + 1);
    if (d) { memcpy(d, s, n); d[n] = 0; }
    return d;
}

void bsc_arena_free(BscArena *a)
{
    while (a->head) { BscArenaChunk *n = a->head->next; free(a->head); a->head = n; }
}

/* ---- growable arrays (malloc'd, freed with the module) ---- */
#define GROW(arr, count, cap, fail) do { \
    if ((count) == (cap)) { \
        const uint32_t ncap_ = (cap) ? (cap) * 2 : 64; \
        void *p_ = realloc((arr), (size_t)ncap_ * sizeof(*(arr))); \
        if (!p_) { fail; } \
        (arr) = p_; (cap) = ncap_; \
    } } while (0)

typedef struct {
    BscModule *m;
    BscBitReader r;
    uint32_t type_cap, value_cap, global_cap, function_cap, md_cap, named_cap;
    uint32_t next_body;              /* next function (index) whose body comes */
    const char *pending_struct_name;
    /* metadata kinds: id -> name */
    struct { uint32_t id; const char *name; } kinds[64];
    uint32_t kind_count;
    uint32_t precise_kind;
} Parser;

static int fail(Parser *p, const char *fmt, ...)
{
    if (!p->m->error[0]) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(p->m->error, sizeof(p->m->error), fmt, ap);
        va_end(ap);
    }
    return 0;
}

static char *record_string(Parser *p, uint32_t from)
{
    const uint32_t n = p->r.op_count > from ? p->r.op_count - from : 0;
    char *s = bsc_alloc(&p->m->arena, n + 1);
    if (!s) return NULL;
    for (uint32_t i = 0; i < n; ++i) s[i] = (char)p->r.ops[from + i];
    return s;
}

/* ---- types ---- */
static uint32_t add_type(Parser *p, const BscType *t)
{
    BscModule *m = p->m;
    GROW(m->types, m->type_count, p->type_cap, return BSC_NONE);
    m->types[m->type_count] = *t;
    return m->type_count++;
}

static uint32_t find_or_add(Parser *p, const BscType *t)
{
    BscModule *m = p->m;
    for (uint32_t i = 0; i < m->type_count; ++i) {
        const BscType *o = &m->types[i];
        if (o->kind == t->kind && o->width == t->width && o->count == t->count && o->elem == t->elem &&
            o->addrspace == t->addrspace && !o->members && !t->members)
            return i;
    }
    return add_type(p, t);
}

static uint32_t pointer_to(Parser *p, uint32_t elem, uint32_t addrspace)
{
    BscType t = { .kind = BSC_TY_POINTER, .elem = elem, .addrspace = addrspace };
    return find_or_add(p, &t);
}

static uint32_t int_type(Parser *p, uint32_t width)
{
    BscType t = { .kind = BSC_TY_INT, .width = width };
    return find_or_add(p, &t);
}

static int parse_types(Parser *p)
{
    BscModule *m = p->m;
    for (;;) {
        const int e = bsc_bits_next(&p->r);
        if (e == BSC_ENTRY_END) return 1;
        if (e == BSC_ENTRY_ENTER) { bsc_bits_skip_block(&p->r); continue; }
        if (e != BSC_ENTRY_RECORD) return fail(p, "type block: bitstream error");
        const uint64_t *o = p->r.ops;
        const uint32_t n = p->r.op_count;
        BscType t = { 0 };
        switch (p->r.code) {
        case 1: GROW(m->types, m->type_count, p->type_cap, return 0); continue;   /* NUMENTRY */
        case 2: t.kind = BSC_TY_VOID; break;
        case 3: t.kind = BSC_TY_FLOAT; break;
        case 4: t.kind = BSC_TY_DOUBLE; break;
        case 5: t.kind = BSC_TY_LABEL; break;
        case 6: t.kind = BSC_TY_OPAQUE; t.name = p->pending_struct_name; p->pending_struct_name = NULL; break;
        case 7: if (n < 1) return fail(p, "bad int type"); t.kind = BSC_TY_INT; t.width = (uint32_t)o[0]; break;
        case 8: if (n < 1) return fail(p, "bad pointer type");
                t.kind = BSC_TY_POINTER; t.elem = (uint32_t)o[0]; t.addrspace = n > 1 ? (uint32_t)o[1] : 0; break;
        case 10: t.kind = BSC_TY_HALF; break;
        case 11: case 12:
            if (n < 2) return fail(p, "bad array type");
            t.kind = p->r.code == 11 ? BSC_TY_ARRAY : BSC_TY_VECTOR; t.count = (uint32_t)o[0]; t.elem = (uint32_t)o[1];
            break;
        case 16: t.kind = BSC_TY_METADATA; break;
        case 19: p->pending_struct_name = record_string(p, 0); continue;
        case 18: case 20:
            if (n < 1) return fail(p, "bad struct type");
            t.kind = BSC_TY_STRUCT;
            t.count = n - 1;
            t.members = bsc_alloc(&m->arena, (n ? n : 1) * sizeof(uint32_t));
            for (uint32_t i = 1; i < n; ++i) t.members[i - 1] = (uint32_t)o[i];
            if (p->r.code == 20) { t.name = p->pending_struct_name; p->pending_struct_name = NULL; }
            break;
        case 21:
            if (n < 2) return fail(p, "bad function type");
            t.kind = BSC_TY_FUNCTION;
            t.vararg = (uint8_t)o[0];
            t.elem = (uint32_t)o[1];
            t.count = n - 2;
            t.members = bsc_alloc(&m->arena, (n ? n : 1) * sizeof(uint32_t));
            for (uint32_t i = 2; i < n; ++i) t.members[i - 2] = (uint32_t)o[i];
            break;
        default: t.kind = BSC_TY_OTHER; break;
        }
        if (add_type(p, &t) == BSC_NONE) return fail(p, "out of memory");
    }
}

/* ---- values ---- */
static BscValue *new_module_value(Parser *p)
{
    BscModule *m = p->m;
    GROW(m->values, m->value_count, p->value_cap, return NULL);
    BscValue *v = &m->values[m->value_count++];
    memset(v, 0, sizeof(*v));
    return v;
}

typedef struct {
    BscFunction *f;
    uint32_t value_cap, inst_cap;
} FnCtx;

static BscValue *new_local_value(FnCtx *c)
{
    BscFunction *f = c->f;
    GROW(f->values, f->value_count, c->value_cap, return NULL);
    BscValue *v = &f->values[f->value_count++];
    memset(v, 0, sizeof(*v));
    return v;
}

const BscValue *bsc_value(const BscModule *m, const BscFunction *f, uint32_t id)
{
    if (id < m->value_count) return &m->values[id];
    if (f && id >= f->value_base && id - f->value_base < f->value_count) return &f->values[id - f->value_base];
    return NULL;
}

static uint64_t decode_signed(uint64_t v)
{
    return (v & 1) ? (uint64_t)(-(int64_t)(v >> 1)) : (v >> 1);
}

static uint64_t sext(uint64_t v, uint32_t width)
{
    if (width == 0 || width >= 64) return v;
    const uint64_t sign = 1ull << (width - 1);
    v &= (sign << 1) - 1;
    return (v ^ sign) - sign;
}

/* A CONSTANTS block; values go to the module (fc == NULL) or the function. */
static int parse_constants(Parser *p, FnCtx *fc)
{
    BscModule *m = p->m;
    uint32_t cur_type = BSC_NONE;
    for (;;) {
        const int e = bsc_bits_next(&p->r);
        if (e == BSC_ENTRY_END) return 1;
        if (e == BSC_ENTRY_ENTER) { bsc_bits_skip_block(&p->r); continue; }
        if (e != BSC_ENTRY_RECORD) return fail(p, "constants block: bitstream error");
        const uint64_t *o = p->r.ops;
        const uint32_t n = p->r.op_count;
        if (p->r.code == 1) {
            if (n < 1 || o[0] >= m->type_count) return fail(p, "bad SETTYPE");
            cur_type = (uint32_t)o[0];
            continue;
        }
        if (cur_type == BSC_NONE) return fail(p, "constant without type");
        BscValue *v = fc ? new_local_value(fc) : new_module_value(p);
        if (!v) return fail(p, "out of memory");
        v->type = cur_type;
        const BscType *ty = &m->types[cur_type];
        switch (p->r.code) {
        case 2: v->kind = BSC_V_NULL; break;
        case 3: v->kind = BSC_V_UNDEF; break;
        case 4: case 5:
            if (n < 1) return fail(p, "bad integer constant");
            v->kind = BSC_V_INT;
            v->bits = sext(decode_signed(o[0]), ty->kind == BSC_TY_INT ? ty->width : 64);
            break;
        case 6: if (n < 1) return fail(p, "bad float constant"); v->kind = BSC_V_FLOAT; v->bits = o[0]; break;
        case 7:
            v->kind = BSC_V_AGGREGATE;
            v->count = n;
            v->elems = bsc_alloc(&m->arena, (n ? n : 1) * sizeof(uint32_t));
            for (uint32_t i = 0; i < n; ++i) v->elems[i] = (uint32_t)o[i];
            break;
        case 8: case 9: case 22:
            v->kind = BSC_V_DATA;
            v->count = n + (p->r.code == 9);
            v->data = bsc_alloc(&m->arena, (v->count ? v->count : 1) * sizeof(uint64_t));
            for (uint32_t i = 0; i < n; ++i) v->data[i] = o[i];
            break;
        case 10:                                           /* CE_BINOP [opcode, lhs, rhs, flags] */
            if (n < 3) return fail(p, "bad CE_BINOP");
            v->kind = BSC_V_CEXPR; v->ce_op = BSC_I_BINOP; v->ce_sub = (uint16_t)o[0];
            v->count = 2; v->elems = bsc_alloc(&m->arena, 2 * sizeof(uint32_t));
            v->elems[0] = (uint32_t)o[1]; v->elems[1] = (uint32_t)o[2];
            break;
        case 11:                                           /* CE_CAST [opc, opty, opval] */
            if (n < 3) return fail(p, "bad CE_CAST");
            v->kind = BSC_V_CEXPR; v->ce_op = BSC_I_CAST; v->ce_sub = (uint16_t)o[0];
            v->count = 1; v->elems = bsc_alloc(&m->arena, sizeof(uint32_t)); v->elems[0] = (uint32_t)o[2];
            break;
        case 12: case 20: {                                /* CE_GEP: [pointee type]? (type, value)* */
            uint32_t i = (n & 1) ? 1 : 0;
            v->kind = BSC_V_CEXPR; v->ce_op = BSC_I_GEP; v->ce_sub = p->r.code == 20;
            v->count = (n - i) / 2;
            v->elems = bsc_alloc(&m->arena, (v->count ? v->count : 1) * sizeof(uint32_t));
            for (uint32_t k = 0; k < v->count; ++k) v->elems[k] = (uint32_t)o[i + 2 * k + 1];
            break;
        }
        case 13:                                           /* CE_SELECT [c, t, f] */
            if (n < 3) return fail(p, "bad CE_SELECT");
            v->kind = BSC_V_CEXPR; v->ce_op = BSC_I_SELECT;
            v->count = 3; v->elems = bsc_alloc(&m->arena, 3 * sizeof(uint32_t));
            for (int k = 0; k < 3; ++k) v->elems[k] = (uint32_t)o[k];
            break;
        case 17:                                           /* CE_CMP [opty, lhs, rhs, pred] */
            if (n < 4) return fail(p, "bad CE_CMP");
            v->kind = BSC_V_CEXPR; v->ce_op = BSC_I_CMP; v->ce_sub = (uint16_t)o[3];
            v->count = 2; v->elems = bsc_alloc(&m->arena, 2 * sizeof(uint32_t));
            v->elems[0] = (uint32_t)o[1]; v->elems[1] = (uint32_t)o[2];
            break;
        default:
            return fail(p, "unsupported constant record %u", p->r.code);
        }
    }
}

/* ---- metadata ---- */
static BscMd *new_md(Parser *p)
{
    BscModule *m = p->m;
    GROW(m->md, m->md_count, p->md_cap, return NULL);
    BscMd *d = &m->md[m->md_count++];
    memset(d, 0, sizeof(*d));
    return d;
}

static int parse_metadata(Parser *p)
{
    BscModule *m = p->m;
    const char *pending_name = NULL;
    for (;;) {
        const int e = bsc_bits_next(&p->r);
        if (e == BSC_ENTRY_END) return 1;
        if (e == BSC_ENTRY_ENTER) { bsc_bits_skip_block(&p->r); continue; }
        if (e != BSC_ENTRY_RECORD) return fail(p, "metadata block: bitstream error");
        const uint64_t *o = p->r.ops;
        const uint32_t n = p->r.op_count;
        switch (p->r.code) {
        case 1: {                                          /* STRING */
            BscMd *d = new_md(p);
            if (!d) return fail(p, "out of memory");
            d->kind = BSC_MD_STRING;
            d->str = record_string(p, 0);
            d->len = n;
            break;
        }
        case 2: {                                          /* VALUE [ty, val] */
            BscMd *d = new_md(p);
            if (!d || n < 2) return fail(p, "bad metadata value");
            d->kind = BSC_MD_VALUE;
            d->type = (uint32_t)o[0];
            d->value = (uint32_t)o[1];
            break;
        }
        case 3: case 5: {                                  /* NODE / DISTINCT_NODE [n x (md+1)] */
            BscMd *d = new_md(p);
            if (!d) return fail(p, "out of memory");
            d->kind = BSC_MD_NODE;
            d->count = n;
            d->ops = bsc_alloc(&m->arena, (n ? n : 1) * sizeof(uint32_t));
            for (uint32_t i = 0; i < n; ++i) d->ops[i] = o[i] ? (uint32_t)(o[i] - 1) : BSC_NONE;
            break;
        }
        case 4: pending_name = record_string(p, 0); break; /* NAME */
        case 6:                                            /* KIND [id, name] */
            if (n >= 1 && p->kind_count < 64) {
                p->kinds[p->kind_count].id = (uint32_t)o[0];
                p->kinds[p->kind_count].name = record_string(p, 1);
                if (p->kinds[p->kind_count].name && !strcmp(p->kinds[p->kind_count].name, "dx.precise"))
                    p->precise_kind = (uint32_t)o[0];
                ++p->kind_count;
            }
            break;
        case 10: {                                         /* NAMED_NODE [md ids] */
            GROW(m->named, m->named_count, p->named_cap, return fail(p, "out of memory"));
            BscNamedMd *nm = &m->named[m->named_count++];
            nm->name = pending_name ? pending_name : "";
            nm->count = n;
            nm->ops = bsc_alloc(&m->arena, (n ? n : 1) * sizeof(uint32_t));
            for (uint32_t i = 0; i < n; ++i) nm->ops[i] = (uint32_t)o[i];
            pending_name = NULL;
            break;
        }
        case 35: {                                         /* STRINGS [count, offset size, blob] (LLVM 3.9+) */
            if (n < 2 || !p->r.blob) return fail(p, "bad metadata strings");
            /* lengths: VBR6 inside the blob prefix; rarely seen in DXIL (3.7) */
            return fail(p, "METADATA_STRINGS not supported");
        }
        case 11: case 36: case 38: case 39:                /* no metadata id */
            break;
        default: {                                         /* debug info etc.: takes an id */
            BscMd *d = new_md(p);
            if (!d) return fail(p, "out of memory");
            d->kind = BSC_MD_OTHER;
            break;
        }
        }
    }
}

static int parse_metadata_kinds(Parser *p)
{
    for (;;) {
        const int e = bsc_bits_next(&p->r);
        if (e == BSC_ENTRY_END) return 1;
        if (e == BSC_ENTRY_ENTER) { bsc_bits_skip_block(&p->r); continue; }
        if (e != BSC_ENTRY_RECORD) return fail(p, "metadata kind block: bitstream error");
        if (p->r.code == 6 && p->r.op_count >= 1 && p->kind_count < 64) {
            p->kinds[p->kind_count].id = (uint32_t)p->r.ops[0];
            p->kinds[p->kind_count].name = record_string(p, 1);
            if (p->kinds[p->kind_count].name && !strcmp(p->kinds[p->kind_count].name, "dx.precise"))
                p->precise_kind = (uint32_t)p->r.ops[0];
            ++p->kind_count;
        }
    }
}

static int parse_module_symtab(Parser *p)
{
    BscModule *m = p->m;
    for (;;) {
        const int e = bsc_bits_next(&p->r);
        if (e == BSC_ENTRY_END) return 1;
        if (e == BSC_ENTRY_ENTER) { bsc_bits_skip_block(&p->r); continue; }
        if (e != BSC_ENTRY_RECORD) return fail(p, "symtab: bitstream error");
        uint32_t name_at;
        if (p->r.code == 1) name_at = 1;                   /* ENTRY [valueid, name] */
        else if (p->r.code == 3) name_at = 2;              /* FNENTRY [valueid, offset, name] */
        else continue;
        if (p->r.op_count < name_at) continue;
        const uint32_t id = (uint32_t)p->r.ops[0];
        if (id >= m->value_count) continue;
        const char *name = record_string(p, name_at);
        m->values[id].name = name;
        if (m->values[id].kind == BSC_V_FUNCTION) m->functions[m->values[id].inst].name = name;
        if (m->values[id].kind == BSC_V_GLOBAL) m->globals[m->values[id].inst].name = name;
    }
}

/* ---- function bodies ---- */
typedef struct {
    Parser *p;
    FnCtx *fc;
    uint32_t next;       /* next value id (absolute) */
    uint32_t i;          /* record cursor */
    int bad;
} Rec;

static uint32_t value_type(Rec *x, uint32_t id)
{
    const BscValue *v = bsc_value(x->p->m, x->fc->f, id);
    return v ? v->type : BSC_NONE;
}

/* getValueTypePair: relative id; a forward reference carries its type in the next operand. */
static uint32_t rec_vt(Rec *x, uint32_t *type)
{
    BscBitReader *r = &x->p->r;
    if (x->i >= r->op_count) { x->bad = 1; return BSC_NONE; }
    const uint32_t id = (uint32_t)(x->next - (uint32_t)r->ops[x->i++]);
    if (id < x->next) { if (type) *type = value_type(x, id); return id; }
    if (x->i >= r->op_count) { x->bad = 1; return BSC_NONE; }
    const uint32_t t = (uint32_t)r->ops[x->i++];
    if (type) *type = t;
    return id;
}

static uint32_t rec_v(Rec *x)
{
    BscBitReader *r = &x->p->r;
    if (x->i >= r->op_count) { x->bad = 1; return BSC_NONE; }
    return (uint32_t)(x->next - (uint32_t)r->ops[x->i++]);
}

static uint64_t rec_lit(Rec *x)
{
    BscBitReader *r = &x->p->r;
    if (x->i >= r->op_count) { x->bad = 1; return 0; }
    return r->ops[x->i++];
}

static int pointee(const BscModule *m, uint32_t ptr)
{
    return ptr < m->type_count && m->types[ptr].kind == BSC_TY_POINTER ? (int)m->types[ptr].elem : -1;
}

/* Type reached by indexing `t` with the constant/dynamic indices (struct indices must be constants). */
static uint32_t drill(Rec *x, uint32_t t, const uint32_t *idx, uint32_t count, int literal)
{
    const BscModule *m = x->p->m;
    for (uint32_t k = 0; k < count && t < m->type_count; ++k) {
        const BscType *ty = &m->types[t];
        if (ty->kind == BSC_TY_STRUCT) {
            uint64_t index = idx[k];
            if (!literal) {
                const BscValue *v = bsc_value(m, x->fc->f, idx[k]);
                if (!v || (v->kind != BSC_V_INT && v->kind != BSC_V_NULL)) return BSC_NONE;   /* zero may be "null" */
                index = v->kind == BSC_V_INT ? v->bits : 0;
            }
            if (index >= ty->count) return BSC_NONE;
            t = ty->members[index];
        } else if (ty->kind == BSC_TY_ARRAY || ty->kind == BSC_TY_VECTOR) {
            t = ty->elem;
        } else {
            return BSC_NONE;
        }
    }
    return t;
}

static int parse_function(Parser *p, BscFunction *f)
{
    BscModule *m = p->m;
    FnCtx fc = { f, 0, 0 };
    const uint32_t md_base = m->md_count;
    f->value_base = m->value_count;
    const BscType *fty = &m->types[f->type];
    for (uint32_t a = 0; a < fty->count; ++a) {
        BscValue *v = new_local_value(&fc);
        if (!v) return fail(p, "out of memory");
        v->kind = BSC_V_ARG;
        v->type = fty->members[a];
        v->inst = a;
    }
    uint32_t block = 0, declared = 0;
    for (;;) {
        const int e = bsc_bits_next(&p->r);
        if (e == BSC_ENTRY_END) break;
        if (e == BSC_ENTRY_ENTER) {
            const uint32_t id = p->r.enter_id;
            if (id == 11) { if (!parse_constants(p, &fc)) return 0; continue; }
            if (id == 15) { if (!parse_metadata(p)) return 0; continue; }
            if (id == 16) {                               /* METADATA_ATTACHMENT: [inst, (kind, md)*] */
                for (;;) {
                    const int a = bsc_bits_next(&p->r);
                    if (a == BSC_ENTRY_END) break;
                    if (a == BSC_ENTRY_ENTER) { bsc_bits_skip_block(&p->r); continue; }
                    if (a != BSC_ENTRY_RECORD) return fail(p, "attachment: bitstream error");
                    if (p->r.code != 11 || !(p->r.op_count & 1)) continue;
                    const uint32_t inst = (uint32_t)p->r.ops[0];
                    for (uint32_t k = 1; k + 1 < p->r.op_count; k += 2)
                        if (p->precise_kind && p->r.ops[k] == p->precise_kind && inst < f->inst_count)
                            f->insts[inst].precise = 1;
                }
                continue;
            }
            bsc_bits_skip_block(&p->r);
            continue;
        }
        if (e != BSC_ENTRY_RECORD) return fail(p, "function block: bitstream error");
        const uint32_t code = p->r.code;
        if (code == 1) { declared = p->r.op_count ? (uint32_t)p->r.ops[0] : 0; continue; }   /* DECLAREBLOCKS */
        if (code == 33 || code == 35) continue;           /* debug locations */
        Rec x = { p, &fc, f->value_base + f->value_count, 0, 0 };
        GROW(f->insts, f->inst_count, fc.inst_cap, return fail(p, "out of memory"));
        BscInst *in = &f->insts[f->inst_count];
        memset(in, 0, sizeof(*in));
        in->value = BSC_NONE;
        in->type = m->void_type;
        in->block = block;
        uint32_t tmp[8], tn = 0, t0 = BSC_NONE, t1 = BSC_NONE;
        uint32_t *dyn = NULL;
        int terminator = 0;
        switch (code) {
        case 2: {                                          /* BINOP */
            in->op = BSC_I_BINOP;
            tmp[tn++] = rec_vt(&x, &t0);
            tmp[tn++] = rec_v(&x);
            in->sub = (uint16_t)rec_lit(&x);
            if (x.i < p->r.op_count) in->flags = (uint32_t)rec_lit(&x);
            in->type = t0;
            break;
        }
        case 3:                                            /* CAST [opval, destty, opc] */
            in->op = BSC_I_CAST;
            tmp[tn++] = rec_vt(&x, NULL);
            in->type = (uint32_t)rec_lit(&x);
            in->sub = (uint16_t)rec_lit(&x);
            break;
        case 6:                                            /* EXTRACTELT [vec, idx] */
            in->op = BSC_I_EXTRACTELT;
            tmp[tn++] = rec_vt(&x, &t0);
            tmp[tn++] = rec_vt(&x, NULL);
            in->type = t0 < m->type_count ? m->types[t0].elem : BSC_NONE;
            break;
        case 7:                                            /* INSERTELT [vec, elt, idx] */
            in->op = BSC_I_INSERTELT;
            tmp[tn++] = rec_vt(&x, &t0);
            tmp[tn++] = rec_v(&x);
            tmp[tn++] = rec_vt(&x, NULL);
            in->type = t0;
            break;
        case 8: {                                          /* SHUFFLEVEC [v1, v2, mask] */
            in->op = BSC_I_SHUFFLEVEC;
            tmp[tn++] = rec_vt(&x, &t0);
            tmp[tn++] = rec_v(&x);
            tmp[tn++] = rec_vt(&x, &t1);
            if (t0 >= m->type_count || t1 >= m->type_count) return fail(p, "bad shufflevector");
            BscType t = { .kind = BSC_TY_VECTOR, .count = m->types[t1].count, .elem = m->types[t0].elem };
            in->type = find_or_add(p, &t);
            break;
        }
        case 9: case 28: {                                 /* CMP [lhs, rhs, pred] */
            in->op = BSC_I_CMP;
            tmp[tn++] = rec_vt(&x, &t0);
            tmp[tn++] = rec_v(&x);
            in->sub = (uint16_t)rec_lit(&x);
            if (x.i < p->r.op_count) in->flags = (uint32_t)rec_lit(&x);
            const uint32_t i1 = int_type(p, 1);
            if (t0 < m->type_count && m->types[t0].kind == BSC_TY_VECTOR) {
                BscType t = { .kind = BSC_TY_VECTOR, .count = m->types[t0].count, .elem = i1 };
                in->type = find_or_add(p, &t);
            } else {
                in->type = i1;
            }
            break;
        }
        case 10:                                           /* RET */
            in->op = BSC_I_RET;
            if (p->r.op_count) tmp[tn++] = rec_vt(&x, NULL);
            terminator = 1;
            break;
        case 11:                                           /* BR [bb] / [t, f, cond] */
            in->op = BSC_I_BR;
            if (p->r.op_count == 1) {
                tmp[tn++] = (uint32_t)rec_lit(&x);
            } else if (p->r.op_count == 3) {
                tmp[tn++] = (uint32_t)rec_lit(&x);
                tmp[tn++] = (uint32_t)rec_lit(&x);
                tmp[tn++] = rec_v(&x);
            } else {
                return fail(p, "bad br");
            }
            terminator = 1;
            break;
        case 12: {                                         /* SWITCH [opty, cond, default, (value, bb)*] */
            in->op = BSC_I_SWITCH;
            const uint32_t n = p->r.op_count;
            if (n < 3 || (p->r.ops[0] >> 16) == 0x4B5) return fail(p, "unsupported switch encoding");
            x.i = 1;
            const uint32_t cases = (n - 3) / 2;
            dyn = bsc_alloc(&m->arena, (2 + 2 * cases) * sizeof(uint32_t));
            dyn[0] = rec_v(&x);
            dyn[1] = (uint32_t)rec_lit(&x);
            for (uint32_t k = 0; k < cases; ++k) {
                dyn[2 + 2 * k] = (uint32_t)rec_lit(&x);    /* absolute value id */
                dyn[3 + 2 * k] = (uint32_t)rec_lit(&x);
            }
            in->ops = dyn;
            in->count = 2 + 2 * cases;
            terminator = 1;
            break;
        }
        case 15: in->op = BSC_I_UNREACHABLE; terminator = 1; break;
        case 16: {                                         /* PHI [ty, (signed val, bb)*] */
            in->op = BSC_I_PHI;
            const uint32_t n = p->r.op_count;
            if (n < 1 || !(n & 1)) return fail(p, "bad phi");
            in->type = (uint32_t)p->r.ops[0];
            const uint32_t pairs = (n - 1) / 2;
            dyn = bsc_alloc(&m->arena, (2 * pairs + 1) * sizeof(uint32_t));
            for (uint32_t k = 0; k < pairs; ++k) {
                dyn[2 * k] = (uint32_t)(x.next - (uint32_t)decode_signed(p->r.ops[1 + 2 * k]));
                dyn[2 * k + 1] = (uint32_t)p->r.ops[2 + 2 * k];
            }
            in->ops = dyn;
            in->count = 2 * pairs;
            break;
        }
        case 19: {                                         /* ALLOCA [instty, opty, op, align] */
            in->op = BSC_I_ALLOCA;
            if (p->r.op_count < 4) return fail(p, "bad alloca");
            const uint32_t ty = (uint32_t)p->r.ops[0];
            const uint64_t align = p->r.ops[3];
            if (align & (1u << 6)) { in->aux = ty; in->type = pointer_to(p, ty, 0); }
            else { in->type = ty; in->aux = (uint32_t)pointee(m, ty); }
            tmp[tn++] = (uint32_t)p->r.ops[2];             /* array size: absolute value id */
            break;
        }
        case 20: {                                         /* LOAD [op, ty?, align, vol] */
            in->op = BSC_I_LOAD;
            tmp[tn++] = rec_vt(&x, &t0);
            if (x.i + 3 == p->r.op_count) in->type = (uint32_t)rec_lit(&x);
            else in->type = (uint32_t)pointee(m, t0);
            in->aux = (uint32_t)rec_lit(&x);
            in->flags = (uint32_t)rec_lit(&x);
            break;
        }
        case 26: case 27: {                                /* EXTRACTVAL [agg, idx...] / INSERTVAL [agg, val, idx...] */
            in->op = code == 26 ? BSC_I_EXTRACTVAL : BSC_I_INSERTVAL;
            const uint32_t agg = rec_vt(&x, &t0);
            const uint32_t val = code == 27 ? rec_vt(&x, NULL) : BSC_NONE;
            const uint32_t nidx = p->r.op_count - x.i;
            dyn = bsc_alloc(&m->arena, (nidx + 2) * sizeof(uint32_t));
            uint32_t k = 0;
            dyn[k++] = agg;
            if (code == 27) dyn[k++] = val;
            for (uint32_t j = 0; j < nidx; ++j) dyn[k + j] = (uint32_t)rec_lit(&x);
            in->ops = dyn;
            in->count = k + nidx;
            in->type = code == 26 ? drill(&x, t0, dyn + k, nidx, 1) : t0;
            break;
        }
        case 29:                                           /* VSELECT [t, f, cond] */
            in->op = BSC_I_SELECT;
            tmp[tn++] = rec_vt(&x, &t0);
            tmp[tn++] = rec_v(&x);
            tmp[tn++] = rec_vt(&x, NULL);
            in->type = t0;
            break;
        case 34: {                                         /* CALL [attrs, cc, fmf?, fnty?, callee, args...] */
            in->op = BSC_I_CALL;
            (void)rec_lit(&x);
            const uint64_t cc = rec_lit(&x);
            if (cc & (1u << 17)) (void)rec_lit(&x);        /* fast-math flags */
            uint32_t fnty = BSC_NONE;
            if (cc & (1u << 15)) fnty = (uint32_t)rec_lit(&x);
            uint32_t callee_ty = BSC_NONE;
            const uint32_t callee = rec_vt(&x, &callee_ty);
            if (fnty == BSC_NONE) { const int pt = pointee(m, callee_ty); fnty = pt < 0 ? BSC_NONE : (uint32_t)pt; }
            if (fnty >= m->type_count || m->types[fnty].kind != BSC_TY_FUNCTION) return fail(p, "bad call type");
            const BscType *ft = &m->types[fnty];
            const uint32_t extra = p->r.op_count > x.i ? p->r.op_count - x.i : 0;
            dyn = bsc_alloc(&m->arena, (1 + ft->count + extra) * sizeof(uint32_t));
            uint32_t k = 0;
            dyn[k++] = callee;
            for (uint32_t a = 0; a < ft->count; ++a) {
                if (m->types[ft->members[a]].kind == BSC_TY_LABEL) dyn[k++] = (uint32_t)rec_lit(&x);
                else dyn[k++] = rec_v(&x);
            }
            while (ft->vararg && x.i < p->r.op_count) dyn[k++] = rec_vt(&x, NULL);
            in->ops = dyn;
            in->count = k;
            in->type = ft->elem;
            break;
        }
        case 36: in->op = BSC_I_FENCE; break;
        case 38: {                                         /* ATOMICRMW [ptr, val, op, vol, ordering, scope] */
            in->op = BSC_I_ATOMICRMW;
            tmp[tn++] = rec_vt(&x, &t0);
            tmp[tn++] = rec_v(&x);
            in->sub = (uint16_t)rec_lit(&x);
            in->type = (uint32_t)pointee(m, t0);
            break;
        }
        case 46: {                                         /* CMPXCHG [ptr, cmp, new, vol, success, scope, fail, weak] */
            in->op = BSC_I_CMPXCHG;
            tmp[tn++] = rec_vt(&x, &t0);
            tmp[tn++] = rec_vt(&x, &t1);
            tmp[tn++] = rec_v(&x);
            BscType t = { .kind = BSC_TY_STRUCT, .count = 2 };
            t.members = bsc_alloc(&m->arena, 2 * sizeof(uint32_t));
            t.members[0] = t1;
            t.members[1] = int_type(p, 1);
            in->type = add_type(p, &t);
            break;
        }
        case 43: {                                         /* GEP [inbounds, ty, (vt)*] */
            in->op = BSC_I_GEP;
            in->sub = (uint16_t)rec_lit(&x);
            const uint32_t src = (uint32_t)rec_lit(&x);
            const uint32_t max = p->r.op_count;
            dyn = bsc_alloc(&m->arena, (max + 1) * sizeof(uint32_t));
            uint32_t k = 0, base_ty = BSC_NONE;
            dyn[k++] = rec_vt(&x, &base_ty);
            while (x.i < p->r.op_count && !x.bad) dyn[k++] = rec_vt(&x, NULL);
            in->ops = dyn;
            in->count = k;
            const uint32_t elem = k > 2 ? drill(&x, src, dyn + 2, k - 2, 0) : src;
            if (elem == BSC_NONE || base_ty >= m->type_count) return fail(p, "bad gep");
            in->type = pointer_to(p, elem, m->types[base_ty].addrspace);
            break;
        }
        case 44: case 24:                                  /* STORE [ptr, val, align, vol] */
            in->op = BSC_I_STORE;
            tmp[tn++] = rec_vt(&x, NULL);
            tmp[tn++] = code == 44 ? rec_vt(&x, NULL) : rec_v(&x);
            in->aux = (uint32_t)rec_lit(&x);
            in->flags = (uint32_t)rec_lit(&x);
            break;
        default:
            return fail(p, "unsupported instruction record %u", code);
        }
        if (x.bad) return fail(p, "malformed instruction record %u", code);
        if (!in->ops && tn) {
            in->ops = bsc_alloc(&m->arena, tn * sizeof(uint32_t));
            memcpy(in->ops, tmp, tn * sizeof(uint32_t));
            in->count = tn;
        }
        if (in->type == BSC_NONE || in->type >= m->type_count) return fail(p, "instruction record %u: bad type", code);
        if (m->types[in->type].kind != BSC_TY_VOID) {
            BscValue *v = new_local_value(&fc);
            if (!v) return fail(p, "out of memory");
            in = &f->insts[f->inst_count];                 /* (values and insts are separate arrays) */
            v->kind = BSC_V_INST;
            v->type = in->type;
            v->inst = f->inst_count;
            in->value = x.next;
        }
        ++f->inst_count;
        if (terminator) ++block;
    }
    if (declared != block) return fail(p, "function %s: %u blocks declared, %u terminated", f->name ? f->name : "?",
                                         declared, block);
    f->block_count = block;
    f->blocks = bsc_alloc(&m->arena, (block ? block : 1) * sizeof(BscBlock));
    for (uint32_t i = 0; i < f->inst_count; ++i) {
        BscBlock *b = &f->blocks[f->insts[i].block];
        if (!b->count) b->first = i;
        ++b->count;
    }
    m->md_count = md_base;                                 /* function-local metadata ends with the function */
    return 1;
}

static int parse_module(Parser *p)
{
    BscModule *m = p->m;
    for (;;) {
        const int e = bsc_bits_next(&p->r);
        if (e == BSC_ENTRY_END || e == BSC_ENTRY_EOF) return 1;
        if (e == BSC_ENTRY_ERROR) return fail(p, "module: bitstream error");
        if (e == BSC_ENTRY_ENTER) {
            switch (p->r.enter_id) {
            case 17: {
                if (!parse_types(p)) return 0;
                BscType vt = { .kind = BSC_TY_VOID };
                m->void_type = find_or_add(p, &vt);
                break;
            }
            case 11: if (!parse_constants(p, NULL)) return 0; break;
            case 15: if (!parse_metadata(p)) return 0; break;
            case 22: if (!parse_metadata_kinds(p)) return 0; break;
            case 14: if (!parse_module_symtab(p)) return 0; break;
            case 12: {
                while (p->next_body < m->function_count && m->functions[p->next_body].is_proto) ++p->next_body;
                if (p->next_body >= m->function_count) return fail(p, "function body without a function");
                if (!parse_function(p, &m->functions[p->next_body++])) return 0;
                break;
            }
            default: bsc_bits_skip_block(&p->r); break;
            }
            continue;
        }
        const uint64_t *o = p->r.ops;
        const uint32_t n = p->r.op_count;
        if (p->r.code == 7) {                              /* GLOBALVAR */
            if (n < 6) return fail(p, "bad global");
            GROW(m->globals, m->global_count, p->global_cap, return fail(p, "out of memory"));
            BscGlobal *g = &m->globals[m->global_count];
            memset(g, 0, sizeof(*g));
            const int explicit = (o[1] & 2) != 0;
            g->is_const = (int)(o[1] & 1);
            if (explicit) {
                g->type = (uint32_t)o[0];
                g->addrspace = (uint32_t)(o[1] >> 2);
                g->ptr_type = pointer_to(p, g->type, g->addrspace);
            } else {
                g->ptr_type = (uint32_t)o[0];
                if (g->ptr_type >= m->type_count) return fail(p, "bad global type");
                g->type = m->types[g->ptr_type].elem;
                g->addrspace = m->types[g->ptr_type].addrspace;
            }
            g->init = o[2] ? (uint32_t)(o[2] - 1) : BSC_NONE;
            BscValue *v = new_module_value(p);
            if (!v) return fail(p, "out of memory");
            v->kind = BSC_V_GLOBAL;
            v->type = g->ptr_type;
            v->inst = m->global_count;
            g->value = m->value_count - 1;
            ++m->global_count;
        } else if (p->r.code == 8) {                       /* FUNCTION [type, cc, isproto, ...] */
            if (n < 3) return fail(p, "bad function");
            GROW(m->functions, m->function_count, p->function_cap, return fail(p, "out of memory"));
            BscFunction *f = &m->functions[m->function_count];
            memset(f, 0, sizeof(*f));
            uint32_t ty = (uint32_t)o[0];
            if (ty < m->type_count && m->types[ty].kind == BSC_TY_POINTER) ty = m->types[ty].elem;
            if (ty >= m->type_count || m->types[ty].kind != BSC_TY_FUNCTION) return fail(p, "bad function type");
            f->type = ty;
            f->is_proto = (int)o[2];
            BscValue *v = new_module_value(p);
            if (!v) return fail(p, "out of memory");
            v->kind = BSC_V_FUNCTION;
            v->type = pointer_to(p, ty, 0);
            v->inst = m->function_count;
            f->value = m->value_count - 1;
            ++m->function_count;
        } else if (p->r.code == 9 || p->r.code == 14) {    /* ALIAS: a value */
            BscValue *v = new_module_value(p);
            if (!v) return fail(p, "out of memory");
            v->kind = BSC_V_UNDEF;
            v->type = n ? (uint32_t)o[0] : 0;
        }
    }
}

int bsc_module_parse(BscModule *m, const uint8_t *bitcode, size_t size)
{
    memset(m, 0, sizeof(*m));
    Parser p;
    memset(&p, 0, sizeof(p));
    p.m = m;
    if (!bsc_bits_init(&p.r, bitcode, size)) { snprintf(m->error, sizeof(m->error), "not LLVM bitcode"); return 0; }
    int ok = 0;
    for (;;) {
        const int e = bsc_bits_next(&p.r);
        if (e == BSC_ENTRY_EOF) { ok = m->function_count != 0 || fail(&p, "no module block"); break; }
        if (e != BSC_ENTRY_ENTER) { fail(&p, "bitstream error at top level"); break; }
        if (p.r.enter_id == 8) {
            ok = parse_module(&p);
            if (!ok) break;
        } else {
            bsc_bits_skip_block(&p.r);
        }
    }
    bsc_bits_free(&p.r);
    return ok;
}

void bsc_module_free(BscModule *m)
{
    for (uint32_t i = 0; i < m->function_count; ++i) { free(m->functions[i].values); free(m->functions[i].insts); }
    free(m->types); free(m->values); free(m->globals); free(m->functions); free(m->md); free(m->named);
    bsc_arena_free(&m->arena);
    memset(m, 0, sizeof(*m));
}

const BscNamedMd *bsc_named_md(const BscModule *m, const char *name)
{
    for (uint32_t i = 0; i < m->named_count; ++i)
        if (!strcmp(m->named[i].name, name)) return &m->named[i];
    return NULL;
}

const BscFunction *bsc_entry_function(const BscModule *m)
{
    for (uint32_t i = 0; i < m->function_count; ++i)
        if (!m->functions[i].is_proto) return &m->functions[i];
    return NULL;
}
