#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#if defined(__linux__) && defined(__x86_64__)
#include "air/air.h"
#include <sys/mman.h>
#endif
#include "air/block_aa.h"
#include "air/block_cross_ssa.h"
#include "air/block_gvn.h"
#include "air/block_licm.h"
#include "air/block_sccp.h"
#include "air/interpret.h"
#include "../c23/frontend/cir_air_pre.inc"

static unsigned seed = 719;
static unsigned rnd(void) {
  seed = seed * 1664525u + 1013904223u;
  return seed >> 8;
}

/* Independent bitset oracle: transitive closure and node deletion. */
static uint64_t avoiding(uint64_t *adj, unsigned skip) {
  uint64_t seen = 0, todo = 1;
  while (todo) {
    unsigned k = air_cfg_take(&todo);
    if (k == skip)
      continue;
    seen |= air_cfg_bit(k);
    todo |= adj[k] & ~seen;
  }
  return seen;
}
static void random_graph(void) {
  AirBlock b[64] = {0};
  AirSwitch sw[64];
  AirSwitchCase cases[128];
  unsigned n = 2 + rnd() % 63;
  AirFunction f = {.block = b,
                   .nb = n,
                   .switches = sw,
                   .nswitches = n,
                   .switch_cases = cases,
                   .nswitch_cases = 2 * n};
  uint64_t edges[64], reach[64];
  for (unsigned k = 0; k < n; k++) {
    b[k].exit = k + 1 < n && rnd() % 2 ? AIR_JNZ : AIR_SWITCH;
    b[k].target = b[k].exit == AIR_SWITCH ? k : rnd() % n;
    sw[k] = (AirSwitch){2 * k, 2, rnd() % n};
    cases[2 * k] = (AirSwitchCase){.block = rnd() % n};
    cases[2 * k + 1] = (AirSwitchCase){.key = 1, .block = rnd() % n};
    if (rnd() % 7 == 0)
      b[k].exit = AIR_RET;
    assert(air_cfg_successors(&f, k, edges + k));
    reach[k] = edges[k];
  }
  for (unsigned k = 0; k < n; k++)
    for (unsigned i = 0; i < n; i++)
      if (reach[i] & air_cfg_bit(k))
        reach[i] |= reach[k];
  AirFlow g = {0};
  assert(air_flow_build(&f, &g, NULL, 0) && air_flow_index(&g));
  uint64_t seen = reach[0] | 1;
  for (unsigned i = 0; i < n; i++) {
    uint64_t bit = air_cfg_bit(i), dom = seen & ~avoiding(edges, i);
    assert(g.reachable[i] == !!(seen & bit));
    assert(g.cyclic[i] == !!(seen & bit & reach[i]));
    uint64_t pred = 0;
    for (unsigned j = g.roff[i]; j < g.roff[i + 1]; j++)
      pred |= air_cfg_bit(g.from[j]);
    for (unsigned j = 0; j < n; j++) {
      assert(!!(pred & air_cfg_bit(j)) == !!(edges[j] & bit));
      assert(air_flow_dominates(&g, i, j) == !!(dom & air_cfg_bit(j)));
      if (g.reachable[i] && g.reachable[j])
        assert((g.component[i] == g.component[j]) ==
               (i == j || ((reach[i] & air_cfg_bit(j)) && (reach[j] & bit))));
    }
  }
  air_flow_free(&g);
}

#define V(OP, A, B, I)                                                                             \
  (AirValue) { .op = AIR_##OP, .type = AIR_U64, .a = A, .b = B, .imm = I }
static void boundary(void) {
  unsigned n = 65536;
  AirFunction f = {.nb = n,
                   .nv = n,
                   .nvars = n,
                   .block = calloc(n, sizeof(AirBlock)),
                   .v = calloc(n, sizeof(AirValue)),
                   .vars = calloc(n, sizeof(AirVar))};
  for (unsigned k = 0; k < n; k++) {
    f.block[k] = (AirBlock){.start = k, .end = k + 1, .exit = AIR_NEXT};
    f.v[k] = V(IMM, 0, 0, k);
    f.vars[k].type = AIR_U64;
  }
  f.block[n - 1].exit = AIR_RET;
  f.block[n - 1].result = n - 1;
  f.block[n - 3].end++;
  f.block[n - 2].start++;
  f.v[n - 2] = V(VSET, n - 3, 0, n - 1);
  f.v[n - 1] = V(VGET, 0, 0, n - 1);
  f.vars[n - 1].uses = 2;
  AirFlow g = {0};
  assert(air_flow_direct(&f, &g) && air_flow_index(&g));
  assert(g.idom[n - 1] == n - 2 && g.block[n - 1] == n - 1 && air_flow_dominates(&g, 1, n - 1));
  air_flow_free(&g);
  AirCrossSource *sources = calloc(n, sizeof *sources);
  sources[n - 1] = (AirCrossSource){n, 1, AIR_U64, 1, 64, 1};
  AirCrossRequest r = {.source = sources, .count = n, .gvn = 1, .pre = 1};
  AirCross x = {0};
  AirCrossLower l = {0};
  assert(air_cross_build(&x, &f, &r) && x.value[n].root == n - 2 && r.promoted == 1);
  assert(air_cross_lower(&x, &l) && l.out.nb == n && l.out.nvars == 0);
  air_cross_dispose(&l);
  air_cross_free(&x);
  free(sources);
  assert(!air_gvn_existing_slots(&f));
  assert(air_sccp_wide(&f, 0).folds == 1 && f.v[n - 1].imm == n - 3);
  f.block[n - 1].exit = AIR_JMP;
  f.block[n - 1].target = 1;
  assert(air_flow_build(&f, &g, NULL, 0) && air_flow_index(&g));
  assert(g.cyclic[n - 1] && g.pre[g.component[n - 1]] == 0);
  air_flow_free(&g);
  f.block[n - 1].target = n;
  assert(!air_flow_build(&f, &g, NULL, 0));
  air_flow_free(&g);
  free(f.v);
  free(f.vars);
  free(f.block);
}

static uint64_t interpret(AirFunction *f, uint64_t x) {
  uint64_t out = 0;
  assert(air_interpret_scalar(f, &x, 1, 1000, &out) == AIR_INTERPRET_OK);
  return out;
}
/* The scalar interpreter doesn't accept switches. Keep an independent
 * evaluator for the acyclic subset generated here. */
static uint64_t dag_result(const AirFunction *f, uint64_t x) {
  uint64_t v[16384], slot[4096] = {0};
  assert(f->nv <= 16384 && f->nvars <= 4096);
  unsigned fuel = f->nb + 1;
  unsigned k = 0;
  while (k < f->nb) {
    const AirBlock *b = f->block + k;
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *op = f->v + i;
      switch (op->op) {
      case AIR_ARG:
        v[i] = x;
        break;
      case AIR_IMM:
        v[i] = op->imm;
        break;
      case AIR_VGET:
        v[i] = slot[op->imm];
        break;
      case AIR_VSET:
        slot[op->imm] = v[op->a];
        break;
      case AIR_ADD:
        v[i] = v[op->a] + v[op->b];
        break;
      case AIR_XOR:
        v[i] = v[op->a] ^ v[op->b];
        break;
      case AIR_AND:
        v[i] = v[op->a] & v[op->b];
        break;
      default:
        abort();
      }
    }
    assert(fuel--);
    switch (b->exit) {
    case AIR_RET:
      return v[b->result];
    case AIR_NEXT:
      k++;
      break;
    case AIR_JNZ:
      k = v[b->result] ? b->target : k + 1;
      break;
    case AIR_JMP:
      k = b->target;
      break;
    case AIR_SWITCH: {
      const AirSwitch *sw = f->switches + b->target;
      k = sw->default_block;
      for (unsigned j = 0; j < sw->count; j++) {
        const AirSwitchCase *c = f->switch_cases + sw->start + j;
        if (v[b->result] == c->key)
          k = c->block;
      }
      break;
    }
    default:
      abort();
    }
  }
  abort();
}

