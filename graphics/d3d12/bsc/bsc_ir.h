/* Beer shader compiler (BSC): LLVM 3.7 (DXIL) module in memory.
 *
 * Values share one numbering, as in the bitcode: module values (globals, functions, module constants) first, then
 * per function its arguments, constants and instruction results. Metadata has its own numbering. */
#ifndef BEER_BSC_IR_H
#define BEER_BSC_IR_H

#include <stddef.h>
#include <stdint.h>

#define BSC_NONE 0xffffffffu

/* ---- arena ---- */
typedef struct BscArenaChunk BscArenaChunk;
typedef struct BscArena { BscArenaChunk *head; } BscArena;
void *bsc_alloc(BscArena *a, size_t size);           /* zeroed */
char *bsc_strdup_n(BscArena *a, const char *s, size_t n);
void bsc_arena_free(BscArena *a);

/* ---- types ---- */
enum {
    BSC_TY_VOID, BSC_TY_HALF, BSC_TY_FLOAT, BSC_TY_DOUBLE, BSC_TY_INT, BSC_TY_POINTER, BSC_TY_ARRAY,
    BSC_TY_VECTOR, BSC_TY_STRUCT, BSC_TY_FUNCTION, BSC_TY_LABEL, BSC_TY_METADATA, BSC_TY_OPAQUE, BSC_TY_OTHER
};
typedef struct BscType {
    uint8_t kind;
    uint8_t vararg;
    uint32_t width;          /* INT bits */
    uint32_t count;          /* ARRAY/VECTOR elements; STRUCT/FUNCTION member/param count */
    uint32_t elem;           /* ARRAY/VECTOR/POINTER element; FUNCTION return */
    uint32_t addrspace;      /* POINTER */
    uint32_t *members;       /* STRUCT members, FUNCTION params */
    const char *name;        /* STRUCT name */
} BscType;

/* ---- values ---- */
enum {
    BSC_V_UNDEF, BSC_V_NULL, BSC_V_INT, BSC_V_FLOAT, BSC_V_AGGREGATE, BSC_V_DATA, BSC_V_CEXPR,
    BSC_V_GLOBAL, BSC_V_FUNCTION, BSC_V_ARG, BSC_V_INST, BSC_V_FORWARD
};
typedef struct BscValue {
    uint8_t kind;
    uint32_t type;
    uint64_t bits;           /* INT (sign-extended to 64), FLOAT (raw bits in the type's width) */
    uint32_t *elems;         /* AGGREGATE value ids / CEXPR operands */
    uint64_t *data;          /* DATA elements */
    uint32_t count;
    uint32_t inst;           /* INST: instruction index in its function; GLOBAL: global index; FUNCTION: function index */
    uint16_t ce_op;          /* CEXPR: BSC_I_* (GEP, CAST, BINOP, ...) */
    uint16_t ce_sub;         /* CEXPR: cast/binop code */
    const char *name;
} BscValue;

/* ---- instructions ---- */
enum {
    BSC_I_BINOP, BSC_I_CAST, BSC_I_EXTRACTELT, BSC_I_INSERTELT, BSC_I_SHUFFLEVEC, BSC_I_CMP, BSC_I_RET, BSC_I_BR,
    BSC_I_SWITCH, BSC_I_UNREACHABLE, BSC_I_PHI, BSC_I_ALLOCA, BSC_I_LOAD, BSC_I_STORE, BSC_I_EXTRACTVAL,
    BSC_I_INSERTVAL, BSC_I_SELECT, BSC_I_GEP, BSC_I_CALL, BSC_I_ATOMICRMW, BSC_I_CMPXCHG, BSC_I_FENCE, BSC_I_COUNT
};
/* LLVM binop codes (BSC_I_BINOP sub) */
enum { BSC_BIN_ADD, BSC_BIN_SUB, BSC_BIN_MUL, BSC_BIN_UDIV, BSC_BIN_SDIV, BSC_BIN_UREM, BSC_BIN_SREM, BSC_BIN_SHL,
       BSC_BIN_LSHR, BSC_BIN_ASHR, BSC_BIN_AND, BSC_BIN_OR, BSC_BIN_XOR };
/* LLVM cast codes */
enum { BSC_CAST_TRUNC, BSC_CAST_ZEXT, BSC_CAST_SEXT, BSC_CAST_FPTOUI, BSC_CAST_FPTOSI, BSC_CAST_UITOFP,
       BSC_CAST_SITOFP, BSC_CAST_FPTRUNC, BSC_CAST_FPEXT, BSC_CAST_PTRTOINT, BSC_CAST_INTTOPTR, BSC_CAST_BITCAST,
       BSC_CAST_ADDRSPACE };
