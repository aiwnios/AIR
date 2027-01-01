/* Shared natural-loop nest tree (AirLoopInfo) and lightweight affine
 * induction-variable / scalar-evolution analyzer (AirScev).
 *
 * Built read-only over AirFlow (block_flow.h) with an explicit compile-time
 * budget: scales beyond 64 blocks, inherits any CFG representation (including
 * explicit 2-target AIR_JNZ), and falls back cleanly to depth=1 on
 * irreducible cyclic SCCs.
 *
 * Header-only with static inline helpers so consumers across all targets
 * (including -Werror=unused-function hygiene checks) compile cleanly. */
#pragma once

#include "block_flow.h"
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------------------
 * Part 1: Natural-Loop Nest Tree (AirLoopInfo)
 * ------------------------------------------------------------------------- */

typedef struct {
  AirBlockId exiting; /* block inside the loop containing the exit edge */
  AirBlockId target;  /* block outside the loop reached by the exit edge */
  uint32_t edge;      /* exact AirFlow forward CSR edge index */
} AirLoopExit;

typedef struct {
  AirBlockId header;
  AirBlockId preheader;      /* unique outside predecessor dominating header, or AIR_FLOW_NONE */
  uint32_t pre_edge;         /* unique AirFlow CSR edge preheader -> header, or AIR_FLOW_NONE */
  int32_t parent;            /* enclosing loop index in AirLoopInfo.loops[], or -1 */
  uint32_t first_child;      /* first child loop index, or AIR_FLOW_NONE */
  uint32_t next_sibling;     /* next sibling loop index, or AIR_FLOW_NONE */
  uint32_t block_off;        /* slice into AirLoopInfo.blocks[] (dom preorder, header first) */
  uint32_t block_cnt;
  uint32_t latch_off;        /* slice into AirLoopInfo.latches[] (deduplicated backedge preds) */
  uint32_t latch_cnt;
  uint32_t exit_off;         /* slice into AirLoopInfo.exits[] */
  uint32_t exit_cnt;
  uint16_t depth;            /* 1 = outermost natural loop, 2 = nested, ... */
  uint8_t single_latch;      /* 1 iff latch_cnt == 1 */
  uint8_t single_exit;       /* 1 iff exit_cnt > 0 and all exit edges share one target block */
  uint8_t preheader_dedicated; /* 1 iff preheader != NONE && pre_edge != NONE && out-degree == 1 */
  uint8_t irreducible;       /* 1 if a side-entry edge not dominated by header was observed */
} AirLoop;

/* Loops in `loops[0..nloops)` are sorted outermost-to-innermost so that every
 * parent appears strictly before all of its descendants:
 *   - Forward  0 .. nloops-1 : outermost-to-innermost (topological nest order)
 *   - Reverse  nloops-1 .. 0 : innermost-to-outermost (post-order for LICM/SR/unroll)
 *
 * When a function is acyclic, nloops == 0 and all pointer arrays may be NULL
 * (zero heap allocations); use the accessor helpers below safely in all cases. */
typedef struct {
  const AirFlow *flow;     /* borrowed indexed AirFlow */
  uint32_t nb;
  AirLoop *loops;
  uint32_t nloops;
  AirBlockId *blocks;      /* packed member blocks per loop (dom preorder) */
  uint32_t nblocks;
  AirBlockId *latches;     /* packed deduplicated latch blocks per loop */
  uint32_t nlatches;
  AirLoopExit *exits;      /* packed exit edges per loop */
  uint32_t nexits;
  int32_t *block_loop;     /* nb entries: innermost enclosing loop index, or -1 */
  uint8_t *block_depth;    /* nb entries: nesting depth (irreducible SCC fallback = 1) */
  uint8_t *is_header;      /* nb entries: 1 iff block is a natural loop header */
  uint8_t has_irreducible; /* 1 if any reachable cyclic block has no dominating header */
  uint8_t truncated;       /* 1 if discovery hit the compile-time budget */
} AirLoopInfo;

static inline void air_loop_info_free(AirLoopInfo *li) {
  if (!li) return;
  free(li->loops);
  free(li->blocks);
  free(li->latches);
  free(li->exits);
  free(li->block_loop);
  free(li->block_depth);
  free(li->is_header);
  *li = (AirLoopInfo){0};
}

static inline uint8_t air_loop_depth_of(const AirLoopInfo *li, AirBlockId b) {
  if (!li || !li->block_depth || b >= li->nb) return 0;
  return li->block_depth[b];
}

static inline int32_t air_loop_of(const AirLoopInfo *li, AirBlockId b) {
  if (!li || !li->block_loop || b >= li->nb) return -1;
  return li->block_loop[b];
}

static inline int air_loop_contains(const AirLoopInfo *li, uint32_t loop_id,
                                    AirBlockId b) {
  if (!li || loop_id >= li->nloops || b >= li->nb || !li->block_loop)
    return 0;
  for (int32_t cur = li->block_loop[b]; cur >= 0; cur = li->loops[cur].parent)
    if ((uint32_t)cur == loop_id) return 1;
  return 0;
}

/* Header-hygiene-safe inline heapsort for block IDs ordered by dom preorder. */
static inline void air_loop_sort_blocks_by_enter(AirBlockId *arr, uint32_t n,
                                                 const uint32_t *enter) {
  if (n <= 1u) return;
  for (uint32_t start = n / 2u; start-- > 0;) {
    uint32_t root = start;
    for (;;) {
      uint32_t child = 2u * root + 1u;
      if (child >= n) break;
      if (child + 1u < n && enter[arr[child]] < enter[arr[child + 1u]])
        child++;
      if (enter[arr[root]] >= enter[arr[child]]) break;
      AirBlockId tmp = arr[root];
      arr[root] = arr[child];
      arr[child] = tmp;
      root = child;
    }
  }
  for (uint32_t end = n; end-- > 1u;) {
    AirBlockId tmp = arr[0];
    arr[0] = arr[end];
    arr[end] = tmp;
    uint32_t root = 0;
    for (;;) {
      uint32_t child = 2u * root + 1u;
      if (child >= end) break;
      if (child + 1u < end && enter[arr[child]] < enter[arr[child + 1u]])
        child++;
      if (enter[arr[root]] >= enter[arr[child]]) break;
      AirBlockId t2 = arr[root];
      arr[root] = arr[child];
      arr[child] = t2;
      root = child;
    }
  }
}

/* Outermost-to-innermost ordering: larger block_cnt first, then smaller enter[header]. */
static inline int air_loop_outer_before(const AirLoop *a, const AirLoop *b,
                                        const uint32_t *enter) {
  if (a->block_cnt != b->block_cnt) return a->block_cnt > b->block_cnt;
  return enter[a->header] < enter[b->header];
}

static inline void air_loop_sort_outermost(AirLoop *arr, uint32_t n,
                                           const uint32_t *enter) {
  if (n <= 1u) return;
  for (uint32_t start = n / 2u; start-- > 0;) {
    uint32_t root = start;
    for (;;) {
      uint32_t child = 2u * root + 1u;
      if (child >= n) break;
      if (child + 1u < n &&
          air_loop_outer_before(&arr[child], &arr[child + 1u], enter))
        child++;
      if (!air_loop_outer_before(&arr[root], &arr[child], enter)) break;
      AirLoop tmp = arr[root];
      arr[root] = arr[child];
      arr[child] = tmp;
      root = child;
    }
  }
  for (uint32_t end = n; end-- > 1u;) {
    AirLoop tmp = arr[0];
    arr[0] = arr[end];
    arr[end] = tmp;
    uint32_t root = 0;
    for (;;) {
      uint32_t child = 2u * root + 1u;
      if (child >= end) break;
      if (child + 1u < end &&
          air_loop_outer_before(&arr[child], &arr[child + 1u], enter))
        child++;
      if (!air_loop_outer_before(&arr[root], &arr[child], enter)) break;
      AirLoop t2 = arr[root];
      arr[root] = arr[child];
      arr[child] = t2;
      root = child;
    }
  }
}

/* Shared natural-loop backward walk from dominating latches of header `h`.
 * Uses g->queue[0..count) and g->queued[] as temporary scratch and leaves
 * g->queued[] completely cleared on return. Sets *irreducible if a non-header
 * member has a reachable predecessor not dominated by `h`. */
static inline int air_loop_collect_members(AirFlow *g, AirBlockId h,
                                           unsigned *budget, unsigned *count,
                                           AirBlockId *pre_out,
                                           uint8_t *irreducible_out) {
  *count = 0;
  if (pre_out) *pre_out = AIR_FLOW_NONE;
  if (irreducible_out) *irreducible_out = 0;
  if (!g || !g->idom || h >= g->n || !g->reachable[h] || !g->cyclic[h])
    return 0;
  unsigned n = 0;
  int back = 0, unique = (h != 0);
  AirBlockId pre = AIR_FLOW_NONE;
  uint8_t irred = 0;
  air_flow_push(g, &n, h);
  for (unsigned i = 0; i < n; i++) {
    unsigned k = g->queue[i];
    if (!air_flow_charge(budget, 1u + g->roff[k + 1] - g->roff[k])) {
      *budget = 0;
      goto clear;
    }
    for (unsigned j = g->roff[k]; j < g->roff[k + 1]; j++) {
      AirBlockId p = g->from[j];
      if (!g->reachable[p]) continue;
      if (k == h) {
        if (!air_flow_dominates(g, h, p)) {
          if (pre != AIR_FLOW_NONE && pre != p) unique = 0;
          pre = p;
        } else {
          back = 1;
          air_flow_push(g, &n, p);
        }
      } else {
        if (!air_flow_dominates(g, h, p)) {
          irred = 1;
          continue;
        }
        air_flow_push(g, &n, p);
      }
    }
  }
  if (back) {
    *count = n;
    if (pre_out && unique && pre != AIR_FLOW_NONE &&
        air_flow_dominates(g, pre, h))
      *pre_out = pre;
    if (irreducible_out) *irreducible_out = irred;
  }
clear:
  for (unsigned i = 0; i < n; i++) g->queued[g->queue[i]] = 0;
  return *count != 0;
}

/* Zero-allocation natural-loop depth computation on an indexed AirFlow.
 * Replaces legacy x64_region_depths(). Irreducible cyclic components without
 * a dominating header receive depth 1. `max_depth == 0` means uncapped (255). */
