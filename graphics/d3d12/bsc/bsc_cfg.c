/* Beer shader compiler (BSC): structured control flow. See bsc_cfg.h. */
#include "bsc_cfg.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int cfg_fail(BscCfg *c, const char *fmt, ...)
{
    if (!c->error[0]) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(c->error, sizeof(c->error), fmt, ap);
        va_end(ap);
        const char *e = getenv("BSC_CFG_TRACE");
        if (e && *e && *e != '0') fprintf(stderr, "FAILED: %s\n", c->error);
    }
    return 0;
}

static uint32_t add_block(BscCfg *c)
{
    if (c->count == c->cap) {
        const uint32_t cap = c->cap ? c->cap * 2 : 64;
        BscCBlock *p = realloc(c->b, cap * sizeof(*p));
        if (!p) return BSC_NONE;
        c->b = p;
        c->cap = cap;
    }
    BscCBlock *b = &c->b[c->count];
    memset(b, 0, sizeof(*b));
    b->src = BSC_NONE;
    b->term_inst = BSC_NONE;
    b->merge = b->cont = b->loop = BSC_NONE;
    b->selector = BSC_NONE;
    return c->count++;
}

static int set_succ(BscCfg *c, uint32_t b, const uint32_t *succ, uint32_t n)
{
    c->b[b].succ = bsc_alloc(c->arena, (n ? n : 1) * sizeof(uint32_t));
    if (!c->b[b].succ) return 0;
    memcpy(c->b[b].succ, succ, n * sizeof(uint32_t));
    c->b[b].nsucc = n;
    return 1;
}

static BscPhi *add_phi(BscCfg *c, uint32_t b, uint32_t result, uint32_t type)
{
    BscCBlock *blk = &c->b[b];
    if (blk->nphi == blk->phi_cap) {
        const uint32_t cap = blk->phi_cap ? blk->phi_cap * 2 : 4;
        BscPhi *p = realloc(blk->phis, cap * sizeof(*p));
        if (!p) return NULL;
        blk->phis = p;
        blk->phi_cap = cap;
    }
    BscPhi *phi = &blk->phis[blk->nphi++];
    memset(phi, 0, sizeof(*phi));
    phi->result = result;
    phi->type = type;
    return phi;
}

static int phi_add_in(BscPhi *phi, uint32_t value, uint32_t pred)
{
    for (uint32_t i = 0; i < phi->count; ++i) if (phi->in[i].pred == pred) return 1;   /* one entry per predecessor */
    if (phi->count == phi->cap) {
        const uint32_t cap = phi->cap ? phi->cap * 2 : 4;
        BscPhiIn *p = realloc(phi->in, cap * sizeof(*p));
        if (!p) return 0;
        phi->in = p;
        phi->cap = cap;
    }
    phi->in[phi->count].value = value;
    phi->in[phi->count].pred = pred;
    ++phi->count;
    return 1;
}

static void phi_remove_pred(BscPhi *phi, uint32_t pred)
{
    for (uint32_t i = 0; i < phi->count; )
        if (phi->in[i].pred == pred) phi->in[i] = phi->in[--phi->count]; else ++i;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* analysis */

typedef struct {
    uint32_t n;
    uint32_t *rpo, rpo_count;      /* reachable blocks */
    uint32_t *rpo_index;           /* BSC_NONE: unreachable */
    uint32_t *idom;
    uint32_t *ipdom;               /* in the acyclic graph (back edges removed, continue -> loop merge), n = exit */
    uint32_t **preds;
    uint32_t *npreds;
    uint8_t *is_header;
    uint32_t *loop;                /* innermost loop header */
    uint32_t *parent;              /* headers: the enclosing loop's header */
    uint8_t *in_loop_scratch;
    uint32_t *dpre, *dsize;        /* dominator tree: preorder number and subtree size (dom_number) */
    int irreducible;
} Ana;

static void ana_free(Ana *a)
{
    if (a->preds) for (uint32_t i = 0; i < a->n; ++i) free(a->preds[i]);
    free(a->preds); free(a->npreds); free(a->rpo); free(a->rpo_index); free(a->idom); free(a->ipdom);
    free(a->is_header); free(a->loop); free(a->parent); free(a->in_loop_scratch); free(a->dpre); free(a->dsize);
    memset(a, 0, sizeof(*a));
}

static int dominates(const Ana *a, uint32_t x, uint32_t y)
{
    if (a->rpo_index[y] == BSC_NONE || a->rpo_index[x] == BSC_NONE) return 0;
    if (x == y) return 1;
    if (a->dpre && a->dpre[x] != BSC_NONE && a->dpre[y] != BSC_NONE)      /* O(1): y lies in x's subtree */
        return a->dpre[y] - a->dpre[x] < a->dsize[x];
    for (;;) {
        if (x == y) return 1;
        const uint32_t up = a->idom[y];
        if (up == y || up == BSC_NONE) return 0;
        y = up;
    }
}

static uint32_t intersect(const uint32_t *idom, const uint32_t *index, uint32_t x, uint32_t y)
{
    while (x != y) {
        while (index[x] > index[y]) x = idom[x];
        while (index[y] > index[x]) y = idom[y];
    }
    return x;
}

/* `is_back(u, v)`: edge excluded from the acyclic graph */
/* a block that ends the invocation with IgnoreHit / AcceptHitAndEndSearch (DXIL: the call, then `unreachable`): it
 * does not reach the function's exit, so it takes no part in post-dominance (else every construct holding one would
 * have the exit as its post-dominator, and the structurizer would share the return block between constructs) */
static int rt_dead_end(const BscCfg *c, uint32_t u)
{
    if (u >= c->count || c->b[u].term != BSC_T_UNREACHABLE || c->b[u].src == BSC_NONE || c->b[u].src >= c->f->block_count)
        return 0;
    const BscBlock *db = &c->f->blocks[c->b[u].src];
    for (uint32_t i = db->first; i < db->first + db->count; ++i) {
        const BscInst *in = &c->f->insts[i];
        if (in->op != BSC_I_CALL || in->count < 2) continue;
        const BscValue *opv = bsc_value(c->m, c->f, in->ops[1]);
        if (opv && opv->kind == BSC_V_INT && (opv->bits == 155 || opv->bits == 156)) return 1;
    }
    return 0;
}

static int is_back_edge(const BscCfg *c, const Ana *a, uint32_t u, uint32_t v)
{
    return a->is_header[v] && dominates(a, v, u);
    (void)c;
}

/* `to` is reachable from `from` in the acyclic graph (back edges not taken) */
static int fwd_reaches(const BscCfg *c, const Ana *a, uint32_t from, uint32_t to)
{
    if (from == to) return 1;
    uint8_t *seen = calloc(c->count, 1);
    uint32_t *stk = malloc(c->count * sizeof(uint32_t)), sp = 0;
    int found = 0;
    if (!seen || !stk) { free(seen); free(stk); return 0; }
    seen[from] = 1; stk[sp++] = from;
    while (sp && !found) {
        const uint32_t u = stk[--sp];
        for (uint32_t k = 0; k < c->b[u].nsucc; ++k) {
            const uint32_t v = c->b[u].succ[k];
            if (seen[v] || is_back_edge(c, a, u, v)) continue;
            if (v == to) { found = 1; break; }
            seen[v] = 1; stk[sp++] = v;
        }
    }
    free(seen); free(stk);
    return found;
}

static int analyze_graph(BscCfg *c, Ana *a);

/* Number the dominator tree so dominates() is a range test. It was an idom-chain walk called ~930 million times on a
 * 2,800-block PBZ shader (78% of 37 s). In reverse post-order every block comes after its immediate dominator. */
static void dom_number(Ana *a)
{
    free(a->dpre); free(a->dsize);
    a->dpre = malloc((a->n + 1) * sizeof(uint32_t));
    a->dsize = calloc(a->n + 1, sizeof(uint32_t));
    uint32_t *next = malloc((a->n + 1) * sizeof(uint32_t));
    if (!a->dpre || !a->dsize || !next) { free(a->dpre); free(a->dsize); free(next); a->dpre = a->dsize = NULL; return; }
    for (uint32_t i = 0; i <= a->n; ++i) a->dpre[i] = BSC_NONE;
    int ok = a->rpo_count > 0;
    for (uint32_t i = 0; ok && i < a->rpo_count; ++i) {         /* every reachable block needs a dominator that precedes it */
        const uint32_t v = a->rpo[i], p = a->idom[v];
        if (i == 0) ok = p == v;
        else ok = p != BSC_NONE && p != v && a->rpo_index[p] != BSC_NONE && a->rpo_index[p] < i;
    }
    if (!ok) { free(a->dpre); free(a->dsize); free(next); a->dpre = a->dsize = NULL; return; }   /* keep the chain walk */
    for (uint32_t i = a->rpo_count; i-- > 0;) {
        const uint32_t v = a->rpo[i];
        a->dsize[v] += 1;
        if (i) a->dsize[a->idom[v]] += a->dsize[v];
    }
    for (uint32_t i = 0; i < a->rpo_count; ++i) {
        const uint32_t v = a->rpo[i];
        if (i == 0) a->dpre[v] = 0;
        else { const uint32_t p = a->idom[v]; a->dpre[v] = next[p]; next[p] += a->dsize[v]; }
        next[v] = a->dpre[v] + 1;
    }
    free(next);
}

static int analyze(BscCfg *c, Ana *a)
{
    if (!analyze_graph(c, a)) return 0;
    if (!getenv("BSC_CFG_SLOWDOM")) dom_number(a);
    return 1;
}

static int analyze_graph(BscCfg *c, Ana *a)
{
    ana_free(a);
    const uint32_t n = c->count;
    a->n = n;
    a->rpo = malloc((n + 1) * sizeof(uint32_t));
    a->rpo_index = malloc((n + 1) * sizeof(uint32_t));
    a->idom = malloc((n + 1) * sizeof(uint32_t));
    a->ipdom = malloc((n + 1) * sizeof(uint32_t));
    a->preds = calloc(n + 1, sizeof(uint32_t *));
    a->npreds = calloc(n + 1, sizeof(uint32_t));
    a->is_header = calloc(n + 1, 1);
    a->loop = malloc((n + 1) * sizeof(uint32_t));
    a->parent = malloc((n + 1) * sizeof(uint32_t));
    a->in_loop_scratch = calloc(n + 1, 1);
    uint32_t *stack = malloc((n + 1) * sizeof(uint32_t)), *next = calloc(n + 1, sizeof(uint32_t));
    uint8_t *state = calloc(n + 1, 1);             /* 0 new, 1 on stack, 2 done */
    uint32_t *post = malloc((n + 1) * sizeof(uint32_t));
    if (!a->rpo || !a->rpo_index || !a->idom || !a->ipdom || !a->preds || !a->npreds || !a->is_header || !a->loop || !a->parent ||
        !a->in_loop_scratch || !stack || !next || !state || !post) {
        free(stack); free(next); free(state); free(post);
        return cfg_fail(c, "out of memory");
    }
    for (uint32_t i = 0; i <= n; ++i) { a->rpo_index[i] = BSC_NONE; a->idom[i] = BSC_NONE; a->loop[i] = BSC_NONE; a->parent[i] = BSC_NONE; }
    /* iterative DFS: post-order; retreating edges recorded */
    uint32_t sp = 0, post_count = 0;
    stack[sp++] = c->entry;
    state[c->entry] = 1;
    uint32_t *retreat_u = malloc((n * 4 + 4) * sizeof(uint32_t)), *retreat_v = malloc((n * 4 + 4) * sizeof(uint32_t));
    uint32_t retreats = 0, retreat_cap = n * 4 + 4;
    while (sp) {
        const uint32_t u = stack[sp - 1];
        if (next[u] < c->b[u].nsucc) {
            const uint32_t v = c->b[u].succ[next[u]++];
            if (state[v] == 0) { state[v] = 1; stack[sp++] = v; }
            else if (state[v] == 1 && retreats < retreat_cap) { retreat_u[retreats] = u; retreat_v[retreats++] = v; }
        } else {
            state[u] = 2;
            post[post_count++] = u;
            --sp;
        }
    }
    a->rpo_count = post_count;
    for (uint32_t i = 0; i < post_count; ++i) {
        a->rpo[i] = post[post_count - 1 - i];
        a->rpo_index[a->rpo[i]] = i;
    }
    /* predecessors (reachable only) */
    for (uint32_t i = 0; i < post_count; ++i) {
        const uint32_t u = a->rpo[i];
        for (uint32_t k = 0; k < c->b[u].nsucc; ++k) {
            const uint32_t v = c->b[u].succ[k];
            int dup = 0;
            for (uint32_t j = 0; j < a->npreds[v]; ++j) if (a->preds[v][j] == u) dup = 1;
            if (dup) continue;
            uint32_t *p = realloc(a->preds[v], (a->npreds[v] + 1) * sizeof(uint32_t));
            if (!p) { free(stack); free(next); free(state); free(post); free(retreat_u); free(retreat_v); return 0; }
            a->preds[v] = p;
            p[a->npreds[v]++] = u;
        }
    }
    /* dominators (Cooper, Harvey, Kennedy) */
    a->idom[c->entry] = c->entry;
    for (int changed = 1; changed; ) {
        changed = 0;
        for (uint32_t i = 1; i < post_count; ++i) {
            const uint32_t v = a->rpo[i];
            uint32_t nd = BSC_NONE;
            for (uint32_t j = 0; j < a->npreds[v]; ++j) {
                const uint32_t p = a->preds[v][j];
                if (a->idom[p] == BSC_NONE) continue;
                nd = nd == BSC_NONE ? p : intersect(a->idom, a->rpo_index, p, nd);
            }
            if (nd != a->idom[v]) { a->idom[v] = nd; changed = 1; }
        }
    }
    /* loops: retreating edges must be back edges (target dominates source) */
    for (uint32_t i = 0; i < retreats; ++i) {
        if (!dominates(a, retreat_v[i], retreat_u[i])) a->irreducible = 1;
        else a->is_header[retreat_v[i]] = 1;
    }
    free(retreat_u); free(retreat_v);
    /* innermost loop of every block: walk headers outer-first (RPO), mark bodies; inner headers overwrite */
    for (uint32_t i = 0; i < post_count; ++i) {
        const uint32_t h = a->rpo[i];
        if (!a->is_header[h]) continue;
        a->parent[h] = a->loop[h];                 /* outer headers were marked first */
        memset(a->in_loop_scratch, 0, n + 1);
        sp = 0;
        a->in_loop_scratch[h] = 1;
        for (uint32_t j = 0; j < a->npreds[h]; ++j) {
            const uint32_t l = a->preds[h][j];
            if (dominates(a, h, l) && !a->in_loop_scratch[l]) { a->in_loop_scratch[l] = 1; stack[sp++] = l; }
        }
        while (sp) {
            const uint32_t u = stack[--sp];
            for (uint32_t j = 0; j < a->npreds[u]; ++j) {
                const uint32_t p = a->preds[u][j];
                if (!a->in_loop_scratch[p]) { a->in_loop_scratch[p] = 1; stack[sp++] = p; }
            }
        }
        for (uint32_t k = 0; k <= n; ++k)
            if (a->in_loop_scratch[k]) a->loop[k] = h;
    }
    /* post-dominators of the acyclic graph: back edges removed, a loop's continue block flows to its merge */
    {
        const uint32_t exit = n;
        uint32_t **rs = calloc(n + 1, sizeof(uint32_t *)), *rn = calloc(n + 1, sizeof(uint32_t));
        uint32_t *rcap = calloc(n + 1, sizeof(uint32_t));
        #define RADD(from, to) do { /* edge from->to in G': reverse edge to->from */ \
            if (rn[to] == rcap[to]) { rcap[to] = rcap[to] ? rcap[to] * 2 : 4; rs[to] = realloc(rs[to], rcap[to] * sizeof(uint32_t)); } \
            rs[to][rn[to]++] = (from); } while (0)
        uint32_t *gsucc_count = calloc(n + 1, sizeof(uint32_t));
        for (uint32_t i = 0; i < post_count; ++i) {
            const uint32_t u = a->rpo[i];
            uint32_t outs = 0;
            for (uint32_t k = 0; k < c->b[u].nsucc; ++k) {
                const uint32_t v = c->b[u].succ[k];
                if (is_back_edge(c, a, u, v)) continue;
                RADD(u, v); ++outs;
            }
            if (c->b[u].is_continue && c->b[u].loop != BSC_NONE && c->b[c->b[u].loop].merge != BSC_NONE) {
                RADD(u, c->b[c->b[u].loop].merge); ++outs;
            }
            if (!outs && !rt_dead_end(c, u)) { RADD(u, exit); }
            gsucc_count[u] = outs;
        }
        /* reverse graph DFS from exit: post-order -> RPO of the reverse graph */
        uint8_t *seen = calloc(n + 1, 1);
        uint32_t *rindex = malloc((n + 1) * sizeof(uint32_t)), *rorder = malloc((n + 1) * sizeof(uint32_t));
        for (uint32_t i = 0; i <= n; ++i) { rindex[i] = BSC_NONE; a->ipdom[i] = BSC_NONE; next[i] = 0; }
        sp = 0; post_count = 0;
        stack[sp++] = exit; seen[exit] = 1;
        while (sp) {
            const uint32_t u = stack[sp - 1];
            if (next[u] < rn[u]) {
                const uint32_t v = rs[u][next[u]++];
                if (!seen[v]) { seen[v] = 1; stack[sp++] = v; }
            } else { post[post_count++] = u; --sp; }
        }
        for (uint32_t i = 0; i < post_count; ++i) { rorder[i] = post[post_count - 1 - i]; rindex[rorder[i]] = i; }
        /* successors in G' are the "predecessors" of the reverse graph */
        a->ipdom[exit] = exit;
        for (int changed = 1; changed; ) {
            changed = 0;
            for (uint32_t i = 1; i < post_count; ++i) {
                const uint32_t v = rorder[i];
                uint32_t nd = BSC_NONE;
                /* G' successors of v */
                uint32_t succs[260], ns = 0;
                for (uint32_t k = 0; k < c->b[v].nsucc && ns < 256; ++k) {
                    const uint32_t s = c->b[v].succ[k];
                    if (!is_back_edge(c, a, v, s)) succs[ns++] = s;
                }
                if (c->b[v].is_continue && c->b[v].loop != BSC_NONE && c->b[c->b[v].loop].merge != BSC_NONE)
                    succs[ns++] = c->b[c->b[v].loop].merge;
                if (!ns && !rt_dead_end(c, v)) succs[ns++] = exit;
                for (uint32_t k = 0; k < ns; ++k) {
                    const uint32_t s = succs[k];
                    if (rindex[s] == BSC_NONE || a->ipdom[s] == BSC_NONE) continue;
                    nd = nd == BSC_NONE ? s : intersect(a->ipdom, rindex, s, nd);
                }
                if (nd != a->ipdom[v]) { a->ipdom[v] = nd; changed = 1; }
            }
        }
        for (uint32_t i = 0; i <= n; ++i) free(rs[i]);
        free(rs); free(rn); free(rcap); free(gsucc_count); free(seen); free(rindex); free(rorder);
        #undef RADD
    }
    free(stack); free(next); free(state); free(post);
    return 1;
}

