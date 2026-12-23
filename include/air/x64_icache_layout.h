/* I-cache-aware block layout planning for the x86-64 emitter.
 *
 * Opt-in with AIR_X64_OPT_ICACHE_LAYOUT. The planner only reads the AIR
 * function: it produces a physical block permutation, a per-block alignment
 * request and the estimated block weights it used. x64_layout.h applies the
 * plan while emitting. Without the flag nothing here runs and the emitted
 * bytes are unchanged.
 *
 * Weights come from PGO block counts when the caller attached them, otherwise
 * from a static estimate: entry weight is propagated along CFG edges with
 * branch heuristics (loop backedges are hot, branches into return/trap-only
 * blocks are cold), so natural loops gain the expected trip-factor weight.
 *
 * Ordering is the Pettis-Hansen bottom-up chain build: sort CFG edges by
 * estimated execution weight, merge the chains of each edge while both
 * endpoints are still free, then place chains by total weight. Hot successors
 * stay contiguous and fall through; zero-weight blocks (never executed under
 * a profile, unreachable otherwise) sink to the end of the function.
 *
 * Alignment requests mark hot loop headers. The emitter decides at emission
 * time whether the required padding is acceptable: it never pads across a hot
 * fallthrough (the NOPs would execute in the hot path) and caps padding at
 * half the alignment, so alignment cannot grow the hot section without bound.
 */
#pragma once
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ir.h"
#ifdef AIR_X64_SORT_IMPLEMENT
#include "sort.h"
#endif

typedef struct {
  unsigned *order;      /* nb entries: physical block order (malloc'd). */
  uint8_t *align_log2;   /* nb entries: requested header alignment exponent. */
  uint8_t *loop_depth;  /* nb entries: number of enclosing natural loops. */
  double *weight;       /* nb entries: estimated entry frequency. */
  unsigned nb;
  unsigned hot_blocks, cold_blocks, loop_headers, aligned_headers;
  unsigned fallthroughs, fallthroughs_before;
} AirX64IcachePlan;

static inline void air_x64_icache_plan_dispose(AirX64IcachePlan *p) {
  if (!p) return;
  free(p->order);
  free(p->align_log2);
  free(p->loop_depth);
  free(p->weight);
  memset(p, 0, sizeof *p);
}

/* Successors of a non-switch block in AIR's CFG. Returns the edge count. */
static inline unsigned air_x64_icache_succs(const AirFunction *f, unsigned k,
                                            unsigned out[2]) {
  if (k >= f->nb) return 0;
  const AirBlock *b = &f->block[k];
  switch (b->exit) {
  case AIR_JNZ: {
    unsigned n = 0;
    if (k + 1 < f->nb) out[n++] = k + 1;
    if (b->target < f->nb && (n == 0 || out[0] != b->target)) out[n++] = b->target;
    return n;
  }
  case AIR_JMP:
    if (b->target >= f->nb) return 0;
    out[0] = b->target;
    return 1;
  case AIR_NEXT:
    if (k + 1 >= f->nb) return 0;
    out[0] = k + 1;
    return 1;
  default:
    return 0;
  }
}

/* Taken-branch probability for JNZ k. Uses attached Q16 probabilities when
 * present, otherwise a conservative static guess. */
static inline double air_x64_icache_jnz_prob(const AirFunction *f, unsigned k,
                                             int target_is_backedge) {
  if (f->branch_prob) return (double)f->branch_prob[k] / 65536.0;
  const AirBlock *b = &f->block[k];
  if (target_is_backedge) return 0.9;
  const AirBlock *t = &f->block[b->target];
  /* A branch into a block that only leaves the function is usually an
   * unlikely error path; the fallthrough continues the hot code. */
  if (t->exit == AIR_RET || t->exit == AIR_TRAP || t->exit == AIR_JMPI)
    return 0.2;
  if (k + 1 < f->nb) {
    const AirBlock *ft = &f->block[k + 1];
    if (ft->exit == AIR_RET || ft->exit == AIR_TRAP) return 0.8;
  }
  return 0.5;
}

/* Reverse post-order over the reachable blocks. rpo[] receives the order,
 * rpo_index[] the position of each block (UINT32_MAX when unreachable).
 * Returns the number of reachable blocks, or 0 on allocation failure. */
