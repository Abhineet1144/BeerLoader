/* Beer shader compiler (BSC): LLVM bitstream reader.
 *
 * DXIL is LLVM 3.7 bitcode inside a DXBC container. This reader walks the bitstream (blocks, abbreviations, records,
 * BLOCKINFO) and hands records to the IR reader (bsc_ir.c) one at a time. Integer-only code (the loader builds with
 * -mno-sse). */
#ifndef BEER_BSC_BITCODE_H
#define BEER_BSC_BITCODE_H

#include <stddef.h>
#include <stdint.h>

typedef struct BscAbbrevOp {
    uint8_t kind;        /* BSC_ABBREV_* */
    uint64_t value;      /* literal value, or fixed/vbr width */
} BscAbbrevOp;
enum { BSC_ABBREV_LITERAL = 0, BSC_ABBREV_FIXED = 1, BSC_ABBREV_VBR = 2, BSC_ABBREV_ARRAY = 3,
       BSC_ABBREV_CHAR6 = 4, BSC_ABBREV_BLOB = 5 };

typedef struct BscAbbrev {
    uint32_t count;
    BscAbbrevOp ops[];
} BscAbbrev;

typedef struct BscAbbrevList {
    BscAbbrev **items;
    uint32_t count, cap;
} BscAbbrevList;

typedef struct BscBlockScope {
    uint32_t block_id;
    uint32_t abbrev_width;
    size_t end_bit;
    BscAbbrevList abbrevs;          /* this block's own DEFINE_ABBREVs (after the BLOCKINFO ones) */
} BscBlockScope;

typedef struct BscBlockInfo {
    uint32_t block_id;
    BscAbbrevList abbrevs;
} BscBlockInfo;

enum { BSC_ENTRY_ERROR = 0, BSC_ENTRY_ENTER = 1, BSC_ENTRY_END = 2, BSC_ENTRY_RECORD = 3, BSC_ENTRY_EOF = 4 };

typedef struct BscBitReader {
    const uint8_t *data;
    size_t size_bits;
    size_t pos;                     /* bit position */
    int error;
    BscBlockScope scopes[32];
    uint32_t depth;                 /* scopes[0] is the top level (abbrev width 2) */
    BscBlockInfo infos[16];
    uint32_t info_count;
    /* last record */
    uint32_t code;
    uint64_t *ops;
    uint32_t op_count, op_cap;
    const uint8_t *blob;
    size_t blob_size;
    uint32_t enter_id;              /* BSC_ENTRY_ENTER: the block entered */
} BscBitReader;

/* `data` points at the bitcode ('BC' 0xC0DE). Returns 0 on a bad magic. */
int bsc_bits_init(BscBitReader *r, const uint8_t *data, size_t size);
void bsc_bits_free(BscBitReader *r);
/* Next entry of the current block: BSC_ENTRY_ENTER (r->enter_id; call bsc_bits_skip_block or keep reading),
 * BSC_ENTRY_END (the block ended; the scope was popped), BSC_ENTRY_RECORD (r->code, r->ops, r->op_count, r->blob). */
int bsc_bits_next(BscBitReader *r);
/* Skips the block just entered (after BSC_ENTRY_ENTER). */
int bsc_bits_skip_block(BscBitReader *r);

#endif
