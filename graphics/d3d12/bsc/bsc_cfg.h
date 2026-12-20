/* Beer shader compiler (BSC): structured control flow for SPIR-V.
 *
 * The DXIL CFG is copied into BscCfg blocks and rewritten until every construct has the shape SPIR-V requires:
 *   - a fresh entry block (the DXIL entry may be a loop header, which SPIR-V forbids);
 *   - loop headers split into a phi-only header (OpLoopMerge, branch to the body) and the body;
 *   - every loop gets a dedicated continue block (all back edges) and a dedicated merge block (all exits);
 *   - return blocks reached from inside a loop are cloned per edge, so loops have one exit;
 *   - selection merges are immediate post-dominators; a merge already taken by another construct (or not dominated
 *     by the header) gets a new block in front of it that the inner region's edges are redirected to.
 * Every rewrite keeps SSA valid: phis on redirected edges move into the new block (as phis when needed). */
#ifndef BEER_BSC_CFG_H
#define BEER_BSC_CFG_H

#include "bsc_ir.h"

/* Synthetic phi results are value ids from here on (the emitter gives them SPIR-V ids). */
#define BSC_SYN_BASE 0x40000000u
/* Synthetic 32-bit constants (selector values) and undefined values of a module type. */
#define BSC_SYN_CONST 0x7e000000u
#define BSC_SYN_UNDEF 0x7f000000u

enum { BSC_T_BRANCH, BSC_T_COND, BSC_T_SWITCH, BSC_T_RET, BSC_T_UNREACHABLE };
enum { BSC_MERGE_NONE, BSC_MERGE_SELECTION, BSC_MERGE_LOOP };

typedef struct BscPhiIn { uint32_t value, pred; } BscPhiIn;
typedef struct BscPhi {
    uint32_t result;          /* dxil value id or synthetic id */
    uint32_t type;            /* module type */
    BscPhiIn *in;
    uint32_t count, cap;
} BscPhi;

typedef struct BscCBlock {
    uint32_t src;             /* DXIL block, BSC_NONE for synthetic blocks */
    int clone;                /* a copy of `src` (its values get fresh ids) */
    int body;                 /* emit `src`'s non-phi instructions (0 for split loop headers) */
    uint8_t term;
    uint32_t term_inst;       /* DXIL terminator (COND condition, SWITCH condition and case values); BSC_NONE with
                               * SWITCH: a dispatch on `selector` (case k -> succ[k], default succ[0]) */
    uint32_t selector;        /* dispatch blocks: synthetic phi holding the target number; COND without term_inst:
                               * branches on selector == cond_value */
    uint32_t cond_value;
    uint32_t *succ;           /* COND: [true, false]; SWITCH: [default, case...] (case i = DXIL case i) */
    uint32_t nsucc;
    BscPhi *phis;
    uint32_t nphi, phi_cap;
    uint8_t merge_kind;
    uint32_t merge, cont;
    uint32_t loop;            /* innermost loop header block (BSC_NONE: none) */
    int is_continue;          /* the dedicated continue block of a loop */
    /* state machine (flat) only: the DXIL block whose code this block belongs to (case, its edge / merge blocks), and
     * the DXIL phi copies done on leaving it: phi `phi` (value id) gets `value` (all values read, then stored) */
    uint32_t owner;
    struct BscCopy { uint32_t phi, value; } *copies;
    uint32_t ncopies;
    int is_loop_merge;
} BscCBlock;

typedef struct BscCfg {
    BscArena *arena;
    const BscModule *m;
    const BscFunction *f;
    BscCBlock *b;
    uint32_t count, cap;
    uint32_t entry;
    uint32_t syn_next;        /* next synthetic value id */
    uint32_t i32_type;        /* module type of the selector phis */
    /* SSA repair: in block `block`, operand `value` of an instruction reads `repl` (a phi added where restructuring
     * put a join between a definition and its use; undef on paths that never ran the definition) */
    struct BscRename { uint32_t block, value, repl; } *ren;
    uint32_t nren, ren_cap;
    /* rematerialized in `block`: handles / pointers re-created where used (their operands repaired there) */
    struct BscRename *remat;
    uint32_t nremat, remat_cap;
    /* tail duplication: in clone block `block`, the copy of DXIL value `value` is synthetic value `repl` */
    struct BscRename *alias;
    uint32_t nalias, alias_cap;
    uint32_t *order;          /* emission order (reverse post-order) */
    uint32_t order_count;
    int flat;                 /* structured as a state machine (fallback when structurizing failed) */
    int allow_dup;            /* tail duplication enabled (the retry after a plain structurizing failure) */
    char error[160];
    char structured_error[160];
} BscCfg;

/* Builds and structurizes the CFG of `f`. 0 with cfg->error on failure (an unsupported shape). */
int bsc_cfg_build(BscCfg *cfg, BscArena *arena, const BscModule *m, const BscFunction *f);
void bsc_cfg_free(BscCfg *cfg);
/* the value operand `vid` of an instruction in block `block` reads (after SSA repair) */
uint32_t bsc_cfg_rename(const BscCfg *cfg, uint32_t block, uint32_t vid);
int bsc_cfg_remat(const BscCfg *cfg, uint32_t block, uint32_t vid);
/* the synthetic id of clone block `block`'s copy of DXIL value `vid` (BSC_NONE: none) */
uint32_t bsc_cfg_alias(const BscCfg *cfg, uint32_t block, uint32_t vid);
/* DXR libraries: a load of a resource variable (an external global, or an element of one): the loaded value is a
 * resource reference (createHandleForLib's operand), re-created where used like a handle. Returns the global's value
 * id and the element index value (BSC_NONE: element 0), or BSC_NONE when `in` is not such a load. */
uint32_t bsc_resource_load(const BscModule *m, const BscFunction *f, const BscInst *in, uint32_t *element);

#endif
