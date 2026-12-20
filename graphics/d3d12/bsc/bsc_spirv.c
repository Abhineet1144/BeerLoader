/* Beer shader compiler (BSC): SPIR-V builder. See bsc_spirv.h. */
#include "bsc_spirv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void push(BscSpv *b, BscWords *s, uint32_t w)
{
    if (s->n == s->cap) {
        const uint32_t cap = s->cap ? s->cap * 2 : 256;
        uint32_t *p = realloc(s->w, cap * sizeof(uint32_t));
        if (!p) { if (b) b->error = 1; return; }
        s->w = p;
        s->cap = cap;
    }
    s->w[s->n++] = w;
}

void bsc_spv_init(BscSpv *b)
{
    memset(b, 0, sizeof(*b));
    b->bound = 1;
}

void bsc_spv_free(BscSpv *b)
{
    BscWords *all[] = { &b->caps, &b->exts, &b->imports, &b->memmodel, &b->entry, &b->exec, &b->debug, &b->annot,
                        &b->types, &b->funcs, &b->keys };
    for (size_t i = 0; i < sizeof(all) / sizeof(*all); ++i) free(all[i]->w);
    free(b->dedup);
    memset(b, 0, sizeof(*b));
}

uint32_t bsc_spv_id(BscSpv *b) { return b->bound++; }

void bsc_spv_words(BscWords *s, uint32_t op, const uint32_t *operands, uint32_t count)
{
    push(NULL, s, ((count + 1) << 16) | op);
    for (uint32_t i = 0; i < count; ++i) push(NULL, s, operands[i]);
}

void bsc_words_append(BscWords *s, const uint32_t *w, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) push(NULL, s, w[i]);
}

uint32_t bsc_spv_string(uint32_t *out, uint32_t max, const char *s)
{
    const size_t len = strlen(s);
    const uint32_t words = (uint32_t)(len / 4 + 1);
    if (words > max) return 0;
    memset(out, 0, words * 4);
    memcpy(out, s, len);
    return words;
}

void bsc_spv_cap(BscSpv *b, SpvCapability cap)
{
    for (uint32_t i = 0; i < b->cap_count; ++i) if (b->cap_list[i] == (uint32_t)cap) return;
    if (b->cap_count < 64) b->cap_list[b->cap_count++] = cap;
    const uint32_t c = cap;
    bsc_spv_words(&b->caps, SpvOpCapability, &c, 1);
}

void bsc_spv_ext(BscSpv *b, const char *name)
{
    for (uint32_t i = 0; i < b->ext_count; ++i) if (!strcmp(b->ext_list[i], name)) return;
    if (b->ext_count < 16) snprintf(b->ext_list[b->ext_count++], sizeof(b->ext_list[0]), "%s", name);
    uint32_t w[16];
    const uint32_t n = bsc_spv_string(w, 16, name);
    bsc_spv_words(&b->exts, SpvOpExtension, w, n);
}

void bsc_spv_decorate(BscSpv *b, uint32_t id, SpvDecoration d, const uint32_t *args, uint32_t count)
{
    uint32_t w[8] = { id, d };
    for (uint32_t i = 0; i < count && i < 6; ++i) w[2 + i] = args[i];
    bsc_spv_words(&b->annot, SpvOpDecorate, w, 2 + count);
}

void bsc_spv_decorate1(BscSpv *b, uint32_t id, SpvDecoration d, uint32_t arg) { bsc_spv_decorate(b, id, d, &arg, 1); }
void bsc_spv_decorate0(BscSpv *b, uint32_t id, SpvDecoration d) { bsc_spv_decorate(b, id, d, NULL, 0); }

void bsc_spv_member_decorate1(BscSpv *b, uint32_t id, uint32_t member, SpvDecoration d, uint32_t arg)
{
    const uint32_t w[4] = { id, member, d, arg };
    bsc_spv_words(&b->annot, SpvOpMemberDecorate, w, 4);
}

void bsc_spv_name(BscSpv *b, uint32_t id, const char *name)
{
    uint32_t w[34] = { id };
    const uint32_t n = bsc_spv_string(w + 1, 33, name);
    if (n) bsc_spv_words(&b->debug, SpvOpName, w, 1 + n);
}

static uint64_t hash_words(uint32_t op, const uint32_t *w, uint32_t n)
{
    uint64_t h = 1469598103934665603ull ^ op;
    for (uint32_t i = 0; i < n; ++i) { h ^= w[i]; h *= 1099511628211ull; h ^= h >> 29; }
    return h;
}

