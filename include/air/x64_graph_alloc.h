/* Opt-in whole-function graph-coloring register allocation for x86-64 SysV.
 *
 * The default x64 allocator is a per-block linear scan. This pass models the
 * whole function instead: one node per block-local SSA value (its live range
 * is [def, last read)), interference from a sweep over live ranges, register
 * classes (GPR and XMM) kept apart, precolored incoming ABI arguments, call
 * clobbers and the implicit RAX/RDX/RCX uses of division and variable shifts
 * as forbidden colors, and conservative move contraction before optimistic
 * simplify/select. Eligible single-call ranges can bridge the call through
 * a private spill slot. Spill costs use PGO block counts when present and natural-loop
 * depth otherwise. It fills the same AirAllocation fields as the linear scan
 * (reg/spill/saved_gprs/slots) and returns 0 without touching state when the
 * function uses something the model does not cover, so the per-block scan
 * remains the fallback.
 */
#pragma once
#include "block_cfg.h"
#ifdef AIR_X64_SORT_IMPLEMENT
#include "sort.h"
#endif

enum {
  X64G_VALUE_LIMIT = 262144,
  X64G_EDGE_BUDGET = 1048576,
  X64G_MOVE_CAP = 16,
  X64G_SPLIT_DISTANCE = 128,
  X64G_ADJ_INLINE = 8,
  X64G_MV_INLINE = 4
};

typedef struct X64GIntChunk {
  struct X64GIntChunk *next;
  unsigned used, cap;
  int data[];
} X64GIntChunk;

typedef struct {
  int *adj;
  unsigned nadj, adjcap;
  int *mv;
  unsigned nmv;
  int adj_inline[X64G_ADJ_INLINE];
  int mv_inline[X64G_MV_INLINE];
  uint64_t cost;
  unsigned id;        /* AIR value id */
  unsigned start, end; /* bounding live range, for spill-slot reuse */
  int color;
  int spill;
  int pref;           /* preferred color from a copy/ABI move, -1 none */
  uint16_t forbid;    /* colors unusable over the whole live range */
  uint8_t cls;        /* 0 GPR, 1 XMM */
  uint8_t vec_bytes;  /* concrete width from the producer, zero for scalars */
  uint8_t fixed;      /* precolored: color is final and never simplified */
  int alias;          /* negative for representative; otherwise a coalesced node */
  int split_call;     /* ordinary call position, only for a single-call candidate */
  unsigned uses;
  uint16_t call_hints; /* soft palette colors, distinct from fixed ABI/home colors */
  uint8_t home_def;
  uint16_t hard; /* forbidden colors apart from call clobbers */
  uint8_t split;
  uint8_t spilled;
} X64GNode;

typedef struct {
  X64GNode *n;
  unsigned len, cap;
  X64GIntChunk *pool;
  unsigned pool_next_cap;
} X64GNodes;

typedef struct {
  unsigned start, end;
  int node;
} X64GSeg;

/* Relocation-safe accessors: inline buffers carry no self-pointers so g->n
 * can be realloc'd freely while low-degree nodes do zero heap allocations. */
static inline int *x64g_adj_ptr(X64GNode *n) {
  return n->adj ? n->adj : n->adj_inline;
}
static inline const int *x64g_adj_cptr(const X64GNode *n) {
  return n->adj ? n->adj : n->adj_inline;
}
static inline int *x64g_mv_ptr(X64GNode *n) {
  return n->mv ? n->mv : n->mv_inline;
}
static inline const int *x64g_mv_cptr(const X64GNode *n) {
  return n->mv ? n->mv : n->mv_inline;
}

static int *x64g_pool_alloc(X64GNodes *g, unsigned count) {
  X64GIntChunk *c = g->pool;
  if (!c || count > c->cap - c->used) {
    /* The inline arrays already cover eight neighbors per node. Scale the
     * first overflow arena to the graph, not the maximal 16 KiB slab, and
     * retain the old geometric growth for dense or unusually large graphs. */
    unsigned cap = g->pool_next_cap;
    if (!cap) {
      cap = g->len < 256u ? 16u * g->len : 4096u;
      if (cap < 128u) cap = 128u;
    }
    if (cap < count) cap = count;
    if (cap > (UINT_MAX - (unsigned)sizeof(X64GIntChunk)) / (unsigned)sizeof(int))
      return NULL;
    c = (X64GIntChunk *)malloc(sizeof(X64GIntChunk) + (size_t)cap * sizeof(int));
    if (!c) return NULL;
    c->next = g->pool;
    c->used = 0;
    c->cap = cap;
    g->pool = c;
    g->pool_next_cap = cap < 32768 ? cap * 2 : 32768;
  }
  int *out = c->data + c->used;
  c->used += count;
  return out;
}

static int x64g_nodes_add(X64GNodes *g, int cls) {
  if (g->len >= g->cap) return -1;
  X64GNode *n = &g->n[g->len];
  *n = (X64GNode){0};
  n->cls = (uint8_t)cls;
  n->color = n->spill = n->pref = n->alias = n->split_call = -1;
  return (int)g->len++;
}

static int x64g_adj_has(const X64GNode *n, int to) {
  const int *adj = x64g_adj_cptr(n);
  for (unsigned i = 0; i < n->nadj; i++)
    if (adj[i] == to) return 1;
  return 0;
}

static int x64g_adj_add(X64GNodes *g, X64GNode *n, int to) {
  /* Multi-segment callers compact repeated edges before contraction. */
  if (!n->adj) {
    if (n->nadj < X64G_ADJ_INLINE) {
      n->adj_inline[n->nadj++] = to;
      return 1;
    }
    unsigned nc = 24;
    int *p = x64g_pool_alloc(g, nc);
    if (!p) return 0;
    memcpy(p, n->adj_inline, X64G_ADJ_INLINE * sizeof *p);
    n->adj = p;
    n->adjcap = nc;
  } else if (n->nadj == n->adjcap) {
    unsigned nc = n->adjcap * 2;
    int *p = x64g_pool_alloc(g, nc);
    if (!p) return 0;
    memcpy(p, n->adj, (size_t)n->nadj * sizeof *p);
    n->adj = p;
    n->adjcap = nc;
  }
  n->adj[n->nadj++] = to;
  return 1;
}

/* Drop one interference edge, if it is present. Used when an operand dies at
 * its instruction and the result may legitimately be written over it. */
static void x64g_adj_del(X64GNode *n, int to) {
  int *adj = x64g_adj_ptr(n);
  for (unsigned i = 0; i < n->nadj; i++)
    if (adj[i] == to) {
      adj[i] = adj[--n->nadj];
      return;
    }
}

static void x64g_move_add(X64GNodes *g, X64GNode *n, int to) {
  if (to < 0 || n->nmv >= X64G_MOVE_CAP) return;
  int *mv = x64g_mv_ptr(n);
  for (unsigned i = 0; i < n->nmv; i++)
    if (mv[i] == to) return;
  if (!n->mv) {
    if (n->nmv < X64G_MV_INLINE) {
      n->mv_inline[n->nmv++] = to;
      return;
    }
    int *p = x64g_pool_alloc(g, X64G_MOVE_CAP);
    if (!p) return;
    memcpy(p, n->mv_inline, X64G_MV_INLINE * sizeof *p);
    n->mv = p;
  }
  n->mv[n->nmv++] = to;
}