static inline void air_loop_depths(AirFlow *g, uint8_t *depth,
                                   uint8_t max_depth) {
  if (!g || !g->idom || !g->n || !depth) return;
  unsigned n = g->n, edges = g->off[n];
  uint8_t cap = max_depth ? max_depth : 255u;
  memset(depth, 0, n);
  unsigned loop_budget = 8u * (n + edges + 16u);
  for (unsigned h = 0; h < n && loop_budget; ++h) {
    if (!g->reachable[h] || !g->cyclic[h]) continue;
    unsigned e = g->roff[h];
    while (e < g->roff[h + 1] &&
           (!g->reachable[g->from[e]] || !air_flow_dominates(g, h, g->from[e])))
      ++e;
    if (e == g->roff[h + 1]) continue;
    unsigned count = 0;
    if (air_loop_collect_members(g, h, &loop_budget, &count, NULL, NULL)) {
      for (unsigned k = 0; k < count; ++k) {
        unsigned m = g->queue[k];
        if (depth[m] < cap) depth[m]++;
      }
    }
  }
  for (unsigned b = 0; b < n; ++b)
    if (g->reachable[b] && g->cyclic[b] && depth[b] == 0)
      depth[b] = 1;
}

/* Convenience helper for callers that only have an AirFunction (direct CFGs
 * without AIR_JMPI). Replaces legacy x64_loop_depths(). Caller frees result. */
static inline uint8_t *air_loop_depths_for_fn(const AirFunction *f,
                                              uint8_t max_depth) {
  if (!f || !f->nb || !f->nv || f->nb > AIR_MAX_BLOCKS || f->nv > AIR_MAX_VALUES)
    return NULL;
  for (unsigned b = 0; b < f->nb; ++b)
    if (f->block[b].exit == AIR_JMPI) return NULL;
  AirFlow g = {0};
  if (!air_flow_build(f, &g, NULL, 0) || !air_flow_index(&g)) {
    air_flow_free(&g);
    return NULL;
  }
  uint8_t *depth = (uint8_t *)malloc(g.n);
  if (depth) air_loop_depths(&g, depth, max_depth);
  air_flow_free(&g);
  return depth;
}

/* Build the full natural-loop nest tree on an indexed AirFlow `g`.
 * `f` may be NULL (or have f->nv == 0); when provided, preheaders ending in
 * AIR_JMPI are rejected. Returns 1 on success (including acyclic functions
 * with nloops == 0), 0 on invalid input or allocation failure. */
static inline int air_loop_info_build_budget(const AirFunction *f, AirFlow *g,
                                             AirLoopInfo *li,
                                             unsigned budget) {
  if (!li) return 0;
  *li = (AirLoopInfo){0};
  if (!g || !g->idom || !g->n) return 0;
  unsigned n = g->n, edges = g->off[n];
  li->flow = g;
  li->nb = n;

  /* Fast path: acyclic functions allocate zero heap memory. */
  int any_cyclic = 0;
  unsigned nh = 0;
  for (unsigned b = 0; b < n; ++b) {
    if (!g->reachable[b] || !g->cyclic[b]) continue;
    any_cyclic = 1;
    for (unsigned j = g->roff[b]; j < g->roff[b + 1]; ++j) {
      AirBlockId p = g->from[j];
      if (g->reachable[p] && air_flow_dominates(g, b, p)) {
        nh++;
        break;
      }
    }
  }
  if (!any_cyclic) return 1;

  li->block_loop = (int32_t *)malloc((size_t)n * sizeof *li->block_loop);
  li->block_depth = (uint8_t *)calloc(n, 1);
  li->is_header = (uint8_t *)calloc(n, 1);
  if (!li->block_loop || !li->block_depth || !li->is_header) {
    air_loop_info_free(li);
    return 0;
  }
  for (unsigned b = 0; b < n; ++b) li->block_loop[b] = -1;

  if (!nh) {
    for (unsigned b = 0; b < n; ++b)
      if (g->reachable[b] && g->cyclic[b]) {
        li->block_depth[b] = 1;
        li->has_irreducible = 1;
      }
    return 1;
  }

  li->loops = (AirLoop *)calloc(nh, sizeof *li->loops);
  uint32_t *mark = (uint32_t *)calloc(n, sizeof *mark);
  if (!li->loops || !mark) {
    free(mark);
    air_loop_info_free(li);
    return 0;
  }

  unsigned cap_blocks = 0, cap_latches = 0, cap_exits = 0;
  unsigned rem_budget = budget ? budget : 64u * (n + edges + 16u);
  unsigned epoch = 0;

  for (unsigned h = 0; h < n; ++h) {
    if (!g->reachable[h] || !g->cyclic[h]) continue;
    unsigned has_back = 0;
    for (unsigned j = g->roff[h]; j < g->roff[h + 1]; ++j) {
      AirBlockId p = g->from[j];
      if (g->reachable[p] && air_flow_dominates(g, h, p)) {
        has_back = 1;
        break;
      }
    }
    if (!has_back) continue;
    if (!rem_budget) {
      li->truncated = 1;
      break;
    }

    unsigned count = 0;
    AirBlockId pre = AIR_FLOW_NONE;
    uint8_t irred = 0;
    if (!air_loop_collect_members(g, h, &rem_budget, &count, &pre, &irred)) {
      if (!rem_budget) li->truncated = 1;
      continue;
    }

    /* Deduplicate latches for header `h`. */
    ++epoch;
    unsigned lcnt = 0;
    for (unsigned j = g->roff[h]; j < g->roff[h + 1]; ++j) {
      AirBlockId p = g->from[j];
      if (g->reachable[p] && air_flow_dominates(g, h, p) && mark[p] != epoch) {
        mark[p] = epoch;
        lcnt++;
      }
    }

    /* Validate preheader and find unique CSR edge pre -> h. */
    uint32_t pre_edge = AIR_FLOW_NONE;
    uint8_t dedicated = 0;
    if (pre != AIR_FLOW_NONE) {
      if (f && pre < f->nb && f->block[pre].exit == AIR_JMPI) {
        pre = AIR_FLOW_NONE;
      } else {
        unsigned n_pre_edges = 0;
        for (unsigned e = g->off[pre]; e < g->off[pre + 1]; ++e) {
          if (g->to[e] == h) {
            pre_edge = e;
            n_pre_edges++;
          }
        }
        if (n_pre_edges != 1u) {
          pre_edge = AIR_FLOW_NONE;
        } else if (g->off[pre + 1] - g->off[pre] == 1u) {
          dedicated = 1;
        }
      }
    }

    /* Grow packed member / latch arrays cleanly. */
    if (li->nblocks + count > cap_blocks) {
      unsigned nc = cap_blocks ? cap_blocks * 2u : (count > 64u ? count : 64u);
      while (nc < li->nblocks + count) nc *= 2u;
      AirBlockId *nb_arr = (AirBlockId *)realloc(li->blocks, (size_t)nc * sizeof *nb_arr);
      if (!nb_arr) { free(mark); air_loop_info_free(li); return 0; }
      li->blocks = nb_arr;
      cap_blocks = nc;
    }
    if (li->nlatches + lcnt > cap_latches) {
      unsigned nc = cap_latches ? cap_latches * 2u : (lcnt > 16u ? lcnt : 16u);
      while (nc < li->nlatches + lcnt) nc *= 2u;
      AirBlockId *nl_arr = (AirBlockId *)realloc(li->latches, (size_t)nc * sizeof *nl_arr);
      if (!nl_arr) { free(mark); air_loop_info_free(li); return 0; }
      li->latches = nl_arr;
      cap_latches = nc;
    }

    AirLoop *lp = &li->loops[li->nloops++];
    lp->header = h;
    lp->preheader = pre;
    lp->pre_edge = pre_edge;
    lp->parent = -1;
    lp->first_child = AIR_FLOW_NONE;
    lp->next_sibling = AIR_FLOW_NONE;
    lp->block_off = li->nblocks;
    lp->block_cnt = count;
    lp->latch_off = li->nlatches;
    lp->latch_cnt = lcnt;
    lp->single_latch = (lcnt == 1u);
    lp->preheader_dedicated = dedicated;
    lp->irreducible = irred;

    memcpy(li->blocks + li->nblocks, g->queue, (size_t)count * sizeof *li->blocks);
    air_loop_sort_blocks_by_enter(li->blocks + li->nblocks, count, g->enter);
    li->nblocks += count;

    ++epoch;
    for (unsigned j = g->roff[h]; j < g->roff[h + 1]; ++j) {
      AirBlockId p = g->from[j];
      if (g->reachable[p] && air_flow_dominates(g, h, p) && mark[p] != epoch) {
        mark[p] = epoch;
        li->latches[li->nlatches++] = p;
      }
    }
    li->is_header[h] = 1;
  }

  /* Sort loops outermost-to-innermost, then build the nest tree in one pass. */
  air_loop_sort_outermost(li->loops, li->nloops, g->enter);
  for (uint32_t i = 0; i < li->nloops; ++i) {
    AirLoop *lp = &li->loops[i];
    int32_t parent = li->block_loop[lp->header];
    lp->parent = parent;
    lp->depth = parent < 0 ? 1u : (uint16_t)(li->loops[parent].depth + 1u);
    if (parent >= 0) {
      lp->next_sibling = li->loops[parent].first_child;
      li->loops[parent].first_child = i;
    }
    uint8_t d = lp->depth > 255u ? 255u : (uint8_t)lp->depth;
    for (uint32_t k = 0; k < lp->block_cnt; ++k) {
      AirBlockId b = li->blocks[lp->block_off + k];
      li->block_loop[b] = (int32_t)i;
      li->block_depth[b] = d;
    }
  }

  /* Compute exit edges for every discovered loop. */
  for (uint32_t i = 0; i < li->nloops; ++i) {
    AirLoop *lp = &li->loops[i];
    ++epoch;
    for (uint32_t k = 0; k < lp->block_cnt; ++k)
      mark[li->blocks[lp->block_off + k]] = epoch;
    lp->exit_off = li->nexits;
    AirBlockId uniq_target = AIR_FLOW_NONE;
    int multi_target = 0;
    for (uint32_t k = 0; k < lp->block_cnt; ++k) {
      AirBlockId b = li->blocks[lp->block_off + k];
      for (unsigned e = g->off[b]; e < g->off[b + 1]; ++e) {
        AirBlockId t = g->to[e];
        if (mark[t] == epoch) continue;
        if (li->nexits == cap_exits) {
          unsigned nc = cap_exits ? cap_exits * 2u : 32u;
          AirLoopExit *ne_arr = (AirLoopExit *)realloc(li->exits, (size_t)nc * sizeof *ne_arr);
          if (!ne_arr) { free(mark); air_loop_info_free(li); return 0; }
          li->exits = ne_arr;
          cap_exits = nc;
        }
        li->exits[li->nexits++] = (AirLoopExit){.exiting = b, .target = t, .edge = e};
        if (uniq_target == AIR_FLOW_NONE) uniq_target = t;
        else if (uniq_target != t) multi_target = 1;
      }
    }
    lp->exit_cnt = li->nexits - lp->exit_off;
    lp->single_exit = (lp->exit_cnt > 0 && !multi_target) ? 1u : 0u;
  }

  /* Irreducible cyclic SCC fallback (also covers budget-truncated cycles). */
  for (unsigned b = 0; b < n; ++b) {
    if (g->reachable[b] && g->cyclic[b] && li->block_depth[b] == 0) {
      li->block_depth[b] = 1;
      li->has_irreducible = 1;
    }
  }

  free(mark);
  return 1;
}