/* key = [op, operands...] (the type, if any, is operand 0) */
static uint32_t dedup(BscSpv *b, uint32_t op, uint32_t type, const uint32_t *operands, uint32_t count)
{
    uint32_t key[40];
    uint32_t kn = 0;
    key[kn++] = op;
    if (type) key[kn++] = type;
    for (uint32_t i = 0; i < count && kn < 40; ++i) key[kn++] = operands[i];
    const uint64_t h = hash_words(0, key, kn);
    if (count + 2 <= 40) {
        for (uint32_t i = 0; i < b->dedup_count; ++i) {
            const BscDedup *d = &b->dedup[i];
            if (d->hash == h && d->len == kn && !memcmp(b->keys.w + d->off, key, kn * 4)) return d->id;
        }
    }
    const uint32_t id = bsc_spv_id(b);
    uint32_t w[42];
    uint32_t n = 0;
    if (type) w[n++] = type;
    w[n++] = id;
    for (uint32_t i = 0; i < count && n < 42; ++i) w[n++] = operands[i];
    bsc_spv_words(&b->types, op, w, n);
    if (count + 2 <= 40) {
        if (b->dedup_count == b->dedup_cap) {
            const uint32_t cap = b->dedup_cap ? b->dedup_cap * 2 : 256;
            BscDedup *p = realloc(b->dedup, cap * sizeof(*p));
            if (!p) { b->error = 1; return id; }
            b->dedup = p;
            b->dedup_cap = cap;
        }
        BscDedup *d = &b->dedup[b->dedup_count++];
        d->hash = h;
        d->off = b->keys.n;
        d->len = kn;
        d->id = id;
        for (uint32_t i = 0; i < kn; ++i) push(b, &b->keys, key[i]);
    }
    return id;
}

uint32_t bsc_spv_type_op(BscSpv *b, uint32_t op, const uint32_t *operands, uint32_t count)
{
    return dedup(b, op, 0, operands, count);
}

uint32_t bsc_spv_typed_op(BscSpv *b, uint32_t op, uint32_t type, const uint32_t *operands, uint32_t count)
{
    return dedup(b, op, type, operands, count);
}

uint32_t bsc_t_void(BscSpv *b) { return bsc_spv_type_op(b, SpvOpTypeVoid, NULL, 0); }
uint32_t bsc_t_bool(BscSpv *b) { return bsc_spv_type_op(b, SpvOpTypeBool, NULL, 0); }
uint32_t bsc_t_int(BscSpv *b, uint32_t width, int is_signed)
{
    const uint32_t w[2] = { width, is_signed ? 1u : 0u };
    if (width == 64) bsc_spv_cap(b, SpvCapabilityInt64);
    if (width == 16) bsc_spv_cap(b, SpvCapabilityInt16);
    return bsc_spv_type_op(b, SpvOpTypeInt, w, 2);
}
uint32_t bsc_t_float(BscSpv *b, uint32_t width)
{
    if (width == 64) bsc_spv_cap(b, SpvCapabilityFloat64);
    if (width == 16) bsc_spv_cap(b, SpvCapabilityFloat16);
    return bsc_spv_type_op(b, SpvOpTypeFloat, &width, 1);
}
uint32_t bsc_t_vec(BscSpv *b, uint32_t elem, uint32_t count)
{
    if (count <= 1) return elem;
    const uint32_t w[2] = { elem, count };
    return bsc_spv_type_op(b, SpvOpTypeVector, w, 2);
}
uint32_t bsc_t_ptr(BscSpv *b, SpvStorageClass sc, uint32_t elem)
{
    const uint32_t w[2] = { sc, elem };
    return bsc_spv_type_op(b, SpvOpTypePointer, w, 2);
}
uint32_t bsc_t_array(BscSpv *b, uint32_t elem, uint32_t length)
{
    const uint32_t w[2] = { elem, bsc_c_u32(b, length) };
    return bsc_spv_type_op(b, SpvOpTypeArray, w, 2);
}
uint32_t bsc_t_rtarray(BscSpv *b, uint32_t elem) { return bsc_spv_type_op(b, SpvOpTypeRuntimeArray, &elem, 1); }
uint32_t bsc_t_func(BscSpv *b, uint32_t ret, const uint32_t *params, uint32_t count)
{
    uint32_t w[17] = { ret };
    for (uint32_t i = 0; i < count && i < 16; ++i) w[1 + i] = params[i];
    return bsc_spv_type_op(b, SpvOpTypeFunction, w, 1 + count);
}
uint32_t bsc_t_image(BscSpv *b, uint32_t sampled_type, SpvDim dim, uint32_t depth, uint32_t arrayed, uint32_t ms,
                     uint32_t sampled, SpvImageFormat format)
{
    const uint32_t w[7] = { sampled_type, dim, depth, arrayed, ms, sampled, format };
    return bsc_spv_type_op(b, SpvOpTypeImage, w, 7);
}
uint32_t bsc_t_sampler(BscSpv *b) { return bsc_spv_type_op(b, SpvOpTypeSampler, NULL, 0); }
uint32_t bsc_t_sampled_image(BscSpv *b, uint32_t image) { return bsc_spv_type_op(b, SpvOpTypeSampledImage, &image, 1); }