static void x64g_nodes_dispose(X64GNodes *g) {
  while (g->pool) {
    X64GIntChunk *next = g->pool->next;
    free(g->pool);
    g->pool = next;
  }
  free(g->n);
  memset(g, 0, sizeof *g);
}

/* Per-block execution weight: PGO counts when the profile supplies them,
 * otherwise 2^loop-depth from the natural-loop spans of backedges. */
static void x64g_block_weights(const AirFunction *f, unsigned *w) {
  int *diff = (int *)calloc(f->nb + 1, sizeof *diff);
  if (!diff) {
    for (unsigned k = 0; k < f->nb; k++) w[k] = 1;
    return;
  }
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target < k) {
      diff[b->target]++;
      diff[k + 1]--;
    }
    if (b->exit == AIR_JNZ) {
      unsigned ft = air_jnz_false(b, k);
      if (ft < k && ft != b->target) {
        diff[ft]++;
        diff[k + 1]--;
      }
    }
  }
  int d = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    d += diff[k];
    uint32_t c = f->block_counts ? f->block_counts[k] : 0;
    unsigned depth = d < 0 ? 0 : d > 12 ? 12 : (unsigned)d;
    w[k] = c ? c : (1u << depth);
  }
  free(diff);
}

static inline int x64g_cmp_seg(const void *pa, const void *pb) {
  const X64GSeg *a = (const X64GSeg *)pa, *b = (const X64GSeg *)pb;
  if (a->start != b->start) return a->start < b->start ? -1 : 1;
  if (a->end != b->end) return a->end > b->end ? -1 : 1;
  return a->node < b->node ? -1 : a->node > b->node;
}
/* Hot sort: the generated sorter is instantiated once, in src/x64_sysv.c
 * (AIR_X64_SORT_IMPLEMENT), and the other TUs only see this declaration.
 * start ascending, end descending, node ascending is a total order. */
#ifdef AIR_X64_SORT_IMPLEMENT
static inline int x64g_seg_less(X64GSeg a, X64GSeg b) {
  if (a.start != b.start) return a.start < b.start;
  if (a.end != b.end) return a.end > b.end;
  return a.node < b.node;
}
AIR_DEFINE_SORT(x64g_seg_sort_impl, X64GSeg, x64g_seg_less)
void x64g_seg_sort(X64GSeg *arr, size_t n) { x64g_seg_sort_impl(arr, n); }
#else
void x64g_seg_sort(X64GSeg *arr, size_t n);
#endif

static unsigned x64g_lower_bound(const unsigned *v, unsigned n, unsigned key) {
  unsigned lo = 0, hi = n;
  while (lo < hi) {
    unsigned mid = (lo + hi) / 2;
    if (v[mid] < key) lo = mid + 1; else hi = mid;
  }
  return lo;
}

/* Does a sorted barrier position list contain an entry in [start,end)? */
static int x64g_range_has(const int *arr, unsigned n, unsigned start, unsigned end) {
  unsigned i = x64g_lower_bound((const unsigned *)arr, n, start);
  return i < n && (unsigned)arr[i] < end;
}

/* Add the interference edges of all overlapping live ranges. Segments are
 * half-open [start,end); a segment is active exactly while start < end. */
static int x64g_sweep(X64GNodes *g, X64GSeg *segs, unsigned nsegs) {
  if (!nsegs) return 1;
  x64g_seg_sort(segs, nsegs);
  int *next = (int *)malloc(nsegs * sizeof *next);
  int *prev = (int *)malloc(nsegs * sizeof *prev);
  int *heap = (int *)malloc(nsegs * sizeof *heap);
  if (!next || !prev || !heap) {
    free(next); free(prev); free(heap);
    return 0;
  }
  unsigned hn = 0, edges = 0; int ok = 1;
  int head = -1;
  for (unsigned s = 0; s < nsegs; s++) {
    unsigned start = segs[s].start;
    while (hn && segs[heap[0]].end <= start) {
      int top = heap[0];
      heap[0] = heap[--hn];
      for (unsigned j = 0; j < hn;) {
        unsigned l = 2 * j + 1, r = l + 1, best = j;
        if (l < hn && segs[heap[l]].end < segs[heap[best]].end) best = l;
        if (r < hn && segs[heap[r]].end < segs[heap[best]].end) best = r;
        if (best == j) break;
        int t = heap[j]; heap[j] = heap[best]; heap[best] = t;
        j = best;
      }
      int p = prev[top], nx = next[top];
      if (p >= 0) next[p] = nx; else head = nx;
      if (nx >= 0) prev[nx] = p;
    }
    int cls = g->n[segs[s].node].cls;
    for (int a = head; a >= 0; a = next[a]) {
      if (g->n[segs[a].node].cls != cls) continue;
      X64GNode *nu = &g->n[segs[s].node], *na = &g->n[segs[a].node];
      /* Charge every overlap, even when two SSA values also interfere
       * in other blocks. The sparse caller deduplicates before coloring. */
      if (++edges > X64G_EDGE_BUDGET || !x64g_adj_add(g, nu, segs[a].node) ||
          !x64g_adj_add(g, na, segs[s].node)) {
        ok = 0;
        goto cleanup;
      }
    }
    prev[s] = -1;
    next[s] = head;
    if (head >= 0) prev[head] = (int)s;
    head = (int)s;
    heap[hn++] = (int)s;
    for (unsigned j = hn - 1; j;) {
      unsigned p = (j - 1) / 2;
      if (segs[heap[p]].end <= segs[heap[j]].end) break;
      int t = heap[p]; heap[p] = heap[j]; heap[j] = t;
      j = p;
    }
  }
cleanup:
  free(next);
  free(prev);
  free(heap);
  return ok;
}

/* One whole-function attempt. gpal/xpal are the allocatable physical
 * registers per class, in preference order. */
typedef struct {
  const AirFunction *f;
  AirAllocation *a;
  X64Layout *L;
  int gpal[16], gnpal;
  int xpal[16], xnpal;
  uint16_t gmask, xmask;
  int *node_of_value;
  X64GNodes g;
  X64GSeg *segs;
  unsigned nsegs;
  int *calls;
  unsigned ncalls, callcap;
  uint8_t *call_parallel;
  int *divs;
  unsigned ndivs, divcap;
  int *shifts;
  unsigned nshifts, shiftcap;
  unsigned *pos_block;
  unsigned *weight;
} X64GGraph;

/* The eligibility pass counts the exact nonempty ranges before allocating.
 * Each range has one node and one segment, in the same source order. */
static int x64g_prepare_ranges(X64GGraph *gr, unsigned count) {
  if (!count) return 1;
  if (count > X64G_VALUE_LIMIT) return 0;
  gr->g.n = (X64GNode *)malloc((size_t)count * sizeof *gr->g.n);
  if (!gr->g.n) return 0;
  gr->g.cap = count;
  gr->segs = (X64GSeg *)malloc((size_t)count * sizeof *gr->segs);
  return gr->segs != NULL; /* caller owns both allocations on all exits */
}