static int cfg_trace(void)
{
    static int v = -1;
    if (v < 0) { const char *e = getenv("BSC_CFG_TRACE"); v = e && *e && *e != '0'; }
    return v;
}

static void cfg_dump(const BscCfg *c, const char *tag)
{
    if (!cfg_trace()) return;
    fprintf(stderr, "-- %s (%u blocks)\n", tag, c->count);
    for (uint32_t b = 0; b < c->count; ++b) {
        const BscCBlock *x = &c->b[b];
        fprintf(stderr, "  %3u src=%-4d t=%u ->", b, x->src == BSC_NONE ? -1 : (int)x->src, x->term);
        for (uint32_t k = 0; k < x->nsucc; ++k) fprintf(stderr, " %u", x->succ[k]);
        if (x->merge_kind == BSC_MERGE_LOOP) fprintf(stderr, "  [loop merge %u cont %u]", x->merge, x->cont);
        else if (x->merge_kind) fprintf(stderr, "  [sel merge %u]", x->merge);
        if (x->nphi) fprintf(stderr, "  phis=%u", x->nphi);
        fprintf(stderr, "\n");
    }
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* rewrites */

/* Edges from blocks in `from` (count) to `target` go to a new block, which branches to `target`. */
static uint32_t redirect(BscCfg *c, const uint32_t *from, uint32_t count, uint32_t target)
{
    const uint32_t nb = add_block(c);
    if (nb == BSC_NONE) return BSC_NONE;
    c->b[nb].term = BSC_T_BRANCH;
    if (!set_succ(c, nb, &target, 1)) return BSC_NONE;
    for (uint32_t i = 0; i < count; ++i) {
        BscCBlock *p = &c->b[from[i]];
        for (uint32_t k = 0; k < p->nsucc; ++k) if (p->succ[k] == target) p->succ[k] = nb;
    }
    /* phis of target: the redirected predecessors' entries move to the new block */
    for (uint32_t pi = 0; pi < c->b[target].nphi; ++pi) {
        BscPhi *phi = &c->b[target].phis[pi];
        uint32_t moved = 0, single_value = BSC_NONE;
        for (uint32_t i = 0; i < count; ++i)
            for (uint32_t k = 0; k < phi->count; ++k)
                if (phi->in[k].pred == from[i]) { ++moved; single_value = phi->in[k].value; }
        if (!moved) continue;
        if (moved == 1) {
            for (uint32_t i = 0; i < count; ++i) phi_remove_pred(phi, from[i]);
            if (!phi_add_in(phi, single_value, nb)) return BSC_NONE;
            continue;
        }
        const uint32_t syn = c->syn_next++;
        const uint32_t type = phi->type;
        BscPhi tmp = { 0 };
        for (uint32_t i = 0; i < count; ++i)
            for (uint32_t k = 0; k < phi->count; ++k)
                if (phi->in[k].pred == from[i] && !phi_add_in(&tmp, phi->in[k].value, from[i])) return BSC_NONE;
        for (uint32_t i = 0; i < count; ++i) phi_remove_pred(phi, from[i]);
        if (!phi_add_in(phi, syn, nb)) return BSC_NONE;
        BscPhi *np = add_phi(c, nb, syn, type);   /* (c->b may not move: add_phi only reallocs the phi array) */
        if (!np) return BSC_NONE;
        *np = tmp;
        np->result = syn;
        np->type = type;
        phi = &c->b[target].phis[pi];
    }
    return nb;
}

static int is_terminal(const BscCfg *c, uint32_t b)
{
    return c->b[b].nsucc == 0;
}

/* Copy of `t` for the edge from `pred` (t ends the function). */
static int clone_for_edge(BscCfg *c, uint32_t pred, uint32_t t)
{
    const uint32_t nb = add_block(c);
    if (nb == BSC_NONE) return 0;
    BscCBlock *src = &c->b[t], *dst = &c->b[nb];
    dst->src = src->src;
    dst->clone = 1;
    dst->body = src->body;
    dst->term = src->term;
    dst->term_inst = src->term_inst;
    for (uint32_t pi = 0; pi < c->b[t].nphi; ++pi) {
        BscPhi *phi = &c->b[t].phis[pi];
        uint32_t value = BSC_NONE;
        for (uint32_t k = 0; k < phi->count; ++k) if (phi->in[k].pred == pred) value = phi->in[k].value;
        BscPhi *np = add_phi(c, nb, phi->result, phi->type);
        if (!np) return 0;
        phi = &c->b[t].phis[pi];
        if (value != BSC_NONE && !phi_add_in(np, value, pred)) return 0;
        phi_remove_pred(phi, pred);
    }
    BscCBlock *p = &c->b[pred];
    for (uint32_t k = 0; k < p->nsucc; ++k) if (p->succ[k] == t) p->succ[k] = nb;
    return 1;
}

/* Routes `ne` edges (eu[i] -> et[i]) and the edges from `mp` (count nm) into `m` (BSC_NONE: none) through one new
 * block that switches on a selector phi to the original targets. Each listed edge is split first, so every
 * predecessor of the new block reaches it by exactly one edge. Returns the new block. */
static uint32_t dispatch(BscCfg *c, const uint32_t *eu, const uint32_t *et, uint32_t ne, const uint32_t *mp,
                         uint32_t nm, uint32_t m)
{
    uint32_t *src = malloc((ne + nm + 1) * sizeof(uint32_t)), *dst = malloc((ne + nm + 1) * sizeof(uint32_t));
    uint32_t targets[256], nt = 0;
    if (!src || !dst) { free(src); free(dst); return BSC_NONE; }
    if (m != BSC_NONE) targets[nt++] = m;
    uint32_t n = 0;
    for (uint32_t i = 0; i < nm; ++i) {                    /* split: mp[i] -> S -> m */
        const uint32_t s = redirect(c, &mp[i], 1, m);
        if (s == BSC_NONE) goto fail;
        src[n] = s; dst[n++] = m;
    }
    for (uint32_t i = 0; i < ne; ++i) {
        int seen = 0;
        for (uint32_t k = 0; k < nt; ++k) if (targets[k] == et[i]) seen = 1;
        if (!seen) { if (nt == 256) goto fail; targets[nt++] = et[i]; }
        const uint32_t s = redirect(c, &eu[i], 1, et[i]);
        if (s == BSC_NONE) goto fail;
        src[n] = s; dst[n++] = et[i];
    }
    const uint32_t nb = add_block(c);
    if (nb == BSC_NONE) goto fail;
    for (uint32_t i = 0; i < n; ++i) c->b[src[i]].succ[0] = nb;
    /* selector */
    const uint32_t sel = c->syn_next++;
    BscPhi *sp = add_phi(c, nb, sel, c->i32_type);
    if (!sp) goto fail;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t k = 0;
        while (k < nt && targets[k] != dst[i]) ++k;
        if (!phi_add_in(&c->b[nb].phis[0], BSC_SYN_CONST + k, src[i])) goto fail;
    }
    /* phis of the targets: their entries from the split blocks move into phis of the new block */
    for (uint32_t k = 0; k < nt; ++k) {
        const uint32_t t = targets[k];
        for (uint32_t pi = 0; pi < c->b[t].nphi; ++pi) {
            const uint32_t result = c->syn_next++, type = c->b[t].phis[pi].type;
            BscPhi *np = add_phi(c, nb, result, type);
            if (!np) goto fail;
            for (uint32_t i = 0; i < n; ++i) {
                uint32_t value = BSC_SYN_UNDEF + type;
                if (dst[i] == t) {
                    BscPhi *phi = &c->b[t].phis[pi];
                    for (uint32_t e = 0; e < phi->count; ++e) if (phi->in[e].pred == src[i]) value = phi->in[e].value;
                    phi_remove_pred(phi, src[i]);
                }
                if (!phi_add_in(&c->b[nb].phis[c->b[nb].nphi - 1], value, src[i])) goto fail;
            }
            if (!phi_add_in(&c->b[t].phis[pi], result, nb)) goto fail;
        }
    }
    c->b[nb].term = nt > 1 ? BSC_T_SWITCH : BSC_T_BRANCH;
    c->b[nb].term_inst = BSC_NONE;
    c->b[nb].selector = sel;
    if (!set_succ(c, nb, targets, nt)) goto fail;
    free(src); free(dst);
    return nb;
fail:
    free(src); free(dst);
    return BSC_NONE;
}

/* ---------------------------------------------------------------------------------------------------------------- */

static int is_dispatch(const BscCfg *c, uint32_t d)
{
    const BscCBlock *b = &c->b[d];
    return b->src == BSC_NONE && b->term_inst == BSC_NONE && b->selector != BSC_NONE &&
           (b->term == BSC_T_SWITCH || b->term == BSC_T_BRANCH) && b->nphi && b->nsucc;
}

/* Adds the edge x -> t to dispatch block d: x branches to d (through a new block), which goes on to t. t's phi
 * entries for the edge move into phis of d. */