/* Random forward CFGs with live and dead stores, data-dependent paths,
 * constant predicates, repeated switch targets and conflicting joins. */
static void random_dag(int direct) {
  enum { MAX = 120 };
  AirBlock b[MAX];
  AirValue v[MAX * 8];
  AirSwitch sw[MAX];
  AirSwitchCase cases[MAX * 2];
  AirVar slots[4] = {0};
  for (unsigned j = 0; j < 4; j++)
    slots[j].type = AIR_U64;
  unsigned n = 65 + rnd() % (MAX - 65), m = 0, ns = 0;
  AirFunction f = {.block = b,
                   .nb = n,
                   .v = v,
                   .vars = slots,
                   .nvars = 4,
                   .argc = 1,
                   .is_aot = direct,
                   .switches = sw,
                   .switch_cases = cases};
  for (unsigned k = 0; k < n; k++) {
    unsigned start = m;
    b[k] = (AirBlock){.start = start};
    if (!k) {
      for (unsigned j = 0; j < 4; j++) {
        v[m] = V(IMM, 0, 0, rnd() % 7);
        m++;
        v[m] = V(VSET, m - 1, 0, j);
        m++;
        slots[j].uses++;
      }
      b[k].exit = AIR_NEXT;
    } else {
      unsigned slot = rnd() % 4;
      v[m++] = V(VGET, 0, 0, slot);
      slots[slot].uses++;
      v[m++] = V(IMM, 0, 0, rnd() % 5);
      v[m++] = V(ADD, start, start + 1, 0);
      if (rnd() % 2)
        v[start + 2].op = AIR_XOR;
      if (k + 1 == n) {
        b[k].exit = AIR_RET;
        b[k].result = start + 2;
      } else {
        unsigned dst = rnd() % (direct ? 3 : 4);
        v[m++] = V(VSET, start + 1 + rnd() % 2, 0, dst);
        slots[dst].uses++;
        v[m++] = V(ARG, 0, 0, 0);
        v[m++] = V(AND, start + 4, start + 1, 0);
        b[k].result = start + (rnd() % 2 ? 5 : 2);
        unsigned target = k + 1 + rnd() % (n - k - 1);
        if (rnd() % 3) {
          b[k].exit = AIR_JNZ;
          b[k].target = target;
        } else {
          b[k].exit = AIR_SWITCH;
          b[k].target = ns;
          sw[ns] = (AirSwitch){2 * ns, 2, k + 1};
          cases[2 * ns] = (AirSwitchCase){.key = 0, .block = target};
          cases[2 * ns + 1] = (AirSwitchCase){.key = 1, .block = k + 1 + rnd() % (n - k - 1)};
          ns++;
        }
      }
    }
    b[k].end = m;
  }
  f.nv = m;
  f.nswitches = ns;
  f.nswitch_cases = 2 * ns;
  uint64_t expected[8];
  assert(air_valid(&f));
  for (unsigned x = 0; x < 8; x++)
    expected[x] = dag_result(&f, x);
  AirCrossSource sources[4];
  for (unsigned a = 0; a < 4; a++)
    sources[a] = (AirCrossSource){a + 1, a + 1, AIR_U64, 1, 64, 1};
  if (direct) {
    sources[3].local = 0; /* Exactly one dominating initialization. */
    sources[0].local = 0; /* Intentionally false export hint, often multiwriter. */
  }
  AirCrossRequest r = {.source = sources, .count = 4, .gvn = 1, .pre = 1};
  AirCross cross = {0};
  AirCrossLower l = {0};
  assert(air_cross_build(&cross, &f, &r) && air_cross_lower(&cross, &l));
  for (unsigned i = 0; i < 8; i++)
    assert(expected[i] == dag_result(&l.out, i));
  air_cross_dispose(&l);
  air_cross_free(&cross);
  if (direct) {
    r = (AirCrossRequest){.source=sources,.count=4,.gvn=1,.pre=1,.use_direct_exports=1};
    assert(air_cross_build(&cross,&f,&r)&&air_cross_lower(&cross,&l));
    if (slots[3].uses>1) assert(cross.direct[3] == 8 && r.direct_exports);
    for (unsigned i=0;i<8;i++) assert(expected[i] == dag_result(&l.out,i));
    air_cross_dispose(&l);air_cross_free(&cross);
  }
  air_gvn_existing_slots(&f);
  assert(air_sccp(&f).blocks && air_valid(&f));
  for (unsigned x = 0; x < 8; x++)
    assert(expected[x] == dag_result(&f, x));
}

static void random_program(void) {
  AirValue v[] = {V(ARG, 0, 0, 0),  V(IMM, 0, 0, rnd()), V(VSET, 0, 0, 0),    V(VSET, 1, 0, 1),
                  V(MUL, 0, 1, 0),  V(VSET, 4, 0, 2),    V(IMM, 0, 0, rnd()), V(VGET, 0, 0, 1),
                  V(VGET, 0, 0, 0), V(MUL, 7, 8, 0),     V(ADD, 9, 7, 0)};
  AirBlock b[70] = {{.end = 6, .exit = AIR_JNZ, .result = 0, .target = 2},
                    {.start = 6, .end = 7, .exit = AIR_RET, .result = 6}};
  for (unsigned k = 2; k < 69; k++)
    b[k] = (AirBlock){.start = 7, .end = 7, .exit = AIR_NEXT};
  b[69] = (AirBlock){.start = 7, .end = 11, .exit = AIR_RET, .result = 10};
  AirVar vars[] = {{AIR_U64, 2}, {AIR_U64, 3}, {AIR_U64, 1}};
  AirFunction f = {.v = v, .nv = 11, .block = b, .nb = 70, .vars = vars, .nvars = 3, .argc = 1};
  AirOp ops[] = {AIR_MUL, AIR_AND, AIR_XOR, AIR_OR, AIR_ADD};
  v[4].op = v[9].op = ops[rnd() % 5];
  uint64_t x = ((uint64_t)rnd() << 40) ^ rnd(), y = interpret(&f, x), z = interpret(&f, 0);
  assert(air_gvn_existing_slots(&f) == 1 && air_sccp_wide(&f, 0).folds);
  assert(air_valid(&f) && interpret(&f, x) == y && interpret(&f, 0) == z);
}