static inline unsigned air_x64_icache_rpo(const AirFunction *f, unsigned *rpo,
                                          unsigned *rpo_index) {
  unsigned nb = f->nb;
  uint8_t *state = (uint8_t *)calloc(nb, 1);
  uint8_t *pending = (uint8_t *)calloc(nb, 1);
  unsigned *stack = (unsigned *)malloc(nb * sizeof *stack);
  if (!state || !pending || !stack) {
    free(state);
    free(pending);
    free(stack);
    return 0;
  }
  for (unsigned k = 0; k < nb; k++) rpo_index[k] = UINT32_MAX;
  unsigned sp = 0, n = 0;
  state[0] = 1;
  stack[sp++] = 0;
  while (sp) {
    unsigned k = stack[sp - 1];
    unsigned succ[2];
    unsigned ns = air_x64_icache_succs(f, k, succ);
    int pushed = 0;
    while (pending[k] < ns) {
      unsigned t = succ[pending[k]++];
      if (state[t]) continue;
      state[t] = 1;
      stack[sp++] = t;
      pushed = 1;
      break;
    }
    if (pushed) continue;
    state[k] = 2;
    sp--;
    rpo[n++] = k;
  }
  for (unsigned i = 0; i < n / 2; i++) {
    unsigned t = rpo[i];
    rpo[i] = rpo[n - 1 - i];
    rpo[n - 1 - i] = t;
  }
  for (unsigned i = 0; i < n; i++) rpo_index[rpo[i]] = i;
  free(state);
  free(pending);
  free(stack);
  return n;
}

/* Bit set helpers over uint64_t words. */
static inline void air_x64_icache_bset(uint64_t *set, unsigned bit) {
  set[bit >> 6] |= UINT64_C(1) << (bit & 63);
}
static inline int air_x64_icache_btest(const uint64_t *set, unsigned bit) {
  return (set[bit >> 6] >> (bit & 63)) & 1;
}

/* Natural-loop headers and per-block loop depth from exact dominators.
 * Returns 1 on success. Memory is caller-owned; arrays have nb entries. */
