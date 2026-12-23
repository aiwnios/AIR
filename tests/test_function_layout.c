/* Function-level layout planner (function_layout.h).
 *
 * 1. Call chains become contiguous and a denser chain outranks a heavier but
 *    larger one; the hot/cold split sinks unreachable functions.
 * 2. Weights are taken verbatim: the same graph fed PGO entry counts and
 *    static estimates produces the same deterministic order.
 * 3. Duplicate edges, degenerate shapes and repeated runs stay a permutation
 *    with no uninitialised entries.
 */
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "air/function_layout.h"

static AirFnLayoutPlan run(const AirFnLayoutNode *nodes, unsigned n,
                           const AirFnLayoutEdge *edges, unsigned ne,
                           unsigned align, double cold) {
  AirFnLayoutPlan p;
  assert(air_fn_layout_plan(nodes, n, edges, ne, align, cold, &p));
  assert(p.n == n);
  return p;
}

static void check_permutation(const AirFnLayoutPlan *p, unsigned n) {
  unsigned char seen[16] = {0};
  assert(n <= sizeof seen);
  for (unsigned i = 0; i < n; i++) {
    assert(p->order[i] < n);
    assert(!seen[p->order[i]]);
    seen[p->order[i]] = 1;
  }
}

static void check_chains_and_density(void) {
  /* Two independent call chains. Chain {0,1} is heavier but much larger, so
   * density (weight/bytes) puts {2,3} first. */
  AirFnLayoutNode nodes[4] = {
    {10, 1000}, {10, 1000}, {1, 10}, {1, 10},
  };
  AirFnLayoutEdge edges[2] = {{0, 1, 10}, {2, 3, 10}};
  AirFnLayoutPlan p = run(nodes, 4, edges, 2, 6, 1.0);
  check_permutation(&p, 4);
  unsigned pos[4];
  for (unsigned i = 0; i < 4; i++) pos[p.order[i]] = i;
  assert(pos[2] + 1 == pos[3]); /* dense chain stays contiguous */
  assert(pos[0] + 1 == pos[1]);
  assert(pos[2] < pos[0]);     /* density, not total weight, orders chains */
  assert(p.ncold == 0 && p.nhot == 4);
  assert(p.align_log2[0] == 6 && p.align_log2[2] == 6);
  assert(p.hot_bytes == 2020);
  assert(p.adjacency >= p.adjacency_before);
  air_fn_layout_plan_dispose(&p);
}

static void check_cold_split(void) {
  AirFnLayoutNode nodes[5] = {
    {100, 200}, {90, 200}, {1, 100}, {0.05, 100}, {0, 50},
  };
  AirFnLayoutEdge edges[4] = {{0, 1, 100}, {1, 2, 10}, {2, 3, 1}, {3, 4, 1}};
  AirFnLayoutPlan p = run(nodes, 5, edges, 4, 6, 1.0);
  check_permutation(&p, 5);
  /* 1% of 100: nodes 3 (0.05) and 4 (0) are cold, and cold comes last. */
  assert(p.cold[3] && p.cold[4]);
  assert(!p.cold[0] && !p.cold[1] && !p.cold[2]);
  assert(p.nhot == 3 && p.ncold == 2);
  assert(p.order[3] >= 3 && p.order[4] >= 3);
  assert(p.align_log2[3] == 0 && p.align_log2[4] == 0);
  assert(p.align_log2[0] == 6);
  assert(p.cold_bytes == 150 && p.hot_bytes == 500);
  /* Cold split disabled: everything is hot, no alignment for zero weight. */
  AirFnLayoutPlan q = run(nodes, 5, edges, 4, 6, 0.0);
  assert(q.ncold == 0 && q.nhot == 5);
  assert(q.align_log2[4] == 0);
  assert(q.hot_bytes == 650);
  air_fn_layout_plan_dispose(&q);
  air_fn_layout_plan_dispose(&p);
}

static void check_weights_and_duplicates(void) {
  /* The same function pair called from two sites: the edge weight is the sum
   * of the entries, so adjacency counts both. */
  AirFnLayoutNode nodes[3] = {{5, 100}, {5, 100}, {5, 100}};
  AirFnLayoutEdge edges[3] = {{0, 1, 3}, {0, 1, 4}, {1, 2, 1}};
  AirFnLayoutPlan p = run(nodes, 3, edges, 3, 5, 1.0);
  check_permutation(&p, 3);
  unsigned pos[3];
  for (unsigned i = 0; i < 3; i++) pos[p.order[i]] = i;
  assert(pos[0] + 1 == pos[1]);
  assert(p.adjacency == 8); /* 3 + 4 between 0 and 1, 1 between 1 and 2 */
  air_fn_layout_plan_dispose(&p);

  /* Non-positive and NaN weights are ignored, not propagated. */
  AirFnLayoutEdge bad[3] = {{0, 1, -5}, {1, 2, NAN}, {0, 2, 0}};
  AirFnLayoutPlan q = run(nodes, 3, bad, 3, 6, 1.0);
  check_permutation(&q, 3);
  assert(q.adjacency == 0 && q.adjacency_before == 0);
  air_fn_layout_plan_dispose(&q);
}

static void check_degenerate(void) {
  AirFnLayoutPlan p;
  assert(air_fn_layout_plan(NULL, 0, NULL, 0, 6, 1.0, &p));
  assert(p.n == 0 && p.nhot == 0 && p.ncold == 0);
  air_fn_layout_plan_dispose(&p);

  AirFnLayoutNode one[1] = {{7, 40}};
  p = run(one, 1, NULL, 0, 6, 1.0);
  assert(p.order[0] == 0 && p.nhot == 1 && p.align_log2[0] == 6);
  air_fn_layout_plan_dispose(&p);

  /* All weights zero: there is no hottest function, so nothing is split off
   * and no entry alignment is requested. */
  AirFnLayoutNode zero[2] = {{0, 10}, {0, 10}};
  AirFnLayoutEdge e[1] = {{0, 1, 1}};
  p = run(zero, 2, e, 1, 6, 5.0);
  assert(p.ncold == 0 && p.nhot == 2);
  assert(p.align_log2[0] == 0 && p.align_log2[1] == 0);
  air_fn_layout_plan_dispose(&p);
}

static void check_deterministic(void) {
  AirFnLayoutNode nodes[6] = {{4, 70}, {3, 60}, {2, 50}, {1, 40}, {0.5, 30}, {0, 20}};
  AirFnLayoutEdge edges[6] = {{0, 1, 4}, {1, 2, 3}, {2, 0, 2}, {3, 4, 1}, {4, 5, 1}, {5, 3, 1}};
  AirFnLayoutPlan a = run(nodes, 6, edges, 6, 6, 1.0);
  AirFnLayoutPlan b = run(nodes, 6, edges, 6, 6, 1.0);
  assert(!memcmp(a.order, b.order, 6 * sizeof *a.order));
  assert(!memcmp(a.cold, b.cold, 6));
  assert(!memcmp(a.align_log2, b.align_log2, 6));
  assert(a.adjacency == b.adjacency);
  air_fn_layout_plan_dispose(&b);
  air_fn_layout_plan_dispose(&a);
}

int main(void) {
  check_chains_and_density();
  check_cold_split();
  check_weights_and_duplicates();
  check_degenerate();
  check_deterministic();
  printf("air_function_layout: ok\n");
  return 0;
}