static void memory(void) {
  AirValue v[] = {V(FRAME_ADDR, 0, 0, -8), V(IMM, 0, 0, 123), V(STORE, 0, 1, 0),
                  V(FRAME_ADDR, 0, 0, -8), V(LOAD, 3, 0, 0)};
  v[2].aux = v[4].aux = 8;
  AirBlock b[65] = {{.end = 3, .exit = AIR_NEXT}};
  for (unsigned i = 1; i < 64; i++)
    b[i] = (AirBlock){.start = 3, .end = 3, .exit = AIR_NEXT};
  b[64] = (AirBlock){.start = 3, .end = 5, .exit = AIR_RET, .result = 4};
  AirFunction f = {.v = v, .nv = 5, .block = b, .nb = 65, .frame_size = 8, .use_cfg_analysis = 1};
  AirAaFacts facts = {.frame_no_escape = 1};
  assert(air_mssa_wide(&f, &facts) == 1 && v[4].op == AIR_IMM && v[4].imm == 123);
}
static void motion(void) {
  AirValue vals[] = {V(ARG, 0, 0, 0),  V(IMM, 0, 0, 7),  V(VSET, 0, 0, 0), V(VSET, 1, 0, 1),
                     V(VGET, 0, 0, 0), V(VGET, 0, 0, 1), V(MUL, 4, 5, 0),  V(IMM, 0, 0, 1),
                     V(VGET, 0, 0, 0), V(VGET, 0, 0, 1), V(MUL, 8, 9, 0),  V(CALL, 8, 0, 0)};
  AirSwitch sw = {.count = 1, .default_block = 1};
  AirSwitchCase arm = {.key = 1, .block = 2};
  AirFunction f = {.argc = 1,
                   .nb = 65,
                   .nv = 12,
                   .nvars = 2,
                   .block = calloc(65, sizeof(AirBlock)),
                   .v = malloc(sizeof vals),
                   .vars = calloc(2, sizeof(AirVar)),
                   .nswitches = 1,
                   .switches = &sw,
                   .nswitch_cases = 1,
                   .switch_cases = &arm,
                   .calls = calloc(1, sizeof(AirCall)),
                   .ncalls = 1,
                   .ncall_args = 1,
                   .call_args = calloc(1, sizeof(AirCallArg))};
  memcpy(f.v, vals, sizeof vals);
  f.vars[0] = f.vars[1] = (AirVar){AIR_U64, 3};
  f.calls[0] = (AirCall){.is_vararg = 1, .nargs = 1, .has_vargc_val = 1, .vargc_val = 9};
  f.call_args[0].val = 10;
  f.block[0] = (AirBlock){.end = 4, .exit = AIR_SWITCH, .result = 0};
  f.block[1] = (AirBlock){.start = 4, .end = 7, .exit = AIR_JMP, .target = 3};
  f.block[2] = (AirBlock){.start = 7, .end = 8, .exit = AIR_NEXT};
  f.block[3] = (AirBlock){.start = 8, .end = 12, .exit = AIR_RET, .result = 11};
  for (unsigned k = 4; k < 65; k++)
    f.block[k] = (AirBlock){.start = 12, .end = 12, .exit = AIR_TRAP};
  assert(air_valid(&f));
  CirAirPre plan;
  AirFlow g = {0};
  uint32_t counts[65] = {0};
  f.block_counts = counts;
  assert(!cir_air_simple_pre(&f, &plan, &g) && !air_sccp(&f).blocks);
  f.block_counts = NULL;
  assert(cir_air_simple_pre(&f, &plan, &g) && air_valid(&f));
  assert(f.v[16].a == 13 && f.call_args[0].val == 15 && f.calls[0].vargc_val == 14);
  assert(f.v[15].op == AIR_VGET && f.v[15].imm == 2);
  f.block[0].exit = AIR_NEXT;
  f.block[1].exit = AIR_JNZ;
  f.block[1].target = 1;
  f.block[1].result = 4;
  unsigned last[17];
  for (unsigned i = 0; i < 17; i++)
    last[i] = i + 1;
  AirAllocation a = {.last = last};
  assert(air_valid(&f) && air_licm_policy(&f, &a, 1, 0) && air_valid(&f));
  assert(f.v[20].a == 17 && f.call_args[0].val == 19 && f.calls[0].vargc_val == 18);
  free(f.v);
  free(f.vars);
  free(f.block);
  free(f.calls);
  free(f.call_args);
}

static void phi(void) {
  for (unsigned variant = 0; variant < 3; variant++) {
    AirValue v[] = {V(ARG, 0, 0, 0), V(IMM, 0, 0, 7),  V(VSET, 1, 0, 0),
                    V(IMM, 0, 0, 7), V(VSET, 3, 0, 0), V(VGET, 0, 0, 0)};
    AirBlock b[] = {{.end = 1, .exit = AIR_JNZ, .result = 0, .target = 2},
                    {.start = 1, .end = 3, .exit = AIR_JMP, .target = 3},
                    {.start = 3, .end = 5, .exit = AIR_NEXT},
                    {.start = 5, .end = 6, .exit = AIR_RET, .result = 5}};
    AirVar vars[65] = {0};
    for (unsigned i = 0; i < 65; i++)
      vars[i].type = AIR_U64;
    AirFunction f = {.v = v, .block = b, .nv = 6, .nb = 4, .vars = vars, .nvars = 65, .argc = 1};
    if (variant == 1)
      v[3].imm = 9;
    if (variant == 2)
      v[4].op = AIR_NOP;
    assert(air_valid(&f));
    assert(air_sccp(&f).folds == (variant == 0));
    assert((v[5].op == AIR_IMM) == (variant == 0));
  }
}