static inline unsigned x64g_range_start(const AirFunction *f, unsigned i) {
  return f->v[i].op == AIR_CALL ? i + 1 : i;
}

static int x64g_push_pos(int **arr, unsigned *len, unsigned *cap, int pos) {
  if (*len == *cap) {
    unsigned nc = *cap ? *cap * 2 : 64;
    int *p = (int *)realloc(*arr, (size_t)nc * sizeof *p);
    if (!p) return 0;
    *arr = p;
    *cap = nc;
  }
  (*arr)[(*len)++] = pos;
  return 1;
}

static int x64g_skip_value(const AirFunction *f, const AirAllocation *a, unsigned i) {
  const AirValue *v = &f->v[i];
  if (a->spill[i] < -1) return 1; /* folded frame address or fused comparison */
  if (!a->last[i]) return 1;
  switch (v->op) {
  case AIR_IMM: case AIR_NOP: case AIR_VSET: case AIR_PIN_SET: case AIR_STORE:
  case AIR_V128_STORE: case AIR_MEMCPY_SMALL: case AIR_MEMSET_SMALL: case AIR_BOUNDS_CHECK:
  case AIR_RAW_ASM: case AIR_PREFETCH: case AIR_X64_PAUSE: case AIR_X64_V128_MOVNTDQ:
    return 1;
  case AIR_ATOMIC_RMW:
    return a->last[i] == i + 1 && air_rmw_op_valid(air_rmw_decode(v->aux).op);
  default:
    return 0;
  }
}

/* A native computed goto enters at the marker's byte offset, not via a
 * normal predecessor edge. Only admit block-entry labels: air_valid checks
 * that every operand (including call arguments and terminators) is defined
 * in that block. No temporary therefore needs a register/spill agreement
 * between dispatch and target. Named variable homes stay function-wide;
 * x64_plan_scalar_arg_homes snapshots incoming registers when it sees JMPI.
 * Recheck the *scheduled* IR here even when a trusted caller skipped input
 * verification. All other machine fragments retain the per-block allocator. */
/* Called only for this exact post-schedule function after air_valid(f). */
static int x64g_label_records_after_valid(const AirFunction *f, const X64Layout *L,
                                          int require_graph_mark) {
  if (!f->nasms || !f->asms || L->opaque_asm) return 0;
  for (unsigned j = 0; j < f->nasms; j++) {
    const AirRawAsm *m = &f->asms[j];
    if (!air_x64_elf_label(m) || m->reloc_start != j || m->contract ||
        m->memory || m->flags_read || m->flags_written || m->gpr_inputs ||
        m->gpr_outputs || m->gpr_clobbers || m->fpr_clobbers ||
        m->gpr_pinned || m->fpr_pinned) return 0;
  }
  unsigned labels = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (f->v[i].op == AIR_RAW_ASM) {
        if (i != b->start || (require_graph_mark && f->v[i].imm != AIR_X64_GRAPH_LABEL_MARK &&
                              f->v[i].imm != AIR_X64_CLOSED_GRAPH_LABEL_MARK)) return 0;
        labels++;
      }
    }
  }
  return labels == f->nasms;
}

static int x64g_label_shape(const AirFunction *f, const X64Layout *L,
                            int require_graph_mark) {
  return f->nasms && f->asms && !L->opaque_asm && air_valid(f) &&
         x64g_label_records_after_valid(f,L,require_graph_mark);
}

/* Eligibility is a policy choice independent of the structural proof used
 * by persistent named homes to form a conservative successor union. */
static int x64g_label_dispatch(const AirFunction *f, const X64Layout *L) {
  return x64g_label_shape(f, L, 1);
}

/* Reasons to decline: the per-block scan stays authoritative for these. */
static int x64g_eligible(const AirFunction *f, const AirAllocation *a,
                         const X64Layout *L) {
  if (!f->nv || !f->nb) return 0;
  if (!f->is_aot && !(f->x64_opt_flags & AIR_X64_OPT_GRAPH_FAST_AOT)) return 0;
  if (f->nv > X64G_VALUE_LIMIT || f->nb > 65536u) return 0;
  if (f->npins || f->has_setjmp || f->x64_gnu_setjmp ||
      f->is_vararg || f->sysv_ret_abi || f->x64_no_sse || f->x64_no_x87)
    return 0;
  if (!a->last || !a->reg || !a->spill || (f->nvars && (!a->var_reg || !a->var_slot))) return 0;
  int indirect = 0;
  for (unsigned k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_JMPI) { indirect = 1; break; }
  if ((indirect || f->nasms) && !(indirect && x64g_label_dispatch(f, L))) return 0;
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_SYSV_VA_START || (v->op == AIR_RAW_ASM && !indirect) ||
        v->op == AIR_PIN_GET || v->op == AIR_PIN_SET || v->op == AIR_PIN_ADDR)
      return 0;
    if (v->op == AIR_ARG && air_x64_vec_arg_bytes(f->param_f64[v->imm])) return 0;
  }
  return 1;
}

/* Optimistic spill priority only grows as neighbors are removed. A lazy
 * min-heap keeps the same (cost/(degree+1), id) choice without scanning
 * every node for every spill in a long sequence of constrained values. */
typedef struct {
  uint64_t rank;
  unsigned id;
} X64GPick;
static int x64g_less(X64GPick a, X64GPick b) {
  return a.rank < b.rank || (a.rank == b.rank && a.id < b.id);
}
static void x64g_sink(X64GPick *h, unsigned len, unsigned i) {
  X64GPick x = h[i];
  for (unsigned j = i * 2 + 1; j < len; j = i * 2 + 1) {
    if (j + 1 < len && x64g_less(h[j + 1], h[j])) j++;
    if (!x64g_less(h[j], x)) break;
    h[i] = h[j];
    i = j;
  }
  h[i] = x;
}
static uint64_t x64g_rank(const X64GNode *n, unsigned deg) {
  return n->cost / (1 + deg + (unsigned)__builtin_popcount(n->forbid));
}

/* Remove the nodes of one color from a stack-shaped graph and return the
 * simplify order. Briggs' optimistic rule: when every remaining node has
 * degree >= K, the cheapest one is pushed anyway and may spill at select.
 * state[] is 0 unqueued, 1 queued, 2 removed; that keeps every node in the
 * worklist at most once so both arrays stay bounded by the node count. */