static inline int air_loop_info_build(const AirFunction *f, AirFlow *g,
                                      AirLoopInfo *li) {
  return air_loop_info_build_budget(f, g, li, 0);
}

/* ---------------------------------------------------------------------------
 * Part 2: Lightweight Affine IV / Scalar-Evolution Analyzer (AirScev)
 * ------------------------------------------------------------------------- */

typedef enum {
  AIR_SCEV_UNKNOWN = 0,
  AIR_SCEV_CONST,      /* 64-bit integer constant in `imm` */
  AIR_SCEV_INVARIANT,  /* loop-invariant value or slot (`a`, tagged if slot) */
  AIR_SCEV_ADD_REC,    /* {start(a), +, step(b)}_loop_id */
  AIR_SCEV_ADD,        /* a + b */
  AIR_SCEV_MUL_CONST,  /* a * imm */
  AIR_SCEV_MUL_INV     /* a * b (b is loop-invariant) */
} AirScevKind;

typedef enum {
  AIR_SCEV_WRAP_NONE = 0,
  AIR_SCEV_NSW       = 1u << 0, /* proven no signed wrap (ready for AIR_FLAG_NSW) */
  AIR_SCEV_NUW       = 1u << 1, /* proven no unsigned wrap */
  AIR_SCEV_SEXT32    = 1u << 2, /* sign-extended 32-bit recurrence / value */
  AIR_SCEV_ZEXT32    = 1u << 3  /* zero-extended 32-bit recurrence / value */
} AirScevFlags;

/* High bit in AirScevNode.a distinguishes an AirVar slot ID from an
 * AirValue index / SSA value ID inside AIR_SCEV_INVARIANT nodes. */
#define AIR_SCEV_INV_SLOT_BIT UINT32_C(0x80000000)

typedef struct {
  AirScevKind kind;
  uint8_t flags;      /* AirScevFlags */
  uint8_t width_bits; /* 32 or 64 (0 for unknown) */
  uint32_t loop_id;   /* loop index for AIR_SCEV_ADD_REC */
  uint32_t a, b;      /* child AirScevId (or value/slot id for INVARIANT) */
  int64_t imm;        /* constant or scale */
} AirScevNode;

/* Optional SSA/phi view (e.g. AirCross or future canonical AirSsa).
 * IDs in SSA mode are 1-based (1..max_id), matching AirCrossValue. */
typedef struct {
  unsigned max_id;
  unsigned (*root_of)(const void *ctx, unsigned id);
  AirBlockId (*block_of)(const void *ctx, unsigned id);
  /* Return number of phi inputs (0 if `id` is not a phi); fill preds/vals up
   * to `cap` and return actual input count (> cap signals overflow). */
  unsigned (*phi_inputs)(const void *ctx, unsigned id, AirBlockId *preds,
                         unsigned *vals, unsigned cap);
  const void *ctx;
} AirScevSsaView;

typedef struct {
  const AirFunction *f;
  const AirLoopInfo *li;
  const AirScevSsaView *ssa; /* NULL => AirVar mode over f; non-NULL => SSA mode */
  AirScevNode *nodes;
  uint32_t nnodes, cap, max_nodes;
  /* Per-loop cached analysis state (invalidated when active_loop changes). */
  uint32_t active_loop;
  uint32_t *val_cache;   /* 0=unvisited, UINT32_MAX=visiting, UINT32_MAX-1=UNKNOWN, else AirScevId */
  uint32_t cache_len;
  uint32_t *slot_writes; /* nvars: number of VSETs in active_loop */
  uint32_t *slot_vset;   /* nvars: sole VSET value index in active_loop */
  AirBlockId *slot_def_blk; /* nvars: block of sole VSET in active_loop */
  uint32_t *slot_scev;   /* nvars: cached pre-update AirScevId for slot in active_loop */
  uint8_t *slot_state;   /* nvars: 0=unvisited, 1=visiting, 2=done */
} AirScev;

typedef struct {
  uint32_t loop_id;
  AirBlockId exiting_block;
  AirBlockId exit_block;
  uint32_t iv_scev;      /* AIR_SCEV_ADD_REC for the tested induction variable */
  uint32_t base_scev;    /* initial value at loop entry */
  int64_t step;          /* constant nonzero step */
  uint32_t limit_scev;   /* loop-invariant bound expression */
  AirCc cc;              /* continue condition: loop stays inside while (iv cc limit) */
  uint8_t post_tested;   /* 1 if the exit tests the post-incremented IV (latch exit) */
  uint8_t has_const_trip;
  uint64_t const_trip;
  uint8_t flags;         /* AirScevFlags */
} AirTripCount;

typedef struct {
  uint32_t base_scev;      /* loop-invariant base pointer expression (0 if none) */
  uint32_t step_scev;      /* step expression per iteration (CONST or INVARIANT) */
  int64_t stride;          /* constant byte stride per iteration when has_const_stride */
  int64_t offset;          /* constant byte offset from base_scev */
  uint32_t iv_scev;        /* underlying AIR_SCEV_ADD_REC node */
  uint8_t has_const_stride;
  uint8_t flags;           /* AirScevFlags */
} AirAffineAddr;

static inline void air_scev_free(AirScev *sc) {
  if (!sc) return;
  free(sc->nodes);
  free(sc->val_cache);
  free(sc->slot_writes);
  free(sc->slot_vset);
  free(sc->slot_def_blk);
  free(sc->slot_scev);
  free(sc->slot_state);
  *sc = (AirScev){0};
}

static inline int air_scev_init_mode(AirScev *sc, const AirFunction *f,
                                     const AirLoopInfo *li,
                                     const AirScevSsaView *ssa) {
  if (!sc) return 0;
  *sc = (AirScev){0};
  if (!f || !li || !li->flow) return 0;
  sc->f = f;
  sc->li = li;
  sc->ssa = ssa;
  sc->active_loop = UINT32_MAX;
  sc->max_nodes = 4096u;
  sc->cap = 64u;
  sc->nodes = (AirScevNode *)calloc(sc->cap, sizeof *sc->nodes);
  sc->cache_len = ssa ? (ssa->max_id + 1u) : (f->nv + 1u);
  sc->val_cache = (uint32_t *)calloc(sc->cache_len, sizeof *sc->val_cache);
  if (!sc->nodes || !sc->val_cache) {
    air_scev_free(sc);
    return 0;
  }
  sc->nnodes = 1u; /* index 0 is AIR_SCEV_UNKNOWN */
  if (!ssa && f->nvars) {
    sc->slot_writes = (uint32_t *)calloc(f->nvars, sizeof *sc->slot_writes);
    sc->slot_vset = (uint32_t *)calloc(f->nvars, sizeof *sc->slot_vset);
    sc->slot_def_blk = (AirBlockId *)calloc(f->nvars, sizeof *sc->slot_def_blk);
    sc->slot_scev = (uint32_t *)calloc(f->nvars, sizeof *sc->slot_scev);
    sc->slot_state = (uint8_t *)calloc(f->nvars, 1);
    if (!sc->slot_writes || !sc->slot_vset || !sc->slot_def_blk ||
        !sc->slot_scev || !sc->slot_state) {
      air_scev_free(sc);
      return 0;
    }
  }
  return 1;
}

static inline int air_scev_init_air(AirScev *sc, const AirFunction *f,
                                    const AirLoopInfo *li) {
  return air_scev_init_mode(sc, f, li, NULL);
}

static inline int air_scev_init_ssa(AirScev *sc, const AirFunction *f,
                                    const AirLoopInfo *li,
                                    const AirScevSsaView *ssa) {
  return air_scev_init_mode(sc, f, li, ssa);
}

static inline const AirScevNode *air_scev_node(const AirScev *sc, uint32_t id) {
  if (!sc || !sc->nodes || id >= sc->nnodes) return NULL;
  return &sc->nodes[id];
}

static inline uint32_t air_scev_alloc(AirScev *sc, AirScevNode node) {
  if (!sc || sc->nnodes >= sc->max_nodes) return 0;
  /* Structural dedup over recent nodes keeps the table compact. */
  uint32_t start = sc->nnodes > 64u ? sc->nnodes - 64u : 1u;
  for (uint32_t i = start; i < sc->nnodes; ++i) {
    const AirScevNode *e = &sc->nodes[i];
    if (e->kind == node.kind && e->flags == node.flags &&
        e->width_bits == node.width_bits && e->loop_id == node.loop_id &&
        e->a == node.a && e->b == node.b && e->imm == node.imm)
      return i;
  }
  if (sc->nnodes == sc->cap) {
    uint32_t nc = sc->cap * 2u;
    if (nc > sc->max_nodes) nc = sc->max_nodes;
    AirScevNode *grown = (AirScevNode *)realloc(sc->nodes, (size_t)nc * sizeof *grown);
    if (!grown) return 0;
    sc->nodes = grown;
    sc->cap = nc;
  }
  uint32_t id = sc->nnodes++;
  sc->nodes[id] = node;
  return id;
}

static inline uint32_t air_scev_const(AirScev *sc, int64_t imm,
                                      uint8_t width_bits) {
  return air_scev_alloc(sc, (AirScevNode){.kind = AIR_SCEV_CONST,
                                          .width_bits = width_bits ? width_bits : 64u,
                                          .imm = imm});
}

static inline uint32_t air_scev_invariant(AirScev *sc, uint32_t ref,
                                          uint8_t width_bits, uint8_t flags) {
  return air_scev_alloc(sc, (AirScevNode){.kind = AIR_SCEV_INVARIANT,
                                          .flags = flags,
                                          .width_bits = width_bits ? width_bits : 64u,
                                          .a = ref});
}