static void indirect(void) {
  AirValue v[] = {V(IMM, 0, 0, 51), V(VSET, 0, 0, 0), V(LADDR, 0, 0, 0), V(LADDR, 0, 0, 0),
                  V(VGET, 0, 0, 0)};
  v[2].aux = 64;
  v[3].aux = 63;
  AirVar vars[513] = {0};
  for (unsigned i = 0; i < 513; i++)
    vars[i].type = AIR_U64;
  AirBlock b[65] = {{.end = 4, .exit = AIR_JMPI, .result = 2}};
  for (unsigned i = 1; i < 64; i++)
    b[i] = (AirBlock){.start = 4, .end = 4, .exit = AIR_TRAP};
  b[64] = (AirBlock){.start = 4, .end = 5, .exit = AIR_RET, .result = 4};
  AirFunction f = {.block = b, .nb = 65, .v = v, .nv = 5, .vars = vars, .nvars = 513, .is_aot = 1};
  assert(air_valid(&f) && !air_sccp(&f).blocks);
  b[0].result = 0;
  assert(!air_sccp_indirect(&f).blocks);
  b[0].result = 2;
  AirFlow g = {0};
  assert(air_flow_indirect(&f, &g) && g.n == 66 && g.off[g.n] == 3 && g.reachable[63]);
  air_flow_free(&g);
  assert(!air_gvn_indirect_existing_slots(&f));
  assert(air_sccp_indirect(&f).folds == 1 && v[4].imm == 51);
  v[4] = V(VGET, 0, 0, 0);
  unsigned last[] = {2, 2, 3, 4, 5};
  AirAllocation alloc = {.last = last};
  assert(air_global_ssa_wide(&f, &alloc).folds == 1 && v[4].imm == 51);
}

static void nested(void) {
  AirBlock blocks[] = {{.exit = AIR_NEXT},
                       {.exit = AIR_NEXT},
                       {.exit = AIR_NEXT},
                       {.exit = AIR_JNZ, .target = 2},
                       {.exit = AIR_JNZ, .target = 1},
                       {.exit = AIR_RET}};
  AirFunction f = {.block = blocks, .nb = 6};
  AirFlow g = {0};
  assert(air_flow_build(&f, &g, NULL, 0) && air_flow_index(&g));
  unsigned count = 0, budget = 2;
  AirBlockId pre;
  assert(!air_flow_loop(&g, 1, &budget, &count, &pre) && !count);
  budget = 100;
  assert(air_flow_loop(&g, 1, &budget, &count, &pre) && count == 4 && pre == 0);
  assert(air_flow_loop(&g, 2, &budget, &count, &pre) && count == 2 && pre == 1);
  air_flow_free(&g);
}

static void large_memory_chain(void) {
  unsigned n = 65536;
  AirValue *v = calloc(n, sizeof *v);
  AirBlock b[] = {{.end = n - 2, .exit = AIR_NEXT},
                  {.start = n - 2, .end = n, .exit = AIR_RET, .result = n - 1}};
  v[0] = V(FRAME_ADDR, 0, 0, -8);
  v[1] = V(IMM, 0, 0, 314);
  for (unsigned i = 2; i < n - 2; i++) {
    v[i] = V(STORE, 0, 1, 0);
    v[i].aux = 8;
  }
  v[n - 2] = v[0];
  v[n - 1] = V(LOAD, n - 2, 0, 0);
  v[n - 1].aux = 8;
  AirFunction f = {.block = b, .nb = 2, .v = v, .nv = n, .frame_size = 8, .use_cfg_analysis = 1};
  AirAaFacts facts = {.frame_no_escape = 1};
  assert(air_aa_sparse_mssa_rle(&f, &facts) == 1 && v[n - 1].imm == 314);
  free(v);
}

#if defined(__linux__) && defined(__x86_64__)
typedef struct {
  uint64_t word;
  double real;
} FlowPair;

static FlowPair flow_pair(void) { return (FlowPair){456, 3.25}; }

/* Exercise the actual RAX/XMM0 spills, independently of the IR assertions. */
static uint64_t flow_native(const AirFunction *f) {
  AirMachineCode mc = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, f, &mc) && mc.size);
  void *page = mmap(NULL, mc.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, mc.bytes, mc.size);
  assert(!mprotect(page, mc.size, PROT_READ | PROT_EXEC));
  uint64_t (*fn)(void) = page;
  uint64_t got = fn();
  assert(!munmap(page, mc.size));
  air_machine_code_dispose(&mc);
  return got;
}
#endif

/* Run both the isolated query and the real pass order. Compact frame RLE
 * precedes MemorySSA and must independently reject the same stale facts. */
enum WitnessPath { MSSA_ONLY, CALL_BEFORE_LOAD, CALL_AFTER_STORE, SAME_BLOCK };
static void memory_witness(unsigned n, int tagged, int lane, enum WitnessPath path, int readonly) {
  int offset = -32 + 8 * lane;
  AirValue v[] = {V(FRAME_ADDR, 0, 0, offset),
                  V(IMM, 0, 0, 123),
                  V(STORE, 0, 1, 0),
                  V(IMM, 0, 0, 0),
                  V(CALL, 3, 0, 0),
                  V(FRAME_ADDR, 0, 0, offset),
                  V(LOAD, 5, 0, 0)};
  v[2].aux = v[6].aux = 8;
  AirCall call = {.sysv_ret_abi = AIR_ABI_INTEGER | (AIR_ABI_SSE << 2),
                  .sysv_ret_offset = -32,
                  .mem_read_only = readonly};
  if (tagged) {
    v[1].symbol_kind = AIR_SYMBOL_WASM_TABLE;
    v[1].symbol_id = 17;
    v[4].op = AIR_NOP;
  }
#if defined(__linux__) && defined(__x86_64__)
  v[3].imm = (uintptr_t)flow_pair;
#endif
  AirBlock b[65] = {{.end = 3, .exit = AIR_NEXT}};
  for (unsigned k = 1; k + 1 < n; k++)
    b[k] = (AirBlock){.start = 3, .end = 3, .exit = AIR_NEXT};
  b[n - 1] = (AirBlock){.start = 3, .end = 7, .exit = AIR_RET, .result = 6};
  if (path == SAME_BLOCK) {
    assert(n == 1);
    b[0].start = 0;
  } else if (path == CALL_AFTER_STORE) {
    b[0].end = 5;
    for (unsigned k = 1; k + 1 < n; k++)
      b[k].start = b[k].end = 5;
    b[n - 1].start = 5;
  }
  AirFunction f = {.block = b,
                   .nb = n,
                   .v = v,
                   .nv = 7,
                   .frame_size = 32,
                   .use_cfg_analysis = 1,
                   .calls = &call,
                   .ncalls = !tagged};
  AirAaFacts facts = {0};
  assert(air_valid(&f) && air_aa_facts_build(&f, &facts) && facts.frame_no_escape);
  if (path != MSSA_ONLY)
    assert(air_aa_eliminate_redundant_loads(&f, &facts, NULL));
  else
    air_aa_sparse_mssa_rle(&f, &facts);
  air_aa_facts_dispose(&facts);
  assert(air_valid(&f));
  if (lane == 2) {
    assert(v[6].op == AIR_IMM && v[6].imm == 123);
    return;
  }
  assert(v[6].op == AIR_LOAD);
  if (tagged)
    assert(v[1].symbol_kind == AIR_SYMBOL_WASM_TABLE && v[1].symbol_id == 17);
#if defined(__linux__) && defined(__x86_64__)
  if (!tagged)
    assert(flow_native(&f) == (lane ? UINT64_C(0x400a000000000000) : 456));
#endif
}