static int dispatch_add_edge(BscCfg *c, uint32_t d, uint32_t x, uint32_t t)
{
    const uint32_t s = redirect(c, &x, 1, t);              /* x -> s -> t */
    if (s == BSC_NONE) return 0;
    c->b[s].succ[0] = d;
    uint32_t k = 0;
    while (k < c->b[d].nsucc && c->b[d].succ[k] != t) ++k;
    const int fresh = k == c->b[d].nsucc;
    if (fresh) {
        uint32_t *succ = bsc_alloc(c->arena, (k + 1) * sizeof(uint32_t));
        if (!succ) return 0;
        memcpy(succ, c->b[d].succ, k * sizeof(uint32_t));
        succ[k] = t;
        c->b[d].succ = succ;
        c->b[d].nsucc = k + 1;
        c->b[d].term = BSC_T_SWITCH;
    }
    /* d's other predecessors (for undef entries of new phis) */
    uint32_t *preds = malloc(c->count * sizeof(uint32_t)), np = 0;
    if (!preds) return 0;
    for (uint32_t u = 0; u < c->count; ++u) {
        if (u == s) continue;
        for (uint32_t q = 0; q < c->b[u].nsucc; ++q) if (c->b[u].succ[q] == d) { preds[np++] = u; break; }
    }
    int ok = 1;
    for (uint32_t pi = 0; ok && pi < c->b[t].nphi; ++pi) {
        BscPhi *tp = &c->b[t].phis[pi];
        uint32_t v = BSC_SYN_UNDEF + tp->type, dv = BSC_NONE;
        for (uint32_t e = 0; e < tp->count; ++e) {
            if (tp->in[e].pred == s) v = tp->in[e].value;
            if (tp->in[e].pred == d) dv = tp->in[e].value;
        }
        phi_remove_pred(tp, s);
        if (!fresh && dv != BSC_NONE) {
            uint32_t q = 0;
            while (q < c->b[d].nphi && c->b[d].phis[q].result != dv) ++q;
            if (q < c->b[d].nphi) { ok = phi_add_in(&c->b[d].phis[q], v, s); continue; }
            /* t reads a value defined before d: pass it through a new phi */
        }
        const uint32_t result = c->syn_next++, type = tp->type;
        BscPhi *np2 = add_phi(c, d, result, type);
        if (!np2) { ok = 0; break; }
        for (uint32_t i = 0; ok && i < np; ++i)
            ok = phi_add_in(np2, dv != BSC_NONE ? dv : BSC_SYN_UNDEF + type, preds[i]);
        if (ok) ok = phi_add_in(np2, v, s);
        tp = &c->b[t].phis[pi];
        if (ok && dv != BSC_NONE) phi_remove_pred(tp, d);
        if (ok) ok = phi_add_in(tp, result, d);
    }
    for (uint32_t q = 0; ok && q < c->b[d].nphi; ++q) {      /* the selector and every phi read on the new edge */
        BscPhi *dp = &c->b[d].phis[q];
        int has = 0;
        for (uint32_t e = 0; e < dp->count; ++e) has |= dp->in[e].pred == s;
        if (!has) ok = phi_add_in(dp, dp->result == c->b[d].selector ? BSC_SYN_CONST + k : BSC_SYN_UNDEF + dp->type, s);
    }
    free(preds);
    return ok;
}

static int build_from_dxil(BscCfg *c)
{
    const BscModule *m = c->m;
    const BscFunction *f = c->f;
    for (uint32_t i = 0; i < f->block_count; ++i) {
        const uint32_t b = add_block(c);
        if (b == BSC_NONE) return cfg_fail(c, "out of memory");
        c->b[b].src = i;
        c->b[b].body = 1;
    }
    for (uint32_t i = 0; i < f->block_count; ++i) {
        const BscBlock *blk = &f->blocks[i];
        if (!blk->count) return cfg_fail(c, "empty block");
        const uint32_t ti = blk->first + blk->count - 1;
        const BscInst *t = &f->insts[ti];
        BscCBlock *b = &c->b[i];
        b->term_inst = ti;
        switch (t->op) {
        case BSC_I_RET: b->term = BSC_T_RET; break;
        case BSC_I_UNREACHABLE: b->term = BSC_T_UNREACHABLE; break;
        case BSC_I_BR:
            if (t->count == 1) {
                b->term = BSC_T_BRANCH;
                if (t->ops[0] >= f->block_count || !set_succ(c, i, t->ops, 1)) return cfg_fail(c, "bad branch");
            } else {
                if (t->ops[0] >= f->block_count || t->ops[1] >= f->block_count) return cfg_fail(c, "bad branch");
                if (t->ops[0] == t->ops[1]) {
                    b->term = BSC_T_BRANCH;
                    if (!set_succ(c, i, t->ops, 1)) return 0;
                } else {
                    b->term = BSC_T_COND;
                    if (!set_succ(c, i, t->ops, 2)) return 0;
                }
            }
            break;
        case BSC_I_SWITCH: {
            b->term = BSC_T_SWITCH;
            const uint32_t cases = (t->count - 2) / 2;
            uint32_t *s = bsc_alloc(c->arena, (cases + 1) * sizeof(uint32_t));
            if (!s) return cfg_fail(c, "out of memory");
            s[0] = t->ops[1];
            for (uint32_t k = 0; k < cases; ++k) s[1 + k] = t->ops[3 + 2 * k];
            for (uint32_t k = 0; k <= cases; ++k) if (s[k] >= f->block_count) return cfg_fail(c, "bad switch");
            b->succ = s;
            b->nsucc = cases + 1;
            break;
        }
        default:
            return cfg_fail(c, "block without terminator");
        }
        /* phis */
        for (uint32_t k = 0; k < blk->count; ++k) {
            const BscInst *in = &f->insts[blk->first + k];
            if (in->op != BSC_I_PHI) continue;
            BscPhi *phi = add_phi(c, i, in->value, in->type);
            if (!phi) return cfg_fail(c, "out of memory");
            for (uint32_t e = 0; e + 1 < in->count; e += 2)
                if (in->ops[e + 1] < f->block_count && !phi_add_in(phi, in->ops[e], in->ops[e + 1]))
                    return cfg_fail(c, "out of memory");
        }
    }
    (void)m;
    /* fresh entry block */
    const uint32_t e = add_block(c);
    if (e == BSC_NONE) return cfg_fail(c, "out of memory");
    c->b[e].term = BSC_T_BRANCH;
    const uint32_t first = 0;
    if (!set_succ(c, e, &first, 1)) return 0;
    c->entry = e;
    return 1;
}

/* Drops phi entries from unreachable predecessors. */
static void prune_phis(BscCfg *c, const Ana *a)
{
    for (uint32_t b = 0; b < c->count; ++b)
        for (uint32_t pi = 0; pi < c->b[b].nphi; ++pi) {
            BscPhi *phi = &c->b[b].phis[pi];
            for (uint32_t k = 0; k < phi->count; ) {
                const uint32_t p = phi->in[k].pred;
                int edge = a->rpo_index[p] != BSC_NONE;
                if (edge) { edge = 0; for (uint32_t s = 0; s < c->b[p].nsucc; ++s) if (c->b[p].succ[s] == b) edge = 1; }
                if (!edge) phi->in[k] = phi->in[--phi->count]; else ++k;
            }
        }
}

static int in_loop(const Ana *a, uint32_t block, uint32_t header)
{
    for (uint32_t l = a->loop[block]; l != BSC_NONE; ) {
        if (l == header) return 1;
        l = a->parent[l];
    }
    return 0;
}

/* Loops: single exit (clone return blocks), dedicated continue and merge blocks, split headers. */
static int shape_loops(BscCfg *c, Ana *a)
{
    uint8_t *done = calloc(1, 1);
    uint32_t done_n = 0, rounds = 0;
    int ok = 1;
    for (;;) {
        if (!analyze(c, a)) { ok = 0; break; }
        if (a->irreducible) { ok = cfg_fail(c, "irreducible control flow"); break; }
        if (done_n < c->count) {
            uint8_t *p = realloc(done, c->count);
            if (!p) { ok = 0; break; }
            memset(p + done_n, 0, c->count - done_n);
            done = p;
            done_n = c->count;
        }
        /* innermost first: the last unshaped header in RPO has no unshaped loop inside it (an inner loop that
         * breaks out of several levels is then dispatched before the outer loops see its exits) */
        uint32_t h = BSC_NONE;
        for (uint32_t i = a->rpo_count; i-- > 0; )
            if (a->is_header[a->rpo[i]] && !done[a->rpo[i]]) { h = a->rpo[i]; break; }
        if (h == BSC_NONE) break;
        if (++rounds > 4096) { ok = cfg_fail(c, "loop shaping does not converge"); break; }
        /* exits */
        uint32_t exits = 0, ex_u[512], ex_v[512];
        for (uint32_t i = 0; i < a->rpo_count; ++i) {
            const uint32_t u = a->rpo[i];
            if (!in_loop(a, u, h)) continue;
            for (uint32_t k = 0; k < c->b[u].nsucc; ++k) {
                uint32_t v = c->b[u].succ[k];
                if (in_loop(a, v, h)) continue;
                uint32_t uu = u;
                /* a split edge of an earlier exit dispatch: the exit is the forwarding block's edge (the forwarding
                 * block becomes part of the loop construct) */
                if (c->b[v].src == BSC_NONE && c->b[v].term == BSC_T_BRANCH && c->b[v].nsucc == 1 && !c->b[v].nphi &&
                    a->npreds[v] == 1 && !c->b[v].is_loop_merge) { uu = v; v = c->b[v].succ[0]; }
                int dup = 0;
                for (uint32_t j = 0; j < exits; ++j) if (ex_u[j] == uu && ex_v[j] == v) dup = 1;
                if (dup) continue;
                if (exits == 512) { ok = cfg_fail(c, "too many loop exits"); break; }
                ex_u[exits] = uu; ex_v[exits++] = v;
            }
        }
        if (!ok) break;
        uint32_t targets[512], ntargets = 0;
        for (uint32_t j = 0; j < exits; ++j) {
            int dup = 0;
            for (uint32_t t = 0; t < ntargets; ++t) if (targets[t] == ex_v[j]) dup = 1;
            if (!dup) targets[ntargets++] = ex_v[j];
        }
        if (cfg_trace()) {
            fprintf(stderr, "loop %u: %u exits, %u targets:", h, exits, ntargets);
            for (uint32_t j = 0; j < exits; ++j) fprintf(stderr, " %u->%u", ex_u[j], ex_v[j]);
            fprintf(stderr, " (%u blocks)\n", c->count);
        }
        if (ntargets > 1) {
            /* keep one target (prefer a non-terminal one, else the most used); clone terminal others per edge */
            uint32_t keep = BSC_NONE, best = 0;
            for (uint32_t t = 0; t < ntargets; ++t)
                if (!is_terminal(c, targets[t])) { if (keep != BSC_NONE) { keep = BSC_NONE; best = 1u << 31; break; } keep = targets[t]; }
            if (best == (1u << 31)) {
                /* several real exits: one dispatch block (outside the loop) selects the target */
                if (dispatch(c, ex_u, ex_v, exits, NULL, 0, BSC_NONE) == BSC_NONE) { ok = cfg_fail(c, "out of memory"); break; }
                continue;
            }
            if (keep == BSC_NONE) {
                for (uint32_t t = 0; t < ntargets; ++t) {
                    uint32_t uses = 0;
                    for (uint32_t j = 0; j < exits; ++j) uses += ex_v[j] == targets[t];
                    if (uses > best) { best = uses; keep = targets[t]; }
                }
            }
            for (uint32_t j = 0; j < exits; ++j)
                if (ex_v[j] != keep && !clone_for_edge(c, ex_u[j], ex_v[j])) { ok = cfg_fail(c, "out of memory"); break; }
            if (!ok) break;
            continue;                                        /* re-analyze */
        }
        /* continue block: every back edge */
        uint32_t latches[512], nl = 0;
        for (uint32_t j = 0; j < a->npreds[h]; ++j)
            if (dominates(a, h, a->preds[h][j]) && nl < 512) latches[nl++] = a->preds[h][j];
        const uint32_t cont = redirect(c, latches, nl, h);
        if (cont == BSC_NONE) { ok = cfg_fail(c, "out of memory"); break; }
        c->b[cont].is_continue = 1;
        /* merge block: every exit edge */
        uint32_t merge;
        if (ntargets == 1) {
            uint32_t from[512], nf = 0;
            for (uint32_t j = 0; j < exits; ++j) {
                int dup = 0;
                for (uint32_t k = 0; k < nf; ++k) if (from[k] == ex_u[j]) dup = 1;
                if (!dup) from[nf++] = ex_u[j];
            }
            merge = redirect(c, from, nf, targets[0]);
        } else {
            merge = add_block(c);                            /* never left: unreachable merge */
            if (merge != BSC_NONE) c->b[merge].term = BSC_T_UNREACHABLE;
        }
        if (merge == BSC_NONE) { ok = cfg_fail(c, "out of memory"); break; }
        c->b[merge].is_loop_merge = 1;
        /* split the header: phis stay, the rest moves to a new body block */
        const uint32_t body = add_block(c);
        if (body == BSC_NONE) { ok = cfg_fail(c, "out of memory"); break; }
        BscCBlock *hb = &c->b[h], *bb = &c->b[body];
        bb->src = hb->src;
        bb->body = hb->body;
        bb->clone = hb->clone;
        bb->term = hb->term;
        bb->term_inst = hb->term_inst;
        bb->succ = hb->succ;
        bb->nsucc = hb->nsucc;
        hb->body = 0;
        hb->term = BSC_T_BRANCH;
        hb->term_inst = BSC_NONE;
        if (!set_succ(c, h, &body, 1)) { ok = 0; break; }
        for (uint32_t k = 0; k < c->b[body].nsucc; ++k) {
            BscCBlock *s = &c->b[c->b[body].succ[k]];
            for (uint32_t pi = 0; pi < s->nphi; ++pi)
                for (uint32_t e = 0; e < s->phis[pi].count; ++e)
                    if (s->phis[pi].in[e].pred == h) s->phis[pi].in[e].pred = body;
        }
        c->b[h].merge_kind = BSC_MERGE_LOOP;
        c->b[h].merge = merge;
        c->b[h].cont = cont;
        c->b[cont].loop = h;
        c->b[merge].loop = h;
        if (done_n < c->count) {
            uint8_t *p = realloc(done, c->count);
            if (!p) { ok = 0; break; }
            memset(p + done_n, 0, c->count - done_n);
            done = p;
            done_n = c->count;
        }
        done[h] = 1;
    }
    free(done);
    return ok;
}

/* x is in the selection construct of b (merge m, BSC_NONE: none) inside a loop with continue/merge lc/lm */
static int in_region(const Ana *a, uint32_t b, uint32_t m, uint32_t lc, uint32_t lm, uint32_t x)
{
    if (!dominates(a, b, x)) return 0;
    if (m != BSC_NONE && a->rpo_index[m] != BSC_NONE && dominates(a, m, x)) return 0;
    if (lc != BSC_NONE && dominates(a, lc, x)) return 0;
    if (lm != BSC_NONE && dominates(a, lm, x)) return 0;
    return 1;
}

static int claimed(const BscCfg *c, const uint8_t *taken, uint32_t b)
{
    return taken[b] || c->b[b].is_continue || c->b[b].is_loop_merge;
}

