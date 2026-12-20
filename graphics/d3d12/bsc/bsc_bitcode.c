/* Beer shader compiler (BSC): LLVM bitstream reader. See bsc_bitcode.h. */
#include "bsc_bitcode.h"

#include <stdlib.h>
#include <string.h>

static uint64_t read_fixed(BscBitReader *r, uint32_t width)
{
    if (!width) return 0;
    if (width > 64 || r->pos + width > r->size_bits) { r->error = 1; r->pos = r->size_bits; return 0; }
    uint64_t v = 0;
    uint32_t got = 0;
    while (got < width) {
        const size_t byte = r->pos >> 3;
        const uint32_t bit = (uint32_t)(r->pos & 7);
        uint32_t take = 8 - bit;
        if (take > width - got) take = width - got;
        const uint64_t chunk = ((uint64_t)r->data[byte] >> bit) & ((1u << take) - 1);
        v |= chunk << got;
        got += take;
        r->pos += take;
    }
    return v;
}

static uint64_t read_vbr(BscBitReader *r, uint32_t width)
{
    if (width < 2 || width > 32) { r->error = 1; return 0; }
    const uint64_t hi = 1ull << (width - 1);
    uint64_t v = 0;
    uint32_t shift = 0;
    for (;;) {
        const uint64_t piece = read_fixed(r, width);
        if (r->error) return 0;
        if (shift < 64) v |= (piece & (hi - 1)) << shift;
        if (!(piece & hi)) break;
        shift += width - 1;
        if (shift > 70) { r->error = 1; return 0; }
    }
    return v;
}

static void align32(BscBitReader *r)
{
    r->pos = (r->pos + 31) & ~(size_t)31;
    if (r->pos > r->size_bits) r->pos = r->size_bits;
}

static int list_push(BscAbbrevList *l, BscAbbrev *a)
{
    if (l->count == l->cap) {
        const uint32_t cap = l->cap ? l->cap * 2 : 8;
        BscAbbrev **items = realloc(l->items, cap * sizeof(*items));
        if (!items) return 0;
        l->items = items;
        l->cap = cap;
    }
    l->items[l->count++] = a;
    return 1;
}

static void list_free(BscAbbrevList *l, int owned)
{
    if (owned)
        for (uint32_t i = 0; i < l->count; ++i) free(l->items[i]);
    free(l->items);
    memset(l, 0, sizeof(*l));
}

static BscBlockInfo *info_for(BscBitReader *r, uint32_t block_id, int create)
{
    for (uint32_t i = 0; i < r->info_count; ++i)
        if (r->infos[i].block_id == block_id) return &r->infos[i];
    if (!create || r->info_count == sizeof(r->infos) / sizeof(r->infos[0])) return NULL;
    BscBlockInfo *b = &r->infos[r->info_count++];
    memset(b, 0, sizeof(*b));
    b->block_id = block_id;
    return b;
}

static int push_op(BscBitReader *r, uint64_t v)
{
    if (r->op_count == r->op_cap) {
        const uint32_t cap = r->op_cap ? r->op_cap * 2 : 64;
        uint64_t *ops = realloc(r->ops, cap * sizeof(*ops));
        if (!ops) { r->error = 1; return 0; }
        r->ops = ops;
        r->op_cap = cap;
    }
    r->ops[r->op_count++] = v;
    return 1;
}

static BscAbbrev *read_define_abbrev(BscBitReader *r)
{
    const uint32_t n = (uint32_t)read_vbr(r, 5);
    if (r->error || n > 4096) { r->error = 1; return NULL; }
    BscAbbrev *a = calloc(1, sizeof(*a) + n * sizeof(BscAbbrevOp));
    if (!a) { r->error = 1; return NULL; }
    for (uint32_t i = 0; i < n; ++i) {
        BscAbbrevOp *op = &a->ops[a->count];
        if (read_fixed(r, 1)) {
            op->kind = BSC_ABBREV_LITERAL;
            op->value = read_vbr(r, 8);
        } else {
            op->kind = (uint8_t)read_fixed(r, 3);
            if (op->kind == BSC_ABBREV_FIXED || op->kind == BSC_ABBREV_VBR) {
                op->value = read_vbr(r, 5);
                /* Fixed(0) / VBR(0) read nothing: a literal zero (LLVM drops such operands the same way). */
                if (op->value == 0) { op->kind = BSC_ABBREV_LITERAL; op->value = 0; }
            } else if (op->kind != BSC_ABBREV_ARRAY && op->kind != BSC_ABBREV_CHAR6 && op->kind != BSC_ABBREV_BLOB) {
                r->error = 1;
            }
        }
        if (r->error) { free(a); return NULL; }
        ++a->count;
    }
    return a;
}