/* The first pass through the header sees constant 1. Its backedge must
 * invalidate that fact, revisit the branch, and discover the exit. */
static void cyclic_slots(unsigned n) {
  AirValue v[] = {V(IMM, 0, 0, 1),  V(VSET, 0, 0, 0), V(IMM, 0, 0, 43), V(VSET, 2, 0, 1),
                  V(VGET, 0, 0, 0), V(VGET, 0, 0, 0), V(VGET, 0, 0, 1), V(ADD, 5, 6, 0),
                  V(IMM, 0, 0, 0),  V(VSET, 8, 0, 0)};
  AirVar slots[] = {{AIR_U64, 4}, {AIR_U64, 2}};
  AirBlock b[65] = {{.end = 4, .exit = AIR_NEXT},
                    {.start = 4, .end = 5, .exit = AIR_JNZ, .result = 4, .target = 3},
                    {.start = 5, .end = 8, .exit = AIR_RET, .result = 7}};
  for (unsigned k = 3; k + 1 < n; k++)
    b[k] = (AirBlock){.start = 8, .end = 8, .exit = AIR_NEXT};
  b[n - 1] = (AirBlock){.start = 8, .end = 10, .exit = AIR_JMP, .target = 1};
  AirFunction f = {.block = b, .nb = n, .v = v, .nv = 10, .vars = slots, .nvars = 2, .argc = 1};
  assert(air_valid(&f) && interpret(&f, 0) == 43);
  AirSccpStats st = air_sccp(&f);
  assert(st.blocks == n && st.folds && b[1].exit == AIR_JNZ && v[4].op == AIR_VGET);
  assert(air_valid(&f) && interpret(&f, 0) == 43);
}

/* Header memory phi merges different stores. Returning the entry fact
 * would cause the loop to run forever. Check the IR without executing it. */
static void cyclic_memory(unsigned n) {
  AirValue v[] = {V(FRAME_ADDR, 0, 0, -8), V(IMM, 0, 0, 1),         V(STORE, 0, 1, 0),
                  V(FRAME_ADDR, 0, 0, -8), V(LOAD, 3, 0, 0),        V(FRAME_ADDR, 0, 0, -8),
                  V(LOAD, 5, 0, 0),        V(FRAME_ADDR, 0, 0, -8), V(IMM, 0, 0, 0),
                  V(STORE, 7, 8, 0)};
  v[2].aux = v[4].aux = v[6].aux = v[9].aux = 8;
  AirBlock b[65] = {{.end = 3, .exit = AIR_NEXT},
                    {.start = 3, .end = 5, .exit = AIR_JNZ, .result = 4, .target = 3},
                    {.start = 5, .end = 7, .exit = AIR_RET, .result = 6}};
  for (unsigned k = 3; k + 1 < n; k++)
    b[k] = (AirBlock){.start = 7, .end = 7, .exit = AIR_NEXT};
  b[n - 1] = (AirBlock){.start = 7, .end = 10, .exit = AIR_JMP, .target = 1};
  AirFunction f = {.block = b, .nb = n, .v = v, .nv = 10, .frame_size = 8, .use_cfg_analysis = 1};
  AirAaFacts facts = {0};
  assert(air_valid(&f) && air_aa_facts_build(&f, &facts) && facts.frame_no_escape);
  assert(!air_aa_sparse_mssa_rle(&f, &facts));
  assert(v[4].op == AIR_LOAD && v[6].op == AIR_LOAD);
  /* No backedge store leaves a self-referencing phi. Fail closed. */
  v[9].op = AIR_NOP;
  assert(air_valid(&f) && !air_aa_sparse_mssa_rle(&f, &facts));
  air_aa_facts_dispose(&facts);
}

static void symbolic_slot(unsigned n) {
  AirValue v[] = {V(IMM, 0, 0, 123), V(VSET, 0, 0, 0), V(VGET, 0, 0, 0)};
  v[0].symbol_kind = AIR_SYMBOL_WASM_TABLE;
  v[0].symbol_id = 17;
  AirVar slot = {AIR_U64, 2};
  AirBlock b[65] = {{.end = 2, .exit = AIR_NEXT}};
  for (unsigned k = 1; k + 1 < n; k++)
    b[k] = (AirBlock){.start = 2, .end = 2, .exit = AIR_NEXT};
  b[n - 1] = (AirBlock){.start = 2, .end = 3, .exit = AIR_RET, .result = 2};
  AirFunction f = {.block = b, .nb = n, .v = v, .nv = 3, .vars = &slot, .nvars = 1};
  unsigned last[] = {2, 2, 3};
  AirAllocation a = {.last = last};
  assert(air_valid(&f));
  assert(!air_sccp(&f).folds);
  AirSsaCaps caps = {.allow_wide = 1, .frame_slots = 0};
  assert(!air_global_ssa_caps(&f, &a, &caps).folds);
  assert(v[2].op == AIR_VGET && v[0].symbol_kind == AIR_SYMBOL_WASM_TABLE && v[0].symbol_id == 17);
}

static void select_wide(int enable) {
#ifdef _WIN32
  assert(!_putenv_s("AIR_WIDE_FLOW", enable ? "1" : "0"));
#else
  assert(!setenv("AIR_WIDE_FLOW", enable ? "1" : "0", 1));
#endif
  air_flow_invalidate_env_cache();
}

static void memory_regressions(unsigned n) {
  memory_witness(n, 1, 0, MSSA_ONLY, 0);
  memory_witness(n, 1, 0, CALL_BEFORE_LOAD, 0);
  for (unsigned path = MSSA_ONLY; path <= CALL_AFTER_STORE; path++)
    for (int lane = 0; lane < 3; lane++)
      for (int ro = 0; ro < 2; ro++)
        memory_witness(n, 0, lane, path, ro);
  symbolic_slot(n);
}