static inline int air_x64_icache_loops(const AirFunction *f, const unsigned *rpo,
                                       unsigned nrpo, const unsigned *rpo_index,
                                       uint64_t *headers, unsigned *depth,
                                       const double *weight, double *header_weight) {
  unsigned nb = f->nb, words = (nb + 63) / 64;
  if (nb > 8192) return 0; /* Keep the quadratic dominator scratch bounded. */
  uint64_t *dom = (uint64_t *)malloc((size_t)nrpo * words * sizeof *dom);
  uint64_t *tmp = (uint64_t *)calloc(words, sizeof *tmp);
  unsigned *pred_off = (unsigned *)calloc(nb + 1, sizeof *pred_off);
  /* Every non-switch block has at most two successors. */
  unsigned *pred = (unsigned *)malloc((size_t)nb * 2 * sizeof *pred);
  unsigned *work = (unsigned *)malloc((size_t)nb * sizeof *work);
  uint8_t *queued = (uint8_t *)calloc(nb, 1);
  if (!dom || !tmp || !pred_off || !pred || !work || !queued) {
    free(dom); free(tmp); free(pred_off); free(pred); free(work); free(queued);
    return 0;
  }
  /* Predecessor lists (bounded: each block has at most two successors). */
  for (unsigned i = 0; i < nrpo; i++) {
    unsigned k = rpo[i], succ[2];
    unsigned ns = air_x64_icache_succs(f, k, succ);
    for (unsigned j = 0; j < ns; j++) {
      if (rpo_index[succ[j]] == UINT32_MAX) continue;
      pred_off[succ[j] + 1]++;
    }
  }
  for (unsigned k = 0; k < nb; k++) pred_off[k + 1] += pred_off[k];
  unsigned *fill = (unsigned *)calloc(nb, sizeof *fill);
  if (!fill) {
    free(dom); free(tmp); free(pred_off); free(pred); free(work); free(queued);
    return 0;
  }
  for (unsigned i = 0; i < nrpo; i++) {
    unsigned k = rpo[i], succ[2];
    unsigned ns = air_x64_icache_succs(f, k, succ);
    for (unsigned j = 0; j < ns; j++) {
      if (rpo_index[succ[j]] == UINT32_MAX) continue;
      pred[pred_off[succ[j]] + fill[succ[j]]++] = k;
    }
  }
  free(fill);

  uint64_t *entry = dom; /* dom[i] is the set for rpo[i] */
  for (unsigned i = 0; i < nrpo; i++) {
    if (i == 0) {
      memset(entry, 0, (size_t)words * sizeof *entry);
      air_x64_icache_bset(entry, rpo[0]);
    } else {
      for (unsigned w = 0; w < words; w++) entry[w] = ~UINT64_C(0);
    }
    entry += words;
  }
  int changed = 1;
  for (unsigned iter = 0; changed && iter < 200; iter++) {
    changed = 0;
    for (unsigned i = 1; i < nrpo; i++) {
      unsigned k = rpo[i];
      uint64_t *d = dom + (size_t)i * words;
      int have = 0;
      for (unsigned w = 0; w < words; w++) tmp[w] = ~UINT64_C(0);
      for (unsigned p = pred_off[k]; p < pred_off[k + 1]; p++) {
        unsigned pi = rpo_index[pred[p]];
        const uint64_t *pd = dom + (size_t)pi * words;
        if (!have) {
          memcpy(tmp, pd, (size_t)words * sizeof *tmp);
          have = 1;
        } else {
          for (unsigned w = 0; w < words; w++) tmp[w] &= pd[w];
        }
      }
      if (!have) tmp[0] = 0;
      air_x64_icache_bset(tmp, k);
      if (memcmp(d, tmp, (size_t)words * sizeof *d) != 0) {
        memcpy(d, tmp, (size_t)words * sizeof *d);
        changed = 1;
      }
    }
  }

  memset(headers, 0, (size_t)words * sizeof *headers);
  memset(depth, 0, (size_t)nb * sizeof *depth);
  memset(header_weight, 0, (size_t)nb * sizeof *header_weight);
  /* A back edge u->v has v dominating u. Collect the natural loop of each
   * header by walking predecessors from the latch back to the header. */
  for (unsigned i = 0; i < nrpo; i++) {
    unsigned u = rpo[i], succ[2];
    unsigned ns = air_x64_icache_succs(f, u, succ);
    for (unsigned j = 0; j < ns; j++) {
      unsigned v = succ[j];
      unsigned vi = rpo_index[v];
      if (vi == UINT32_MAX) continue;
      if (!air_x64_icache_btest(dom + (size_t)vi * words, u)) continue;
      air_x64_icache_bset(headers, v);
      if (weight && weight[u] > header_weight[v]) header_weight[v] = weight[u];
      unsigned nq = 0;
      work[nq++] = u;
      queued[u] = 1;
      if (!queued[v]) { work[nq++] = v; queued[v] = 1; }
      for (unsigned q = 0; q < nq; q++) {
        unsigned x = work[q];
        depth[x]++;
        /* Never walk past the header: outside predecessors are not members. */
        if (x == v) continue;
        for (unsigned p = pred_off[x]; p < pred_off[x + 1]; p++) {
          unsigned y = pred[p];
          if (!queued[y]) { queued[y] = 1; work[nq++] = y; }
        }
      }
      for (unsigned q = 0; q < nq; q++) queued[work[q]] = 0;
    }
  }
  free(dom); free(tmp); free(pred_off); free(pred); free(work); free(queued);
  return 1;
}

typedef struct {
  unsigned from, to;
  double weight;
} AirX64IcacheEdge;

static inline int air_x64_icache_edge_cmp(const void *pa, const void *pb) {
  const AirX64IcacheEdge *a = (const AirX64IcacheEdge *)pa;
  const AirX64IcacheEdge *b = (const AirX64IcacheEdge *)pb;
  if (a->weight < b->weight) return 1;
  if (a->weight > b->weight) return -1;
  if (a->from != b->from) return a->from < b->from ? -1 : 1;
  if (a->to != b->to) return a->to < b->to ? -1 : 1;
  return 0;
}
/* Hot sort, instantiated once in src/x64_sysv.c. Same order as
 * air_x64_icache_edge_cmp; elements it calls equal are identical in every
 * field, so stability cannot change the result. */