static int x64g_simplify(X64GGraph *gr, int *stack, unsigned *sp_out,
                         uint8_t *state) {
  unsigned nn = gr->g.len;
  unsigned *deg = (unsigned *)malloc(nn * sizeof *deg);
  int *work = (int *)malloc(nn * sizeof *work);
  if (!deg || !work) {
    free(deg); free(work);
    return 0;
  }
  unsigned wn = 0, sp = 0, hn = 0, active=0;
  X64GPick *heap=NULL;
  for (unsigned i = 0; i < nn; i++) {
    X64GNode *n = &gr->g.n[i];
    deg[i] = n->nadj; active += !n->fixed && n->alias<0;
    if (!n->fixed && n->alias < 0 && deg[i] + (unsigned)__builtin_popcount((unsigned)n->forbid) <
        (unsigned)(n->cls ? gr->xnpal : gr->gnpal)) {
      state[i] = 1;
      work[wn++] = (int)i;
    }
  }
  while (1) {
    while (wn) {
      int v = work[--wn];
      if (state[v] != 1) continue;
      state[v] = 2;
      stack[sp++] = v;
      X64GNode *n = &gr->g.n[v];
      const int *adj = x64g_adj_cptr(n);
      for (unsigned j = 0; j < n->nadj; j++) {
        int u = adj[j];
        if (state[u] || gr->g.n[u].fixed) continue;
        unsigned ku = gr->g.n[u].cls ? (unsigned)gr->xnpal : (unsigned)gr->gnpal;
        if (--deg[u] + (unsigned)__builtin_popcount((unsigned)gr->g.n[u].forbid) < ku) {
          state[u] = 1;
          work[wn++] = u;
        }
      }
    }
    /* No low-degree node left: optimistically push the cheapest. */
    if (sp == active) break;
    if (!heap) {
      heap = malloc(nn * sizeof *heap);
      if (!heap) {
        free(work);
        free(deg);
        return 0;
      }
      for (unsigned i = 0; i < nn; i++)
        if (!state[i] && !gr->g.n[i].fixed && gr->g.n[i].alias < 0)
          heap[hn++] = (X64GPick){x64g_rank(&gr->g.n[i], deg[i]), i};
      for (unsigned i = hn / 2; i-- > 0;) x64g_sink(heap, hn, i);
    }
    int best = -1;
    while (hn) {
      unsigned id = heap[0].id;
      if (!state[id]) {
        uint64_t rank = x64g_rank(&gr->g.n[id], deg[id]);
        if (rank != heap[0].rank) {
          heap[0].rank = rank;
          x64g_sink(heap, hn, 0);
          continue;
        }
        best = (int)id;
      }
      heap[0] = heap[--hn];
      if (hn) x64g_sink(heap, hn, 0);
      if (best >= 0) break;
    }
    if (best < 0) break;
    state[best] = 2;
    stack[sp++] = best;
    X64GNode *n = &gr->g.n[best];
    const int *adj = x64g_adj_cptr(n);
    for (unsigned j = 0; j < n->nadj; j++) {
      int u = adj[j];
      if (!state[u] && !gr->g.n[u].fixed && deg[u]) {
        unsigned ku = gr->g.n[u].cls ? gr->xnpal : gr->gnpal;
        if (--deg[u] + (unsigned)__builtin_popcount(gr->g.n[u].forbid) < ku) {
          state[u] = 1;
          work[wn++] = u;
        }
      }
    }
  }
  free(heap);
  free(deg);
  free(work);
  *sp_out = sp;
  return 1;
}

/* Assign colors in reverse simplify order, preferring move partners and the
 * ABI home of an argument. Nodes with no free color become spills. */
static void x64g_select(X64GGraph *gr, const int *stack, unsigned sp) {
  for (unsigned si = sp; si-- > 0;) {
    int v = stack[si];
    X64GNode *n = &gr->g.n[v];
    unsigned used = n->forbid;
    const int *adj = x64g_adj_cptr(n);
    for (unsigned j = 0; j < n->nadj; j++) {
      int u = adj[j];
      if (gr->g.n[u].color >= 0) used |= 1u << (unsigned)gr->g.n[u].color;
    }
    int pick = -1;
    uint16_t palmask = n->cls ? gr->xmask : gr->gmask;
    if (n->pref >= 0 && ((palmask >> n->pref) & 1) &&
        !(used & (1u << (unsigned)n->pref)))
      pick = n->pref;
    const int *mv = x64g_mv_cptr(n);
    for (unsigned j = 0; pick < 0 && j < n->nmv; j++) {
      int u = mv[j];
      while(gr->g.n[u].alias>=0)u=gr->g.n[u].alias;
      int c = gr->g.n[u].color;
      /* A hint may name a register outside the palette (a promoted variable
       * home, for one); taking it would clobber state the graph does not
       * model as this node's. Only palette colors are safe to inherit. */
      if (c >= 0 && ((palmask >> c) & 1) && !(used & (1u << (unsigned)c)))
        pick = c;
    }
    unsigned hints = n->call_hints & palmask & ~used;
    if (pick < 0 && hints) pick = __builtin_ctz(hints);
    if (pick < 0) {
      int npal = n->cls ? gr->xnpal : gr->gnpal;
      const int *pal = n->cls ? gr->xpal : gr->gpal;
      for (int j = 0; j < npal; j++) {
        if (used & (1u << (unsigned)pal[j])) continue;
        pick = pal[j];
        break;
      }
    }
    if (pick < 0) { n->spilled = 1; continue; }
    n->color = pick;
  }
}

/* Contract move-related nodes only if (1) their representations agree,
 * (2) they never interfere and (3) the combined neighborhood satisfies
 * Briggs' conservative colorability test. Fixed variable/ABI homes do
 * not participate; giving one to another definition changes ownership.
 * Colors forbidden by a constrained *neighbor* also count toward its
 * degree: simply counting graph edges would understate pressure. */
static int x64g_root(X64GNodes *g, int v) {
  while (g->n[v].alias >= 0) {
    int a = g->n[v].alias;
    if (g->n[a].alias >= 0) g->n[v].alias = g->n[a].alias;
    v = g->n[v].alias;
  }
  return v;
}

static int x64g_coalesce(X64GGraph *gr) {
  X64GNodes *g = &gr->g;
  unsigned *seen = calloc(g->len, sizeof *seen), stamp = 0;
  if (!seen) return 0;
  for (unsigned i = 0; i < g->len; i++)
    for (unsigned j = 0; j < g->n[i].nmv; j++) {
      int x = x64g_root(g, (int)i), y = x64g_root(g, x64g_mv_cptr(&g->n[i])[j]);
      if (x == y) continue;
      if (g->n[x].nadj < g->n[y].nadj) {
        int t = x;
        x = y;
        y = t;
      }
      X64GNode *a = &g->n[x], *b = &g->n[y];
      if (a->fixed || b->fixed || a->cls != b->cls || x64g_adj_has(b, x)) continue;
      if (a->vec_bytes != b->vec_bytes)
        continue; /* A coalesced spill has a single concrete width. */
      unsigned mask = a->cls ? gr->xmask : gr->gmask;
      unsigned k = __builtin_popcount(mask & ~(a->forbid | b->forbid));
      if (!k) continue;
      ++stamp;
      unsigned high = 0;
      for (int z = 0; z < 2 && high < k; z++) {
        X64GNode *v = z ? b : a;
        const int *vadj = x64g_adj_cptr(v);
        for (unsigned e = 0; e < v->nadj && high < k; e++) {
          int nb = vadj[e];
          if (seen[nb] == stamp) continue;
          seen[nb] = stamp;
          X64GNode *u = &g->n[nb];
          if (u->fixed || u->nadj + (unsigned)__builtin_popcount(u->forbid & mask) >= k) high++;
        }
      }
      if (high >= k) continue;
      const int *aadj = x64g_adj_cptr(a);
      for (unsigned e = 0; e < a->nadj; e++) seen[aadj[e]] = stamp + 1;
      const int *badj = x64g_adj_cptr(b);
      for (unsigned e = 0; e < b->nadj; e++) {
        int nb = badj[e];
        X64GNode *u = &g->n[nb];
        x64g_adj_del(u, y);
        if (seen[nb] != stamp + 1) {
          if (!x64g_adj_add(g, u, x) || !x64g_adj_add(g, a, nb)) {
            free(seen);
            return 0;
          }
        }
      }
      ++stamp;
      b->nadj = 0;
      b->alias = x;
      a->forbid |= b->forbid;
      a->hard |= b->hard;
      a->call_hints |= b->call_hints;
      a->cost += b->cost;
      a->split_call = -1; /* A union may contain distinct call boundaries. */
      if (a->pref < 0) a->pref = b->pref;
      const int *bmv = x64g_mv_cptr(b);
      for (unsigned e = 0; e < b->nmv; e++) x64g_move_add(g, a, bmv[e]);
    }
  free(seen);
  return 1;
}

