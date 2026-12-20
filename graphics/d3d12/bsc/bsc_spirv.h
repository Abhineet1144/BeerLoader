/* Beer shader compiler (BSC): SPIR-V module builder (sections, id allocation, deduplicated types and constants). */
#ifndef BEER_BSC_SPIRV_H
#define BEER_BSC_SPIRV_H

#include <stddef.h>
#include <stdint.h>

#include "third_party/spirv-headers/include/spirv/unified1/spirv.h"
#include "third_party/spirv-headers/include/spirv/unified1/GLSL.std.450.h"

typedef struct BscWords { uint32_t *w; uint32_t n, cap; } BscWords;

typedef struct BscDedup { uint64_t hash; uint32_t off, len, id; } BscDedup;

typedef struct BscSpv {
    BscWords caps, exts, imports, memmodel, entry, exec, debug, annot, types, funcs;
    uint32_t bound;
    uint32_t version;              /* 0: SPIR-V 1.3 */
    BscWords keys;                 /* dedup key storage */
    BscDedup *dedup;
    uint32_t dedup_count, dedup_cap;
    uint32_t cap_list[64], cap_count;
    char ext_list[16][48];
    uint32_t ext_count;
    uint32_t glsl;                 /* GLSL.std.450 import id */
    int error;
} BscSpv;

void bsc_spv_init(BscSpv *b);
void bsc_spv_free(BscSpv *b);
/* Final module (malloc'd words). */
uint32_t *bsc_spv_finish(BscSpv *b, size_t *bytes);

uint32_t bsc_spv_id(BscSpv *b);
void bsc_words_append(BscWords *s, const uint32_t *w, uint32_t n);
void bsc_spv_words(BscWords *s, uint32_t op, const uint32_t *operands, uint32_t count);
/* Appends a string operand (nul-terminated, padded) to a word list being built. */
uint32_t bsc_spv_string(uint32_t *out, uint32_t max, const char *s);

void bsc_spv_cap(BscSpv *b, SpvCapability cap);
void bsc_spv_ext(BscSpv *b, const char *name);
void bsc_spv_decorate(BscSpv *b, uint32_t id, SpvDecoration d, const uint32_t *args, uint32_t count);
void bsc_spv_decorate1(BscSpv *b, uint32_t id, SpvDecoration d, uint32_t arg);
void bsc_spv_decorate0(BscSpv *b, uint32_t id, SpvDecoration d);
void bsc_spv_member_decorate1(BscSpv *b, uint32_t id, uint32_t member, SpvDecoration d, uint32_t arg);
void bsc_spv_name(BscSpv *b, uint32_t id, const char *name);

/* Deduplicated instruction in the types/constants section: returns the result id. */
uint32_t bsc_spv_type_op(BscSpv *b, uint32_t op, const uint32_t *operands, uint32_t count);
/* Same, with a result type (constants, undef). */
uint32_t bsc_spv_typed_op(BscSpv *b, uint32_t op, uint32_t type, const uint32_t *operands, uint32_t count);

uint32_t bsc_t_void(BscSpv *b);
uint32_t bsc_t_bool(BscSpv *b);
uint32_t bsc_t_int(BscSpv *b, uint32_t width, int is_signed);
uint32_t bsc_t_float(BscSpv *b, uint32_t width);
uint32_t bsc_t_vec(BscSpv *b, uint32_t elem, uint32_t count);
uint32_t bsc_t_ptr(BscSpv *b, SpvStorageClass sc, uint32_t elem);
uint32_t bsc_t_array(BscSpv *b, uint32_t elem, uint32_t length);   /* length: literal */
uint32_t bsc_t_rtarray(BscSpv *b, uint32_t elem);
uint32_t bsc_t_func(BscSpv *b, uint32_t ret, const uint32_t *params, uint32_t count);
uint32_t bsc_t_image(BscSpv *b, uint32_t sampled_type, SpvDim dim, uint32_t depth, uint32_t arrayed, uint32_t ms,
                     uint32_t sampled, SpvImageFormat format);
uint32_t bsc_t_sampler(BscSpv *b);
uint32_t bsc_t_sampled_image(BscSpv *b, uint32_t image);
/* A struct is never deduplicated (decorations differ). */
uint32_t bsc_t_struct(BscSpv *b, const uint32_t *members, uint32_t count);

uint32_t bsc_c_u32(BscSpv *b, uint32_t v);
uint32_t bsc_c_u64(BscSpv *b, uint64_t v);
uint32_t bsc_c_f32(BscSpv *b, uint32_t bits);
uint32_t bsc_c_f64(BscSpv *b, uint64_t bits);
uint32_t bsc_c_bool(BscSpv *b, int v);
uint32_t bsc_c_null(BscSpv *b, uint32_t type);
uint32_t bsc_c_composite(BscSpv *b, uint32_t type, const uint32_t *ids, uint32_t count);
uint32_t bsc_undef(BscSpv *b, uint32_t type);

#endif