#ifdef AIR_X64_SORT_IMPLEMENT
static inline int x64i_edge_less(AirX64IcacheEdge a, AirX64IcacheEdge b) {
  return air_x64_icache_edge_cmp(&a, &b) < 0;
}
AIR_DEFINE_SORT(x64i_edge_sort_impl, AirX64IcacheEdge, x64i_edge_less)
void x64i_edge_sort(AirX64IcacheEdge *arr, size_t n) { x64i_edge_sort_impl(arr, n); }
#else
void x64i_edge_sort(AirX64IcacheEdge *arr, size_t n);
#endif

typedef struct {
  unsigned head;
  double weight;
} AirX64IcacheChain;

static inline int air_x64_icache_chain_cmp(const void *pa, const void *pb) {
  const AirX64IcacheChain *a = (const AirX64IcacheChain *)pa;
  const AirX64IcacheChain *b = (const AirX64IcacheChain *)pb;
  if (a->weight < b->weight) return 1;
  if (a->weight > b->weight) return -1;
  return a->head < b->head ? -1 : (a->head > b->head);
}
/* Hot sort, instantiated once in src/x64_sysv.c. Head is unique per chain,
 * so this is a total order. */
#ifdef AIR_X64_SORT_IMPLEMENT
static inline int x64i_chain_less(AirX64IcacheChain a, AirX64IcacheChain b) {
  return air_x64_icache_chain_cmp(&a, &b) < 0;
}
AIR_DEFINE_SORT(x64i_chain_sort_impl, AirX64IcacheChain, x64i_chain_less)
void x64i_chain_sort(AirX64IcacheChain *arr, size_t n) { x64i_chain_sort_impl(arr, n); }
#else
void x64i_chain_sort(AirX64IcacheChain *arr, size_t n);
#endif

/* Build the layout plan. max_align_log2 caps loop-header alignment
 * (4 = 16B, 5 = 32B, 6 = 64B; below 4 disables alignment). Returns 1 when a
 * plan was produced, 0 when the function should keep its index order. */