static inline uint8_t air_scev_val_wrap_flags(const AirValue *v) {
  uint8_t flags = AIR_SCEV_WRAP_NONE;
#ifdef AIR_FLAG_NSW
  if (v && (v->flags & AIR_FLAG_NSW)) flags |= AIR_SCEV_NSW;
#endif
#ifdef AIR_FLAG_NUW
  if (v && (v->flags & AIR_FLAG_NUW)) flags |= AIR_SCEV_NUW;
#endif
  (void)v;
  return flags;
}

static inline int air_scev_is_invariant_rec(const AirScev *sc, uint32_t loop_id,
                                            uint32_t id, unsigned depth) {
  if (!sc || !id || id >= sc->nnodes || depth > 16u) return 0;
  const AirScevNode *n = &sc->nodes[id];
  switch (n->kind) {
  case AIR_SCEV_CONST:
  case AIR_SCEV_INVARIANT:
    return 1;
  case AIR_SCEV_ADD_REC:
    if (n->loop_id == loop_id) return 0;
    /* An outer loop's recurrence is invariant inside an inner loop. */
    return !air_loop_contains(sc->li, loop_id, sc->li->loops[n->loop_id].header);
  case AIR_SCEV_ADD:
  case AIR_SCEV_MUL_INV:
    return air_scev_is_invariant_rec(sc, loop_id, n->a, depth + 1u) &&
           air_scev_is_invariant_rec(sc, loop_id, n->b, depth + 1u);
  case AIR_SCEV_MUL_CONST:
    return air_scev_is_invariant_rec(sc, loop_id, n->a, depth + 1u);
  default:
    return 0;
  }
}

static inline int air_scev_is_invariant(const AirScev *sc, uint32_t loop_id,
                                        uint32_t id) {
  return air_scev_is_invariant_rec(sc, loop_id, id, 0);
}

static inline uint32_t air_scev_mul_const(AirScev *sc, uint32_t a, int64_t k,
                                          uint8_t flags, unsigned depth);
static inline uint32_t air_scev_add(AirScev *sc, uint32_t loop_id, uint32_t a,
                                    uint32_t b, uint8_t flags, unsigned depth);

static inline uint32_t air_scev_neg(AirScev *sc, uint32_t a, unsigned depth) {
  return air_scev_mul_const(sc, a, -1, AIR_SCEV_WRAP_NONE, depth + 1u);
}

static inline uint32_t air_scev_mul_const(AirScev *sc, uint32_t a, int64_t k,
                                          uint8_t flags, unsigned depth) {
  if (!a || depth > 16u) return 0;
  if (k == 0) return air_scev_const(sc, 0, 64u);
  if (k == 1) return a;
  AirScevNode na = sc->nodes[a];
  if (na.kind == AIR_SCEV_CONST) {
    uint64_t prod = (uint64_t)na.imm * (uint64_t)k;
    return air_scev_const(sc, (int64_t)prod, na.width_bits);
  }
  if (na.kind == AIR_SCEV_MUL_CONST) {
    uint64_t prod = (uint64_t)na.imm * (uint64_t)k;
    return air_scev_mul_const(sc, na.a, (int64_t)prod,
                              (uint8_t)(na.flags & flags), depth + 1u);
  }
  if (na.kind == AIR_SCEV_ADD) {
    uint32_t la = air_scev_mul_const(sc, na.a, k, flags, depth + 1u);
    uint32_t lb = air_scev_mul_const(sc, na.b, k, flags, depth + 1u);
    if (la && lb)
      return air_scev_add(sc, sc->active_loop, la, lb,
                          (uint8_t)(na.flags & flags), depth + 1u);
  }
  if (na.kind == AIR_SCEV_ADD_REC) {
    /* Only distribute through 32-bit wrapped recurrences when wrap flags allow. */
    if ((na.flags & (AIR_SCEV_SEXT32 | AIR_SCEV_ZEXT32)) &&
        !(na.flags & (AIR_SCEV_NSW | AIR_SCEV_NUW))) {
      return air_scev_alloc(sc, (AirScevNode){.kind = AIR_SCEV_MUL_CONST,
                                              .flags = flags,
                                              .width_bits = na.width_bits,
                                              .a = a,
                                              .imm = k});
    }
    uint32_t nb = air_scev_mul_const(sc, na.a, k, flags, depth + 1u);
    uint32_t ns = air_scev_mul_const(sc, na.b, k, flags, depth + 1u);
    if (!nb || !ns) return 0;
    return air_scev_alloc(sc, (AirScevNode){.kind = AIR_SCEV_ADD_REC,
                                            .flags = (uint8_t)(na.flags & flags),
                                            .width_bits = na.width_bits,
                                            .loop_id = na.loop_id,
                                            .a = nb,
                                            .b = ns});
  }
  return air_scev_alloc(sc, (AirScevNode){.kind = AIR_SCEV_MUL_CONST,
                                          .flags = flags,
                                          .width_bits = na.width_bits,
                                          .a = a,
                                          .imm = k});
}

static inline uint32_t air_scev_mul_inv(AirScev *sc, uint32_t loop_id,
                                        uint32_t a, uint32_t b, uint8_t flags,
                                        unsigned depth) {
  if (!a || !b || depth > 16u) return 0;
  AirScevNode na = sc->nodes[a], nb = sc->nodes[b];
  if (nb.kind == AIR_SCEV_CONST)
    return air_scev_mul_const(sc, a, nb.imm, flags, depth + 1u);
  if (na.kind == AIR_SCEV_CONST)
    return air_scev_mul_const(sc, b, na.imm, flags, depth + 1u);
  int a_inv = air_scev_is_invariant(sc, loop_id, a);
  int b_inv = air_scev_is_invariant(sc, loop_id, b);
  if (!a_inv && !b_inv) return 0; /* nonlinear product iv * iv */
  if (a_inv && !b_inv) {
    uint32_t t = a; a = b; b = t;
    na = sc->nodes[a];
  }
  if (na.kind == AIR_SCEV_ADD_REC && na.loop_id == loop_id) {
    if ((na.flags & (AIR_SCEV_SEXT32 | AIR_SCEV_ZEXT32)) &&
        !(na.flags & (AIR_SCEV_NSW | AIR_SCEV_NUW)))
      return air_scev_alloc(sc, (AirScevNode){.kind = AIR_SCEV_MUL_INV,
                                              .flags = flags,
                                              .width_bits = na.width_bits,
                                              .a = a,
                                              .b = b});
    uint32_t start = air_scev_mul_inv(sc, loop_id, na.a, b, flags, depth + 1u);
    uint32_t step = air_scev_mul_inv(sc, loop_id, na.b, b, flags, depth + 1u);
    if (!start || !step) return 0;
    return air_scev_alloc(sc, (AirScevNode){.kind = AIR_SCEV_ADD_REC,
                                            .flags = (uint8_t)(na.flags & flags),
                                            .width_bits = na.width_bits,
                                            .loop_id = loop_id,
                                            .a = start,
                                            .b = step});
  }
  return air_scev_alloc(sc, (AirScevNode){.kind = AIR_SCEV_MUL_INV,
                                          .flags = flags,
                                          .width_bits = na.width_bits,
                                          .a = a,
                                          .b = b});
}

static inline uint32_t air_scev_add(AirScev *sc, uint32_t loop_id, uint32_t a,
                                    uint32_t b, uint8_t flags, unsigned depth) {
  if (!a || !b || depth > 16u) return 0;
  AirScevNode na = sc->nodes[a], nb = sc->nodes[b];
  if (na.kind == AIR_SCEV_CONST && nb.kind == AIR_SCEV_CONST) {
    uint64_t sum = (uint64_t)na.imm + (uint64_t)nb.imm;
    return air_scev_const(sc, (int64_t)sum, na.width_bits);
  }
  if (na.kind == AIR_SCEV_CONST && na.imm == 0) return b;
  if (nb.kind == AIR_SCEV_CONST && nb.imm == 0) return a;
  /* Fold ADD_REC + ADD_REC on the same loop. */
  if (na.kind == AIR_SCEV_ADD_REC && nb.kind == AIR_SCEV_ADD_REC &&
      na.loop_id == nb.loop_id &&
      !((na.flags | nb.flags) & (AIR_SCEV_SEXT32 | AIR_SCEV_ZEXT32))) {
    uint32_t start = air_scev_add(sc, loop_id, na.a, nb.a, flags, depth + 1u);
    uint32_t step = air_scev_add(sc, loop_id, na.b, nb.b, flags, depth + 1u);
    if (!start || !step) return 0;
    if (sc->nodes[step].kind == AIR_SCEV_CONST && sc->nodes[step].imm == 0)
      return start;
    return air_scev_alloc(sc, (AirScevNode){.kind = AIR_SCEV_ADD_REC,
                                            .flags = (uint8_t)(na.flags & nb.flags & flags),
                                            .width_bits = na.width_bits,
                                            .loop_id = na.loop_id,
                                            .a = start,
                                            .b = step});
  }
  /* Fold ADD_REC + invariant into ADD_REC{start + inv, +, step}. */
  if (na.kind == AIR_SCEV_ADD_REC && na.loop_id == loop_id &&
      air_scev_is_invariant(sc, loop_id, b)) {
    if (!((na.flags & (AIR_SCEV_SEXT32 | AIR_SCEV_ZEXT32)) &&
          !(na.flags & (AIR_SCEV_NSW | AIR_SCEV_NUW)))) {
      uint32_t start = air_scev_add(sc, loop_id, na.a, b, flags, depth + 1u);
      if (!start) return 0;
      return air_scev_alloc(sc, (AirScevNode){.kind = AIR_SCEV_ADD_REC,
                                              .flags = (uint8_t)(na.flags & flags),
                                              .width_bits = na.width_bits,
                                              .loop_id = loop_id,
                                              .a = start,
                                              .b = na.b});
    }
  }
  if (nb.kind == AIR_SCEV_ADD_REC && nb.loop_id == loop_id &&
      air_scev_is_invariant(sc, loop_id, a)) {
    return air_scev_add(sc, loop_id, b, a, flags, depth + 1u);
  }
  /* Canonicalize constant on RHS and flatten (x + c1) + c2. */
  if (na.kind == AIR_SCEV_CONST && nb.kind != AIR_SCEV_CONST) {
    uint32_t t = a; a = b; b = t;
    na = sc->nodes[a]; nb = sc->nodes[b];
  }
  if (na.kind == AIR_SCEV_ADD && nb.kind == AIR_SCEV_CONST &&
      sc->nodes[na.b].kind == AIR_SCEV_CONST) {
    uint32_t c = air_scev_const(sc, (int64_t)((uint64_t)sc->nodes[na.b].imm + (uint64_t)nb.imm),
                                na.width_bits);
    return air_scev_add(sc, loop_id, na.a, c, (uint8_t)(na.flags & flags), depth + 1u);
  }
  return air_scev_alloc(sc, (AirScevNode){.kind = AIR_SCEV_ADD,
                                          .flags = flags,
                                          .width_bits = na.width_bits,
                                          .a = a,
                                          .b = b});
}

