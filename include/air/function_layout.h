/* Function-level code layout planning: HFSort+ over the call graph.
 *
 * AIR compiles one function at a time, so function ordering is a frontend
 * concern: the C23 AOT path emits every function of a translation unit into
 * the same .text stream. This planner decides that physical order. It is
 * orthogonal to the per-function block layout (x64_icache_layout.h): this pass
 * only permutes whole functions, splits cold ones into a cold section and
 * raises hot entry alignment, so both can be enabled together.
 *
 * Algorithm (HFSort, Ottoni & Ma, CGO 2017, plus the density refinement):
 *   1. Drop self edges and non-positive weights; keep the call edges.
 *   2. Sort edges by decreasing weight (ties: caller, callee).
 *   3. HFSort chain building: every function starts as its own chain. An edge
 *      u -> v merges the chain ending at u with the chain starting at v while
 *      both endpoints are still free, so a hot caller/callee pair becomes
 *      contiguous and keeps fallthrough-like locality.
 *   4. HFSort+ refinement: repeatedly move a whole chain to the position in
 *      another chain with the largest adjacency gain (call weight gained at
 *      the new neighbours minus the displaced adjacency), heaviest chain
 *      first, until a pass makes no positive move.
 *   5. Chains are ordered by density (weight / bytes), so a small hot chain
 *      outranks a large lukewarm one. Functions below `cold_percent` of the
 *      hottest weight sink to the end of the order (the caller puts them in a
 *      cold section); hot entries request `hot_align_log2` alignment.
 *
 * The planner is pure: it reads nodes/edges and owns only the plan arrays.
 * Weights are entry frequencies. A caller with PGO data passes the measured
 * counts; otherwise a frontend derives static weights (call frequency times
 * loop depth). The algorithm treats both identically.
 */
#ifndef AIR_FUNCTION_LAYOUT_H
#define AIR_FUNCTION_LAYOUT_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "sort.h"

typedef struct {
  unsigned from, to; /* node indices */
  double weight;     /* estimated calls along this edge */
} AirFnLayoutEdge;

typedef struct {
  double weight; /* estimated entry frequency */
  unsigned size; /* emitted bytes, used only for density */
} AirFnLayoutNode;

typedef struct {
  unsigned *order;     /* n entries: node index at each physical position */
  uint8_t *cold;       /* n entries, indexed by node: 1 = cold section */
  uint8_t *align_log2;  /* n entries, indexed by node: entry alignment request */
  unsigned n, nhot, ncold;
  unsigned hot_bytes, cold_bytes;
  double hot_weight;
  /* Sum of mutual call weight between consecutive hot functions, before
   * (input order) and after (planned order). Same hot set in both figures. */
  double adjacency_before, adjacency;
} AirFnLayoutPlan;

static inline void air_fn_layout_plan_dispose(AirFnLayoutPlan *p) {
  if (!p) return;
  free(p->order);
  free(p->cold);
  free(p->align_log2);
  memset(p, 0, sizeof *p);
}

/* ---- deterministic sorts (see sort.h) ---- */

static inline int air_fn_layout_edge_cmp(const AirFnLayoutEdge *a,
                                         const AirFnLayoutEdge *b) {
  if (a->weight < b->weight) return 1;
  if (a->weight > b->weight) return -1;
  if (a->from != b->from) return a->from < b->from ? -1 : 1;
  if (a->to != b->to) return a->to < b->to ? -1 : 1;
  return 0;
}

typedef struct {
  unsigned head;
  double weight;
} AirFnLayoutCandidate;

static inline int air_fn_layout_candidate_cmp(const AirFnLayoutCandidate *a,
                                              const AirFnLayoutCandidate *b) {
  if (a->weight < b->weight) return 1;
  if (a->weight > b->weight) return -1;
  return a->head < b->head ? -1 : (a->head > b->head);
}

typedef struct {
  unsigned head;
  double density;
} AirFnLayoutChain;

static inline int air_fn_layout_chain_cmp(const AirFnLayoutChain *a,
                                          const AirFnLayoutChain *b) {
  if (a->density < b->density) return 1;
  if (a->density > b->density) return -1;
  return a->head < b->head ? -1 : (a->head > b->head);
}

/* Sorts are instantiated once in src/function_layout.c. Elements each
 * comparator calls equal are identical in every field, so stability cannot
 * change the result. */