static inline int air_x64_icache_plan_build(const AirFunction *f,
                                            unsigned max_align_log2,
                                            AirX64IcachePlan *out) {
  memset(out, 0, sizeof *out);
  if (!f || f->nb < 2 || f->nswitches || f->nasms) return 0;
  unsigned nb = f->nb;
  unsigned *rpo = (unsigned *)malloc(nb * sizeof *rpo);
  unsigned *rpo_index = (unsigned *)malloc(nb * sizeof *rpo_index);
  double *weight = (double *)calloc(nb, sizeof *weight);
  unsigned *succ = (unsigned *)malloc(nb * sizeof *succ);
  unsigned *pred = (unsigned *)malloc(nb * sizeof *pred);
  AirX64IcacheEdge *edges = (AirX64IcacheEdge *)malloc((size_t)nb * 2 * sizeof *edges);
  uint8_t *align = (uint8_t *)calloc(nb, 1);
  if (!rpo || !rpo_index || !weight || !succ || !pred || !edges || !align) {
    free(rpo); free(rpo_index); free(weight); free(succ); free(pred);
    free(edges); free(align);
    return 0;
  }
  unsigned nrpo = air_x64_icache_rpo(f, rpo, rpo_index);
  if (!nrpo) {
    free(rpo); free(rpo_index); free(weight); free(succ); free(pred);
    free(edges); free(align);
    return 0;
  }

  /* ---- Block weights ---- */
  int have_counts = f->block_counts != NULL;
  if (have_counts) {
    double total = 0;
    for (unsigned k = 0; k < nb; k++) {
      weight[k] = (double)f->block_counts[k];
      total += weight[k];
    }
    if (total <= 0) have_counts = 0; /* empty profile: use static estimate */
    if (have_counts) weight[0] = weight[0] > 0 ? weight[0] : 1.0;
  }
  if (!have_counts) {
    double *next = (double *)calloc(nb, sizeof *next);
    if (!next) {
      free(rpo); free(rpo_index); free(weight); free(succ); free(pred);
      free(edges); free(align);
      return 0;
    }
    weight[0] = 1.0;
    for (unsigned iter = 0; iter < 64; iter++) {
      memset(next, 0, nb * sizeof *next);
      next[0] = 1.0;
      for (unsigned i = 0; i < nrpo; i++) {
        unsigned k = rpo[i];
        double wk = weight[k];
        if (wk <= 0) continue;
        const AirBlock *b = &f->block[k];
        if (b->exit == AIR_JNZ && k + 1 < nb && b->target < nb) {
          unsigned vi = rpo_index[b->target];
          int back = vi != UINT32_MAX && vi <= i;
          double p = air_x64_icache_jnz_prob(f, k, back);
          if (p < 0) p = 0;
          if (p > 1) p = 1;
          next[k + 1] += wk * (1.0 - p);
          next[b->target] += wk * p;
        } else {
          unsigned s[2];
          unsigned ns = air_x64_icache_succs(f, k, s);
          for (unsigned j = 0; j < ns; j++) next[s[j]] += wk;
        }
      }
      for (unsigned k = 0; k < nb; k++)
        if (next[k] > 1e15) next[k] = 1e15;
      double delta = 0;
      for (unsigned k = 0; k < nb; k++) {
        double d = next[k] - weight[k];
        delta += d < 0 ? -d : d;
      }
      double *swap = weight;
      weight = next;
      next = swap;
      if (delta < 1e-9) break;
    }
    free(next);
  }

  /* ---- Edge weights ---- */
  unsigned nedges = 0;
  for (unsigned k = 0; k < nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JNZ && k + 1 < nb && b->target < nb) {
      double p;
      if (have_counts && f->branch_prob)
        p = (double)f->branch_prob[k] / 65536.0;
      else if (have_counts) {
        double sum = weight[k + 1] + weight[b->target];
        p = sum > 0 ? weight[b->target] / sum : 0.5;
      } else {
        unsigned vi = rpo_index[b->target];
        p = air_x64_icache_jnz_prob(f, k, vi != UINT32_MAX && vi <= rpo_index[k]);
      }
      if (b->target == k + 1) {
        /* Both JNZ edges reach the same block: one full-weight edge. */
        if (weight[k] > 0)
          edges[nedges++] = (AirX64IcacheEdge){k, k + 1, weight[k]};
      } else {
        if (weight[k + 1] > 0)
          edges[nedges++] = (AirX64IcacheEdge){k, k + 1, weight[k] * (1.0 - p)};
        if (weight[b->target] > 0)
          edges[nedges++] = (AirX64IcacheEdge){k, b->target, weight[k] * p};
      }
    } else {
      unsigned s[2];
      unsigned ns = air_x64_icache_succs(f, k, s);
      for (unsigned j = 0; j < ns; j++)
        if (weight[s[j]] > 0)
          edges[nedges++] = (AirX64IcacheEdge){k, s[j], weight[k]};
    }
  }
  x64i_edge_sort(edges, nedges);

  /* ---- Chain build ---- */
  for (unsigned k = 0; k < nb; k++) { succ[k] = UINT32_MAX; pred[k] = UINT32_MAX; }
  for (unsigned e = 0; e < nedges; e++) {
    unsigned u = edges[e].from, v = edges[e].to;
    /* The entry block must stay first: never chain anything in front of it. */
    if (u == v || v == 0 || succ[u] != UINT32_MAX || pred[v] != UINT32_MAX) continue;
    int cycle = 0;
    for (unsigned x = v; x != UINT32_MAX; x = succ[x])
      if (x == u) { cycle = 1; break; }
    if (cycle) continue;
    succ[u] = v;
    pred[v] = u;
  }
  AirX64IcacheChain *chains = (AirX64IcacheChain *)malloc(nb * sizeof *chains);
  if (!chains) {
    free(rpo); free(rpo_index); free(weight); free(succ); free(pred);
    free(edges); free(align);
    return 0;
  }
  unsigned nchains = 0;
  for (unsigned k = 0; k < nb; k++) {
    if (pred[k] != UINT32_MAX) continue;
    double w = 0;
    for (unsigned x = k; x != UINT32_MAX; x = succ[x]) w += weight[x];
    chains[nchains++] = (AirX64IcacheChain){k, w};
  }
  x64i_chain_sort(chains, nchains);
  /* Entry first even when its chain is not the heaviest. */
  for (unsigned c = 0; c < nchains; c++)
    if (chains[c].head == 0 && c) {
      AirX64IcacheChain t = chains[0];
      chains[0] = chains[c];
      chains[c] = t;
      break;
    }
  unsigned *order = (unsigned *)malloc(nb * sizeof *order);
  if (!order) {
    free(chains); free(rpo); free(rpo_index); free(weight); free(succ);
    free(pred); free(edges); free(align);
    return 0;
  }
  unsigned n = 0;
  for (unsigned c = 0; c < nchains; c++)
    for (unsigned x = chains[c].head; x != UINT32_MAX; x = succ[x]) order[n++] = x;
  if (n != nb) { /* defensive: malformed chain graph keeps index order */
    free(order); free(chains); free(rpo); free(rpo_index); free(weight);
    free(succ); free(pred); free(edges); free(align);
    return 0;
  }

  /* ---- Loop-header alignment ---- */
  unsigned hot_blocks = 0, cold_blocks = 0, loop_headers = 0, aligned = 0;
  double max_weight = 0;
  for (unsigned k = 0; k < nb; k++) {
    if (weight[k] > 0) hot_blocks++; else cold_blocks++;
    if (weight[k] > max_weight) max_weight = weight[k];
  }
  uint8_t *loop_depth = NULL;
  if (max_align_log2 >= 4 && max_weight > 0) {
    unsigned words = (nb + 63) / 64;
    uint64_t *headers = (uint64_t *)calloc(words, sizeof *headers);
    unsigned *depth = (unsigned *)calloc(nb, sizeof *depth);
    double *header_weight = (double *)calloc(nb, sizeof *header_weight);
    if (headers && depth && header_weight &&
        air_x64_icache_loops(f, rpo, nrpo, rpo_index, headers, depth,
                            weight, header_weight)) {
      loop_depth = (uint8_t *)calloc(nb, 1);
      if (loop_depth)
        for (unsigned k = 0; k < nb; k++)
          loop_depth[k] = depth[k] > UINT8_MAX ? UINT8_MAX : (uint8_t)depth[k];
      for (unsigned h = 0; h < nb; h++) {
        if (!air_x64_icache_btest(headers, h)) continue;
        loop_headers++;
        /* Only loops that are actually entered get aligned padding. */
        if (header_weight[h] < max_weight * 1e-4) continue;
        /* Inner loops get the widest requested alignment, outer loops 16B. */
        unsigned log2 = max_align_log2;
        if (depth[h] < 2 && log2 > 4) log2 = 4;
        align[h] = (uint8_t)log2;
        aligned++;
      }
    }
    free(headers); free(depth); free(header_weight);
  }

  /* Fallthrough edges are the layout quality metric: a CFG edge whose
   * destination is physically next needs no jump. */
  unsigned ft = 0, ft_before = 0;
  for (unsigned pos = 0; pos + 1 < nb; pos++) {
    unsigned u = order[pos], v = order[pos + 1];
    const AirBlock *b = &f->block[u];
    if ((b->exit == AIR_JMP && b->target == v) ||
        ((b->exit == AIR_JNZ || b->exit == AIR_NEXT) && u + 1 == v) ||
        (b->exit == AIR_JNZ && b->target == v))
      ft++;
  }
  for (unsigned pos = 0; pos + 1 < nb; pos++) {
    unsigned u = pos, v = pos + 1;
    const AirBlock *b = &f->block[u];
    if ((b->exit == AIR_JMP && b->target == v) ||
        ((b->exit == AIR_JNZ || b->exit == AIR_NEXT) && u + 1 == v))
      ft_before++;
  }
  out->fallthroughs = ft;
  out->fallthroughs_before = ft_before;
  out->order = order;
  out->align_log2 = align;
  out->loop_depth = loop_depth;
  out->weight = weight;
  out->nb = nb;
  out->hot_blocks = hot_blocks;
  out->cold_blocks = cold_blocks;
  out->loop_headers = loop_headers;
  out->aligned_headers = aligned;
  free(chains); free(rpo); free(rpo_index); free(succ); free(pred); free(edges);
  return 1;
}