/* LLVM predicates */
enum { BSC_FCMP_FALSE = 0, BSC_FCMP_OEQ, BSC_FCMP_OGT, BSC_FCMP_OGE, BSC_FCMP_OLT, BSC_FCMP_OLE, BSC_FCMP_ONE,
       BSC_FCMP_ORD, BSC_FCMP_UNO, BSC_FCMP_UEQ, BSC_FCMP_UGT, BSC_FCMP_UGE, BSC_FCMP_ULT, BSC_FCMP_ULE,
       BSC_FCMP_UNE, BSC_FCMP_TRUE,
       BSC_ICMP_EQ = 32, BSC_ICMP_NE, BSC_ICMP_UGT, BSC_ICMP_UGE, BSC_ICMP_ULT, BSC_ICMP_ULE, BSC_ICMP_SGT,
       BSC_ICMP_SGE, BSC_ICMP_SLT, BSC_ICMP_SLE };

typedef struct BscInst {
    uint8_t op;              /* BSC_I_* */
    uint16_t sub;            /* binop/cast/predicate/atomic op; GEP: inbounds */
    uint32_t type;           /* result type (void type for none) */
    uint32_t value;          /* result value id, BSC_NONE when the instruction has no result */
    uint32_t block;          /* owning block index */
    uint32_t *ops;           /* value ids; BR: [true bb, false bb, cond] or [bb]; SWITCH: [cond, default, (case value, bb)*];
                              * PHI: [(value, bb)*]; CALL: [callee, args...]; EXTRACT/INSERTVAL: indices after the
                              * aggregate (and value) are literal numbers */
    uint32_t count;
    uint32_t aux;            /* LOAD/STORE align, ALLOCA allocated type */
    uint32_t flags;          /* binop flags (nsw/nuw/exact/fast-math), volatile */
    uint32_t precise;        /* dx.precise metadata */
} BscInst;

typedef struct BscBlock {
    uint32_t first, count;   /* instructions */
} BscBlock;

typedef struct BscFunction {
    const char *name;
    uint32_t value;          /* module value id */
    uint32_t type;           /* function type */
    int is_proto;            /* declaration only */
    uint32_t value_base;     /* first local value id (= module value count) */
    BscValue *values;        /* locals: args, constants, instruction results */
    uint32_t value_count;
    BscInst *insts;
    uint32_t inst_count;
    BscBlock *blocks;
    uint32_t block_count;
} BscFunction;

/* ---- metadata ---- */
enum { BSC_MD_NONE, BSC_MD_STRING, BSC_MD_VALUE, BSC_MD_NODE, BSC_MD_OTHER };
typedef struct BscMd {
    uint8_t kind;
    const char *str;         /* STRING */
    uint32_t len;
    uint32_t type, value;    /* VALUE: value id */
    uint32_t *ops;           /* NODE: metadata ids (BSC_NONE = null) */
    uint32_t count;
} BscMd;
typedef struct BscNamedMd {
    const char *name;
    uint32_t *ops;
    uint32_t count;
} BscNamedMd;

typedef struct BscGlobal {
    uint32_t value;
    uint32_t type;           /* the variable's value type */
    uint32_t ptr_type;       /* the global's pointer type */
    uint32_t addrspace;
    uint32_t init;           /* value id or BSC_NONE */
    int is_const;
    const char *name;
} BscGlobal;

typedef struct BscModule {
    BscArena arena;
    BscType *types;
    uint32_t type_count;
    uint32_t void_type;      /* index of a void type (created if absent) */
    BscValue *values;        /* module values */
    uint32_t value_count;
    BscGlobal *globals;
    uint32_t global_count;
    BscFunction *functions;
    uint32_t function_count;
    BscMd *md;
    uint32_t md_count;
    BscNamedMd *named;
    uint32_t named_count;
    char error[256];
} BscModule;

/* Parses LLVM bitcode. Returns 0 with m->error set on failure. bsc_module_free releases everything. */
int bsc_module_parse(BscModule *m, const uint8_t *bitcode, size_t size);
void bsc_module_free(BscModule *m);

/* Value lookup in the scope of `f` (NULL: module scope). */
const BscValue *bsc_value(const BscModule *m, const BscFunction *f, uint32_t id);
const BscNamedMd *bsc_named_md(const BscModule *m, const char *name);
/* The function with a body (the entry point), or NULL. */
const BscFunction *bsc_entry_function(const BscModule *m);

#endif