static void cross_loop(void) {
  /* Branch to the loop header on a critical edge. Swap both live
   * inputs on every backedge. The last predecessor is unreachable. */
  AirValue v[] = {V(ARG, 0, 0, 0),  V(VSET, 0, 0, 0), V(IMM, 0, 0, 31),  V(VSET, 2, 0, 1),
                  V(IMM, 0, 0, 73), V(VSET, 4, 0, 2), V(VGET, 0, 0, 0),  V(VGET, 0, 0, 1),
                  V(VGET, 0, 0, 1), V(VGET, 0, 0, 2), V(VSET, 9, 0, 1),  V(VSET, 8, 0, 2),
                  V(VGET, 0, 0, 0), V(IMM, 0, 0, 1),  V(SUB, 12, 13, 0), V(VSET, 14, 0, 0)};
  AirBlock b[] = {{.end = 6, .exit = AIR_JNZ, .result = 0, .target = 1},
                  {.start = 6, .end = 7, .exit = AIR_JNZ, .result = 6, .target = 3},
                  {.start = 7, .end = 8, .exit = AIR_RET, .result = 7},
                  {.start = 8, .end = 16, .exit = AIR_JMP, .target = 1},
                  {.start = 16, .end = 16, .exit = AIR_JMP, .target = 1}};
  AirVar slots[] = {{AIR_U64, 4}, {AIR_U64, 4}, {AIR_U64, 3}};
  AirFunction f = {.block = b, .nb = 5, .v = v, .nv = 16, .vars = slots, .nvars = 3, .argc = 1};
  AirCrossSource source[] = {
      {1, 42, AIR_U64, 1, 64, 1}, {2, 43, AIR_U64, 1, 64, 1}, {3, 44, AIR_U64, 1, 64, 1}};
  AirCrossRequest r = {.source = source, .count = 3, .gvn = 1, .pre = 1};
  AirCross x = {0};
  AirCrossLower l = {0};
  assert(air_cross_build(&x, &f, &r) && r.phis == 3 && r.inputs == 9);
  for (unsigned p = 1; p <= x.np; p++) {
    AirCrossPhi *phi = x.phi + p;
    assert(x.value[phi->id].type == AIR_U64 && phi->block == 1);
    const AirCrossSource *origin = air_cross_origin(&x, phi->id);
    assert(origin && origin->cir == phi->slot + 1 && origin->apter == phi->slot + 42);
    for (unsigned j = 0; j < 3; j++) {
      AirCrossInput in = x.input[phi->first + j];
      assert(in.value && in.pred == (j == 2 ? 3 : 0));
      if (j == 2 && phi->slot)
        assert(x.phi[x.value[in.value].phi].slot == 3 - phi->slot);
    }
  }
  assert(air_cross_lower(&x, &l) && r.splits == 2);
  for (unsigned i = 0; i < 32; i++)
    assert(interpret(&l.out, i) == (i % 2 ? 73 : 31));
  air_cross_dispose(&l);
  air_cross_free(&x);
  /* Canonical lowering carries a typed slot prefix independently from
   * source identity. The surviving opaque slot maps to the original CIR
   * identity, while two synthesized homes are deliberately anonymous. */
  AirCrossSource producer[] = {{31,100,AIR_U64,1,64,1},
                               {67,400,AIR_U64,0,64,1}};
  uint32_t remap[] = {2};
  AirCrossSourceView source_view = {3, 1, remap};
  x.source_view = &source_view;
  r = (AirCrossRequest){.source = producer, .count = 2,
      .gvn = 1, .pre = 1, .use_direct_exports = 1};
  assert(air_cross_build(&x, &f, &r) && r.phis == 3 && r.inputs == 9);
  assert(r.promoted == 3 && !x.direct && !r.direct_exports);
  for (unsigned p = 1; p <= x.np; p++) {
    AirCrossPhi *phi = x.phi + p;
    assert(air_cross_origin(&x, phi->id) == (phi->slot == 0 ? producer + 1 : NULL));
  }
  assert(air_cross_lower(&x, &l) && r.splits == 2);
  for (unsigned i = 0; i < 32; i++)
    assert(interpret(&l.out, i) == (i % 2 ? 73 : 31));
  air_cross_dispose(&l);
  air_cross_free(&x);
  /* A source may be unavailable, or a later pass may append slots. Neither
   * case can mint additional frontend IDs or change the admitted prefix. */
  source_view = (AirCrossSourceView){.canonical_slots = 2};
  x.source_view = &source_view;
  r = (AirCrossRequest){.gvn = 1, .pre = 1};
  assert(air_cross_build(&x, &f, &r) && x.eligible[0] && x.eligible[1] && !x.eligible[2]);
  for (unsigned p = 1; p <= x.np; p++) assert(!air_cross_origin(&x, x.phi[p].id));
  assert(air_cross_lower(&x, &l));
  for (unsigned i = 0; i < 32; i++)
    assert(interpret(&l.out, i) == (i % 2 ? 73 : 31));
  air_cross_dispose(&l);
  air_cross_free(&x);
  /* Borrow the very same full CSR for two trials. Its unreachable incoming
   * edge must not shorten/mutate the parent cache's reverse arrays. */
  AirFlow retained = {0};
  assert(air_flow_build(&f, &retained, NULL, 0) && air_flow_index(&retained));
  unsigned n = retained.n, e = retained.off[n];
  unsigned *reverse = malloc(((size_t)n + 1 + e) * sizeof *reverse);
  assert(reverse && retained.roff[n] == e);
  memcpy(reverse, retained.roff, (n + 1) * sizeof *reverse);
  memcpy(reverse + n + 1, retained.from, e * sizeof *reverse);
  for (unsigned trial = 0; trial < 2; ++trial) {
    r = (AirCrossRequest){.source = source, .count = 3, .gvn = 1, .pre = 1};
    x.graph = retained;
    assert(air_cross_build(&x, &f, &r) && r.phis == 3 && r.inputs == 9);
    assert(x.graph.roff[n] < e && retained.roff[n] == e);
    assert(!memcmp(reverse, retained.roff, (n + 1) * sizeof *reverse));
    assert(!memcmp(reverse + n + 1, retained.from, e * sizeof *reverse));
    assert(air_cross_lower(&x, &l));
    for (unsigned i = 0; i < 32; ++i)
      assert(interpret(&l.out, i) == (i % 2 ? 73 : 31));
    air_cross_dispose(&l);
    x.graph = (AirFlow){0};
    air_cross_free(&x);
  }
  free(reverse);
  air_flow_free(&retained);
  /* The swapped values only feed each other now. The counter and its
   * backedge must survive even when its phi index changes. */
  v[7] = V(IMM, 0, 0, 42);
  /* Put the live counter last in slot order, after both dead phis. */
  for (unsigned i = 0; i < f.nv; ++i)
    if (v[i].op == AIR_VGET || v[i].op == AIR_VSET)
      v[i].imm = 2 - v[i].imm;
  r = (AirCrossRequest){.source = source, .count = 3, .gvn = 1, .pre = 1};
  assert(air_cross_build(&x, &f, &r) && x.np == 1 && x.ni == 3 && x.phi[1].slot == 2);
  assert(x.phi[1].id == f.nv + 3 && air_cross_origin(&x, x.phi[1].id) == source + 2);
  assert(air_cross_lower(&x, &l) && l.out.nvars == 2);
  for (unsigned i = 0; i < 32; i++)
    assert(interpret(&l.out, i) == 42);
  air_cross_dispose(&l);
  air_cross_free(&x);
  v[7] = V(VGET, 0, 0, 1);
  f.has_setjmp = 1;
  assert(!air_cross_build(&x, &f, &r));
  air_cross_free(&x);
  f.has_setjmp = 0;
  v[1].op = AIR_NOP;
  assert(!air_cross_build(&x, &f, &r));
  air_cross_free(&x);
}