uint32_t bsc_cfg_alias(const BscCfg *c, uint32_t block, uint32_t vid)
{
    for (uint32_t i = 0; i < c->nalias; ++i) if (c->alias[i].block == block && c->alias[i].value == vid) return c->alias[i].repl;
    return BSC_NONE;
}
static int alias_add(BscCfg *c, uint32_t block, uint32_t value)
{
    if (c->nalias == c->alias_cap) {
        const uint32_t cap = c->alias_cap ? c->alias_cap * 2 : 64;
        struct BscRename *n = bsc_alloc(c->arena, cap * sizeof(*n));
        if (!n) return 0;
        if (c->nalias) memcpy(n, c->alias, c->nalias * sizeof(*n));
        c->alias = n; c->alias_cap = cap;
    }
    c->alias[c->nalias++] = (struct BscRename){ block, value, c->syn_next++ };
    return 1;
}

/* Tail duplication: the blocks reachable from `t` before the point where all its paths rejoin (ipdom), when small and
 * cloneable. Returns the count (0: none / too large). */
static uint32_t tail_region(const BscCfg *c, const Ana *a, uint32_t t, uint32_t lcont, uint32_t lmerge, uint32_t *out,
                            uint32_t max)
{
    const BscFunction *f = c->f;
    const uint32_t stop = a->ipdom[t];
    uint32_t n = 0, insts = 0, sp = 0, stk[64];
    out[n++] = t; stk[sp++] = t;
    while (sp) {
        const uint32_t u = stk[--sp];
        const BscCBlock *x = &c->b[u];
        if (x->src == BSC_NONE || !x->body || x->clone || x->merge_kind == BSC_MERGE_LOOP || x->is_continue ||
            x->is_loop_merge || a->is_header[u])
            return 0;
        const BscBlock *db = &f->blocks[x->src];
        insts += db->count;
        if (insts > 96) return 0;
        /* struct, handle and pointer values must not be used outside their block (clones cannot reroute them) */
        for (uint32_t k = 0; k < db->count; ++k) {
            const BscInst *in = &f->insts[db->first + k];
            if (in->value == BSC_NONE) continue;
            const BscValue *v = bsc_value(c->m, f, in->value);
            const BscType *ty = v && v->type < c->m->type_count ? &c->m->types[v->type] : NULL;
            if (!ty || (ty->kind != BSC_TY_STRUCT && ty->kind != BSC_TY_POINTER)) continue;
            for (uint32_t j = 0; j < f->inst_count; ++j) {
                const BscInst *u2 = &f->insts[j];
                if (u2->block == x->src) continue;
                for (uint32_t o = 0; o < u2->count; ++o) if (u2->ops[o] == in->value) return 0;
            }
        }
        for (uint32_t k = 0; k < x->nsucc; ++k) {
            const uint32_t v = x->succ[k];
            if (v == stop || v == lcont || v == lmerge || is_back_edge(c, a, u, v)) continue;
            int seen = 0;
            for (uint32_t i = 0; i < n; ++i) if (out[i] == v) seen = 1;
            if (seen) continue;
            if (n == max || sp == 64) return 0;
            out[n++] = v; stk[sp++] = v;
        }
    }
    return n;
}

/* Clones `region` (count n) for the edges into it from blocks dominated by `from_hdr` (the construct taking the copy):
 * clones point to clones inside the region and to the original targets outside (whose phis get the clones as
 * predecessors). Every DXIL value defined in a clone gets an alias (repair_ssa routes uses through phis). */
static int clone_region(BscCfg *c, const Ana *a, const uint32_t *region, uint32_t n, uint32_t from_hdr)
{
    uint32_t *map = malloc(n * sizeof(uint32_t));
    if (!map) return 0;
    for (uint32_t i = 0; i < n; ++i) {
        map[i] = add_block(c);
        if (map[i] == BSC_NONE) { free(map); return 0; }
    }
    #define CMAP(x) ({ uint32_t _r = BSC_NONE; for (uint32_t _i = 0; _i < n; ++_i) if (region[_i] == (x)) _r = map[_i]; _r; })
    /* entry edges: preds of region blocks that are dominated by from_hdr and not in the region */
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t ob = region[i], nb = map[i];
        BscCBlock *dst = &c->b[nb];
        const BscCBlock *src = &c->b[ob];
        dst->src = src->src; dst->clone = 1; dst->body = src->body;
        dst->term = src->term; dst->term_inst = src->term_inst;
        dst->nsucc = src->nsucc;
        dst->succ = bsc_alloc(c->arena, (src->nsucc ? src->nsucc : 1) * sizeof(uint32_t));
        if (!dst->succ) { free(map); return 0; }
        for (uint32_t k = 0; k < src->nsucc; ++k) {
            const uint32_t s2 = c->b[ob].succ[k], cm = CMAP(s2);
            c->b[nb].succ[k] = cm != BSC_NONE ? cm : s2;
        }
    }
    /* phis of the clones: incoming from cloned preds (inside) and from the entry preds (moved from the original) */
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t ob = region[i], nb = map[i];
        for (uint32_t pi = 0; pi < c->b[ob].nphi; ++pi) {
            if (!add_phi(c, nb, c->b[ob].phis[pi].result, c->b[ob].phis[pi].type)) { free(map); return 0; }
            BscPhi *np = &c->b[nb].phis[c->b[nb].nphi - 1];
            const BscPhi *op = &c->b[ob].phis[pi];
            for (uint32_t k = 0; k < op->count; ++k) {
                const uint32_t pr = op->in[k].pred, cp = CMAP(pr);
                if (cp != BSC_NONE) { if (!phi_add_in(np, op->in[k].value, cp)) { free(map); return 0; } }
                else if (a->rpo_index[pr] != BSC_NONE && dominates(a, from_hdr, pr)) {
                    if (!phi_add_in(np, op->in[k].value, pr)) { free(map); return 0; }
                }
            }
        }
    }
    /* redirect the entry edges and drop them from the originals' phis */
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t ob = region[i];
        for (uint32_t j = 0; j < a->npreds[ob]; ++j) {
            const uint32_t pr = a->preds[ob][j];
            if (CMAP(pr) != BSC_NONE || a->rpo_index[pr] == BSC_NONE || !dominates(a, from_hdr, pr)) continue;
            int in_r = 0;
            for (uint32_t q = 0; q < n; ++q) if (region[q] == pr) in_r = 1;
            if (in_r) continue;
            for (uint32_t k = 0; k < c->b[pr].nsucc; ++k) if (c->b[pr].succ[k] == ob) c->b[pr].succ[k] = map[i];
            for (uint32_t pi = 0; pi < c->b[ob].nphi; ++pi) phi_remove_pred(&c->b[ob].phis[pi], pr);
        }
    }
    /* successors outside the region: the clones are new predecessors (same incoming value as from the original) */
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t ob = region[i], nb = map[i];
        for (uint32_t k = 0; k < c->b[nb].nsucc; ++k) {
            const uint32_t s2 = c->b[nb].succ[k];
            if (CMAP(s2) != BSC_NONE) continue;
            int dup = 0;
            for (uint32_t q = 0; q < k; ++q) if (c->b[nb].succ[q] == s2) dup = 1;
            if (dup) continue;
            for (uint32_t pi = 0; pi < c->b[s2].nphi; ++pi) {
                uint32_t val = BSC_NONE;
                for (uint32_t q = 0; q < c->b[s2].phis[pi].count; ++q)
                    if (c->b[s2].phis[pi].in[q].pred == ob) val = c->b[s2].phis[pi].in[q].value;
                if (val != BSC_NONE && !phi_add_in(&c->b[s2].phis[pi], val, nb)) { free(map); return 0; }
            }
        }
    }
    /* aliases for every DXIL value a clone defines */
    for (uint32_t i = 0; i < n; ++i) {
        const BscCBlock *x = &c->b[map[i]];
        if (x->src == BSC_NONE) continue;
        const BscBlock *db = &c->f->blocks[x->src];
        for (uint32_t k = 0; k < db->count; ++k) {
            const BscInst *in = &c->f->insts[db->first + k];
            if (in->value != BSC_NONE && !alias_add(c, map[i], in->value)) { free(map); return 0; }
        }
    }
    #undef CMAP
    free(map);
    return 1;
}