/* Prepare per-loop AirVar write summary when switching loops in AirVar mode. */
static inline void air_scev_select_loop(AirScev *sc, uint32_t loop_id) {
  if (sc->active_loop == loop_id) return;
  sc->active_loop = loop_id;
  memset(sc->val_cache, 0, (size_t)sc->cache_len * sizeof *sc->val_cache);
  if (sc->ssa || !sc->f->nvars || loop_id >= sc->li->nloops) return;
  const AirFunction *f = sc->f;
  const AirLoop *lp = &sc->li->loops[loop_id];
  memset(sc->slot_writes, 0, (size_t)f->nvars * sizeof *sc->slot_writes);
  memset(sc->slot_vset, 0, (size_t)f->nvars * sizeof *sc->slot_vset);
  memset(sc->slot_def_blk, 0, (size_t)f->nvars * sizeof *sc->slot_def_blk);
  memset(sc->slot_scev, 0, (size_t)f->nvars * sizeof *sc->slot_scev);
  memset(sc->slot_state, 0, f->nvars);
  for (uint32_t k = 0; k < lp->block_cnt; ++k) {
    AirBlockId b = sc->li->blocks[lp->block_off + k];
    if (b >= f->nb) continue;
    const AirBlock *bb = &f->block[b];
    for (unsigned i = bb->start; i < bb->end; ++i) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_VSET && v->imm < f->nvars) {
        unsigned s = (unsigned)v->imm;
        sc->slot_writes[s]++;
        sc->slot_vset[s] = i;
        sc->slot_def_blk[s] = b;
      }
    }
  }
}

/* Check whether `def_b` executes on every iteration of `loop_id` (dominates
 * every latch of `loop_id` and is not inside a nested child loop). */
static inline int air_scev_runs_once_per_iter(const AirLoopInfo *li,
                                              uint32_t loop_id,
                                              AirBlockId def_b) {
  const AirLoop *lp = &li->loops[loop_id];
  if (li->block_loop[def_b] != (int32_t)loop_id) return 0;
  for (uint32_t k = 0; k < lp->latch_cnt; ++k) {
    if (!air_flow_dominates(li->flow, def_b, li->latches[lp->latch_off + k]))
      return 0;
  }
  return 1;
}

static inline uint32_t air_scev_eval_air(AirScev *sc, uint32_t loop_id,
                                         unsigned val_id, unsigned depth);
static inline uint32_t air_scev_eval_ssa(AirScev *sc, uint32_t loop_id,
                                         unsigned ssa_id, unsigned depth);

/* Find the loop-entry base value for an AirVar slot `s` entering `loop_id`. */
static inline uint32_t air_scev_slot_init(AirScev *sc, uint32_t loop_id,
                                          unsigned slot, unsigned depth) {
  const AirFunction *f = sc->f;
  const AirLoop *lp = &sc->li->loops[loop_id];
  uint8_t wbits = (uint8_t)air_int_width(f->vars[slot].type);
  if (!wbits) wbits = 64u;
  if (lp->preheader != AIR_FLOW_NONE && lp->preheader < f->nb) {
    /* Walk up the dominator tree from preheader (bounded) looking for the
     * nearest dominating VSET to `slot` with no intervening multi-pred merge
     * that could carry another definition. */
    AirBlockId cur = lp->preheader;
    for (unsigned hops = 0; hops < 8u && cur < f->nb; ++hops) {
      const AirBlock *bb = &f->block[cur];
      for (unsigned i = bb->end; i-- > bb->start;) {
        const AirValue *v = &f->v[i];
        if (v->op == AIR_VSET && (unsigned)v->imm == slot) {
          uint32_t init = air_scev_eval_air(sc, loop_id, v->a, depth + 1u);
          if (init && air_scev_is_invariant(sc, loop_id, init)) return init;
          return air_scev_invariant(sc, v->a, wbits, AIR_SCEV_WRAP_NONE);
        }
      }
      if (cur == 0) break;
      const AirFlow *g = sc->li->flow;
      if (g->roff[cur + 1] - g->roff[cur] != 1u) break;
      AirBlockId next = g->from[g->roff[cur]];
      if (next == cur || air_loop_contains(sc->li, loop_id, next)) break;
      cur = next;
    }
  }
  return air_scev_invariant(sc, AIR_SCEV_INV_SLOT_BIT | slot, wbits,
                            AIR_SCEV_WRAP_NONE);
}

/* Strip COPY and track 32-bit SEXT/ZEXT when matching a recurrence RHS. */
static inline unsigned air_scev_peel_ext(const AirFunction *f, unsigned id,
                                         uint8_t *ext_flags) {
  for (unsigned steps = 0; steps < 8u && id < f->nv; ++steps) {
    const AirValue *v = &f->v[id];
    if (v->op == AIR_COPY && !v->aux && !v->symbol_kind) {
      id = v->a;
      continue;
    }
    if (v->op == AIR_SEXT && v->aux == 4 && !v->symbol_kind) {
      if (ext_flags) *ext_flags |= AIR_SCEV_SEXT32;
      id = v->a;
      continue;
    }
    if (v->op == AIR_ZEXT && v->aux == 4 && !v->symbol_kind) {
      if (ext_flags) *ext_flags |= AIR_SCEV_ZEXT32;
      id = v->a;
      continue;
    }
    break;
  }
  return id;
}

/* Analyze an AirVar slot `slot` in `loop_id` (returns its pre-update SCEV). */
static inline uint32_t air_scev_eval_slot(AirScev *sc, uint32_t loop_id,
                                          unsigned slot, unsigned depth) {
  const AirFunction *f = sc->f;
  if (slot >= f->nvars || depth > 16u) return 0;
  if (sc->slot_state[slot] == 2u) return sc->slot_scev[slot];
  if (sc->slot_state[slot] == 1u) return 0; /* cycle */
  sc->slot_state[slot] = 1u;
  uint32_t res = 0;
  uint8_t wbits = (uint8_t)air_int_width(f->vars[slot].type);
  if (!wbits) {
    sc->slot_state[slot] = 2u;
    sc->slot_scev[slot] = 0;
    return 0;
  }
  unsigned nw = sc->slot_writes[slot];
  if (nw == 0) {
    res = air_scev_slot_init(sc, loop_id, slot, depth + 1u);
    sc->slot_state[slot] = 2u;
    sc->slot_scev[slot] = res;
    return res;
  }
  if (nw == 1u) {
    AirBlockId def_b = sc->slot_def_blk[slot];
    unsigned vset_id = sc->slot_vset[slot];
    if (air_scev_runs_once_per_iter(sc->li, loop_id, def_b)) {
      const AirValue *vs = &f->v[vset_id];
      uint8_t wrap = 0;
      unsigned rhs_id = air_scev_peel_ext(f, vs->a, &wrap);
      const AirValue *rhs = rhs_id < f->nv ? &f->v[rhs_id] : NULL;
      if (rhs && !rhs->aux && !rhs->symbol_kind &&
          (rhs->op == AIR_ADD || rhs->op == AIR_SUB)) {
        if (wrap & AIR_SCEV_SEXT32) {
          if (air_val_has_nsw32(rhs)) wrap |= AIR_SCEV_NSW;
        } else {
          wrap |= air_scev_val_wrap_flags(rhs);
        }
        unsigned a_id = air_scev_peel_ext(f, rhs->a, NULL);
        unsigned b_id = air_scev_peel_ext(f, rhs->b, NULL);
        int a_self = (a_id < f->nv && f->v[a_id].op == AIR_VGET &&
                      (unsigned)f->v[a_id].imm == slot && a_id < vset_id);
        int b_self = (rhs->op == AIR_ADD && b_id < f->nv &&
                      f->v[b_id].op == AIR_VGET &&
                      (unsigned)f->v[b_id].imm == slot && b_id < vset_id);
        if (a_self ^ b_self) {
          unsigned step_val = a_self ? rhs->b : rhs->a;
          uint32_t step = air_scev_eval_air(sc, loop_id, step_val, depth + 1u);
          if (step && air_scev_is_invariant(sc, loop_id, step)) {
            if (rhs->op == AIR_SUB) step = air_scev_neg(sc, step, depth + 1u);
            if (step && !(sc->nodes[step].kind == AIR_SCEV_CONST &&
                          sc->nodes[step].imm == 0)) {
              uint32_t base = air_scev_slot_init(sc, loop_id, slot, depth + 1u);
              if (base) {
                uint8_t rbits = (wrap & (AIR_SCEV_SEXT32 | AIR_SCEV_ZEXT32))
                                    ? 32u : wbits;
                res = air_scev_alloc(sc, (AirScevNode){
                    .kind = AIR_SCEV_ADD_REC,
                    .flags = wrap,
                    .width_bits = rbits,
                    .loop_id = loop_id,
                    .a = base,
                    .b = step});
              }
            }
          }
        }
      }
    }
  }
  sc->slot_state[slot] = 2u;
  sc->slot_scev[slot] = res;
  return res;
}

static inline int64_t air_scev_imm_val(AirType t, uint64_t imm) {
  if (t == AIR_I8)  return (int64_t)(int8_t)(uint8_t)imm;
  if (t == AIR_I16) return (int64_t)(int16_t)(uint16_t)imm;
  if (t == AIR_I32) return (int64_t)(int32_t)(uint32_t)imm;
  if (t == AIR_U8)  return (int64_t)(uint64_t)(uint8_t)imm;
  if (t == AIR_U16) return (int64_t)(uint64_t)(uint16_t)imm;
  if (t == AIR_U32) return (int64_t)(uint64_t)(uint32_t)imm;
  return (int64_t)imm;
}