/* Immutable export metadata is only an admission hint. A single exact
 * dominating writer can bypass mutable dataflow; a falsely marked export
 * with two writers must still produce an ordinary join phi. */
static void direct_exports(void) {
  AirValue v[] = {V(ARG,0,0,0),V(VSET,0,0,0),
    V(VGET,0,0,0),V(IMM,0,0,7),V(ADD,2,3,0),V(VSET,4,0,1),
    V(VGET,0,0,0),V(IMM,0,0,11),V(ADD,6,7,0),V(VSET,8,0,1),
    V(VGET,0,0,1),V(VGET,0,0,0),V(ADD,10,11,0)};
  AirBlock b[] = {{.end=2,.exit=AIR_JNZ,.result=0,.target=2},
    {.start=2,.end=6,.exit=AIR_JMP,.target=3},
    {.start=6,.end=10,.exit=AIR_NEXT},
    {.start=10,.end=13,.exit=AIR_RET,.result=12}};
  AirVar slots[]={{AIR_U64,4},{AIR_U64,3}};
  AirCrossSource source[]={{1,42,AIR_U64,0,64,1},{2,43,AIR_U64,0,64,1}};
  AirFunction f={.v=v,.nv=13,.block=b,.nb=4,.vars=slots,.nvars=2,
                 .argc=1,.is_aot=1};
  unsigned old_steps=0;
  for (unsigned mode=0;mode<3;++mode) {
    f.is_aot=mode!=2;
    AirCrossRequest r={.source=source,.count=2,.gvn=1,.pre=1,.use_direct_exports=mode!=0};
    AirCross x={0};AirCrossLower l={0};
    assert(air_cross_build(&x,&f,&r)&&r.phis==1);
    if (!mode) old_steps=r.placement_steps;
    assert(r.direct_exports==(mode==1)&&r.direct_reads==(mode==1?3:0));
    assert(r.direct_rejected==(mode==1));
    if (mode==1) {
      assert(x.direct[0]==2&&!x.direct[1]&&r.placement_steps<old_steps);
      assert(x.value[3].root==1&&x.value[7].root==1&&x.value[12].root==1);
      assert(air_cross_origin(&x,3)==source&&air_cross_origin(&x,11)==source+1);
    } else assert(!x.direct && r.placement_steps==old_steps);
    assert(air_cross_lower(&x,&l));
    for (unsigned i=0;i<32;++i) assert(interpret(&l.out,i)==2*i+(i?11:7));
    air_cross_dispose(&l);air_cross_free(&x);
  }
  /* A chain with only an immutable export avoids frontier construction
   * entirely, even where empty joins remain in the graph. */
  AirValue one[]={V(ARG,0,0,0),V(VSET,0,0,0),V(VGET,0,0,0),V(VGET,0,0,0),V(ADD,2,3,0)};
  AirBlock diamond[]={{.end=2,.exit=AIR_JNZ,.result=0,.target=2},
    {.start=2,.end=2,.exit=AIR_JMP,.target=3},
    {.start=2,.end=2,.exit=AIR_NEXT},
    {.start=2,.end=5,.exit=AIR_RET,.result=4}};
  f=(AirFunction){.v=one,.nv=5,.block=diamond,.nb=4,.vars=slots,.nvars=1,.argc=1,.is_aot=1};
  for(unsigned mode=0;mode<2;++mode){
    AirCrossRequest r={.source=source,.count=1,.use_direct_exports=mode};
    AirCross x={0};AirCrossLower l={0};
    assert(air_cross_build(&x,&f,&r)&&!r.phis);
    if(!mode) old_steps=r.placement_steps;
    else assert(r.direct_exports==1&&r.direct_reads==2&&!r.placement_steps&&old_steps);
    assert(air_cross_lower(&x,&l));for(unsigned i=0;i<32;++i)assert(interpret(&l.out,i)==2*i);
    air_cross_dispose(&l);air_cross_free(&x);
  }
  /* Source-marked local, one writer, no fast path. */
  source[0].local=1; AirCrossRequest r={.source=source,.count=1,.use_direct_exports=1};
  AirCross x={0};assert(air_cross_build(&x,&f,&r)&&!r.direct_exports&&r.promoted==1);
  air_cross_free(&x);source[0].local=0;
  /* A read before its only writer, and a writer on only one arm of a
   * diamond, cannot prove a reaching definition. Both must fail normal
   * SSA construction as well; the fast path never invents a zero. */
  AirValue before[]={V(ARG,0,0,0),V(VGET,0,0,0),V(VSET,0,0,0)};
  AirBlock only={.end=3,.exit=AIR_RET,.result=1};
  AirValue skipped[]={V(ARG,0,0,0),V(IMM,0,0,99),V(VSET,1,0,0),V(VGET,0,0,0)};
  AirBlock skip[]={{.end=1,.exit=AIR_JNZ,.result=0,.target=2},
    {.start=1,.end=3,.exit=AIR_NEXT},{.start=3,.end=4,.exit=AIR_RET,.result=3}};
  for(unsigned bad=0;bad<2;++bad)for(unsigned mode=0;mode<2;++mode){
    f=(AirFunction){.v=bad?skipped:before,.nv=bad?4:3,.block=bad?skip:&only,
                     .nb=bad?3:1,.vars=slots,.nvars=1,.argc=1,.is_aot=1};
    r=(AirCrossRequest){.source=source,.count=1,.use_direct_exports=mode};
    assert(air_valid(&f)&&!air_cross_build(&x,&f,&r));
    assert(!r.direct_exports&&r.direct_rejected==mode);air_cross_free(&x);
  }
  /* A static single writer executes each loop iteration. Its value is
   * current for all dominated reads; the mutable induction variable still
   * needs a backedge phi. */
  AirValue lv[]={V(ARG,0,0,0),V(VSET,0,0,0),V(VGET,0,0,0),V(IMM,0,0,1),V(ADD,2,3,0),V(VSET,4,0,1),
    V(VGET,0,0,1),V(VGET,0,0,1),V(IMM,0,0,2),V(SUB,7,8,0),V(VSET,9,0,0)};
  AirBlock lb[]={{.end=2,.exit=AIR_NEXT},{.start=2,.end=6,.exit=AIR_JNZ,.result=2,.target=3},
    {.start=6,.end=7,.exit=AIR_RET,.result=6},{.start=7,.end=11,.exit=AIR_JMP,.target=1}};
  source[0].local=1;
  f=(AirFunction){.v=lv,.nv=11,.block=lb,.nb=4,.vars=slots,.nvars=2,.argc=1,.is_aot=1};
  for(unsigned mode=0;mode<2;++mode){
    r=(AirCrossRequest){.source=source,.count=2,.use_direct_exports=mode};
    AirCrossLower l={0};assert(air_cross_build(&x,&f,&r)&&r.phis==1);
    assert(r.direct_exports==mode&&r.direct_reads==2*mode);
    assert(air_cross_lower(&x,&l));for(unsigned i=0;i<32;++i)assert(interpret(&l.out,i)==1);
    air_cross_dispose(&l);air_cross_free(&x);
  }
}