/* Selection merges for every conditional branch and switch. */
static int shape_selections(BscCfg *c, Ana *a)
{
    uint8_t *done = NULL, *taken = NULL;
    uint32_t cap = 0, hoists = 0, npinned = 0, dups = 0, tail[16], tn = 0;
    static __thread uint32_t pinned[8192];
    int ok = 1;
    uint64_t shape = 0;
    int guard = 0;
    for (; guard < 100000; ++guard) {
        {   /* The analysis depends only on the graph's shape (blocks, edges, loop marks). Most steps only record a
             * merge, so it is redone only when the shape changed: a 1,400-block UE5 shader went through 50,000
             * analyses (17 s) before. */
            uint64_t hsh = 1469598103934665603ull ^ c->count;
            hsh = (hsh ^ c->entry) * 1099511628211ull;
            for (uint32_t i = 0; i < c->count; ++i) {
                const BscCBlock *x = &c->b[i];
                hsh = (hsh ^ x->nsucc ^ ((uint64_t)x->is_continue << 20) ^ ((uint64_t)x->loop << 24)) * 1099511628211ull;
                for (uint32_t k = 0; k < x->nsucc; ++k) hsh = (hsh ^ x->succ[k]) * 1099511628211ull;
            }
            if (!hsh) hsh = 1;
            if (hsh == shape) goto analyzed;
            shape = hsh;
        }
        if (!analyze(c, a)) { ok = 0; break; }
        {   /* a rewrite must never make a cycle (it would come back here forever) */
            uint32_t cyc = BSC_NONE;
            for (uint32_t i = 0; i < a->rpo_count && cyc == BSC_NONE; ++i)
                if (a->is_header[a->rpo[i]] && c->b[a->rpo[i]].merge_kind != BSC_MERGE_LOOP) cyc = a->rpo[i];
            if (cyc != BSC_NONE && cfg_trace()) {   /* print one cycle through cyc */
                uint32_t *par = malloc(c->count * sizeof(uint32_t)), *stk = malloc(c->count * sizeof(uint32_t)), sp = 0;
                for (uint32_t i = 0; i < c->count; ++i) par[i] = BSC_NONE;
                stk[sp++] = cyc; par[cyc] = cyc;
                uint32_t hit = BSC_NONE;
                while (sp && hit == BSC_NONE) {
                    const uint32_t u = stk[--sp];
                    for (uint32_t k = 0; k < c->b[u].nsucc; ++k) {
                        const uint32_t v = c->b[u].succ[k];
                        if (v == cyc) { hit = u; break; }
                        if (par[v] == BSC_NONE) { par[v] = u; stk[sp++] = v; }
                    }
                }
                fprintf(stderr, "cycle:");
                for (uint32_t u = hit; u != BSC_NONE && u != cyc; u = par[u]) fprintf(stderr, " %u", u);
                fprintf(stderr, " %u\n", cyc);
                free(par); free(stk);
            }
            if (cyc != BSC_NONE) { ok = cfg_fail(c, "restructuring made a cycle at %u", cyc); break; }
        }
analyzed:
        if (cap < c->count + 1) {
            uint8_t *d = realloc(done, c->count + 64), *t = realloc(taken, c->count + 64);
            if (!d || !t) { free(d ? d : done); free(t ? t : taken); return cfg_fail(c, "out of memory"); }
            memset(d + cap, 0, c->count + 64 - cap);
            memset(t + cap, 0, c->count + 64 - cap);
            done = d; taken = t; cap = c->count + 64;
        }
        for (uint32_t b = 0; b < c->count; ++b)
            if (c->b[b].merge_kind == BSC_MERGE_LOOP) { taken[c->b[b].merge] = 1; }
        uint32_t b = BSC_NONE;
        for (uint32_t i = 0; i < a->rpo_count; ++i) {
            const uint32_t x = a->rpo[i];
            if (!done[x] && (c->b[x].term == BSC_T_COND || c->b[x].term == BSC_T_SWITCH)) { b = x; break; }
        }
        if (b == BSC_NONE) break;
        done[b] = 1;
        if (cfg_trace()) { char t[64]; snprintf(t, sizeof(t), "selection %u (ipdom %u)", b, a->ipdom[b]); cfg_dump(c, t); }
        const uint32_t h = a->loop[b];
        const uint32_t lcont = h != BSC_NONE ? c->b[h].cont : BSC_NONE, lmerge = h != BSC_NONE ? c->b[h].merge : BSC_NONE;
        uint32_t normal[256], nn = 0, nonterm = BSC_NONE, nonterm_count = 0;
        for (uint32_t k = 0; k < c->b[b].nsucc; ++k) {
            const uint32_t t = c->b[b].succ[k];
            if (t == lcont || t == lmerge) continue;
            /* an empty pad that only forwards to the loop's merge or continue block (loop shaping puts one on each
             * exit edge) is still a break/continue: `if (x) break;` keeps its other arm as the merge */
            if (h != BSC_NONE && c->b[t].src == BSC_NONE && c->b[t].term == BSC_T_BRANCH && c->b[t].nsucc == 1 &&
                (c->b[t].succ[0] == lmerge || c->b[t].succ[0] == lcont) && !getenv("BSC_CFG_NOPAD"))
                continue;
            int dup = 0;
            for (uint32_t j = 0; j < nn; ++j) if (normal[j] == t) dup = 1;
            if (dup || nn == 256) continue;
            normal[nn++] = t;
            if (!is_terminal(c, t)) { nonterm = t; ++nonterm_count; }
        }
        if (c->b[b].term == BSC_T_COND && nn == 0) continue;     /* break/continue only */
        uint32_t m = a->ipdom[b];
        const int valid = m != BSC_NONE && m != c->count && m != lcont && m != lmerge &&
                          (h == BSC_NONE || in_loop(a, m, h)) && a->rpo_index[m] != BSC_NONE;
        if (!valid) {
            if (c->b[b].term == BSC_T_COND && nonterm_count == 1) m = nonterm;
            else if (c->b[b].term == BSC_T_COND && nn == 1) m = normal[0];
            else m = BSC_NONE;
        }
        if (m != BSC_NONE) {   /* nested: the merge cannot lie past the merge of the construct holding b */
            for (uint32_t v = a->idom[b]; v != BSC_NONE; v = a->idom[v]) {
                if (c->b[v].merge_kind == BSC_MERGE_LOOP || a->loop[v] != h) break;   /* not past b's loop */
                if (c->b[v].merge_kind == BSC_MERGE_SELECTION) {
                    const uint32_t em = c->b[v].merge;
                    if (a->rpo_index[em] != BSC_NONE && !dominates(a, em, b)) {   /* b is inside v's construct */
                        /* past the enclosing merge: dominated by it, or reachable from it (a hoisted merge in front
                         * of a block that also has other predecessors) */
                        if (m == em || dominates(a, em, m)) m = em;
                        else if (fwd_reaches(c, a, em, m)) {   /* a hoisted merge in front of a join */
                            if (cfg_trace()) fprintf(stderr, "  clamp %u: merge %u lies past enclosing merge %u (header %u)\n", b, m, em, v);
                            m = em;
                        }
                        break;
                    }
                }
                if (a->idom[v] == v) break;
            }
        }
        {   /* Edges leaving the construct for anything but its merge (or a break/continue of the innermost loop).
             *  - the target post-dominates the merge (a break out of nested selections to an outer merge): a dispatch
             *    block becomes this construct's merge and branches on to the original targets;
             *  - otherwise the target is a block shared by arms of an enclosing construct (LLVM tail merging): every
             *    edge into it goes through a dispatch block that becomes the merge of the nearest construct holding
             *    both, then all selections are redone. */
            uint32_t ex = BSC_NONE, et0 = BSC_NONE;
            int cloned = 0;
            const int m_ok = m != BSC_NONE;
            for (uint32_t i = 0; i < a->rpo_count && ex == BSC_NONE && !cloned; ++i) {
                const uint32_t x = a->rpo[i];
                if (!in_region(a, b, m, lcont, lmerge, x)) continue;
                for (uint32_t k = 0; k < c->b[x].nsucc; ++k) {
                    const uint32_t t = c->b[x].succ[k];
                    if (t == m || t == lcont || t == lmerge) continue;
                    if (dominates(a, b, t)) continue;
                    if (is_terminal(c, t) && c->b[t].src != BSC_NONE) {   /* shared return: a copy per edge */
                        if (!clone_for_edge(c, x, t)) return cfg_fail(c, "out of memory");
                        cloned = 1;
                        break;
                    }
                    ex = x; et0 = t;
                    break;
                }
            }
            if (cloned) { done[b] = 0; continue; }
            if (ex != BSC_NONE) {
                if (cfg_trace()) fprintf(stderr, "escape %u->%u from construct %u (merge %d, loop %d cont %d lmerge %d)\n", ex, et0, b,
                                         m_ok ? (int)m : -1, (int)h, (int)lcont, (int)lmerge);
                {   /* a break past the enclosing selection's merge: routed through that merge, made a dispatch */
                    uint32_t hv = BSC_NONE, em = BSC_NONE;
                    for (uint32_t v = a->idom[b]; v != BSC_NONE; v = a->idom[v]) {
                        if (c->b[v].merge_kind == BSC_MERGE_LOOP || a->loop[v] != h) break;
                        if (c->b[v].merge_kind == BSC_MERGE_SELECTION) {
                            const uint32_t e2 = c->b[v].merge;
                            if (a->rpo_index[e2] != BSC_NONE && !dominates(a, e2, b)) { hv = v; em = e2; break; }
                        }
                        if (a->idom[v] == v) break;
                    }
                    if (em != BSC_NONE && et0 != em && a->loop[em] == h && a->loop[et0] == h && fwd_reaches(c, a, em, et0)) {
                        uint32_t d = em;
                        if (!is_dispatch(c, em)) {
                            uint32_t mp2[512], nm2 = 0;
                            for (uint32_t j = 0; j < a->npreds[em] && nm2 < 512; ++j)
                                if (dominates(a, hv, a->preds[em][j])) mp2[nm2++] = a->preds[em][j];
                            d = dispatch(c, NULL, NULL, 0, mp2, nm2, em);
                            if (d == BSC_NONE) { ok = cfg_fail(c, "out of memory"); break; }
                            c->b[hv].merge = d;
                        }
                        if (!dispatch_add_edge(c, d, ex, et0)) { ok = cfg_fail(c, "out of memory"); break; }
                        if (cfg_trace()) fprintf(stderr, "  routed %u->%u through enclosing merge %u (header %u)\n", ex, et0, d, hv);
                        done[b] = 0;
                        continue;
                    }
                }
                int post = 0;
                for (uint32_t v = m_ok ? m : b; v != BSC_NONE && v < c->count; v = a->ipdom[v]) {
                    if (v == et0) { post = 1; break; }
                    if (a->ipdom[v] == v) break;
                }
                for (uint32_t v = a->idom[b]; !post && v != BSC_NONE; v = a->idom[v]) {   /* an enclosing merge */
                    if (c->b[v].merge_kind == BSC_MERGE_SELECTION && c->b[v].merge == et0) post = 1;
                    if (a->idom[v] == v) break;
                }
                uint32_t eu[256], et[256], ne = 0, mp[256], nm = 0;
                if (post) {
                    /* every edge from the region to a block outside it that post-dominates the merge */
                    for (uint32_t i = 0; i < a->rpo_count; ++i) {
                        const uint32_t x = a->rpo[i];
                        if (!in_region(a, b, m, lcont, lmerge, x)) continue;
                        for (uint32_t k = 0; k < c->b[x].nsucc; ++k) {
                            const uint32_t t = c->b[x].succ[k];
                            if (t == m || t == lcont || t == lmerge || dominates(a, b, t)) continue;
                            int dup = 0;
                            for (uint32_t j = 0; j < ne; ++j) if (eu[j] == x && et[j] == t) dup = 1;
                            if (dup) continue;
                            if (ne == 256) { ok = cfg_fail(c, "too many construct exits"); break; }
                            eu[ne] = x; et[ne++] = t;
                        }
                        if (!ok) break;
                    }
                    if (!ok) break;
                    if (m_ok)
                        for (uint32_t j = 0; j < a->npreds[m] && nm < 256; ++j)
                            if (dominates(a, b, a->preds[m][j])) mp[nm++] = a->preds[m][j];
                    const uint32_t nb = dispatch(c, eu, et, ne, mp, nm, m_ok ? m : BSC_NONE);
                    if (nb == BSC_NONE) { ok = cfg_fail(c, "out of memory"); break; }
                    if (cfg_trace()) fprintf(stderr, "  break-out dispatch %u (%u edges, %u merge preds)\n", nb, ne, nm);
                    if (nb + 64 > cap) {
                        uint8_t *d = realloc(done, nb + 64), *t = realloc(taken, nb + 64);
                        if (!d || !t) { free(d ? d : done); free(t ? t : taken); return cfg_fail(c, "out of memory"); }
                        memset(d + cap, 0, nb + 64 - cap);
                        memset(t + cap, 0, nb + 64 - cap);
                        done = d; taken = t; cap = nb + 64;
                    }
                    c->b[b].merge_kind = BSC_MERGE_SELECTION;
                    c->b[b].merge = nb;
                    taken[nb] = 1;
                    {   /* kept when selections are redone after a hoist (the dispatch is this construct's exit) */
                        int known = 0;
                        for (uint32_t i = 0; i < npinned; ++i) known |= pinned[i] == b;
                        if (!known) {
                            if (npinned == 8192) { ok = cfg_fail(c, "too many dispatch merges"); break; }
                            pinned[npinned++] = b;
                        }
                    }
                    continue;
                } else if (c->allow_dup && dups < 256 && (tn = tail_region(c, a, et0, lcont, lmerge, tail, 16)) &&
                           clone_region(c, a, tail, tn, b)) {
                    /* a tail shared with other arms (LLVM tail merging): this construct gets its own copy */
                    ++dups;
                    if (cfg_trace()) fprintf(stderr, "  duplicated tail of %u blocks at %u for construct %u\n", tn, et0, b);
                    done[b] = 0;
                    if (c->count + 64 > cap) {
                        uint8_t *d = realloc(done, c->count + 64), *t2 = realloc(taken, c->count + 64);
                        if (!d || !t2) { free(d ? d : done); free(t2 ? t2 : taken); return cfg_fail(c, "out of memory"); }
                        memset(d + cap, 0, c->count + 64 - cap);
                        memset(t2 + cap, 0, c->count + 64 - cap);
                        done = d; taken = t2; cap = c->count + 64;
                    }
                    continue;
                } else {
                    /* the nearest enclosing selection whose region (before its merge) holds every edge into et0 */
                    uint32_t hh = intersect(a->idom, a->rpo_index, b, et0);
                    for (;;) {
                        if (c->b[hh].merge_kind != BSC_MERGE_SELECTION) { hh = BSC_NONE; break; }
                        const uint32_t mm = c->b[hh].merge;
                        int inside = a->rpo_index[mm] == BSC_NONE || !dominates(a, mm, et0);
                        for (uint32_t j = 0; inside && j < a->npreds[et0]; ++j)
                            if (a->rpo_index[mm] != BSC_NONE && dominates(a, mm, a->preds[et0][j])) inside = 0;
                        if (inside) break;
                        if (a->idom[hh] == hh || a->idom[hh] == BSC_NONE) { hh = BSC_NONE; break; }
                        hh = a->idom[hh];
                        while (c->b[hh].merge_kind == BSC_MERGE_NONE && a->idom[hh] != hh && a->idom[hh] != BSC_NONE)
                            hh = a->idom[hh];
                    }
                    /* the hoist budget guards against a rewrite that never settles; UE5 shaders with long chains of the
                     * same pattern need hundreds (PBZ: 44 of 6000 shaders stopped at the old limit of 64) */
                    static int hoist_max = -1;
                    if (hoist_max < 0) { const char *v = getenv("BSC_CFG_HOIST_MAX"); hoist_max = v ? atoi(v) : 4096; }
                    if (hh == BSC_NONE || ++hoists > (uint32_t)hoist_max) {
                        ok = cfg_fail(c, "branch %u->%u leaves its construct", ex, et0); break;
                    }
                    const uint32_t mh = c->b[hh].merge;
                    const int mh_ok = a->rpo_index[mh] != BSC_NONE;
                    if (mh_ok && (dominates(a, mh, et0) || fwd_reaches(c, a, mh, et0))) { ok = cfg_fail(c, "branch %u->%u passes a merge", ex, et0); break; }
                    for (uint32_t j = 0; j < a->npreds[et0] && ne < 256; ++j) { eu[ne] = a->preds[et0][j]; et[ne++] = et0; }
                    /* blocks reached from the target before the merge keep their edges to the merge (else: a cycle) */
                    uint8_t *reach = calloc(c->count, 1);
                    uint32_t *stk = malloc(c->count * sizeof(uint32_t)), sp = 0;
                    if (!reach || !stk) { free(reach); free(stk); return cfg_fail(c, "out of memory"); }
                    reach[et0] = 1; stk[sp++] = et0;
                    while (sp) {
                        const uint32_t u = stk[--sp];
                        for (uint32_t k = 0; k < c->b[u].nsucc; ++k) {
                            const uint32_t v = c->b[u].succ[k];
                            if (reach[v] || (mh_ok && v == mh) || !dominates(a, hh, v) || is_back_edge(c, a, u, v)) continue;
                            reach[v] = 1; stk[sp++] = v;
                        }
                    }
                    if (mh_ok)
                        for (uint32_t j = 0; j < a->npreds[mh] && nm < 256; ++j)
                            if (dominates(a, hh, a->preds[mh][j]) && !reach[a->preds[mh][j]])
                                mp[nm++] = a->preds[mh][j];
                    free(reach); free(stk);
                    const uint32_t q = dispatch(c, eu, et, ne, mp, nm, mh_ok ? mh : BSC_NONE);
                    if (q == BSC_NONE) { ok = cfg_fail(c, "out of memory"); break; }
                    if (cfg_trace()) fprintf(stderr, "  hoisted dispatch %u at %u (old merge %d, %u edges, %u merge preds)\n", q, hh,
                                             mh_ok ? (int)mh : -1, ne, nm);
                    /* redo every other selection on the new graph (earlier merge blocks stay as plain blocks); the
                     * dispatch block is the merge of hh from now on */
                    c->b[hh].merge = q;
                    int known = 0;
                    for (uint32_t i = 0; i < npinned; ++i) known |= pinned[i] == hh;
                    if (!known) {
                        if (npinned == 8192) { ok = cfg_fail(c, "too many hoisted merges"); break; }
                        pinned[npinned++] = hh;
                    }
                    /* Only the selections inside hh's construct see the rewrite (every redirected edge starts at a
                     * block hh dominates), so only those are redone. Redoing all of them made the step count
                     * selections x hoists: 44 PBZ shaders ran out of steps, after ~8 s each. BSC_CFG_FULL_RESET=1
                     * restores that. */
                    static int full_reset = -1;
                    if (full_reset < 0) full_reset = getenv("BSC_CFG_FULL_RESET") != NULL;
                    const uint32_t old_count = a->n;
                    for (uint32_t x = 0; x < c->count; ++x) {
                        int pin = 0;
                        for (uint32_t i = 0; i < npinned; ++i) pin |= pinned[i] == x;
                        if (pin || c->b[x].merge_kind != BSC_MERGE_SELECTION) continue;
                        if (!full_reset && x < old_count && a->rpo_index[x] != BSC_NONE && !dominates(a, hh, x)) continue;
                        c->b[x].merge_kind = BSC_MERGE_NONE; c->b[x].merge = 0;
                        if (x < cap) done[x] = 0;
                    }
                    if (q + 64 > cap) {
                        uint8_t *d = realloc(done, q + 64), *t = realloc(taken, q + 64);
                        if (!d || !t) { free(d ? d : done); free(t ? t : taken); return cfg_fail(c, "out of memory"); }
                        memset(d + cap, 0, q + 64 - cap);
                        done = d; taken = t; cap = q + 64;
                    }
                    if (full_reset) memset(done, 0, cap);
                    else
                        for (uint32_t x = 0; x < c->count && x < cap; ++x)   /* undecided blocks in hh's construct */
                            if (c->b[x].merge_kind != BSC_MERGE_SELECTION &&
                                (x >= old_count || a->rpo_index[x] == BSC_NONE || dominates(a, hh, x))) done[x] = 0;
                    memset(taken, 0, cap);
                    for (uint32_t x = 0; x < c->count; ++x)    /* merges kept so far stay */
                        if (c->b[x].merge_kind == BSC_MERGE_SELECTION) { done[x] = 1; taken[c->b[x].merge] = 1; }
                    continue;
                }
            }
        }
        if (c->b[b].term == BSC_T_SWITCH) {
            /* A case construct is the blocks its case target dominates. A block of the switch that no case target
             * dominates (code shared by several cases), or a case target also entered from other cases, breaks the
             * case rules: every edge into such a block goes through a dispatch block that becomes the switch's merge
             * and branches on to it (and to the old merge). */
            uint32_t eu[256], et[256], ne = 0, mp[256], nm = 0;
            int over = 0;
            for (uint32_t i = 0; i < a->rpo_count && !over; ++i) {
                const uint32_t u = a->rpo[i];
                if (u == b || a->idom[u] != b || !in_region(a, b, m, lcont, lmerge, u)) continue;
                int is_case = 0, clean = 1;
                for (uint32_t k = 0; k < c->b[b].nsucc; ++k) is_case |= c->b[b].succ[k] == u;
                for (uint32_t j = 0; j < a->npreds[u]; ++j) clean &= a->preds[u][j] == b;
                if (is_case && clean) continue;
                for (uint32_t j = 0; j < a->npreds[u]; ++j) {
                    const uint32_t p = a->preds[u][j];
                    if (is_back_edge(c, a, p, u) || (p != b && !in_region(a, b, m, lcont, lmerge, p))) continue;
                    if (m != BSC_NONE && a->rpo_index[m] != BSC_NONE && fwd_reaches(c, a, m, p)) continue;
                    if (ne == 256) { over = 1; break; }
                    eu[ne] = p; et[ne++] = u;
                }
            }
            if (over) { ok = cfg_fail(c, "switch %u: too many shared case blocks", b); break; }
            if (ne) {   /* edges from blocks reached from a routed block stay direct (else: a cycle through the dispatch) */
                uint8_t *reach = calloc(c->count, 1);
                uint32_t *stk = malloc(c->count * sizeof(uint32_t)), sp = 0;
                if (!reach || !stk) { free(reach); free(stk); return cfg_fail(c, "out of memory"); }
                for (uint32_t i = 0; i < ne; ++i) if (!reach[et[i]]) { reach[et[i]] = 1; stk[sp++] = et[i]; }
                while (sp) {
                    const uint32_t u = stk[--sp];
                    for (uint32_t k = 0; k < c->b[u].nsucc; ++k) {
                        const uint32_t v = c->b[u].succ[k];
                        if (reach[v] || v == m || is_back_edge(c, a, u, v)) continue;
                        reach[v] = 1; stk[sp++] = v;
                    }
                }
                uint32_t kept = 0;
                for (uint32_t i = 0; i < ne; ++i) if (!reach[eu[i]]) { eu[kept] = eu[i]; et[kept++] = et[i]; }
                ne = kept;
                free(reach); free(stk);
            }
            if (ne) {
                const int m_ok = m != BSC_NONE && a->rpo_index[m] != BSC_NONE;
                if (m_ok) {
                    /* merge predecessors reached from a routed block keep their edge (else: a cycle through the
                     * dispatch) */
                    uint8_t *reach = calloc(c->count, 1);
                    uint32_t *stk = malloc(c->count * sizeof(uint32_t)), sp = 0;
                    if (!reach || !stk) { free(reach); free(stk); return cfg_fail(c, "out of memory"); }
                    for (uint32_t i = 0; i < ne; ++i) if (!reach[et[i]]) { reach[et[i]] = 1; stk[sp++] = et[i]; }
                    while (sp) {
                        const uint32_t u = stk[--sp];
                        for (uint32_t k = 0; k < c->b[u].nsucc; ++k) {
                            const uint32_t v = c->b[u].succ[k];
                            if (reach[v] || v == m || is_back_edge(c, a, u, v)) continue;
                            reach[v] = 1; stk[sp++] = v;
                        }
                    }
                    for (uint32_t j = 0; j < a->npreds[m] && nm < 256; ++j)
                        if (dominates(a, b, a->preds[m][j]) && !reach[a->preds[m][j]]) mp[nm++] = a->preds[m][j];
                    free(reach); free(stk);
                }
                const uint32_t nb = dispatch(c, eu, et, ne, mp, nm, m_ok ? m : BSC_NONE);
                if (nb == BSC_NONE) { ok = cfg_fail(c, "out of memory"); break; }
                if (cfg_trace()) fprintf(stderr, "  switch %u: shared case blocks through dispatch %u (%u edges)\n", b, nb, ne);
                if (nb + 64 > cap) {
                    uint8_t *d = realloc(done, nb + 64), *t = realloc(taken, nb + 64);
                    if (!d || !t) { free(d ? d : done); free(t ? t : taken); return cfg_fail(c, "out of memory"); }
                    memset(d + cap, 0, nb + 64 - cap);
                    memset(t + cap, 0, nb + 64 - cap);
                    done = d; taken = t; cap = nb + 64;
                }
                c->b[b].merge_kind = BSC_MERGE_SELECTION;
                c->b[b].merge = nb;
                taken[nb] = 1;
                int known = 0;
                for (uint32_t i = 0; i < npinned; ++i) known |= pinned[i] == b;
                if (!known) {
                    if (npinned == 8192) { ok = cfg_fail(c, "too many dispatch merges"); break; }
                    pinned[npinned++] = b;
                }
                continue;
            }
        }
        if (m == BSC_NONE) {
            m = add_block(c);                               /* no reconvergence: unreachable merge */
            if (m == BSC_NONE) { ok = cfg_fail(c, "out of memory"); break; }
            c->b[m].term = BSC_T_UNREACHABLE;
        } else if (claimed(c, taken, m) || !dominates(a, b, m) || m == b) {
            /* the region's edges into m go to a new merge block */
            uint32_t from[512], nf = 0;
            for (uint32_t j = 0; j < a->npreds[m]; ++j) {
                const uint32_t p = a->preds[m][j];
                if (dominates(a, b, p) && nf < 512) from[nf++] = p;
            }
            if (!nf) { ok = cfg_fail(c, "selection merge not reached from its header"); break; }
            m = redirect(c, from, nf, m);
            if (m == BSC_NONE) { ok = cfg_fail(c, "out of memory"); break; }
        }
        c->b[b].merge_kind = BSC_MERGE_SELECTION;
        c->b[b].merge = m;
        if (m >= cap) {
            uint8_t *d = realloc(done, m + 64), *t = realloc(taken, m + 64);
            if (!d || !t) { free(d ? d : done); free(t ? t : taken); return cfg_fail(c, "out of memory"); }
            memset(d + cap, 0, m + 64 - cap);
            memset(t + cap, 0, m + 64 - cap);
            done = d; taken = t; cap = m + 64;
        }
        taken[m] = 1;
    }
    /* Running out of steps left selections without a merge and the module invalid ("Selection must be structured"):
     * 25 PBZ shaders, once the hoist budget let them get this far. Refuse instead. */
    if (ok && guard == 100000) ok = cfg_fail(c, "selection shaping did not settle");
    free(done);
    free(taken);
    return ok;
}