static const BscAbbrev *find_abbrev(BscBitReader *r, uint32_t id)
{
    /* ids 0-3 are builtin; 4.. index the BLOCKINFO abbrevs of this block, then the block's own */
    const BscBlockScope *s = &r->scopes[r->depth];
    uint32_t index = id - 4;
    const BscBlockInfo *info = info_for(r, s->block_id, 0);
    if (info) {
        if (index < info->abbrevs.count) return info->abbrevs.items[index];
        index -= info->abbrevs.count;
    }
    return index < s->abbrevs.count ? s->abbrevs.items[index] : NULL;
}

static uint64_t read_scalar(BscBitReader *r, const BscAbbrevOp *op)
{
    switch (op->kind) {
    case BSC_ABBREV_LITERAL: return op->value;
    case BSC_ABBREV_FIXED: return read_fixed(r, (uint32_t)op->value);
    case BSC_ABBREV_VBR: return read_vbr(r, (uint32_t)op->value);
    case BSC_ABBREV_CHAR6: {
        const uint64_t c = read_fixed(r, 6);
        static const char map[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._";
        return (uint8_t)map[c & 63];
    }
    default: r->error = 1; return 0;
    }
}

static int read_abbrev_record(BscBitReader *r, const BscAbbrev *a)
{
    r->op_count = 0;
    r->blob = NULL;
    r->blob_size = 0;
    int have_code = 0;
    for (uint32_t i = 0; i < a->count && !r->error; ++i) {
        const BscAbbrevOp *op = &a->ops[i];
        if (op->kind == BSC_ABBREV_ARRAY) {
            if (i + 1 >= a->count) { r->error = 1; break; }
            const BscAbbrevOp *elt = &a->ops[++i];
            const uint64_t n = read_vbr(r, 6);
            if (n > (r->size_bits - r->pos)) { r->error = 1; break; }   /* each element takes >= 1 bit */
            for (uint64_t k = 0; k < n && !r->error; ++k) {
                const uint64_t v = read_scalar(r, elt);
                if (!have_code) { r->code = (uint32_t)v; have_code = 1; } else push_op(r, v);
            }
            continue;
        }
        if (op->kind == BSC_ABBREV_BLOB) {
            const uint64_t n = read_vbr(r, 6);
            align32(r);
            if (r->pos / 8 + n > r->size_bits / 8) { r->error = 1; break; }
            r->blob = r->data + r->pos / 8;
            r->blob_size = (size_t)n;
            for (uint64_t k = 0; k < n; ++k) push_op(r, r->blob[k]);
            r->pos += (size_t)n * 8;
            align32(r);
            continue;
        }
        const uint64_t v = read_scalar(r, op);
        if (!have_code) { r->code = (uint32_t)v; have_code = 1; } else push_op(r, v);
    }
    return !r->error && have_code;
}

int bsc_bits_init(BscBitReader *r, const uint8_t *data, size_t size)
{
    memset(r, 0, sizeof(*r));
    if (size < 4 || data[0] != 'B' || data[1] != 'C' || data[2] != 0xc0 || data[3] != 0xde) return 0;
    r->data = data;
    r->size_bits = (size & ~(size_t)3) * 8;
    r->pos = 32;
    r->scopes[0].abbrev_width = 2;
    r->scopes[0].end_bit = r->size_bits;
    r->scopes[0].block_id = ~0u;
    return 1;
}

void bsc_bits_free(BscBitReader *r)
{
    for (uint32_t i = 0; i <= r->depth && i < 32; ++i) list_free(&r->scopes[i].abbrevs, 1);
    for (uint32_t i = 0; i < r->info_count; ++i) list_free(&r->infos[i].abbrevs, 1);
    free(r->ops);
    memset(r, 0, sizeof(*r));
}

static int enter_block(BscBitReader *r)
{
    const uint32_t id = (uint32_t)read_vbr(r, 8);
    const uint32_t width = (uint32_t)read_vbr(r, 4);
    align32(r);
    const uint64_t words = read_fixed(r, 32);
    if (r->error || width < 1 || width > 32 || r->depth + 1 >= 32) { r->error = 1; return 0; }
    if (r->pos + words * 32 > r->size_bits) { r->error = 1; return 0; }
    BscBlockScope *s = &r->scopes[++r->depth];
    memset(s, 0, sizeof(*s));
    s->block_id = id;
    s->abbrev_width = width;
    s->end_bit = r->pos + (size_t)words * 32;
    r->enter_id = id;
    return 1;
}

static void pop_scope(BscBitReader *r)
{
    list_free(&r->scopes[r->depth].abbrevs, 1);
    if (r->depth) --r->depth;
}

/* BLOCKINFO (block 0): abbreviations for other blocks. Consumed here, never returned to the caller. */
static int read_blockinfo(BscBitReader *r)
{
    BscBlockInfo *cur = NULL;
    for (;;) {
        const uint32_t id = (uint32_t)read_fixed(r, r->scopes[r->depth].abbrev_width);
        if (r->error) return 0;
        if (id == 0) { align32(r); pop_scope(r); return 1; }
        if (id == 1) { if (!enter_block(r)) return 0; if (!bsc_bits_skip_block(r)) return 0; continue; }
        if (id == 2) {
            BscAbbrev *a = read_define_abbrev(r);
            if (!a || !cur || !list_push(&cur->abbrevs, a)) { free(a); r->error = 1; return 0; }
            continue;
        }
        if (id == 3) {
            r->code = (uint32_t)read_vbr(r, 6);
            const uint32_t n = (uint32_t)read_vbr(r, 6);
            r->op_count = 0;
            for (uint32_t i = 0; i < n && !r->error; ++i) push_op(r, read_vbr(r, 6));
        } else {
            const BscAbbrev *a = find_abbrev(r, id);
            if (!a || !read_abbrev_record(r, a)) { r->error = 1; return 0; }
        }
        if (r->code == 1 && r->op_count >= 1) {          /* SETBID */
            cur = info_for(r, (uint32_t)r->ops[0], 1);
            if (!cur) { r->error = 1; return 0; }
        }
    }
}

int bsc_bits_next(BscBitReader *r)
{
    for (;;) {
        if (r->error) return BSC_ENTRY_ERROR;
        if (r->depth == 0 && r->pos + 32 > r->size_bits) return BSC_ENTRY_EOF;
        const uint32_t id = (uint32_t)read_fixed(r, r->scopes[r->depth].abbrev_width);
        if (r->error) return BSC_ENTRY_ERROR;
        switch (id) {
        case 0:                                             /* END_BLOCK */
            align32(r);
            if (r->depth == 0) return BSC_ENTRY_EOF;
            pop_scope(r);
            return BSC_ENTRY_END;
        case 1:                                             /* ENTER_SUBBLOCK */
            if (!enter_block(r)) return BSC_ENTRY_ERROR;
            if (r->enter_id == 0) { if (!read_blockinfo(r)) return BSC_ENTRY_ERROR; continue; }
            return BSC_ENTRY_ENTER;
        case 2: {                                           /* DEFINE_ABBREV */
            BscAbbrev *a = read_define_abbrev(r);
            if (!a || !list_push(&r->scopes[r->depth].abbrevs, a)) { free(a); r->error = 1; return BSC_ENTRY_ERROR; }
            continue;
        }
        case 3: {                                           /* UNABBREV_RECORD */
            r->code = (uint32_t)read_vbr(r, 6);
            const uint32_t n = (uint32_t)read_vbr(r, 6);
            r->op_count = 0;
            r->blob = NULL;
            r->blob_size = 0;
            for (uint32_t i = 0; i < n && !r->error; ++i) push_op(r, read_vbr(r, 6));
            return r->error ? BSC_ENTRY_ERROR : BSC_ENTRY_RECORD;
        }
        default: {
            const BscAbbrev *a = find_abbrev(r, id);
            if (!a || !read_abbrev_record(r, a)) { r->error = 1; return BSC_ENTRY_ERROR; }
            return BSC_ENTRY_RECORD;
        }
        }
    }
}

int bsc_bits_skip_block(BscBitReader *r)
{
    if (!r->depth) return 0;
    r->pos = r->scopes[r->depth].end_bit;
    pop_scope(r);
    return 1;
}