static void cross_expressions(void) {
  /* No virtual slots at all. The add is available in one predecessor,
   * and the xor in the entry dominates the repeated xor at the join. */
  AirValue v[] = {V(ARG, 0, 0, 0),  V(IMM, 0, 0, 7),  V(IMM, 0, 0, 13), V(XOR, 1, 2, 0),
                  V(IMM, 0, 0, 7),  V(IMM, 0, 0, 13), V(ADD, 4, 5, 0),  V(IMM, 0, 0, 7),
                  V(IMM, 0, 0, 13), V(ADD, 7, 8, 0),  V(XOR, 7, 8, 0),  V(ADD, 9, 10, 0)};
  AirBlock b[] = {{.end = 4, .exit = AIR_JNZ, .result = 0, .target = 2},
                  {.start = 4, .end = 7, .exit = AIR_NEXT},
                  {.start = 7, .end = 12, .exit = AIR_RET, .result = 11}};
  AirFunction f = {.block = b, .nb = 3, .v = v, .nv = 12, .argc = 1};
  AirCross x = {0};
  AirCrossLower l = {0};
  AirCrossRequest r = {.gvn = 1, .pre = 1};
  assert(air_cross_build(&x, &f, &r) && r.reused == 1 && r.partial == 1 && x.value[11].root == 4);
  assert(x.input[0].value && x.input[1].value);
  assert(x.value[x.input[0].value].type == AIR_U64 && x.value[x.input[1].value].type == AIR_U64);
  assert(air_cross_lower(&x, &l) && r.splits == 1);
  for (unsigned i = 0; i < 2; i++)
    assert(interpret(&l.out, i) == 30);
  air_cross_dispose(&l);
  air_cross_free(&x);
  /* Both transport chains become dead through the final unused add. */
  b[2].result = 7;
  r = (AirCrossRequest){.gvn = 1, .pre = 1};
  assert(air_cross_build(&x, &f, &r) && !r.reused && !r.partial && !x.np);
  assert(air_cross_lower(&x, &l) && l.out.nvars == 0 && !r.splits);
  assert(interpret(&l.out, 0) == 7 && interpret(&l.out, 1) == 7);
  air_cross_dispose(&l);
  air_cross_free(&x);
}

static void cross_dead_pre(void) {
  /* Eight values. The conditional edge into the join would need a split
   * for the missing addition, but its result has no users. */
  AirValue v[] = {V(ARG, 0, 0, 0), V(IMM, 0, 0, 7),  V(IMM, 0, 0, 13), V(ADD, 1, 2, 0),
                  V(IMM, 0, 0, 7), V(IMM, 0, 0, 13), V(ADD, 4, 5, 0),  V(IMM, 0, 0, 47)};
  AirBlock b[] = {{.end = 1, .exit = AIR_JNZ, .result = 0, .target = 2},
                  {.start = 1, .end = 4, .exit = AIR_NEXT},
                  {.start = 4, .end = 8, .exit = AIR_RET, .result = 7}};
  AirFunction f = {.block = b, .nb = 3, .v = v, .nv = 8, .argc = 1};
  for (unsigned live = 0; live < 2; live++) {
    b[2].result = live ? 6 : 7;
    AirCross x = {0};
    AirCrossLower l = {0};
    AirCrossRequest r = {.gvn = 1, .pre = 1};
    assert(air_cross_build(&x, &f, &r));
    assert(x.np == live && x.ni == 2 * live && r.partial == live);
    assert(air_cross_lower(&x, &l) && r.splits == live && l.out.nb == 3 + live);
    if (!live) {
      assert(l.out.nv == 2 && l.out.nvars == 0);
      assert(l.out.v[0].op == AIR_ARG && l.out.v[1].op == AIR_IMM);
    }
    for (unsigned i = 0; i < 2; i++)
      assert(interpret(&l.out, i) == (live ? 20 : 47));
    air_cross_dispose(&l);
    air_cross_free(&x);
  }
}

int main(void) {
  cross_loop();
  direct_exports();
  cross_expressions();
  cross_dead_pre();
  select_wide(0);
  memory_witness(65, 1, 0, MSSA_ONLY, 0);
  memory_witness(65, 0, 0, MSSA_ONLY, 0);
  memory_regressions(2);
  memory_witness(1, 0, 0, SAME_BLOCK, 1);
  select_wide(1);
  memory_regressions(65);
  AirCall complex_ret = {.sysv_ret_abi = AIR_ABI_COMPLEX_X87, .sysv_ret_offset = -32};
  assert(aa_call_writes_home(&complex_ret, (AirFrameRange){-16, 8, 1}));
  assert(!aa_call_writes_home(&complex_ret, (AirFrameRange){-40, 8, 1}));
  cyclic_slots(4);
  cyclic_slots(65);
  cyclic_memory(4);
  cyclic_memory(65);
  indirect();
  nested();
  large_memory_chain();
  for (unsigned i = 0; i < 1000; i++)
    random_graph();
  for (unsigned i = 0; i < 500; i++)
    random_program();
  for (unsigned i = 0; i < 250; i++)
    random_dag(0);
  for (unsigned i = 0; i < 250; i++)
    random_dag(1);
  boundary();
  memory();
  motion();
  phi();
  puts("AIR wide flow passed");
}