/* Every edge of a construct must stay in it, leave to its merge, or break/continue the innermost loop. */
static int check_edges(BscCfg *c, Ana *a)
{
    if (!analyze(c, a)) return 0;
    for (uint32_t i = 0; i < a->rpo_count; ++i)        /* rewrites must not have made a cycle */
        if (a->is_header[a->rpo[i]] && c->b[a->rpo[i]].merge_kind != BSC_MERGE_LOOP)
            return cfg_fail(c, "restructuring made a cycle at %u", a->rpo[i]);
    for (uint32_t i = 0; i < a->rpo_count; ++i) {
        const uint32_t b = a->rpo[i];
        if (c->b[b].merge_kind != BSC_MERGE_SELECTION) continue;
        const uint32_t m = c->b[b].merge;
        const uint32_t h = a->loop[b];
        for (uint32_t j = 0; j < a->rpo_count; ++j) {
            const uint32_t x = a->rpo[j];
            if (!in_region(a, b, m, h != BSC_NONE ? c->b[h].cont : BSC_NONE, h != BSC_NONE ? c->b[h].merge : BSC_NONE, x))
                continue;
            for (uint32_t k = 0; k < c->b[x].nsucc; ++k) {
                const uint32_t t = c->b[x].succ[k];
                if (t == m || (dominates(a, b, t) && !(a->rpo_index[m] != BSC_NONE && dominates(a, m, t) && t != m))) continue;
                if (h != BSC_NONE && (t == c->b[h].cont || t == c->b[h].merge)) continue;
                return cfg_fail(c, "edge %u->%u leaves the construct of %u", x, t, b);
            }
        }
        /* switches: a case construct (blocks the case target dominates) branches only within itself, to the merge,
         * to another case (fall-through, one per target) or to the innermost loop's merge / continue */
        if (c->b[b].term != BSC_T_SWITCH) continue;
        const uint32_t lc = h != BSC_NONE ? c->b[h].cont : BSC_NONE, lm = h != BSC_NONE ? c->b[h].merge : BSC_NONE;
        for (uint32_t k = 0; k < c->b[b].nsucc; ++k) {
            const uint32_t t = c->b[b].succ[k];
            if (t == m || t == lc || t == lm) continue;
            uint32_t into = 0;
            for (uint32_t j = 0; j < a->rpo_count; ++j) {
                const uint32_t x = a->rpo[j];
                if (!dominates(a, t, x) || (a->rpo_index[m] != BSC_NONE && dominates(a, m, x))) continue;
                for (uint32_t q = 0; q < c->b[x].nsucc; ++q) {
                    const uint32_t y = c->b[x].succ[q];
                    if (y == m || y == lc || y == lm || is_back_edge(c, a, x, y)) continue;
                    if (dominates(a, t, y) && !(a->rpo_index[m] != BSC_NONE && dominates(a, m, y))) continue;
                    int is_case = 0;
                    for (uint32_t z = 0; z < c->b[b].nsucc; ++z) if (c->b[b].succ[z] == y) is_case = 1;
                    if (!is_case) return cfg_fail(c, "switch %u: case %u branches out of the switch (%u->%u)", b, t, x, y);
                }
            }
            for (uint32_t j = 0; j < a->npreds[t]; ++j) if (a->preds[t][j] != b) ++into;
            if (into > 1) return cfg_fail(c, "switch %u: case %u entered from %u other cases", b, t, into);
        }
    }
    return 1;
}

/* Every use must be dominated by its definition after the rewrites (a structurizer bug would otherwise make invalid
 * SPIR-V): instruction operands by the block emitting the defining instruction, phi inputs at their predecessor. */
typedef struct SsaMap { uint32_t *phi_blk, *body_blk, syn_count; uint32_t *syn_blk; } SsaMap;

static uint32_t ssa_def_block(const BscCfg *c, const SsaMap *sm, uint32_t vid)
{
    if (vid >= BSC_SYN_BASE) {
        if (vid >= BSC_SYN_CONST) return BSC_NONE;                 /* constants, undef */
        return vid - BSC_SYN_BASE < sm->syn_count ? sm->syn_blk[vid - BSC_SYN_BASE] : BSC_NONE;
    }
    const BscValue *v = bsc_value(c->m, c->f, vid);
    if (!v || v->kind != BSC_V_INST || v->inst >= c->f->inst_count) return BSC_NONE;
    const BscInst *in = &c->f->insts[v->inst];
    return in->op == BSC_I_PHI ? sm->phi_blk[in->block] : sm->body_blk[in->block];
}

static int ssa_check_use(BscCfg *c, const Ana *a, const SsaMap *sm, uint32_t vid, uint32_t at, uint32_t user)
{
    const uint32_t d = ssa_def_block(c, sm, vid);
    if (d == BSC_NONE || d == at || dominates(a, d, at)) return 1;
    const BscValue *v = vid < BSC_SYN_BASE ? bsc_value(c->m, c->f, vid) : NULL;
    const BscInst *in = v && v->kind == BSC_V_INST && v->inst < c->f->inst_count ? &c->f->insts[v->inst] : NULL;
    if (in && in->op == BSC_I_CALL && in->count >= 2) {   /* AllocateRayQuery: a function-wide variable */
        const BscValue *opv = bsc_value(c->m, c->f, in->ops[1]);
        if (opv && opv->kind == BSC_V_INT && opv->bits == 178) return 1;
    }
    const BscType *t = v && v->type < c->m->type_count ? &c->m->types[v->type] : NULL;
    return cfg_fail(c, "value %u (block %u) does not dominate its use in block %u (op %d, type kind %d %s)", vid, d, user,
                    in ? in->op : -1, t ? t->kind : -1, t && t->name ? t->name : "");
}

static int ssa_map_build(BscCfg *c, const Ana *a, SsaMap *sm)
{
    const BscFunction *f = c->f;
    memset(sm, 0, sizeof(*sm));
    sm->phi_blk = malloc((f->block_count + 1) * sizeof(uint32_t));
    sm->body_blk = malloc((f->block_count + 1) * sizeof(uint32_t));
    sm->syn_count = c->syn_next - BSC_SYN_BASE;
    sm->syn_blk = malloc((sm->syn_count + 1) * sizeof(uint32_t));
    if (!sm->phi_blk || !sm->body_blk || !sm->syn_blk) {
        free(sm->phi_blk); free(sm->body_blk); free(sm->syn_blk);
        return cfg_fail(c, "out of memory");
    }
    for (uint32_t i = 0; i < f->block_count; ++i) sm->phi_blk[i] = sm->body_blk[i] = BSC_NONE;
    for (uint32_t i = 0; i < sm->syn_count; ++i) sm->syn_blk[i] = BSC_NONE;
    for (uint32_t b = 0; b < c->count; ++b) {
        const BscCBlock *x = &c->b[b];
        if (a->rpo_index[b] == BSC_NONE) continue;
        for (uint32_t p = 0; p < x->nphi; ++p)
            if (x->phis[p].result >= BSC_SYN_BASE && x->phis[p].result < BSC_SYN_CONST &&
                x->phis[p].result - BSC_SYN_BASE < sm->syn_count)
                sm->syn_blk[x->phis[p].result - BSC_SYN_BASE] = b;
        if (x->src == BSC_NONE || x->clone) continue;
        if (x->nphi || !x->body) sm->phi_blk[x->src] = b;
        if (x->body) { sm->body_blk[x->src] = b; if (sm->phi_blk[x->src] == BSC_NONE) sm->phi_blk[x->src] = b; }
    }
    return 1;
}

int bsc_cfg_remat(const BscCfg *c, uint32_t block, uint32_t vid)
{
    for (uint32_t i = 0; i < c->nremat; ++i) if (c->remat[i].block == block && c->remat[i].value == vid) return 1;
    return 0;
}

uint32_t bsc_cfg_rename(const BscCfg *c, uint32_t block, uint32_t vid)
{
    for (uint32_t i = 0; i < c->nren; ++i)
        if (c->ren[i].block == block && c->ren[i].value == vid) return c->ren[i].repl;
    return vid;
}

/* ---- SSA repair ----
 * Restructuring (dispatch / forwarding blocks) can put a join between a definition and a use the definition used to
 * dominate. The use is still only reached on paths through the definition, so the classic on-demand SSA construction
 * (Braun et al.) restores dominance: phis at the joins, undef on paths that never ran the definition. */