static inline int x64g_compare_spill(const void *pa, const void *pb) {
  const X64GNode *const *a = (const X64GNode *const *)pa;
  const X64GNode *const *b = (const X64GNode *const *)pb;
  if ((*a)->start != (*b)->start) return (*a)->start < (*b)->start ? -1 : 1;
  return (*a)->id < (*b)->id ? -1 : (*a)->id > (*b)->id;
}
/* Hot sort, instantiated once in src/x64_sysv.c. start ascending, id
 * ascending is a total order (node ids are unique). */
#ifdef AIR_X64_SORT_IMPLEMENT
static inline int x64g_spill_less(X64GNode *a, X64GNode *b) {
  if (a->start != b->start) return a->start < b->start;
  return a->id < b->id;
}
AIR_DEFINE_SORT(x64g_spill_sort_impl, X64GNode *, x64g_spill_less)
void x64g_spill_sort(X64GNode **arr, size_t n) { x64g_spill_sort_impl(arr, n); }
#else
void x64g_spill_sort(X64GNode **arr, size_t n);
#endif

static int x64g_run(X64GGraph *gr) {
  const AirFunction *f = gr->f;
  AirAllocation *a = gr->a;
  unsigned nn;
  int ok = 0;
  unsigned graph_remats = 0;
  int *stack = NULL;
  uint8_t *state = NULL;
  AirAllocation t = *a;
  t.reg = t.spill = NULL;

  t.reg = (int *)malloc((size_t)f->nv * sizeof *t.reg);
  t.spill = (int *)malloc((size_t)f->nv * sizeof *t.spill);
  if (!t.reg || !t.spill) goto done;
  for (unsigned i = 0; i < f->nv; i++) t.reg[i] = -1;
  memcpy(t.spill, a->spill, (size_t)f->nv * sizeof *t.spill);

  /* Nodes: one per SSA value that owns a register or a spill home. A value
   * whose range is empty (an unused result) keeps no home at all: the
   * emitter then discards the result instead of clobbering a live color. */
  for (unsigned i = 0; i < f->nv; i++) {
    if (x64g_skip_value(f, a, i)) continue;
    /* A result is live from its defining instruction, not after it: the
     * emitter may write the destination before reading a later operand
     * (materializing an immediate into dst), so the result must interfere
     * with every operand of the same instruction. A call result is different:
     * it is produced after all arguments are read, so it starts past the
     * call and may use the caller-saved registers the call itself clobbers. */
    unsigned start = x64g_range_start(f, i);
    unsigned end = a->last[i];
    if (end <= start) continue;
    int cls = air_is_xmm_type(f->v[i].type) ? 1 : 0;
    int id = x64g_nodes_add(&gr->g, cls);
    if (id < 0) goto done;
    X64GNode *n = &gr->g.n[id];
    n->id = i;
    n->vec_bytes = air_val_vec_bytes(&f->v[i]);
    int hint = cls ? -1 : x64_outgoing_arg_hint(f, a, gr->L, i);
    if (hint >= 0) n->call_hints = (uint16_t)(1u << (unsigned)hint);
    n->start = start;
    n->end = end;
    gr->node_of_value[i] = id;
    gr->segs[gr->nsegs++] = (X64GSeg){start, end, id};
  }
  nn = gr->g.len;
  if (!nn) {
    /* No value needs a home; commit the untouched reg/spill arrays. */
    memcpy(a->reg, t.reg, (size_t)f->nv * sizeof *a->reg);
    memcpy(a->spill, t.spill, (size_t)f->nv * sizeof *a->spill);
    ok = 1;
    goto done;
  }

  /* Interference from the live ranges. */
  if (!x64g_sweep(&gr->g, gr->segs, gr->nsegs)) goto done;

  /* Copy-like moves: SSA copies and variable get/set pairs. */
  for (unsigned i = 0; i < f->nv; i++) {
    int id = gr->node_of_value[i];
    if (id < 0) continue;
    const AirValue *v = &f->v[i];
    if (v->op == AIR_COPY) {
      int src = gr->node_of_value[v->a];
      if (src >= 0 && gr->g.n[src].cls == gr->g.n[id].cls) {
        x64g_move_add(&gr->g, &gr->g.n[id], src);
        x64g_move_add(&gr->g, &gr->g.n[src], id);
      }
    }
  }

  /* In-place operand reuse: when an operand dies at its instruction and the
   * emitter can write the result over it (the same operations the per-block
   * scan reuses), the one-position overlap is not a real conflict. Drop that
   * edge and hint the color instead, mirroring the scan's in-place choice. */
  for (unsigned i = 0; i < f->nv; i++) {
    int id = gr->node_of_value[i];
    if (id < 0) continue;
    const AirValue *v = &f->v[i];
    int can_lhs = (v->op == AIR_COPY || v->op == AIR_NEG || v->op == AIR_BNOT ||
                   v->op == AIR_SEXT || v->op == AIR_ZEXT || v->op == AIR_ZERO ||
                   v->op == AIR_LOAD || v->op == AIR_ADD || v->op == AIR_SUB ||
                   v->op == AIR_MUL || v->op == AIR_AND || v->op == AIR_OR ||
                   v->op == AIR_XOR || v->op == AIR_SHL || v->op == AIR_SHR ||
                   v->op == AIR_SAR || v->op == AIR_FADD || v->op == AIR_FSUB ||
                   v->op == AIR_FMUL || v->op == AIR_FDIV || v->op == AIR_FNEG);
    if (!can_lhs) continue;
    int commutes = (v->op == AIR_ADD || v->op == AIR_MUL ||
                    v->op == AIR_AND || v->op == AIR_OR || v->op == AIR_XOR);
    unsigned cands[2] = {v->a, v->b};
    int ncands = commutes ? 2 : 1;
    for (int ci = 0; ci < ncands; ci++) {
      int cid = gr->node_of_value[cands[ci]];
      if (cid < 0 || cid == id) continue;
      X64GNode *c = &gr->g.n[cid];
      if (c->end != i + 1 || c->cls != gr->g.n[id].cls) continue;
      x64g_adj_del(&gr->g.n[id], cid);
      x64g_adj_del(c, id);
      x64g_move_add(&gr->g, &gr->g.n[id], cid);
      x64g_move_add(&gr->g, c, id);
    }
  }

  /* Forbidden colors: call clobbers and the implicit fixed registers. Each
   * node range queries the sorted barrier positions, so the work is
   * proportional to the barriers that actually overlap a live range. */
  uint16_t gm = (uint16_t)(x64_call_clobber_gprs() & gr->gmask);
  uint16_t xm = (uint16_t)(x64_call_clobber_fprs() & gr->xmask);
  uint16_t divmask = (uint16_t)((1u << AIR_X64_WORD_DIV_LOW_GPR) |
                               (1u << AIR_X64_WORD_DIV_HIGH_GPR));
  for (unsigned i = 0; i < f->nv; i++) {
    int id = gr->node_of_value[i];
    if (id < 0) continue;
    X64GNode *n = &gr->g.n[id];
    uint16_t full = n->cls ? xm : gm;
    for (unsigned ci = x64g_lower_bound((const unsigned *)gr->calls, gr->ncalls, n->start);
         ci < gr->ncalls; ci++) {
      unsigned c = (unsigned)gr->calls[ci];
      if (c >= n->end) break;
      if (gr->call_parallel[ci] && c + 1 >= n->end) continue; /* dies at call */
      /* Allow a memory segment *at* one ordinary parallel call only,
       * never across setjmp, tails, TLS, opaque or aggregate calls. */
      if (gr->call_parallel[ci] && f->v[c].op == AIR_CALL && c + 1 < n->end &&
          c - n->id < X64G_SPLIT_DISTANCE &&
          (ci + 1 == gr->ncalls || (unsigned)gr->calls[ci + 1] >= n->end) &&
          !f->calls[f->v[c].aux].is_sibling_tail && !f->calls[f->v[c].aux].x64_ms_abi &&
          !f->calls[f->v[c].aux].x64_tls_gd)
        n->split_call = (int)c;
      n->forbid |= full;
      if ((n->forbid & full) == full) break;
    }
    if (n->cls) continue;
    for (unsigned di = x64g_lower_bound((const unsigned *)gr->divs, gr->ndivs, n->start);
         di < gr->ndivs; di++) {
      unsigned d = (unsigned)gr->divs[di];
      if (d >= n->end) break;
      n->forbid |= divmask; n->hard |= divmask;
      break;
    }
    for (unsigned si = x64g_lower_bound((const unsigned *)gr->shifts, gr->nshifts, n->start);
         si < gr->nshifts; si++) {
      unsigned d = (unsigned)gr->shifts[si];
      if (d >= n->end) break;
      n->forbid |= 1u << 1; n->hard |= 1u << 1; /* RCX carries the variable count */
      break;
    }
  }

  /* Entry arguments keep their ABI register when it is allocatable and is
   * not clobbered anywhere in the range (a call or a fixed-register
   * instruction): otherwise they are ordinary nodes with a home preference. */
  for (unsigned i = 0; i < f->nv; i++) {
    int id = gr->node_of_value[i];
    if (id < 0 || f->v[i].op != AIR_ARG) continue;
    unsigned arg = f->v[i].imm;
    if (arg >= f->argc || !gr->L->arg_is_reg[arg] ||
        air_x64_vec_arg_bytes(f->param_f64[arg]))
      continue;
    int r = gr->L->arg_loc[arg];
    if (r < 0 || r >= 16) continue;
    X64GNode *n = &gr->g.n[id];
    uint16_t mask = n->cls ? gr->xmask : gr->gmask;
    if (!((mask >> r) & 1)) continue;
    if (n->forbid & (1u << (unsigned)r)) {
      n->pref = r;
    } else {
      n->fixed = 1;
      n->color = r;
    }
  }

  /* Reuse the exact immutable portion of a register-backed variable or
   * frame slot. Track writes by *physical* home in reverse block order;
   * two distinct variable numbers can share a home. This also avoids a
   * scan of every interval and matches the default scan's frame handling. */
  for (unsigned k = 0; k < f->nb; k++) {
    unsigned write[2][16];
    for (unsigned c = 0; c < 2; c++)
      for (unsigned r = 0; r < 16; r++) write[c][r] = UINT_MAX;
    for (unsigned i = f->block[k].end; i-- > f->block[k].start;) {
      const AirValue *v = &f->v[i];
      int r = -1, cls = 0, wr = 0;
      if (v->op == AIR_VSET || v->op == AIR_VGET) {
        r = a->var_reg[v->imm];
        cls = air_is_xmm_type(f->vars[v->imm].type);
        wr = v->op == AIR_VSET;
      } else if (v->op == AIR_LOAD || v->op == AIR_STORE) {
        r = x64_promoted_frame_reg(f, gr->L, v->a);
        wr = v->op == AIR_STORE;
      }
      if (r < 0) continue;
      if (wr) {
        write[cls][r] = i;
        continue;
      }
      int id = gr->node_of_value[i];
      if (id < 0) continue;
      X64GNode *n = &gr->g.n[id];
      if (n->cls != cls || n->end > write[cls][r]) continue;
      int saved = cls ? (a->saved_xmms & (1u << r)) : (a->saved_gprs & (1u << r));
      if (!saved && (x64g_range_has(gr->calls, gr->ncalls, n->start, n->end) ||
                     x64g_range_has(gr->divs, gr->ndivs, n->start, n->end) ||
                     x64g_range_has(gr->shifts, gr->nshifts, n->start, n->end)))
        continue;
      n->fixed = 1;
      n->color = r;
    }
  }

  /* If a definition immediately feeds VSET as its last use, it may
   * compute into the home itself. Restrict to scalar integer results and
   * unique reserved homes; the old home may still be a source, so use
   * interference after the emitter's in-place rules, never just adjacency
   * in the IR. No call splitting or cross-block speculation is involved. */
  for (unsigned i = 1; i < f->nv; i++) {
    const AirValue *v = &f->v[i], *d = &f->v[i - 1];
    if (v->op != AIR_VSET || v->a != i - 1 || a->last[i - 1] != i + 1 ||
        gr->pos_block[i] != gr->pos_block[i - 1] || !a->last[i] || v->imm >= f->nvars)
      continue;
    if (!(d->op == AIR_COPY || d->op == AIR_ADD || d->op == AIR_SUB || d->op == AIR_AND ||
          d->op == AIR_OR || d->op == AIR_XOR || d->op == AIR_MUL || d->op == AIR_NEG ||
          d->op == AIR_BNOT || d->op == AIR_ZEXT || d->op == AIR_SEXT))
      continue;
    int id = gr->node_of_value[i - 1], home = a->var_reg[v->imm];
    if (id < 0 || home < 0 || !(a->saved_gprs & (1u << home)) || gr->g.n[id].cls ||
        air_is_xmm_type(f->vars[v->imm].type) || gr->g.n[id].fixed)
      continue;
    X64GNode *n = &gr->g.n[id];
    const int *adj = x64g_adj_cptr(n);
    int legal = 1;
    for (unsigned e = 0; e < n->nadj; e++) {
      X64GNode *u = &gr->g.n[adj[e]];
      if (u->fixed && u->color == home) legal = 0;
    }
    if (legal) {
      n->fixed = 1;
      n->color = home;
      n->home_def = 1;
    }
  }

  /* Reserve the incoming ABI location until the *last* direct ARG read;
   * an earlier ARG copied to another home must not overwrite an unread
   * parameter. Callee-saved/stack snapshots were already handled above. */
  unsigned lastarg[2][16] = {{0}};
  for (unsigned i = 0; i < f->block[0].end; i++)
    if (a->last[i] && f->v[i].op == AIR_ARG) {
      unsigned arg = f->v[i].imm;
      if (gr->L->arg_is_reg[arg]) lastarg[!!f->param_f64[arg]][gr->L->arg_loc[arg]] = i + 1;
    }
  for (unsigned i = 0; i < nn; i++) {
    X64GNode *n = &gr->g.n[i];
    unsigned id = n->id;
    for (unsigned r = 0; r < 16; r++)
      if (id + 1 < lastarg[n->cls][r] &&
          !(f->v[id].op == AIR_ARG && gr->L->arg_is_reg[f->v[id].imm] &&
            (unsigned)gr->L->arg_loc[f->v[id].imm] == r)) {
        n->hard |= 1u << r;
        n->forbid |= 1u << r;
      }
  }

  /* Spill costs: every definition and use adds its block weight, so a value
   * read many times in a hot block outranks a long but rarely read one. */
  for (unsigned i = 0; i < f->nv; i++) {
    uint64_t w = gr->weight[gr->pos_block[i]];
    int id = gr->node_of_value[i];
    if (id >= 0) gr->g.n[id].cost += w;
    const AirValue *v = &f->v[i];
    int ar = air_arity(v->op);
    for (int k = 0; k < ar && k < 3; k++) {
      unsigned op = k == 0 ? v->a : k == 1 ? v->b : v->c;
      int oid = op < f->nv ? gr->node_of_value[op] : -1;
      if (oid >= 0) { gr->g.n[oid].cost += w; gr->g.n[oid].uses++; }
    }
    if (v->op == AIR_CALL) {
      const AirCall *c = &f->calls[v->aux];
      for (unsigned j = 0; j < c->nargs; j++) {
        unsigned op = f->call_args[c->arg_start + j].val;
        int oid = op < f->nv ? gr->node_of_value[op] : -1;
        if (oid >= 0) { gr->g.n[oid].cost += w; gr->g.n[oid].uses++; }
      }
    }
  }

  stack = (int *)malloc(nn * sizeof *stack);
  state = (uint8_t *)calloc(nn, 1);
  if (!stack || !state) goto done;
  unsigned sp = 0;
  unsigned max_degree = 0;
  for (unsigned i = 0; i < nn; i++)
    if (gr->g.n[i].nadj > max_degree) max_degree = gr->g.n[i].nadj;
  if (!x64g_coalesce(gr)) goto done;
  if (!x64g_simplify(gr, stack, &sp, state)) goto done;
  x64g_select(gr, stack, sp);

  /* When the only register-class barrier is one known ordinary call,
   * keep a frequently used, otherwise spilled value in a caller-saved
   * register before and after the call. A private stack slot bridges the
   * two segments during call setup/execution. Ordinary colored neighbors
   * and fixed-register hazards still apply. Do not split return register
   * zero: return lowering may fuse its consumer and skip a result move. */
  for (unsigned i = 0; i < nn; i++) {
    X64GNode *n = &gr->g.n[i];
    if (!n->spilled || n->alias >= 0 || n->uses < 3 || n->split_call < 0) continue;
    unsigned avail = (n->cls ? xm : gm) & ~(n->hard | 1u);
    const int *adj = x64g_adj_cptr(n);
    for (unsigned e = 0; e < n->nadj && avail; e++) {
      int c = gr->g.n[adj[e]].color;
      if (c >= 0) avail &= ~(1u << c);
    }
    if (avail) {
      n->color = __builtin_ctz(avail);
      n->split = 1;
      n->spilled = 0;
    }
  }
  for (unsigned i = 0; i < nn; i++)
    if (gr->g.n[i].alias >= 0) {
      X64GNode *n = &gr->g.n[i], *root = &gr->g.n[x64g_root(&gr->g, (int)i)];
      n->color = root->color;
      n->spilled = root->spilled;
    }

  /* A graph spill with no register segment may use the same one-instruction
   * recipe as classic scan. Neither side of a coalesced pair may be changed,
   * and a split value still needs its call bridge. Reuse simplify scratch.
   * Cap whole-function eligibility scans; decline the remainder unchanged. */
  if ((f->x64_select & AIR_X64_SELECT_GRAPH_LEAF_REMAT) &&
      (f->x64_opt_flags & AIR_X64_OPT_REMAT) && !gr->L->abi.explicit_profile &&
      !f->x64_debug && !f->x64_cfi && !f->nasms) {
    unsigned budget = 1u << 20;
    memset(state, 0, nn);
    for (unsigned i = 0; i < nn; ++i)
      if (gr->g.n[i].alias >= 0)
        state[x64g_root(&gr->g, (int)i)] = 1;
    for (unsigned i = 0; i < nn && budget >= f->nv + f->nb; ++i) {
      X64GNode *n = &gr->g.n[i];
      if (!n->spilled || n->color >= 0 || n->cls || n->fixed || n->home_def ||
          n->split || n->alias >= 0 || state[i] || a->spill[n->id] != -1 ||
          f->v[n->id].op == AIR_PIN_ADDR || !x64_remat_cost(f, n->id)) continue;
      budget -= f->nv + f->nb;
      if (x64_remat_blocked(f, n->id)) continue;
      t.spill[n->id] = X64_REMAT;
      ++graph_remats;
    }
  }

  /* Spill slots are reused across disjoint live ranges. */
  {
    X64GNode **sv = (X64GNode **)malloc(nn * sizeof *sv);
    unsigned nsv = 0;
    if (!sv) goto done;
    for (unsigned i = 0; i < nn; i++)
      if (gr->g.n[i].spilled && t.spill[gr->g.n[i].id] != X64_REMAT)
        sv[nsv++] = &gr->g.n[i];
    x64g_spill_sort(sv, nsv);
    struct SpillHome { unsigned end, width; int slot; };
    struct SpillHome *ends = malloc((nsv ? nsv : 1) * sizeof *ends);
    unsigned nslots = 0, nhomes = 0;
    if (!ends) { free(sv); goto done; }
    for (unsigned i = 0; i < nsv; i++) {
      unsigned j = 0;
      const AirValue *v=&f->v[sv[i]->id];
      unsigned width=air_val_vec_bytes(v);
      while (j < nhomes && (ends[j].end > sv[i]->start || ends[j].width != width)) j++;
      if (j == nhomes) {
        ends[j].slot = x64_temp_slot(&nslots, v);
        ends[j].width = width;
        nhomes++;
      }
      ends[j].end=sv[i]->end;
      sv[i]->spill=ends[j].slot;
    }
    free(ends);
    free(sv);
    t.slots = nslots;
  }

  int bridge[2][16][4]; memset(bridge,-1,sizeof bridge);
  for (unsigned i = 0; i < nn; i++) {
    X64GNode *n = &gr->g.n[i];
    if (n->color >= 0) {
      t.reg[n->id] = n->color;
      t.spill[n->id] = -1;
      if (n->split) {
        const AirValue *v=&f->v[n->id];
        unsigned wc = x64_spill_class(v);
        int *slot = &bridge[n->cls][n->color][wc];
        if (*slot < 0) *slot=x64_temp_slot(&t.slots,v);
        t.spill[n->id] = *slot;
        gr->L->graph_splits = 1;
      }
      if (!n->cls && (t.saved_gprs & (1u << (unsigned)n->color)) == 0) {
        int callee = 0;
        for (int j = 0; j < x64_abi.n_saved_gprs; j++)
          if (x64_abi.saved_gprs[j] == n->color) callee = 1;
        if (callee) t.saved_gprs |= (uint16_t)(1u << (unsigned)n->color);
      }
    } else if (n->spill >= 0) {
      t.reg[n->id] = -1;
      t.spill[n->id] = n->spill;
    }
  }

  memcpy(a->reg, t.reg, (size_t)f->nv * sizeof *a->reg);
  memcpy(a->spill, t.spill, (size_t)f->nv * sizeof *a->spill);
  a->saved_gprs = t.saved_gprs;
  a->slots = t.slots;
  gr->L->remat_values += graph_remats;
  ok = 1;
  if (f->x64_opt_stats) {
    AirX64OptStats *st = f->x64_opt_stats;
    st->graph_regalloc_done++;
    st->graph_max_degree = max_degree;
    for (unsigned i = 0; i < nn; i++) {
      st->graph_merges += gr->g.n[i].alias >= 0;
      st->graph_home_defs += gr->g.n[i].home_def;
      st->graph_call_splits += gr->g.n[i].split;
    }
  }

done:
  free(t.reg);
  free(t.spill);
  free(stack);
  free(state);
  return ok;
}