#ifdef AIR_FUNCTION_LAYOUT_SORT_IMPLEMENT
static inline int air_fn_layout_edge_less(AirFnLayoutEdge a, AirFnLayoutEdge b) {
  return air_fn_layout_edge_cmp(&a, &b) < 0;
}
AIR_DEFINE_SORT(air_fn_layout_edge_sort_impl, AirFnLayoutEdge,
                air_fn_layout_edge_less)
void air_fn_layout_edge_sort(AirFnLayoutEdge *arr, size_t n) {
  air_fn_layout_edge_sort_impl(arr, n);
}
static inline int air_fn_layout_candidate_less(AirFnLayoutCandidate a,
                                               AirFnLayoutCandidate b) {
  return air_fn_layout_candidate_cmp(&a, &b) < 0;
}
AIR_DEFINE_SORT(air_fn_layout_candidate_sort_impl, AirFnLayoutCandidate,
                air_fn_layout_candidate_less)
void air_fn_layout_candidate_sort(AirFnLayoutCandidate *arr, size_t n) {
  air_fn_layout_candidate_sort_impl(arr, n);
}
static inline int air_fn_layout_chain_less(AirFnLayoutChain a,
                                           AirFnLayoutChain b) {
  return air_fn_layout_chain_cmp(&a, &b) < 0;
}
AIR_DEFINE_SORT(air_fn_layout_chain_sort_impl, AirFnLayoutChain,
                air_fn_layout_chain_less)
void air_fn_layout_chain_sort(AirFnLayoutChain *arr, size_t n) {
  air_fn_layout_chain_sort_impl(arr, n);
}
#else
void air_fn_layout_edge_sort(AirFnLayoutEdge *arr, size_t n);
void air_fn_layout_candidate_sort(AirFnLayoutCandidate *arr, size_t n);
void air_fn_layout_chain_sort(AirFnLayoutChain *arr, size_t n);
#endif

/* ---- planner ---- */

typedef struct {
  unsigned other;
  double weight;
} AirFnLayoutArc;

/* Mutual call weight between adjacent functions x and y: every stored edge
 * appears in both endpoints' arc lists, so this sums both directions. */
static inline double air_fn_layout_adj(const AirFnLayoutArc *arc,
                                       const unsigned *off, unsigned x,
                                       unsigned y) {
  double w = 0;
  for (unsigned k = off[x]; k < off[x + 1]; k++)
    if (arc[k].other == y) w += arc[k].weight;
  return w;
}

static inline double air_fn_layout_max(double a, double b) { return a > b ? a : b; }

#define AIR_FN_LAYOUT_MAX_PASSES 8u
#define AIR_FN_LAYOUT_EPS 1e-9

/* Build the plan. nodes[i] describes function i, edges are directed calls.
 * hot_align_log2 caps at 12 (4096 bytes); 0 disables entry alignment.
 * cold_percent is a percentage of the hottest node weight (0 disables the
 * cold split). Returns 1 on success; on failure the plan stays empty. */