typedef struct Repair {
    BscCfg *c;
    const Ana *a;
    uint32_t vid, def, type;
    uint32_t *site, *site_val, nsite;   /* extra definition sites: clone blocks and their alias of vid */
    uint32_t *memo;           /* block -> value at the start of the block (0: not computed) */
    int depth;
} Repair;

static uint32_t repair_start(Repair *r, uint32_t b);
static uint32_t repair_end(Repair *r, uint32_t b)
{
    if (b == r->def) return r->vid;
    for (uint32_t i = 0; i < r->nsite; ++i) if (r->site[i] == b) return r->site_val[i];
    return repair_start(r, b);
}
/* clone blocks defining a copy of vid (tail duplication) */
static void repair_sites(Repair *r, uint32_t vid)
{
    r->nsite = 0;
    const BscCfg *c = r->c;
    for (uint32_t i = 0; i < c->nalias && r->nsite < 256; ++i)
        if (c->alias[i].value == vid) { r->site[r->nsite] = c->alias[i].block; r->site_val[r->nsite++] = c->alias[i].repl; }
}
static uint32_t repair_start(Repair *r, uint32_t b)
{
    if (r->memo[b]) return r->memo[b];
    const Ana *a = r->a;
    BscCfg *c = r->c;
    if (++r->depth > 1500) { cfg_fail(c, "SSA repair too deep"); return BSC_SYN_UNDEF + r->type; }
    uint32_t out;
    if (!a->npreds[b]) {
        out = BSC_SYN_UNDEF + r->type;
    } else if (a->npreds[b] == 1) {
        out = repair_end(r, a->preds[b][0]);
    } else {
        const uint32_t result = c->syn_next++;
        if (!add_phi(c, b, result, r->type)) { cfg_fail(c, "out of memory"); return BSC_SYN_UNDEF + r->type; }
        const uint32_t pi = c->b[b].nphi - 1;
        out = result;
        r->memo[b] = out;                                    /* before the operands: loops come back here */
        for (uint32_t k = 0; k < a->npreds[b]; ++k) {
            const uint32_t p = a->preds[b][k];
            const uint32_t v = repair_end(r, p);
            if (!phi_add_in(&c->b[b].phis[pi], v, p)) { cfg_fail(c, "out of memory"); break; }
        }
    }
    r->memo[b] = out;
    --r->depth;
    return out;
}

static int ren_add(BscCfg *c, uint32_t block, uint32_t value, uint32_t repl)
{
    if (bsc_cfg_rename(c, block, value) != value) return 1;
    if (c->nren == c->ren_cap) {
        const uint32_t cap = c->ren_cap ? c->ren_cap * 2 : 16;
        struct BscRename *n = bsc_alloc(c->arena, cap * sizeof(*n));
        if (!n) return 0;
        if (c->nren) memcpy(n, c->ren, c->nren * sizeof(*n));
        c->ren = n; c->ren_cap = cap;
    }
    c->ren[c->nren++] = (struct BscRename){ block, value, repl };
    return 1;
}

/* a value the repair may route through phis: a DXIL instruction result of a plain (non-aggregate, non-pointer) type
 * defined in exactly one block (not cloned) */
static int repairable(BscCfg *c, const SsaMap *sm, uint32_t vid, uint32_t *def, uint32_t *type)
{
    if (vid >= BSC_SYN_BASE) return 0;
    const BscValue *v = bsc_value(c->m, c->f, vid);
    if (!v || v->kind != BSC_V_INST || v->inst >= c->f->inst_count) return 0;
    const BscInst *in = &c->f->insts[v->inst];
    const BscType *t = v->type < c->m->type_count ? &c->m->types[v->type] : NULL;
    if (!t || t->kind == BSC_TY_POINTER || t->kind == BSC_TY_VOID || t->kind == BSC_TY_ARRAY) return 0;
    /* multi-value results (ResRet, CBufRet, ...) get a phi per component; handles are rematerialized instead */
    if (t->kind == BSC_TY_STRUCT && (!t->name || strstr(t->name, "dx.types.Handle"))) return 0;
    if (bsc_resource_load(c->m, c->f, in, NULL) != BSC_NONE) return 0;   /* (rematerialized like handles) */
    if (in->op == BSC_I_CALL && in->count >= 2) {   /* AllocateRayQuery: the object is a function-wide variable */
        const BscValue *opv = bsc_value(c->m, c->f, in->ops[1]);
        if (opv && opv->kind == BSC_V_INT && opv->bits == 178) return 0;
    }
    *def = in->op == BSC_I_PHI ? sm->phi_blk[in->block] : sm->body_blk[in->block];
    *type = v->type;
    return *def != BSC_NONE;
}

/* handles (createHandle*, annotateHandle) and pointers (GEP, pointer casts) are pure: re-created in the using block */
static int rematerializable(const BscCfg *c, uint32_t vid, const BscInst **def)
{
    if (vid >= BSC_SYN_BASE) return 0;
    const BscValue *v = bsc_value(c->m, c->f, vid);
    if (!v || v->kind != BSC_V_INST || v->inst >= c->f->inst_count) return 0;
    const BscInst *in = &c->f->insts[v->inst];
    const BscType *t = v->type < c->m->type_count ? &c->m->types[v->type] : NULL;
    if (!t) return 0;
    *def = in;
    if (in->op == BSC_I_GEP) return 1;
    if (in->op == BSC_I_CAST && t->kind == BSC_TY_POINTER) return 1;
    if (bsc_resource_load(c->m, c->f, in, NULL) != BSC_NONE) return 1;
    if (in->op == BSC_I_CALL && t->kind == BSC_TY_STRUCT && t->name && strstr(t->name, "dx.types.Handle") && in->count >= 2) {
        const BscValue *opv = bsc_value(c->m, c->f, in->ops[1]);
        const uint64_t op = opv && opv->kind == BSC_V_INT ? opv->bits : 0;
        return op == 57 || op == 216 || op == 217 || op == 218 || op == 160;   /* 160: createHandleForLib */
    }
    return 0;
}
static int remat_add(BscCfg *c, uint32_t block, uint32_t value)
{
    if (bsc_cfg_remat(c, block, value)) return 1;
    if (c->nremat == c->remat_cap) {
        const uint32_t cap = c->remat_cap ? c->remat_cap * 2 : 16;
        struct BscRename *n = bsc_alloc(c->arena, cap * sizeof(*n));
        if (!n) return 0;
        if (c->nremat) memcpy(n, c->remat, c->nremat * sizeof(*n));
        c->remat = n; c->remat_cap = cap;
    }
    c->remat[c->nremat++] = (struct BscRename){ block, value, value };
    return 1;
}

/* a use of `vid` by an instruction in block b: repair it (phis) or rematerialize it there */
static int repair_use(Repair *r, const SsaMap *sm, uint32_t b, uint32_t vid, int depth)
{
    BscCfg *c = r->c;
    const Ana *a = r->a;
    const BscFunction *f = c->f;
    const BscValue *v = vid < BSC_SYN_BASE ? bsc_value(c->m, f, vid) : NULL;
    if (!v || v->kind != BSC_V_INST || v->inst >= f->inst_count) return 1;
    const uint32_t d = ssa_def_block(c, sm, vid);
    if (d == BSC_NONE || d == b || dominates(a, d, b)) return 1;
    uint32_t def, type;
    if (repairable(c, sm, vid, &def, &type)) {
        if (bsc_cfg_rename(c, b, vid) != vid) return 1;
        memset(r->memo, 0, (c->count + 1) * sizeof(uint32_t));
        r->vid = vid; r->def = def; r->type = type; r->depth = 0;
        repair_sites(r, vid);
        const uint32_t v2 = repair_start(r, b);
        return ren_add(c, b, vid, v2) || cfg_fail(c, "out of memory");
    }
    const BscInst *din;
    if (depth > 16 || !rematerializable(c, vid, &din) || bsc_cfg_remat(c, b, vid)) return 1;
    if (!remat_add(c, b, vid)) return cfg_fail(c, "out of memory");
    for (uint32_t k = din->op == BSC_I_CALL ? 2 : 0; k < din->count; ++k)
        if (!repair_use(r, sm, b, din->ops[k], depth + 1)) return 0;
    return 1;
}

static int repair_ssa(BscCfg *c, const Ana *a)
{
    const BscFunction *f = c->f;
    SsaMap sm;
    if (!ssa_map_build(c, a, &sm)) return 0;
    uint32_t sites[256], site_vals[256];
    Repair r = { c, a, 0, 0, 0, sites, site_vals, 0, calloc(c->count + 1, sizeof(uint32_t)), 0 };
    int ok = r.memo != NULL;
    const uint32_t nblocks = c->count;     /* (phis are added to existing blocks only) */
    for (uint32_t i = 0; ok && i < a->rpo_count; ++i) {
        const uint32_t b = a->rpo[i];
        if (b >= nblocks) continue;
        BscCBlock *x = &c->b[b];
        /* phi operands: the value at the end of the predecessor */
        for (uint32_t p = 0; ok && p < x->nphi; ++p)
            for (uint32_t k = 0; ok && k < x->phis[p].count; ++k) {
                const uint32_t vid = x->phis[p].in[k].value, pred = x->phis[p].in[k].pred;
                const uint32_t d = ssa_def_block(c, &sm, vid);
                if (d == BSC_NONE || d == pred || dominates(a, d, pred)) continue;
                uint32_t def, type;
                if (!repairable(c, &sm, vid, &def, &type)) continue;
                memset(r.memo, 0, (c->count + 1) * sizeof(uint32_t));
                r.vid = vid; r.def = def; r.type = type; r.depth = 0;
                repair_sites(&r, vid);
                const uint32_t v = repair_end(&r, pred);
                c->b[b].phis[p].in[k].value = v;
                x = &c->b[b];
            }
        if (!ok || x->src == BSC_NONE || !x->body) continue;
        const BscBlock *db = &f->blocks[x->src];
        for (uint32_t j = 0; ok && j < db->count; ++j) {
            const BscInst *in = &f->insts[db->first + j];
            uint32_t from = 0, to = in->count;
            switch (in->op) {
            case BSC_I_PHI: continue;
            case BSC_I_BR: if (in->count != 3) continue; from = 2; break;
            case BSC_I_SWITCH: to = in->count ? 1 : 0; break;
            case BSC_I_CALL: from = 1; break;
            case BSC_I_EXTRACTVAL: to = in->count ? 1 : 0; break;
            case BSC_I_INSERTVAL: to = in->count < 2 ? in->count : 2; break;
            default: break;
            }
            for (uint32_t k = from; ok && k < to; ++k) {
                const uint32_t vid = in->ops[k];
                const BscValue *v = vid < BSC_SYN_BASE ? bsc_value(c->m, f, vid) : NULL;
                if (!v || v->kind != BSC_V_INST || v->inst >= f->inst_count) continue;
                if (x->clone && f->insts[v->inst].block == x->src) continue;
                ok = repair_use(&r, &sm, b, vid, 0);
                x = &c->b[b];
            }
        }
        if (c->error[0]) ok = 0;
    }
    free(r.memo);
    free(sm.phi_blk); free(sm.body_blk); free(sm.syn_blk);
    return ok;
}

static int verify_ssa(BscCfg *c, const Ana *a)
{
    const BscFunction *f = c->f;
    SsaMap sm;
    if (!ssa_map_build(c, a, &sm)) return 0;
    int ok = 1;
    for (uint32_t i = 0; ok && i < a->rpo_count; ++i) {
        const uint32_t b = a->rpo[i];
        const BscCBlock *x = &c->b[b];
        for (uint32_t p = 0; ok && p < x->nphi; ++p)
            for (uint32_t k = 0; ok && k < x->phis[p].count; ++k)
                ok = ssa_check_use(c, a, &sm, x->phis[p].in[k].value, x->phis[p].in[k].pred, b);
        if (!ok || x->src == BSC_NONE || !x->body) continue;
        const BscBlock *db = &f->blocks[x->src];
        for (uint32_t j = 0; ok && j < db->count; ++j) {
            const BscInst *in = &f->insts[db->first + j];
            uint32_t from = 0, to = in->count;
            switch (in->op) {
            case BSC_I_PHI: continue;
            case BSC_I_BR: if (in->count != 3) continue; from = 2; break;
            case BSC_I_SWITCH: to = in->count ? 1 : 0; break;
            case BSC_I_CALL: from = 1; break;
            case BSC_I_EXTRACTVAL: to = in->count ? 1 : 0; break;
            case BSC_I_INSERTVAL: to = in->count < 2 ? in->count : 2; break;
            default: break;
            }
            for (uint32_t k = from; ok && k < to; ++k) {
                const uint32_t vid = in->ops[k];
                const BscValue *v = vid < BSC_SYN_BASE ? bsc_value(c->m, f, vid) : NULL;
                if (!v || v->kind != BSC_V_INST || v->inst >= f->inst_count) continue;
                if (x->clone && f->insts[v->inst].block == x->src) continue;   /* the clone's own copy */
                if (bsc_cfg_remat(c, b, vid)) continue;          /* re-created here; its operands were repaired */
                ok = ssa_check_use(c, a, &sm, bsc_cfg_rename(c, b, vid), b, b);
            }
        }
    }
    free(sm.phi_blk); free(sm.body_blk); free(sm.syn_blk);
    return ok;
}

/* incoming value of DXIL phi instruction `pi` when control goes from DXIL block `from` to `target` */
static uint32_t flat_phi_in(const BscCfg *c, const BscFunction *f, uint32_t pi, uint32_t from, uint32_t target)
{
    const BscInst *in = &f->insts[pi];
    (void)c;
    if (in->block != target) return BSC_SYN_UNDEF + in->type;
    for (uint32_t e = 0; e + 1 < in->count; e += 2)
        if (in->ops[e + 1] == from) return in->ops[e];
    return BSC_SYN_UNDEF + in->type;
}

/* ---- fallback: the function as a state machine ----
 * When structurizing fails, every DXIL block becomes a case of a switch inside one loop:
 *     H: state = phi(entry, next)      loop header (merge X, continue C); state == EXIT -> X, else -> D
 *     D: switch (state)                one case per DXIL block (selection merge M)
 *     case b: the block's code, then the next state: straight to M, or through edge blocks into the case's own
 *             selection merge (conditional branches / switches)
 *     M: next = phi(...)  -> C -> H    X: return
 * DXIL phis become values carried around the loop (set on the edge into their block, read at its start); every other
 * value used across blocks is reconnected by repair_ssa. Always valid structured control flow. */