/* Try graph coloring for this function. Returns 0 without modifying a->reg,
 * a->spill, a->saved_gprs or a->slots when declined. */
static int x64_graph_allocate(const AirFunction *f, AirAllocation *a, X64Layout *L,
                              const int *gpr_pool, int ngpr,
                              const int *xmm_pool, int nxmm,
                              const int *cs_pool, int n_cs,
                              uint16_t incoming_gpr_mask,
                              uint16_t incoming_xmm_mask,
                              unsigned leaf_reserved) {
  (void)incoming_gpr_mask;
  (void)incoming_xmm_mask;
  (void)leaf_reserved;
  if (AIR_X64_WIN64) return 0;
  if (f->x64_opt_stats) f->x64_opt_stats->graph_regalloc_tried++;
  if (!x64g_eligible(f, a, L)) return 0;

  X64GGraph gr = {0};
  gr.f = f;
  gr.a = a;
  gr.L = L;
  for (int j = 0; j < ngpr; j++) {
    int r = gpr_pool[j];
    if (r < 0 || r >= 16 || (a->saved_gprs & (1u << (unsigned)r))) continue;
    if (gr.gmask & (1u << (unsigned)r)) continue;
    gr.gmask |= (uint16_t)(1u << (unsigned)r);
    gr.gpal[gr.gnpal++] = r;
  }
  for (int j = 0; j < n_cs; j++) {
    int r = cs_pool[j];
    if (r < 0 || r >= 16 || (a->saved_gprs & (1u << (unsigned)r))) continue;
    if (leaf_reserved & (1u << (unsigned)r)) continue;
    if (gr.gmask & (1u << (unsigned)r)) continue;
    gr.gmask |= (uint16_t)(1u << (unsigned)r);
    gr.gpal[gr.gnpal++] = r;
  }
  for (int j = 0; j < nxmm; j++) {
    int r = xmm_pool[j];
    if (r < 0 || r >= 16) continue;
    if (gr.xmask & (1u << (unsigned)r)) continue;
    gr.xmask |= (uint16_t)(1u << (unsigned)r);
    gr.xpal[gr.xnpal++] = r;
  }
  unsigned nranges = 0;
  int has_gpr = 0, has_xmm = 0;
  for (unsigned i = 0; i < f->nv; i++) {
    if (x64g_skip_value(f, a, i)) continue;
    if (air_is_xmm_type(f->v[i].type)) has_xmm = 1; else has_gpr = 1;
    nranges += a->last[i] > x64g_range_start(f, i);
  }
  if ((has_gpr && !gr.gnpal) || (has_xmm && !gr.xnpal)) return 0;

  gr.node_of_value = (int *)malloc((size_t)f->nv * sizeof *gr.node_of_value);
  gr.pos_block = (unsigned *)malloc((size_t)f->nv * sizeof *gr.pos_block);
  gr.weight = (unsigned *)malloc((size_t)f->nb * sizeof *gr.weight);
  int ok = 0;
  if (!gr.node_of_value || !gr.pos_block || !gr.weight) goto done;
  for (unsigned i = 0; i < f->nv; i++) gr.node_of_value[i] = -1;
  for (unsigned k = 0; k < f->nb; k++)
    for (unsigned i = f->block[k].start; i < f->block[k].end; i++)
      gr.pos_block[i] = k;
  x64g_block_weights(f, gr.weight);

  /* Call-class barriers and fixed-register instructions, in position order. */
  for (unsigned i = 0; i < f->nv; i++) {
    AirOp op = f->v[i].op;
    if (op == AIR_CALL || op == AIR_BOUNDS_CHECK) {
      int parallel = op == AIR_CALL &&
          x64_parallel_call_ok(f, L, &f->calls[f->v[i].aux]);
      if (!x64g_push_pos(&gr.calls, &gr.ncalls, &gr.callcap, (int)i)) goto done;
      unsigned nc = gr.ncalls;
      uint8_t *q = (uint8_t *)realloc(gr.call_parallel, (size_t)nc);
      if (!q) goto done;
      gr.call_parallel = q;
      gr.call_parallel[nc - 1] = (uint8_t)parallel;
    } else if (op == AIR_UMULHI || op == AIR_SDIV || op == AIR_UDIV ||
               op == AIR_SMOD || op == AIR_UMOD) {
      if (!x64g_push_pos(&gr.divs, &gr.ndivs, &gr.divcap, (int)i)) goto done;
    } else if ((op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) &&
               f->v[f->v[i].b].op != AIR_IMM) {
      if (!x64g_push_pos(&gr.shifts, &gr.nshifts, &gr.shiftcap, (int)i)) goto done;
    }
  }

  if (!x64g_prepare_ranges(&gr, nranges)) goto done;
  ok = x64g_run(&gr);

done:
  free(gr.node_of_value);
  free(gr.pos_block);
  free(gr.weight);
  free(gr.segs);
  free(gr.calls);
  free(gr.call_parallel);
  free(gr.divs);
  free(gr.shifts);
  x64g_nodes_dispose(&gr.g);
  return ok;
}