static int air_fn_layout_plan(const AirFnLayoutNode *nodes, unsigned n,
                              const AirFnLayoutEdge *edges, unsigned ne,
                              unsigned hot_align_log2, double cold_percent,
                              AirFnLayoutPlan *out) {
  if (!out || (n && !nodes)) return 0;
  memset(out, 0, sizeof *out);
  out->n = n;
  if (hot_align_log2 > 12) hot_align_log2 = 12;
  if (cold_percent < 0) cold_percent = 0;
  if (cold_percent > 100) cold_percent = 100;
  if (!n) return 1;
  out->order = (unsigned *)malloc(n * sizeof *out->order);
  out->cold = (uint8_t *)calloc(n, 1);
  out->align_log2 = (uint8_t *)calloc(n, 1);
  AirFnLayoutEdge *e = NULL;
  AirFnLayoutArc *arc = NULL;
  double *nw = NULL;
  unsigned *deg = NULL, *off = NULL, *fill = NULL;
  unsigned *next = NULL, *prev = NULL, *cid = NULL, *head = NULL, *tail = NULL;
  AirFnLayoutCandidate *cand = NULL;
  AirFnLayoutChain *chains = NULL;
  int ok = 0;
  if (!out->order || !out->cold || !out->align_log2) goto done;
  nw = (double *)malloc(n * sizeof *nw);
  if (!nw) goto done;
  /* Entry weights are frequencies: finite and non-negative. Reject NaN and
   * negative inputs so they cannot poison the density sort. */
  for (unsigned i = 0; i < n; i++)
    nw[i] = (nodes[i].weight == nodes[i].weight && nodes[i].weight > 0)
                ? nodes[i].weight : 0;
  if (ne) {
    e = (AirFnLayoutEdge *)malloc(ne * sizeof *e);
    if (!e) goto done;
  }
  unsigned m = 0;
  for (unsigned i = 0; i < ne; i++) {
    if (edges[i].from >= n || edges[i].to >= n) continue;
    if (edges[i].from == edges[i].to) continue;
    double w = edges[i].weight;
    if (!(w > 0)) continue; /* also rejects NaN */
    e[m++] = (AirFnLayoutEdge){edges[i].from, edges[i].to, w};
  }
  deg = (unsigned *)calloc(n + 1, sizeof *deg);
  off = (unsigned *)malloc((n + 1) * sizeof *off);
  fill = (unsigned *)calloc(n, sizeof *fill);
  if (!deg || !off || !fill) goto done;
  for (unsigned i = 0; i < m; i++) {
    deg[e[i].from]++;
    deg[e[i].to]++;
  }
  off[0] = 0;
  for (unsigned i = 0; i < n; i++) off[i + 1] = off[i] + deg[i];
  if (off[n]) {
    arc = (AirFnLayoutArc *)malloc((size_t)off[n] * sizeof *arc);
    if (!arc) goto done;
  }
  for (unsigned i = 0; i < m; i++) {
    unsigned u = e[i].from, v = e[i].to;
    arc[off[u] + fill[u]++] = (AirFnLayoutArc){v, e[i].weight};
    arc[off[v] + fill[v]++] = (AirFnLayoutArc){u, e[i].weight};
  }
  next = (unsigned *)malloc(n * sizeof *next);
  prev = (unsigned *)malloc(n * sizeof *prev);
  cid = (unsigned *)malloc(n * sizeof *cid);
  head = (unsigned *)malloc(n * sizeof *head);
  tail = (unsigned *)malloc(n * sizeof *tail);
  cand = (AirFnLayoutCandidate *)malloc(n * sizeof *cand);
  chains = (AirFnLayoutChain *)malloc(n * sizeof *chains);
  if (!next || !prev || !cid || !head || !tail || !cand || !chains) goto done;
  for (unsigned i = 0; i < n; i++) {
    next[i] = prev[i] = UINT32_MAX;
    cid[i] = head[i] = tail[i] = i;
  }
  air_fn_layout_edge_sort(e, m);
  for (unsigned k = 0; k < m; k++) {
    unsigned u = e[k].from, v = e[k].to;
    unsigned cu = cid[u], cv = cid[v];
    if (cu == cv) continue;
    if (tail[cu] != u || head[cv] != v) continue;
    next[u] = head[cv];
    prev[head[cv]] = u;
    tail[cu] = tail[cv];
    for (unsigned p = head[cv]; p != UINT32_MAX; p = next[p]) cid[p] = cu;
  }
  /* HFSort+ refinement: insert whole chains at their best position. */
  for (unsigned pass = 0; pass < AIR_FN_LAYOUT_MAX_PASSES; pass++) {
    unsigned nc = 0;
    for (unsigned i = 0; i < n; i++)
      if (prev[i] == UINT32_MAX) {
        double w = 0;
        for (unsigned p = i; p != UINT32_MAX; p = next[p]) w += nw[p];
        cand[nc++] = (AirFnLayoutCandidate){i, w};
      }
    air_fn_layout_candidate_sort(cand, nc);
    int moved = 0;
    for (unsigned ci = 0; ci < nc; ci++) {
      unsigned h = cand[ci].head;
      if (prev[h] != UINT32_MAX) continue; /* absorbed by an earlier move */
      unsigned c = cid[h], t = tail[c];
      if (h == t) continue;               /* singleton: nothing to insert */
      double best_gain = 0;
      unsigned best_host = UINT32_MAX, best_after = UINT32_MAX;
      for (unsigned u = h; u != UINT32_MAX; u = next[u]) {
        for (unsigned k = off[u]; k < off[u + 1]; k++) {
          unsigned v = arc[k].other;
          if (cid[v] == c) continue;
          unsigned l = prev[v];
          /* Insert the chain between l and v. */
          double gain = air_fn_layout_adj(arc, off, t, v);
          if (l != UINT32_MAX)
            gain += air_fn_layout_adj(arc, off, l, h) -
                    air_fn_layout_adj(arc, off, l, v);
          if (gain > best_gain + AIR_FN_LAYOUT_EPS) {
            best_gain = gain;
            best_host = v;
            best_after = l;
          }
          unsigned r = next[v];
          /* Insert the chain between v and r. */
          gain = air_fn_layout_adj(arc, off, v, h);
          if (r != UINT32_MAX)
            gain += air_fn_layout_adj(arc, off, t, r) -
                    air_fn_layout_adj(arc, off, v, r);
          if (gain > best_gain + AIR_FN_LAYOUT_EPS) {
            best_gain = gain;
            best_host = v;
            best_after = v;
          }
        }
      }
      if (best_host == UINT32_MAX) continue;
      unsigned d = cid[best_host];
      /* Detach c from its own chain. */
      unsigned ph = prev[h], nt = next[t];
      if (ph != UINT32_MAX) next[ph] = nt; else head[c] = nt;
      if (nt != UINT32_MAX) prev[nt] = ph; else tail[c] = ph;
      /* Insert after best_after (UINT32_MAX = at the head of d). */
      if (best_after == UINT32_MAX) {
        unsigned dh = head[d];
        next[t] = dh;
        prev[dh] = t;
        prev[h] = UINT32_MAX;
        head[d] = h;
      } else {
        unsigned q = next[best_after];
        next[best_after] = h;
        prev[h] = best_after;
        next[t] = q;
        if (q != UINT32_MAX) prev[q] = t; else tail[d] = t;
      }
      for (unsigned p = h; p != UINT32_MAX; p = next[p]) cid[p] = d;
      moved = 1;
    }
    if (!moved) break;
  }
  /* Order chains by density (hotness per byte). */
  unsigned nch = 0;
  for (unsigned i = 0; i < n; i++) {
    if (prev[i] != UINT32_MAX) continue;
    double w = 0;
    unsigned size = 0;
    for (unsigned p = i; p != UINT32_MAX; p = next[p]) {
      w += nw[p];
      size += nodes[p].size;
    }
    chains[nch++] = (AirFnLayoutChain){i, w / (size ? (double)size : 1.0)};
  }
  air_fn_layout_chain_sort(chains, nch);
  double max_weight = 0;
  for (unsigned i = 0; i < n; i++) max_weight = air_fn_layout_max(max_weight, nw[i]);
  double threshold = cold_percent > 0 ? cold_percent / 100.0 * max_weight : -1;
  int split = max_weight > 0 && cold_percent > 0;
  unsigned pos = 0;
  for (int arm = 0; arm < 2; arm++)
    for (unsigned ci = 0; ci < nch; ci++)
      for (unsigned p = chains[ci].head; p != UINT32_MAX; p = next[p]) {
        int cold = split && nw[p] < threshold;
        if (cold != arm) continue;
        out->order[pos++] = p;
        out->cold[p] = (uint8_t)cold;
        if (cold) {
          out->ncold++;
          out->cold_bytes += nodes[p].size;
        } else {
          out->nhot++;
          out->hot_bytes += nodes[p].size;
          out->hot_weight += nw[p];
          if (hot_align_log2 && nw[p] > 0)
            out->align_log2[p] = (uint8_t)hot_align_log2;
        }
      }
  /* Adjacency over the same hot set in input order and planned order. */
  unsigned last = UINT32_MAX;
  for (unsigned i = 0; i < n; i++) {
    if (split && nw[i] < threshold) continue;
    if (last != UINT32_MAX) out->adjacency_before += air_fn_layout_adj(arc, off, last, i);
    last = i;
  }
  last = UINT32_MAX;
  for (unsigned i = 0; i < n; i++) {
    unsigned p = out->order[i];
    if (out->cold[p]) continue;
    if (last != UINT32_MAX) out->adjacency += air_fn_layout_adj(arc, off, last, p);
    last = p;
  }
  ok = 1;
done:
  if (!ok) air_fn_layout_plan_dispose(out);
  free(e);
  free(arc);
  free(nw);
  free(deg);
  free(off);
  free(fill);
  free(next);
  free(prev);
  free(cid);
  free(head);
  free(tail);
  free(cand);
  free(chains);
  return ok;
}

#endif /* AIR_FUNCTION_LAYOUT_H */