uint32_t bsc_t_struct(BscSpv *b, const uint32_t *members, uint32_t count)
{
    const uint32_t id = bsc_spv_id(b);
    uint32_t w[129] = { id };
    for (uint32_t i = 0; i < count && i < 128; ++i) w[1 + i] = members[i];
    bsc_spv_words(&b->types, SpvOpTypeStruct, w, 1 + count);
    return id;
}

uint32_t bsc_c_u32(BscSpv *b, uint32_t v) { return bsc_spv_typed_op(b, SpvOpConstant, bsc_t_int(b, 32, 0), &v, 1); }
uint32_t bsc_c_u64(BscSpv *b, uint64_t v)
{
    const uint32_t w[2] = { (uint32_t)v, (uint32_t)(v >> 32) };
    return bsc_spv_typed_op(b, SpvOpConstant, bsc_t_int(b, 64, 0), w, 2);
}
uint32_t bsc_c_f32(BscSpv *b, uint32_t bits) { return bsc_spv_typed_op(b, SpvOpConstant, bsc_t_float(b, 32), &bits, 1); }
uint32_t bsc_c_f64(BscSpv *b, uint64_t bits)
{
    const uint32_t w[2] = { (uint32_t)bits, (uint32_t)(bits >> 32) };
    return bsc_spv_typed_op(b, SpvOpConstant, bsc_t_float(b, 64), w, 2);
}
uint32_t bsc_c_bool(BscSpv *b, int v)
{
    return bsc_spv_typed_op(b, v ? SpvOpConstantTrue : SpvOpConstantFalse, bsc_t_bool(b), NULL, 0);
}
uint32_t bsc_c_null(BscSpv *b, uint32_t type) { return bsc_spv_typed_op(b, SpvOpConstantNull, type, NULL, 0); }
uint32_t bsc_c_composite(BscSpv *b, uint32_t type, const uint32_t *ids, uint32_t count)
{
    if (count <= 38) return bsc_spv_typed_op(b, SpvOpConstantComposite, type, ids, count);
    /* large aggregates (lookup tables): not deduplicated */
    const uint32_t id = bsc_spv_id(b);
    push(b, &b->types, ((count + 3) << 16) | SpvOpConstantComposite);
    push(b, &b->types, type);
    push(b, &b->types, id);
    for (uint32_t i = 0; i < count; ++i) push(b, &b->types, ids[i]);
    return id;
}
uint32_t bsc_undef(BscSpv *b, uint32_t type) { return bsc_spv_typed_op(b, SpvOpUndef, type, NULL, 0); }

static void append(BscSpv *b, BscWords *dst, const BscWords *src)
{
    for (uint32_t i = 0; i < src->n; ++i) push(b, dst, src->w[i]);
}

uint32_t *bsc_spv_finish(BscSpv *b, size_t *bytes)
{
    BscWords out = { 0 };
    push(b, &out, SpvMagicNumber);
    push(b, &out, b->version ? b->version : 0x00010300);   /* SPIR-V 1.3 (Vulkan 1.1); 1.4 for mesh shaders */
    push(b, &out, 0x42455200);            /* generator: Beer */
    push(b, &out, b->bound);
    push(b, &out, 0);
    append(b, &out, &b->caps);
    append(b, &out, &b->exts);
    append(b, &out, &b->imports);
    append(b, &out, &b->memmodel);
    append(b, &out, &b->entry);
    append(b, &out, &b->exec);
    append(b, &out, &b->debug);
    append(b, &out, &b->annot);
    append(b, &out, &b->types);
    append(b, &out, &b->funcs);
    if (b->error) { free(out.w); return NULL; }
    out.w[3] = b->bound;
    *bytes = (size_t)out.n * 4;
    return out.w;
}