static inline uint32_t air_scev_eval_op(AirScev *sc, uint32_t loop_id,
                                        const AirValue *v, uint32_t a_sc,
                                        uint32_t b_sc, unsigned depth) {
  uint8_t wbits = (uint8_t)air_int_width(v->type);
  if (!wbits || v->symbol_kind) return 0;
  uint8_t wflags = air_scev_val_wrap_flags(v);
  switch (v->op) {
  case AIR_IMM:
    return v->aux ? 0 : air_scev_const(sc, air_scev_imm_val(v->type, v->imm), wbits);
  case AIR_COPY:
    return v->aux ? 0 : a_sc;
  case AIR_SEXT:
    if (v->aux != 4 || !a_sc) return 0;
    if (sc->nodes[a_sc].kind == AIR_SCEV_CONST)
      return air_scev_const(sc, (int64_t)(int32_t)(uint32_t)sc->nodes[a_sc].imm, wbits);
    if (sc->nodes[a_sc].kind == AIR_SCEV_ADD_REC) {
      AirScevNode n = sc->nodes[a_sc];
      if (n.flags & AIR_SCEV_NSW) {
        AirScevNode na = sc->nodes[n.a];
        AirScevNode nb = sc->nodes[n.b];
        if (na.kind == AIR_SCEV_CONST)
          n.a = air_scev_const(sc, (int64_t)(int32_t)(uint32_t)na.imm, 64u);
        else if (na.width_bits != 64u)
          return 0;
        if (nb.kind == AIR_SCEV_CONST)
          n.b = air_scev_const(sc, (int64_t)(int32_t)(uint32_t)nb.imm, 64u);
        else if (nb.width_bits != 64u)
          return 0;
        if (!n.a || !n.b) return 0;
        n.width_bits = 64u;
        return air_scev_alloc(sc, n);
      }
      n.flags |= AIR_SCEV_SEXT32;
      return air_scev_alloc(sc, n);
    }
    return 0;
  case AIR_ZEXT:
    if (v->aux != 4 || !a_sc) return 0;
    if (sc->nodes[a_sc].kind == AIR_SCEV_CONST)
      return air_scev_const(sc, (int64_t)(uint64_t)(uint32_t)sc->nodes[a_sc].imm, wbits);
    if (sc->nodes[a_sc].kind == AIR_SCEV_ADD_REC) {
      AirScevNode n = sc->nodes[a_sc];
      if (n.flags & AIR_SCEV_NUW) {
        AirScevNode na = sc->nodes[n.a];
        AirScevNode nb = sc->nodes[n.b];
        if (na.kind == AIR_SCEV_CONST)
          n.a = air_scev_const(sc, (int64_t)(uint64_t)(uint32_t)na.imm, 64u);
        else if (na.width_bits != 64u)
          return 0;
        if (nb.kind == AIR_SCEV_CONST)
          n.b = air_scev_const(sc, (int64_t)(uint64_t)(uint32_t)nb.imm, 64u);
        else if (nb.width_bits != 64u)
          return 0;
        if (!n.a || !n.b) return 0;
        n.width_bits = 64u;
        return air_scev_alloc(sc, n);
      }
      n.flags |= AIR_SCEV_ZEXT32;
      return air_scev_alloc(sc, n);
    }
    return 0;
  case AIR_ADD:
    return v->aux ? 0 : air_scev_add(sc, loop_id, a_sc, b_sc, wflags, depth + 1u);
  case AIR_SUB: {
    if (v->aux || !a_sc || !b_sc) return 0;
    uint32_t nb = air_scev_neg(sc, b_sc, depth + 1u);
    return air_scev_add(sc, loop_id, a_sc, nb, wflags, depth + 1u);
  }
  case AIR_MUL:
    return v->aux ? 0 : air_scev_mul_inv(sc, loop_id, a_sc, b_sc, wflags, depth + 1u);
  case AIR_SHL:
    if (v->aux || !a_sc || !b_sc || sc->nodes[b_sc].kind != AIR_SCEV_CONST)
      return 0;
    if (sc->nodes[b_sc].imm < 0 || sc->nodes[b_sc].imm > 62) return 0;
    return air_scev_mul_const(sc, a_sc, (int64_t)(UINT64_C(1) << (unsigned)sc->nodes[b_sc].imm),
                              wflags, depth + 1u);
  case AIR_NEG:
    return v->aux ? 0 : air_scev_neg(sc, a_sc, depth + 1u);
  default:
    return 0;
  }
}

static inline uint32_t air_scev_eval_air(AirScev *sc, uint32_t loop_id,
                                         unsigned val_id, unsigned depth) {
  const AirFunction *f = sc->f;
  if (val_id >= f->nv || depth > 24u) return 0;
  uint32_t cached = sc->val_cache[val_id];
  if (cached) return (cached >= UINT32_MAX - 1u) ? 0 : cached;
  sc->val_cache[val_id] = UINT32_MAX;

  const AirValue *v = &f->v[val_id];
  const AirFlow *g = sc->li->flow;
  AirBlockId b = g->block[val_id];
  uint32_t res = 0;

  if (v->op == AIR_IMM && !v->symbol_kind && !v->aux && air_int_width(v->type)) {
    res = air_scev_const(sc, air_scev_imm_val(v->type, v->imm), (uint8_t)air_int_width(v->type));
  } else if (v->op == AIR_ARG || v->op == AIR_FRAME_ADDR || v->op == AIR_DATA_ADDR) {
    uint8_t wb = (uint8_t)air_int_width(v->type);
    if (wb) res = air_scev_invariant(sc, val_id, wb, AIR_SCEV_WRAP_NONE);
  } else if (v->op == AIR_VGET && !v->aux && v->imm < f->nvars &&
             air_int_width(v->type) && b < f->nb) {
    unsigned slot = (unsigned)v->imm;
    /* A VGET outside the loop is a snapshot at its original program point,
     * not the slot's value on entry to the loop.  In particular, a preheader
     * can read a reused slot, then overwrite it before entering the loop.
     * Resolve a preceding same-block definition where possible; otherwise
     * retain the value identity so consumers must prove materializability. */
    if (!air_loop_contains(sc->li, loop_id, b)) {
      const AirBlock *bb = &f->block[b];
      /* Bound the local fold; the snapshot remains valid when we stop. */
      unsigned first = val_id - bb->start > 128u ? val_id - 128u : bb->start;
      for (unsigned j = val_id; j-- > first;) {
        if (f->v[j].op == AIR_VSET && f->v[j].imm == slot) {
          res = air_scev_eval_air(sc, loop_id, f->v[j].a, depth + 1u);
          break;
        }
      }
      if (!res)
        res = air_scev_invariant(sc, val_id, (uint8_t)air_int_width(v->type),
                                 AIR_SCEV_WRAP_NONE);
      sc->val_cache[val_id] = res ? res : (UINT32_MAX - 1u);
      return res;
    }
    uint32_t pre_sc = air_scev_eval_slot(sc, loop_id, slot, depth + 1u);
    if (pre_sc) {
      if (sc->slot_writes[slot] == 0) {
        res = pre_sc;
      } else if (sc->slot_writes[slot] == 1u) {
        AirBlockId def_b = sc->slot_def_blk[slot];
        unsigned vset_id = sc->slot_vset[slot];
        if (b == def_b) {
          /* Same block: reads before VSET see header IV; reads after VSET see +step. */
          res = (val_id < vset_id) ? pre_sc
                                   : air_scev_eval_air(sc, loop_id, f->v[vset_id].a, depth + 1u);
        } else if (b != sc->li->loops[loop_id].header &&
                   air_flow_dominates(g, def_b, b)) {
          res = air_scev_eval_air(sc, loop_id, f->v[vset_id].a, depth + 1u);
        } else if (air_flow_dominates(g, b, def_b) ||
                   (sc->li->loops[loop_id].single_latch &&
                    def_b == sc->li->latches[sc->li->loops[loop_id].latch_off])) {
          res = pre_sc;
        } else {
          res = 0; /* ambiguous relative to VSET in multi-path body */
        }
      }
    }
  } else if (!air_loop_contains(sc->li, loop_id, b)) {
    /* Value defined strictly outside the loop: fold pure constants, else invariant. */
    if (v->op == AIR_COPY || v->op == AIR_ADD || v->op == AIR_SUB ||
        v->op == AIR_MUL || v->op == AIR_SHL || v->op == AIR_SEXT ||
        v->op == AIR_ZEXT || v->op == AIR_NEG) {
      int ar = air_mode_arity(v->op, v->aux);
      uint32_t a_sc = ar >= 1 ? air_scev_eval_air(sc, loop_id, v->a, depth + 1u) : 0;
      uint32_t b_sc = ar >= 2 ? air_scev_eval_air(sc, loop_id, v->b, depth + 1u) : 0;
      res = air_scev_eval_op(sc, loop_id, v, a_sc, b_sc, depth + 1u);
    }
    if (!res && air_int_width(v->type))
      res = air_scev_invariant(sc, val_id, (uint8_t)air_int_width(v->type),
                               AIR_SCEV_WRAP_NONE);
  } else {
    int ar = air_mode_arity(v->op, v->aux);
    if (ar >= 1 && ar <= 2 &&
        (v->op == AIR_COPY || v->op == AIR_ADD || v->op == AIR_SUB ||
         v->op == AIR_MUL || v->op == AIR_SHL || v->op == AIR_SEXT ||
         v->op == AIR_ZEXT || v->op == AIR_NEG)) {
      uint32_t a_sc = air_scev_eval_air(sc, loop_id, v->a, depth + 1u);
      uint32_t b_sc = ar == 2 ? air_scev_eval_air(sc, loop_id, v->b, depth + 1u) : 0;
      res = air_scev_eval_op(sc, loop_id, v, a_sc, b_sc, depth + 1u);
    }
  }

  sc->val_cache[val_id] = res ? res : (UINT32_MAX - 1u);
  return res;
}