#define FLAT_EXIT 1u
#define FLAT_STATE(i) ((i) + 2u)
/* copies for the DXIL phis of `target` when control leaves DXIL block `from` (recorded on cfg block `on`) */
static int flat_copies(BscCfg *c, uint32_t on, uint32_t from, uint32_t target)
{
    const BscFunction *f = c->f;
    const BscBlock *blk = &f->blocks[target];
    uint32_t n = 0;
    for (uint32_t k = 0; k < blk->count; ++k) if (f->insts[blk->first + k].op == BSC_I_PHI) ++n;
    if (!n) return 1;
    struct BscCopy *cp = bsc_alloc(c->arena, n * sizeof(*cp));
    if (!cp) return cfg_fail(c, "out of memory");
    n = 0;
    for (uint32_t k = 0; k < blk->count; ++k) {
        const BscInst *in = &f->insts[blk->first + k];
        if (in->op != BSC_I_PHI) continue;
        cp[n].phi = in->value;
        cp[n].value = flat_phi_in(c, f, blk->first + k, from, target);
        ++n;
    }
    c->b[on].copies = cp;
    c->b[on].ncopies = n;
    return 1;
}
static int build_flat(BscCfg *c)
{
    const BscFunction *f = c->f;
    const uint32_t nb = f->block_count;
    if (c->i32_type == BSC_NONE) return cfg_fail(c, "no i32 type for the state machine");
    if (!nb) return cfg_fail(c, "empty function");
    const uint32_t E = add_block(c), H = add_block(c), D = add_block(c), M = add_block(c), C = add_block(c), X = add_block(c);
    if (X == BSC_NONE) return cfg_fail(c, "out of memory");
    uint32_t *cs = bsc_alloc(c->arena, nb * sizeof(uint32_t));
    if (!cs) return cfg_fail(c, "out of memory");
    for (uint32_t i = 0; i < nb; ++i) {
        cs[i] = add_block(c);
        if (cs[i] == BSC_NONE) return cfg_fail(c, "out of memory");
        c->b[cs[i]].src = i;
        c->b[cs[i]].body = 1;
        c->b[cs[i]].owner = i;
    }
    for (uint32_t b = 0; b < c->count; ++b) if (c->b[b].src == BSC_NONE) c->b[b].owner = BSC_NONE;
    const uint32_t S = c->syn_next++, Snext = c->syn_next++;
    /* the DXIL entry block runs once before the loop (what it defines dominates every case) */
    c->entry = E;
    c->b[E].term = BSC_T_BRANCH;
    if (!set_succ(c, E, &cs[0], 1)) return 0;
    if (!add_phi(c, H, S, c->i32_type) || !phi_add_in(&c->b[H].phis[0], Snext, C)) return cfg_fail(c, "out of memory");
    c->b[H].merge_kind = BSC_MERGE_LOOP;
    c->b[H].merge = X;
    c->b[H].cont = C;
    c->b[H].term = BSC_T_COND;
    c->b[H].selector = S;
    c->b[H].cond_value = FLAT_EXIT;
    { const uint32_t hs[2] = { X, D }; if (!set_succ(c, H, hs, 2)) return 0; }
    uint32_t *ds = bsc_alloc(c->arena, (nb + 2) * sizeof(uint32_t));
    if (!ds) return cfg_fail(c, "out of memory");
    ds[0] = M; ds[1] = M;
    for (uint32_t i = 0; i < nb; ++i) ds[2 + i] = i ? cs[i] : M;
    c->b[D].term = BSC_T_SWITCH;
    c->b[D].selector = S;
    c->b[D].succ = ds;
    c->b[D].nsucc = nb + 2;
    c->b[D].merge_kind = BSC_MERGE_SELECTION;
    c->b[D].merge = M;
    if (!add_phi(c, M, Snext, c->i32_type) || !phi_add_in(&c->b[M].phis[0], BSC_SYN_CONST + FLAT_EXIT, D))
        return cfg_fail(c, "out of memory");
    c->b[M].term = BSC_T_BRANCH;
    if (!set_succ(c, M, &C, 1)) return 0;
    c->b[C].term = BSC_T_BRANCH;
    c->b[C].is_continue = 1;
    if (!set_succ(c, C, &H, 1)) return 0;
    c->b[X].term = BSC_T_RET;
    c->b[X].is_loop_merge = 1;
    for (uint32_t i = 0; i < nb; ++i) {
        const BscBlock *blk = &f->blocks[i];
        if (!blk->count) return cfg_fail(c, "empty block");
        const uint32_t ti = blk->first + blk->count - 1;
        const BscInst *t = &f->insts[ti];
        const uint32_t cb = cs[i];
        const uint32_t to = i ? M : H;                    /* block 0 enters the loop */
        if (t->op == BSC_I_RET) {
            c->b[cb].term = BSC_T_BRANCH;
            if (!set_succ(c, cb, &to, 1) || !phi_add_in(&c->b[to].phis[0], BSC_SYN_CONST + FLAT_EXIT, cb))
                return cfg_fail(c, "out of memory");
            continue;
        }
        if (t->op == BSC_I_UNREACHABLE) { c->b[cb].term = BSC_T_UNREACHABLE; continue; }
        uint32_t targets[1024], nt = 0;
        int uncond = 0;
        if (t->op == BSC_I_BR) {
            if (t->count == 1 || t->ops[0] == t->ops[1]) { targets[nt++] = t->ops[0]; uncond = 1; }
            else { targets[nt++] = t->ops[0]; targets[nt++] = t->ops[1]; }
        } else if (t->op == BSC_I_SWITCH) {
            const uint32_t cases = (t->count - 2) / 2;
            if (cases + 1 > 1024) return cfg_fail(c, "switch too large");
            targets[nt++] = t->ops[1];
            for (uint32_t k = 0; k < cases; ++k) targets[nt++] = t->ops[3 + 2 * k];
        } else {
            return cfg_fail(c, "block without terminator");
        }
        for (uint32_t k = 0; k < nt; ++k) if (targets[k] >= nb) return cfg_fail(c, "bad branch");
        if (uncond) {
            c->b[cb].term = BSC_T_BRANCH;
            if (!set_succ(c, cb, &to, 1) || !flat_copies(c, cb, i, targets[0]) ||
                !phi_add_in(&c->b[to].phis[0], BSC_SYN_CONST + FLAT_STATE(targets[0]), cb))
                return cfg_fail(c, "out of memory");
            continue;
        }
        /* conditional / switch: an edge block per target (its phi copies) into the case's selection merge */
        const uint32_t mi = add_block(c);
        if (mi == BSC_NONE) return cfg_fail(c, "out of memory");
        c->b[mi].owner = i;
        uint32_t *es = bsc_alloc(c->arena, nt * sizeof(uint32_t));
        if (!es) return cfg_fail(c, "out of memory");
        const uint32_t sm = c->syn_next++;
        if (!add_phi(c, mi, sm, c->i32_type)) return cfg_fail(c, "out of memory");
        for (uint32_t k = 0; k < nt; ++k) {
            es[k] = add_block(c);
            if (es[k] == BSC_NONE) return cfg_fail(c, "out of memory");
            c->b[es[k]].owner = i;
            c->b[es[k]].term = BSC_T_BRANCH;
            if (!set_succ(c, es[k], &mi, 1) || !flat_copies(c, es[k], i, targets[k]) ||
                !phi_add_in(&c->b[mi].phis[0], BSC_SYN_CONST + FLAT_STATE(targets[k]), es[k]))
                return cfg_fail(c, "out of memory");
        }
        c->b[cb].term = t->op == BSC_I_BR ? BSC_T_COND : BSC_T_SWITCH;
        c->b[cb].term_inst = ti;
        c->b[cb].succ = es;
        c->b[cb].nsucc = nt;
        c->b[cb].merge_kind = BSC_MERGE_SELECTION;
        c->b[cb].merge = mi;
        c->b[mi].term = BSC_T_BRANCH;
        if (!set_succ(c, mi, &to, 1) || !phi_add_in(&c->b[to].phis[0], sm, mi)) return cfg_fail(c, "out of memory");
    }
    c->flat = 1;
    return 1;
}

static int bsc_cfg_build_structured(BscCfg *c, Ana *a)
{
    int ok = build_from_dxil(c) && analyze(c, a);
    if (ok) prune_phis(c, a);
    ok = ok && shape_loops(c, a);
    if (ok) cfg_dump(c, "loops shaped");
    ok = ok && shape_selections(c, a);
    if (ok) cfg_dump(c, "selections shaped");
    return ok && check_edges(c, a) && repair_ssa(c, a) && verify_ssa(c, a);
}

/* back to an empty cfg (a retry with another strategy) */
static void cfg_reset(BscCfg *c)
{
    for (uint32_t b = 0; b < c->count; ++b) {
        for (uint32_t p = 0; p < c->b[b].nphi; ++p) free(c->b[b].phis[p].in);
        free(c->b[b].phis);
    }
    free(c->b);
    c->b = NULL; c->count = c->cap = 0;
    c->ren = NULL; c->nren = c->ren_cap = 0;
    c->remat = NULL; c->nremat = c->remat_cap = 0;
    c->alias = NULL; c->nalias = c->alias_cap = 0;
    c->error[0] = 0;
    c->allow_dup = 0;
    c->syn_next = BSC_SYN_BASE;
}

int bsc_cfg_build(BscCfg *c, BscArena *arena, const BscModule *m, const BscFunction *f)
{
    memset(c, 0, sizeof(*c));
    c->arena = arena;
    c->m = m;
    c->f = f;
    c->syn_next = BSC_SYN_BASE;
    c->i32_type = BSC_NONE;
    for (uint32_t t = 0; t < m->type_count; ++t)
        if (m->types[t].kind == BSC_TY_INT && m->types[t].width == 32) { c->i32_type = t; break; }
    Ana a;
    memset(&a, 0, sizeof(a));
    const char *force = getenv("BSC_CFG_FLAT"), *never = getenv("BSC_CFG_NOFLAT");
    int ok = !(force && *force == '1') && bsc_cfg_build_structured(c, &a);
    if (!ok && !(force && *force == '1') && !(getenv("BSC_CFG_NODUP") && *getenv("BSC_CFG_NODUP") == '1')) {
        /* retry with tail duplication (LLVM-merged tails shared between arms get a copy per construct) */
        char first[160];
        snprintf(first, sizeof(first), "%s", c->error);
        cfg_reset(c);
        ana_free(&a);
        memset(&a, 0, sizeof(a));
        c->allow_dup = 1;
        ok = bsc_cfg_build_structured(c, &a);
        if (!ok) snprintf(c->error, sizeof(c->error), "%s", first);   /* report the plain structurizer's reason */
    }
    /* the state machine suits small functions only: drivers took 30-46 s (and GBs) to compile RE9's 250 KB ones */
    const char *maxb = getenv("BSC_CFG_FLAT_MAX_BLOCKS");
    const uint32_t flat_max = maxb && *maxb ? (uint32_t)strtoul(maxb, NULL, 10) : 100;
    if (!ok && !(never && *never == '1') && f->block_count > flat_max)
        snprintf(c->structured_error, sizeof(c->structured_error), "%.100s (%u blocks: too large for the state machine)",
                 c->error[0] ? c->error : "?", f->block_count);
    else if (!ok && !(never && *never == '1')) {
        /* fallback: a state machine (always structured) */
        snprintf(c->structured_error, sizeof(c->structured_error), "%s", c->error[0] ? c->error : "forced");
        cfg_reset(c);
        ana_free(&a);
        memset(&a, 0, sizeof(a));
        ok = build_flat(c) && analyze(c, &a) && check_edges(c, &a);
    }
    if (ok) {
        /* loops of blocks (for the emitter) and the emission order: reachable in RPO, then unreachable merges */
        c->order = bsc_alloc(arena, (c->count + 1) * sizeof(uint32_t));
        if (!c->order) ok = cfg_fail(c, "out of memory");
        for (uint32_t i = 0; ok && i < a.rpo_count; ++i) c->order[c->order_count++] = a.rpo[i];
        for (uint32_t b = 0; ok && b < c->count; ++b) {
            c->b[b].loop = a.loop[b];
            if (a.rpo_index[b] != BSC_NONE) continue;
            int needed = 0;                                  /* unreachable: emit only if it is some merge */
            for (uint32_t x = 0; x < c->count; ++x)
                if (a.rpo_index[x] != BSC_NONE && c->b[x].merge_kind && (c->b[x].merge == b || c->b[x].cont == b))
                    needed = 1;
            if (needed) {
                c->b[b].term = BSC_T_UNREACHABLE;
                c->b[b].nsucc = 0;
                c->b[b].nphi = 0;
                c->b[b].body = 0;
                c->order[c->order_count++] = b;
            }
        }
        prune_phis(c, &a);
    }
    ana_free(&a);
    return ok;
}

void bsc_cfg_free(BscCfg *c)
{
    for (uint32_t b = 0; b < c->count; ++b) {
        for (uint32_t p = 0; p < c->b[b].nphi; ++p) free(c->b[b].phis[p].in);
        free(c->b[b].phis);
    }
    free(c->b);
    memset(c, 0, sizeof(*c));
}

uint32_t bsc_resource_load(const BscModule *m, const BscFunction *f, const BscInst *in, uint32_t *element)
{
    if (element) *element = BSC_NONE;
    if (in->op != BSC_I_LOAD || !in->count || in->type >= m->type_count) return BSC_NONE;
    const BscType *t = &m->types[in->type];
    if (t->kind != BSC_TY_STRUCT || (t->name && strstr(t->name, "dx.types.") && !strstr(t->name, "dx.types.Handle")))
        return BSC_NONE;                                /* (SM 6.6 libraries declare resources as dx.types.Handle too) */
    const BscValue *v = bsc_value(m, f, in->ops[0]);
    uint32_t elem = BSC_NONE;
    if (v && (v->kind == BSC_V_CEXPR || (v->kind == BSC_V_INST && v->inst < f->inst_count))) {
        const uint32_t *ops; uint32_t n;
        if (v->kind == BSC_V_CEXPR) {
            if (v->ce_op != BSC_I_GEP) return BSC_NONE;
            ops = v->elems; n = v->count;
        } else {
            const BscInst *g = &f->insts[v->inst];
            if (g->op != BSC_I_GEP) return BSC_NONE;
            ops = g->ops; n = g->count;
        }
        if (n != 3) return BSC_NONE;                    /* (global, 0, element) */
        elem = ops[2];
        v = bsc_value(m, f, ops[0]);
    }
    if (!v || v->kind != BSC_V_GLOBAL) return BSC_NONE;
    const BscGlobal *g = &m->globals[v->inst];
    if (g->init != BSC_NONE || g->addrspace != 0) return BSC_NONE;   /* resources: external, no initializer */
    if (element) *element = elem;
    return g->value;
}