static inline uint32_t air_scev_eval_ssa(AirScev *sc, uint32_t loop_id,
                                         unsigned ssa_id, unsigned depth) {
  const AirFunction *f = sc->f;
  const AirScevSsaView *ssa = sc->ssa;
  if (!ssa || !ssa_id || ssa_id > ssa->max_id || depth > 24u) return 0;
  ssa_id = ssa->root_of(ssa->ctx, ssa_id);
  if (!ssa_id || ssa_id > ssa->max_id) return 0;
  uint32_t cached = sc->val_cache[ssa_id];
  if (cached) return (cached >= UINT32_MAX - 1u) ? 0 : cached;
  sc->val_cache[ssa_id] = UINT32_MAX;

  AirBlockId b = ssa->block_of(ssa->ctx, ssa_id);
  uint32_t res = 0;

  if (!air_loop_contains(sc->li, loop_id, b)) {
    if (ssa_id <= f->nv) {
      const AirValue *v = &f->v[ssa_id - 1u];
      if (v->op == AIR_IMM && !v->symbol_kind && !v->aux && air_int_width(v->type))
        res = air_scev_const(sc, air_scev_imm_val(v->type, v->imm), (uint8_t)air_int_width(v->type));
      else if (air_int_width(v->type))
        res = air_scev_invariant(sc, ssa_id, (uint8_t)air_int_width(v->type),
                                 AIR_SCEV_WRAP_NONE);
    } else {
      res = air_scev_invariant(sc, ssa_id, 64u, AIR_SCEV_WRAP_NONE);
    }
    sc->val_cache[ssa_id] = res ? res : (UINT32_MAX - 1u);
    return res;
  }

  AirBlockId preds[16];
  unsigned vals[16];
  unsigned nin = ssa->phi_inputs(ssa->ctx, ssa_id, preds, vals, 16u);
  if (nin > 0) {
    /* Header phi recurrence: require loop header, 1 agreed entry value,
     * and 1 agreed backedge update `phi +/- inv_step`. */
    const AirLoop *lp = &sc->li->loops[loop_id];
    if (b == lp->header && nin <= 16u) {
      unsigned entry_val = 0, back_val = 0;
      int ok = 1;
      for (unsigned j = 0; j < nin; ++j) {
        unsigned vroot = ssa->root_of(ssa->ctx, vals[j]);
        if (!vroot) { ok = 0; break; }
        if (air_loop_contains(sc->li, loop_id, preds[j])) {
          if (back_val && back_val != vroot) { ok = 0; break; }
          back_val = vroot;
        } else {
          if (entry_val && entry_val != vroot) { ok = 0; break; }
          entry_val = vroot;
        }
      }
      if (ok && entry_val && back_val && back_val <= f->nv) {
        const AirValue *upd = &f->v[back_val - 1u];
        uint8_t wrap = 0;
        if ((upd->op == AIR_SEXT || upd->op == AIR_ZEXT) && upd->aux == 4 &&
            !upd->symbol_kind) {
          wrap |= (upd->op == AIR_SEXT) ? AIR_SCEV_SEXT32 : AIR_SCEV_ZEXT32;
          unsigned inner = ssa->root_of(ssa->ctx, upd->a + 1u);
          upd = (inner && inner <= f->nv) ? &f->v[inner - 1u] : NULL;
        }
        if (upd && !upd->aux && !upd->symbol_kind &&
            (upd->op == AIR_ADD || upd->op == AIR_SUB)) {
          if (wrap & AIR_SCEV_SEXT32) {
            if (air_val_has_nsw32(upd)) wrap |= AIR_SCEV_NSW;
          } else {
            wrap |= air_scev_val_wrap_flags(upd);
          }
          unsigned ra = ssa->root_of(ssa->ctx, upd->a + 1u);
          unsigned rb = ssa->root_of(ssa->ctx, upd->b + 1u);
          int a_self = (ra == ssa_id);
          int b_self = (upd->op == AIR_ADD && rb == ssa_id);
          if (a_self ^ b_self) {
            unsigned step_id = a_self ? rb : ra;
            uint32_t step = air_scev_eval_ssa(sc, loop_id, step_id, depth + 1u);
            if (step && air_scev_is_invariant(sc, loop_id, step)) {
              if (upd->op == AIR_SUB) step = air_scev_neg(sc, step, depth + 1u);
              if (step && !(sc->nodes[step].kind == AIR_SCEV_CONST &&
                            sc->nodes[step].imm == 0)) {
                uint32_t base = air_scev_eval_ssa(sc, loop_id, entry_val, depth + 1u);
                if (base && air_scev_is_invariant(sc, loop_id, base)) {
                  uint8_t wb = (wrap & (AIR_SCEV_SEXT32 | AIR_SCEV_ZEXT32))
                                   ? 32u
                                   : (uint8_t)(air_int_width(upd->type)
                                                   ? air_int_width(upd->type)
                                                   : 64u);
                  res = air_scev_alloc(sc, (AirScevNode){
                      .kind = AIR_SCEV_ADD_REC,
                      .flags = wrap,
                      .width_bits = wb,
                      .loop_id = loop_id,
                      .a = base,
                      .b = step});
                }
              }
            }
          }
        }
      }
    }
  } else if (ssa_id <= f->nv) {
    const AirValue *v = &f->v[ssa_id - 1u];
    if (v->op == AIR_IMM && !v->symbol_kind && !v->aux && air_int_width(v->type)) {
      res = air_scev_const(sc, (int64_t)v->imm, (uint8_t)air_int_width(v->type));
    } else if (v->op == AIR_ARG || v->op == AIR_FRAME_ADDR || v->op == AIR_DATA_ADDR) {
      if (air_int_width(v->type))
        res = air_scev_invariant(sc, ssa_id, (uint8_t)air_int_width(v->type),
                                 AIR_SCEV_WRAP_NONE);
    } else if (v->op == AIR_COPY || v->op == AIR_ADD || v->op == AIR_SUB ||
               v->op == AIR_MUL || v->op == AIR_SHL || v->op == AIR_SEXT ||
               v->op == AIR_ZEXT || v->op == AIR_NEG) {
      int ar = air_mode_arity(v->op, v->aux);
      uint32_t a_sc = ar >= 1 ? air_scev_eval_ssa(sc, loop_id, v->a + 1u, depth + 1u) : 0;
      uint32_t b_sc = ar >= 2 ? air_scev_eval_ssa(sc, loop_id, v->b + 1u, depth + 1u) : 0;
      res = air_scev_eval_op(sc, loop_id, v, a_sc, b_sc, depth + 1u);
    }
  }

  sc->val_cache[ssa_id] = res ? res : (UINT32_MAX - 1u);
  return res;
}

/* Public SCEV query:
 *   - AirVar mode (`ssa == NULL`): `id` is a 0-based index into `f->v[]`.
 *   - SSA mode (`ssa != NULL`):    `id` is a 1-based SSA ID (`1..ssa->max_id`). */
static inline uint32_t air_scev_get(AirScev *sc, uint32_t loop_id,
                                    AirValueId id) {
  if (!sc || !sc->li || loop_id >= sc->li->nloops) return 0;
  air_scev_select_loop(sc, loop_id);
  return sc->ssa ? air_scev_eval_ssa(sc, loop_id, id, 0)
                 : air_scev_eval_air(sc, loop_id, id, 0);
}

/* Convenience query for an AirVar slot in AirVar mode. */
static inline uint32_t air_scev_get_slot(AirScev *sc, uint32_t loop_id,
                                         AirSlotId slot) {
  if (!sc || sc->ssa || !sc->li || loop_id >= sc->li->nloops) return 0;
  air_scev_select_loop(sc, loop_id);
  return air_scev_eval_slot(sc, loop_id, slot, 0);
}

/* Check whether an AirValue / SSA ID is loop-invariant in `loop_id`. */
static inline int air_loop_is_invariant_val(AirScev *sc, uint32_t loop_id,
                                            AirValueId id) {
  uint32_t sid = air_scev_get(sc, loop_id, id);
  return sid != 0 && air_scev_is_invariant(sc, loop_id, sid);
}

/* Split an invariant SCEV expression into (non_const_base, const_offset). */
static inline void air_scev_split_const_offset(const AirScev *sc, uint32_t id,
                                               uint32_t *base_out,
                                               int64_t *off_out,
                                               unsigned depth) {
  if (!id || id >= sc->nnodes || depth > 16u) {
    *base_out = 0;
    *off_out = 0;
    return;
  }
  const AirScevNode *n = &sc->nodes[id];
  if (n->kind == AIR_SCEV_CONST) {
    *base_out = 0;
    *off_out = n->imm;
    return;
  }
  if (n->kind == AIR_SCEV_ADD && sc->nodes[n->b].kind == AIR_SCEV_CONST) {
    uint32_t sub_base = 0;
    int64_t sub_off = 0;
    air_scev_split_const_offset(sc, n->a, &sub_base, &sub_off, depth + 1u);
    *base_out = sub_base;
    *off_out = (int64_t)((uint64_t)sub_off + (uint64_t)sc->nodes[n->b].imm);
    return;
  }
  *base_out = id;
  *off_out = 0;
}

/* Decompose an address value inside `loop_id` into base + iv * stride + offset. */
static inline int air_scev_affine_addr(AirScev *sc, uint32_t loop_id,
                                       AirValueId addr_id, AirAffineAddr *out) {
  if (!out) return 0;
  *out = (AirAffineAddr){0};
  uint32_t sid = air_scev_get(sc, loop_id, addr_id);
  if (!sid) return 0;
  const AirScevNode *n = air_scev_node(sc, sid);
  if (!n || n->kind != AIR_SCEV_ADD_REC || n->loop_id != loop_id) return 0;
  const AirScevNode *step = air_scev_node(sc, n->b);
  if (!step) return 0;
  uint32_t base_sc = 0;
  int64_t off = 0;
  air_scev_split_const_offset(sc, n->a, &base_sc, &off, 0);
  out->base_scev = base_sc;
  out->step_scev = n->b;
  out->offset = off;
  out->iv_scev = sid;
  out->flags = n->flags;
  if (step->kind == AIR_SCEV_CONST) {
    out->has_const_stride = 1u;
    out->stride = step->imm;
  }
  return 1;
}

static inline AirCc air_scev_invert_cc(AirCc cc) {
  switch (cc) {
  case AIR_CC_EQ:  return AIR_CC_NE;
  case AIR_CC_NE:  return AIR_CC_EQ;
  case AIR_CC_SLT: return AIR_CC_SGE;
  case AIR_CC_SLE: return AIR_CC_SGT;
  case AIR_CC_SGT: return AIR_CC_SLE;
  case AIR_CC_SGE: return AIR_CC_SLT;
  case AIR_CC_ULT: return AIR_CC_UGE;
  case AIR_CC_ULE: return AIR_CC_UGT;
  case AIR_CC_UGT: return AIR_CC_ULE;
  case AIR_CC_UGE: return AIR_CC_ULT;
  default: return cc;
  }
}

static inline AirCc air_scev_swap_cc(AirCc cc) {
  switch (cc) {
  case AIR_CC_SLT: return AIR_CC_SGT;
  case AIR_CC_SLE: return AIR_CC_SGE;
  case AIR_CC_SGT: return AIR_CC_SLT;
  case AIR_CC_SGE: return AIR_CC_SLE;
  case AIR_CC_ULT: return AIR_CC_UGT;
  case AIR_CC_ULE: return AIR_CC_UGE;
  case AIR_CC_UGT: return AIR_CC_ULT;
  case AIR_CC_UGE: return AIR_CC_ULE;
  default: return cc;
  }
}

/* Compute exact constant trip count when start, step, and limit are constants
 * and the recurrence does not wrap. Returns 1 and writes *trip_out on proof. */
static inline int air_scev_const_trip(AirCc cc, int64_t start, int64_t step,
                                      int64_t limit, uint8_t post_tested,
                                      uint64_t *trip_out) {
  if (!step || !trip_out) return 0;
#if defined(__SIZEOF_INT128__) && (defined(__GNUC__) || defined(__clang__))
  __extension__ typedef __int128 i128_t;
  __extension__ typedef unsigned __int128 u128_t;
  if (step > 0) {
    if (cc == AIR_CC_SLT || cc == AIR_CC_SLE) {
      i128_t s = (i128_t)start, lim = (i128_t)limit, st = (i128_t)step;
      int cond = (cc == AIR_CC_SLT) ? (s < lim) : (s <= lim);
      if (!cond) {
        *trip_out = post_tested ? 1u : 0u;
        return 1;
      }
      i128_t diff = lim - s + (cc == AIR_CC_SLE ? 1 : 0);
      i128_t iters = (diff + st - 1) / st;
      i128_t last = s + (iters - 1) * st;
      if (last > (i128_t)INT64_MAX - st) return 0; /* wrap guard */
      uint64_t total = (uint64_t)iters + (post_tested ? 1u : 0u);
      *trip_out = total;
      return 1;
    }
    if (cc == AIR_CC_ULT || cc == AIR_CC_ULE) {
      u128_t s = (uint64_t)start, lim = (uint64_t)limit, st = (uint64_t)step;
      int cond = (cc == AIR_CC_ULT) ? (s < lim) : (s <= lim);
      if (!cond) {
        *trip_out = post_tested ? 1u : 0u;
        return 1;
      }
      u128_t diff = lim - s + (cc == AIR_CC_ULE ? 1u : 0u);
      u128_t iters = (diff + st - 1u) / st;
      u128_t last = s + (iters - 1u) * st;
      if (last > (u128_t)UINT64_MAX - st) return 0;
      *trip_out = (uint64_t)iters + (post_tested ? 1u : 0u);
      return 1;
    }
    if (cc == AIR_CC_NE) {
      u128_t s = (uint64_t)start, lim = (uint64_t)limit, st = (uint64_t)step;
      if (s == lim) {
        *trip_out = post_tested ? 1u : 0u;
        return 1;
      }
      if (lim < s) return 0;
      u128_t diff = lim - s;
      if (diff % st != 0) return 0;
      *trip_out = (uint64_t)(diff / st) + (post_tested ? 1u : 0u);
      return 1;
    }
  } else {
    /* Negative step (countdown loop). */
    if (step == INT64_MIN) return 0;
    i128_t abs_st = -(i128_t)step;
    if (cc == AIR_CC_SGT || cc == AIR_CC_SGE) {
      i128_t s = (i128_t)start, lim = (i128_t)limit;
      int cond = (cc == AIR_CC_SGT) ? (s > lim) : (s >= lim);
      if (!cond) {
        *trip_out = post_tested ? 1u : 0u;
        return 1;
      }
      i128_t diff = s - lim + (cc == AIR_CC_SGE ? 1 : 0);
      i128_t iters = (diff + abs_st - 1) / abs_st;
      i128_t last = s - (iters - 1) * abs_st;
      if (last < (i128_t)INT64_MIN + abs_st) return 0;
      *trip_out = (uint64_t)iters + (post_tested ? 1u : 0u);
      return 1;
    }
    if (cc == AIR_CC_UGT || cc == AIR_CC_UGE) {
      u128_t s = (uint64_t)start, lim = (uint64_t)limit, ust = (u128_t)abs_st;
      int cond = (cc == AIR_CC_UGT) ? (s > lim) : (s >= lim);
      if (!cond) {
        *trip_out = post_tested ? 1u : 0u;
        return 1;
      }
      u128_t diff = s - lim + (cc == AIR_CC_UGE ? 1u : 0u);
      u128_t iters = (diff + ust - 1u) / ust;
      u128_t last = s - (iters - 1u) * ust;
      if (last < ust) return 0;
      *trip_out = (uint64_t)iters + (post_tested ? 1u : 0u);
      return 1;
    }
    if (cc == AIR_CC_NE) {
      u128_t s = (uint64_t)start, lim = (uint64_t)limit, ust = (u128_t)abs_st;
      if (s == lim) {
        *trip_out = post_tested ? 1u : 0u;
        return 1;
      }
      if (s < lim) return 0;
      u128_t diff = s - lim;
      if (diff % ust != 0) return 0;
      *trip_out = (uint64_t)(diff / ust) + (post_tested ? 1u : 0u);
      return 1;
    }
  }
#endif
  return 0;
}

/* Query exit-compare & trip-count metadata for `loop_id`.
 * Inspects a single-exit (or single-exiting-edge) JNZ compare in the loop. */
static inline int air_scev_trip_count(AirScev *sc, uint32_t loop_id,
                                      AirTripCount *out) {
  if (!sc || !sc->li || !out || loop_id >= sc->li->nloops) return 0;
  *out = (AirTripCount){0};
  const AirFunction *f = sc->f;
  const AirLoopInfo *li = sc->li;
  const AirLoop *lp = &li->loops[loop_id];
  if (lp->exit_cnt != 1u) return 0;

  AirLoopExit ex = li->exits[lp->exit_off];
  if (ex.exiting >= f->nb) return 0;
  const AirBlock *eb = &f->block[ex.exiting];
  if (eb->exit != AIR_JNZ) return 0;
  const AirFlow *g = li->flow;
  if (g->off[ex.exiting + 1] - g->off[ex.exiting] != 2u) return 0;
  AirBlockId fallthrough = g->to[g->off[ex.exiting]];
  AirBlockId taken = g->to[g->off[ex.exiting] + 1u];
  int taken_exits = (taken == ex.target);
  int fall_exits = (fallthrough == ex.target);
  if (taken_exits == fall_exits) return 0;

  /* Peel COPY / ZERO boolean wrappers around AIR_ICMP. */
  unsigned cond_id = eb->result;
  int invert = taken_exits ? 1 : 0; /* we want `cc` to be the CONTINUE condition */
  for (unsigned steps = 0; steps < 8u && cond_id < f->nv; ++steps) {
    const AirValue *cv = &f->v[cond_id];
    if (cv->op == AIR_COPY && !cv->aux && !cv->symbol_kind) {
      cond_id = cv->a;
      continue;
    }
    if (cv->op == AIR_ZERO && !cv->aux && !cv->symbol_kind) {
      cond_id = cv->a;
      invert ^= 1;
      continue;
    }
    break;
  }
  if (cond_id >= f->nv || f->v[cond_id].op != AIR_ICMP ||
      (unsigned)f->v[cond_id].aux > AIR_CC_UGE)
    return 0;

  const AirValue *cmp = &f->v[cond_id];
  AirCc cc = (AirCc)cmp->aux;
  if (invert) cc = air_scev_invert_cc(cc);

  AirValueId lhs_ref = sc->ssa ? (cmp->a + 1u) : cmp->a;
  AirValueId rhs_ref = sc->ssa ? (cmp->b + 1u) : cmp->b;
  uint32_t lhs_sc = air_scev_get(sc, loop_id, lhs_ref);
  uint32_t rhs_sc = air_scev_get(sc, loop_id, rhs_ref);
  if (!lhs_sc || !rhs_sc) return 0;

  const AirScevNode *ln = air_scev_node(sc, lhs_sc);
  const AirScevNode *rn = air_scev_node(sc, rhs_sc);
  if (!ln || !rn) return 0;

  unsigned iv_val_idx = cmp->a;
  if (rn->kind == AIR_SCEV_ADD_REC && rn->loop_id == loop_id &&
      air_scev_is_invariant(sc, loop_id, lhs_sc)) {
    uint32_t t = lhs_sc; lhs_sc = rhs_sc; rhs_sc = t;
    ln = air_scev_node(sc, lhs_sc);
    rn = air_scev_node(sc, rhs_sc);
    cc = air_scev_swap_cc(cc);
    iv_val_idx = cmp->b;
  }
  if (ln->kind != AIR_SCEV_ADD_REC || ln->loop_id != loop_id ||
      !air_scev_is_invariant(sc, loop_id, rhs_sc))
    return 0;

  const AirScevNode *step_n = air_scev_node(sc, ln->b);
  if (!step_n || step_n->kind != AIR_SCEV_CONST || step_n->imm == 0)
    return 0;

  /* Distinguish pre-tested header exit from post-tested latch exit:
   * when exiting_block != header (or exiting_block is a single-block loop
   * testing the post-incremented IV), the body runs >= 1 time before exit. */
  uint8_t post_tested = 0;
  if (ex.exiting != lp->header) {
    post_tested = 1u;
  } else if (lp->single_latch && li->latches[lp->latch_off] == lp->header) {
    if (sc->ssa) {
      unsigned ssa_iv = sc->ssa->root_of(sc->ssa->ctx, iv_val_idx + 1u);
      AirBlockId dummy_p[1];
      unsigned dummy_v[1];
      if (ssa_iv && sc->ssa->phi_inputs(sc->ssa->ctx, ssa_iv, dummy_p, dummy_v, 1u) == 0)
        post_tested = 1u;
    } else if (iv_val_idx < f->nv) {
      const AirValue *ivv = &f->v[iv_val_idx];
      if (ivv->op == AIR_VGET && ivv->imm < f->nvars &&
          sc->slot_writes[ivv->imm] == 1u &&
          sc->slot_def_blk[ivv->imm] == lp->header &&
          iv_val_idx > sc->slot_vset[ivv->imm])
        post_tested = 1u;
      else if (ivv->op == AIR_ADD || ivv->op == AIR_SUB)
        post_tested = 1u;
    }
  }

  out->loop_id = loop_id;
  out->exiting_block = ex.exiting;
  out->exit_block = ex.target;
  out->iv_scev = lhs_sc;
  out->base_scev = ln->a;
  out->step = step_n->imm;
  out->limit_scev = rhs_sc;
  out->cc = cc;
  out->post_tested = post_tested;
  out->flags = ln->flags;

  const AirScevNode *base_n = air_scev_node(sc, ln->a);
  if (base_n && base_n->kind == AIR_SCEV_CONST &&
      rn->kind == AIR_SCEV_CONST) {
    uint64_t trip = 0;
    if (air_scev_const_trip(cc, base_n->imm, step_n->imm, rn->imm, post_tested,
                            &trip)) {
      out->has_const_trip = 1u;
      out->const_trip = trip;
    }
  }
  return 1;
}
