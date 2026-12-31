#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/block_cross_ssa.h"
#include "air/block_loop_info.h"

static void build_flow(const AirFunction *f, AirFlow *g) {
  *g = (AirFlow){0};
  assert(air_flow_build(f, g, NULL, 0));
  assert(air_flow_index(g));
}

/* 1. Acyclic diamond: zero loops, zero allocations in AirLoopInfo. */
static void test_acyclic(void) {
  AirBlock b[] = {
    {.exit = AIR_JNZ, .target = 2},
    {.exit = AIR_JMP, .target = 3},
    {.exit = AIR_JMP, .target = 3},
    {.exit = AIR_RET},
  };
  AirFunction f = {.block = b, .nb = 4};
  AirFlow g;
  build_flow(&f, &g);

  AirLoopInfo li;
  assert(air_loop_info_build(&f, &g, &li));
  assert(li.nloops == 0);
  assert(li.loops == NULL);
  assert(li.block_depth == NULL);
  assert(!li.has_irreducible);
  assert(!li.truncated);
  for (unsigned k = 0; k < 4; ++k) {
    assert(air_loop_depth_of(&li, k) == 0);
    assert(air_loop_of(&li, k) == -1);
  }
  uint8_t d[4] = {9, 9, 9, 9};
  air_loop_depths(&g, d, 6u);
  for (unsigned k = 0; k < 4; ++k) assert(d[k] == 0);

  air_loop_info_free(&li);
  air_flow_free(&g);
}

/* 2. Simple natural loop: preheader(0) -> header(1) -> body(2) -> latch(3) -> 1; 1 -> exit(4). */
static void test_simple_loop(void) {
  AirBlock b[] = {
    {.exit = AIR_JMP, .target = 1}, /* 0: dedicated preheader */
    {.exit = AIR_JNZ, .target = 4}, /* 1: header (fallthrough=2, exit=4) */
    {.exit = AIR_NEXT}, /* 2: body */
    {.exit = AIR_JMP, .target = 1}, /* 3: latch */
    {.exit = AIR_RET}, /* 4: exit */
  };
  AirFunction f = {.block = b, .nb = 5};
  AirFlow g;
  build_flow(&f, &g);

  AirLoopInfo li;
  assert(air_loop_info_build(&f, &g, &li));
  assert(li.nloops == 1);
  assert(!li.has_irreducible);
  const AirLoop *lp = &li.loops[0];
  assert(lp->header == 1);
  assert(lp->preheader == 0);
  assert(lp->pre_edge == g.off[0]);
  assert(lp->preheader_dedicated == 1);
  assert(lp->parent == -1);
  assert(lp->depth == 1);
  assert(lp->block_cnt == 3);
  assert(lp->latch_cnt == 1 && lp->single_latch == 1);
  assert(li.latches[lp->latch_off] == 3);
  assert(lp->exit_cnt == 1 && lp->single_exit == 1);
  assert(li.exits[lp->exit_off].exiting == 1);
  assert(li.exits[lp->exit_off].target == 4);
  assert(li.blocks[lp->block_off] == 1); /* header always first in dom preorder */
  assert(!air_loop_contains(&li, 0, 0));
  assert(air_loop_contains(&li, 0, 1));
  assert(air_loop_contains(&li, 0, 2));
  assert(air_loop_contains(&li, 0, 3));
  assert(!air_loop_contains(&li, 0, 4));

  uint8_t expect[5] = {0, 1, 1, 1, 0};
  uint8_t d[5];
  air_loop_depths(&g, d, 6u);
  for (unsigned k = 0; k < 5; ++k) {
    assert(air_loop_depth_of(&li, k) == expect[k]);
    assert(d[k] == expect[k]);
  }

  air_loop_info_free(&li);
  air_flow_free(&g);
}

/* 3. Nested loops (depth 1 / 2 / 3) + sibling inner loops. */
static void test_nested_loops(void) {
  /* 0 (entry) -> 1 (L0 hdr, d=1)
   * 1 -> 2 (L1 hdr, d=2) | 9 (exit)
   * 2 -> 3 (L2 hdr, d=3) | 5 (L1b hdr, d=2)
   * 3 -> 4 (L2 latch)    | 2 (back to L1)
   * 4 -> 3 (back to L2)
   * 5 -> 6 (L1b latch)   | 7 (L0 latch)
   * 6 -> 5 (back to L1b)
   * 7 -> 1 (back to L0)
   * 8 (unreachable)
   * 9 (RET) */
  AirBlock b[] = {
    {.exit = AIR_JMP, .target = 1}, /* 0 */
    {.exit = AIR_JNZ, .target = 9}, /* 1: L0 hdr */
    {.exit = AIR_JNZ, .target = 5}, /* 2: L1 hdr */
    {.exit = AIR_JNZ, .target = 2}, /* 3: L2 hdr (fall=4, taken=2) */
    {.exit = AIR_JMP, .target = 3}, /* 4: L2 latch */
    {.exit = AIR_JNZ, .target = 7}, /* 5: L1b hdr (fall=6, taken=7) */
    {.exit = AIR_JMP, .target = 5}, /* 6: L1b latch */
    {.exit = AIR_JMP, .target = 1}, /* 7: L0 latch */
    {.exit = AIR_RET}, /* 8: unreachable */
    {.exit = AIR_RET}, /* 9: exit */
  };
  AirFunction f = {.block = b, .nb = 10};
  AirFlow g;
  build_flow(&f, &g);

  AirLoopInfo li;
  assert(air_loop_info_build(&f, &g, &li));
  assert(li.nloops == 4);
  assert(!li.has_irreducible);

  /* Check outermost-to-innermost parent invariant. */
  for (uint32_t i = 0; i < li.nloops; ++i) {
    if (li.loops[i].parent >= 0) assert((uint32_t)li.loops[i].parent < i);
  }

  int32_t l0 = air_loop_of(&li, 1);
  int32_t l1 = air_loop_of(&li, 2);
  int32_t l2 = air_loop_of(&li, 3);
  int32_t l1b = air_loop_of(&li, 5);
  assert(l0 >= 0 && l1 >= 0 && l2 >= 0 && l1b >= 0);
  assert(li.loops[l0].parent == -1 && li.loops[l0].depth == 1);
  assert(li.loops[l1].parent == l0 && li.loops[l1].depth == 2);
  assert(li.loops[l1b].parent == l0 && li.loops[l1b].depth == 2);
  assert(li.loops[l2].parent == l1 && li.loops[l2].depth == 3);

  /* Verify child/sibling links under L0. */
  unsigned seen_l1 = 0, seen_l1b = 0, nchildren = 0;
  for (uint32_t c = li.loops[l0].first_child; c != AIR_FLOW_NONE;
       c = li.loops[c].next_sibling) {
    nchildren++;
    if ((int32_t)c == l1) seen_l1++;
    if ((int32_t)c == l1b) seen_l1b++;
  }
  assert(nchildren == 2 && seen_l1 == 1 && seen_l1b == 1);

  /* Transitive containment. */
  assert(air_loop_contains(&li, (uint32_t)l0, 4));
  assert(air_loop_contains(&li, (uint32_t)l1, 4));
  assert(air_loop_contains(&li, (uint32_t)l2, 4));
  assert(!air_loop_contains(&li, (uint32_t)l1b, 4));
  assert(!air_loop_contains(&li, (uint32_t)l2, 7));

  uint8_t expect[10] = {0, 1, 2, 3, 3, 2, 2, 1, 0, 0};
  uint8_t d[10];
  air_loop_depths(&g, d, 6u);
  for (unsigned k = 0; k < 10; ++k) {
    assert(air_loop_depth_of(&li, k) == expect[k]);
    assert(d[k] == expect[k]);
  }

  air_loop_info_free(&li);
  air_flow_free(&g);
}

/* 4. Multi-latch shared header, non-dedicated preheader, multi-entry preheader, multi-exit. */
static void test_latches_preheaders_exits(void) {
  /* 4a: Conditional preheader (0 -> 1 or 5), shared header 1 with 2 latches (2, 3),
   * and 2 exits targeting distinct blocks (4, 5). */
  AirBlock b1[] = {
    {.exit = AIR_JNZ, .target = 5}, /* 0: non-dedicated preheader (fall=1, bypass=5) */
    {.exit = AIR_JNZ, .target = 3}, /* 1: header (fall=2, taken=3) */
    {.exit = AIR_JNZ, .target = 4}, /* 2: latch A? Wait: fall=3? Make 2 exit to 4 or back to 1 */
    {.exit = AIR_JNZ, .target = 1}, /* 3: latch B (taken=1, fall=4) */
    {.exit = AIR_RET}, /* 4: exit 1 */
    {.exit = AIR_RET}, /* 5: exit 2 / bypass */
  };
  /* Adjust block 2 so it jumps back to 1 on taken and exits to 5 on fallthrough?
   * Easier: 1 -> 2 (fall) or 3 (taken); 2 -> 1 (taken) or 3? No, let's make 2 -> 4 (fall? no, 2->1 taken, 2->3 fall),
   * wait: 2->1 (taken) and 2->3 (fall); 3->1 (taken) and 3->4 (fall). Let's add block 2 exit to 5: */
  AirBlock b1_clean[] = {
    {.exit = AIR_JNZ, .target = 6}, /* 0: non-dedicated preheader (fall=1, taken=6) */
    {.exit = AIR_JNZ, .target = 3}, /* 1: header (fall=2, taken=3) */
    {.exit = AIR_JNZ, .target = 1}, /* 2: latch A (taken=1, fall=3? No, 2->5?) */
    {.exit = AIR_JNZ, .target = 1}, /* 3: latch B (taken=1, fall=4) */
    {.exit = AIR_RET}, /* 4: exit A */
    {.exit = AIR_RET}, /* 5: exit B */
    {.exit = AIR_RET}, /* 6: bypass */
  };
  (void)b1;
  /* Make 2 jump to 1 (taken) or 5 via block 2->3 fallthrough: instead put exit B at 3, latch B at 4: */
  AirBlock b_multi[] = {
    {.exit = AIR_JNZ, .target = 6}, /* 0: non-dedicated preheader (fall=1, bypass=6) */
    {.exit = AIR_JNZ, .target = 4}, /* 1: header (fall=2, taken=4) */
    {.exit = AIR_JNZ, .target = 1}, /* 2: latch A (taken=1, fall=3) */
    {.exit = AIR_JMP, .target = 5}, /* 3: loop exit edge to 5 */
    {.exit = AIR_JNZ, .target = 1}, /* 4: latch B (taken=1, fall=5? wait: 4->5 makes single_exit=1!) */
    {.exit = AIR_RET}, /* 5: shared exit */
    {.exit = AIR_RET}, /* 6: bypass */
  };
  (void)b1_clean;
  AirFunction f1 = {.block = b_multi, .nb = 7};
  AirFlow g1;
  build_flow(&f1, &g1);
  AirLoopInfo li1;
  assert(air_loop_info_build(&f1, &g1, &li1));
  assert(li1.nloops == 1);
  const AirLoop *lp1 = &li1.loops[0];
  assert(lp1->header == 1);
  assert(lp1->preheader == 0);
  assert(lp1->pre_edge == g1.off[0]);
  assert(lp1->preheader_dedicated == 0); /* 0 has 2 successors: 1 and 6 */
  assert(lp1->latch_cnt == 2 && lp1->single_latch == 0);
  assert(lp1->block_cnt == 3); /* {1, 2, 4}; block 3 does not reach 1 */
  assert(lp1->exit_cnt == 2 && lp1->single_exit == 0); /* exits to 3 and 5 */
  air_loop_info_free(&li1);
  air_flow_free(&g1);

  /* 4b: Multiple outside predecessors (1 and 2 both jump to header 3) -> no preheader,
   * and two exits to the same target block 5 -> single_exit == 1. */
  AirBlock b2[] = {
    {.exit = AIR_JNZ, .target = 2}, /* 0 */
    {.exit = AIR_JMP, .target = 3}, /* 1: outside pred A */
    {.exit = AIR_JMP, .target = 3}, /* 2: outside pred B */
    {.exit = AIR_JNZ, .target = 5}, /* 3: header (fall=4, exit=5) */
    {.exit = AIR_JNZ, .target = 3}, /* 4: latch (taken=3, exit=5) */
    {.exit = AIR_RET}, /* 5: single unique exit target */
  };
  AirFunction f2 = {.block = b2, .nb = 6};
  AirFlow g2;
  build_flow(&f2, &g2);
  AirLoopInfo li2;
  assert(air_loop_info_build(&f2, &g2, &li2));
  assert(li2.nloops == 1);
  const AirLoop *lp2 = &li2.loops[0];
  assert(lp2->header == 3);
  assert(lp2->preheader == AIR_FLOW_NONE);
  assert(lp2->pre_edge == AIR_FLOW_NONE);
  assert(lp2->preheader_dedicated == 0);
  assert(lp2->exit_cnt == 2 && lp2->single_exit == 1);
  air_loop_info_free(&li2);
  air_flow_free(&g2);
}

/* 5. Irreducible 2-entry SCC fallback: 0 -> {1, 2}, 1 -> 2, 2 -> 1 | 3. */
static void test_irreducible_scc(void) {
  AirBlock b[] = {
    {.exit = AIR_JNZ, .target = 2}, /* 0: enters both 1 and 2 */
    {.exit = AIR_JMP, .target = 2}, /* 1: <-> 2 */
    {.exit = AIR_JNZ, .target = 1}, /* 2: back to 1 or exit to 3 */
    {.exit = AIR_RET}, /* 3 */
  };
  AirFunction f = {.block = b, .nb = 4};
  AirFlow g;
  build_flow(&f, &g);

  AirLoopInfo li;
  assert(air_loop_info_build(&f, &g, &li));
  assert(li.nloops == 0);
  assert(li.has_irreducible == 1);
  assert(air_loop_depth_of(&li, 0) == 0);
  assert(air_loop_depth_of(&li, 1) == 1);
  assert(air_loop_depth_of(&li, 2) == 1);
  assert(air_loop_depth_of(&li, 3) == 0);
  assert(air_loop_of(&li, 1) == -1);
  assert(air_loop_of(&li, 2) == -1);

  uint8_t d[4];
  air_loop_depths(&g, d, 6u);
  assert(d[0] == 0 && d[1] == 1 && d[2] == 1 && d[3] == 0);

  air_loop_info_free(&li);
  air_flow_free(&g);
}

/* 6. Large (>64 blocks) switch dispatch loop + budget truncation fallback. */
static void test_large_switch_and_budget(void) {
  enum { N = 128 };
  AirBlock *blocks = calloc(N + 2, sizeof *blocks);
  AirSwitchCase *cases = calloc(N + 2, sizeof *cases);
  assert(blocks && cases);
  AirSwitch sw = {.start = 0, .count = N + 2, .default_block = N + 1};
  blocks[0] = (AirBlock){.exit = AIR_SWITCH, .target = 0};
  for (unsigned j = 0; j < N; ++j) {
    cases[j] = (AirSwitchCase){.key = j, .block = j + 1};
    blocks[j + 1] = (AirBlock){.exit = AIR_JMP, .target = 0};
  }
  /* Duplicate switch cases to block 1 verify latch deduplication. */
  cases[N] = (AirSwitchCase){.key = N, .block = 1};
  cases[N + 1] = (AirSwitchCase){.key = N + 1, .block = 1};
  blocks[N + 1] = (AirBlock){.exit = AIR_RET};

  AirFunction f = {
    .block = blocks, .nb = N + 2, .switches = &sw, .nswitches = 1,
    .switch_cases = cases, .nswitch_cases = N + 2
  };
  AirFlow g;
  build_flow(&f, &g);

  AirLoopInfo li;
  assert(air_loop_info_build(&f, &g, &li));
  assert(li.nloops == 1);
  assert(!li.truncated);
  assert(li.loops[0].header == 0);
  assert(li.loops[0].preheader == AIR_FLOW_NONE); /* entry block is header */
  assert(li.loops[0].latch_cnt == N); /* deduplicated */
  assert(li.loops[0].block_cnt == N + 1);
  assert(li.loops[0].exit_cnt == 1 && li.loops[0].single_exit == 1);
  assert(air_loop_depth_of(&li, N + 1) == 0);
  for (unsigned k = 0; k <= N; ++k) assert(air_loop_depth_of(&li, k) == 1);
  air_loop_info_free(&li);

  /* Budget truncation must still assign conservative depth=1 to cyclic blocks. */
  assert(air_loop_info_build_budget(&f, &g, &li, 1u));
  assert(li.truncated == 1);
  assert(air_loop_depth_of(&li, 0) == 1);
  assert(air_loop_depth_of(&li, 1) == 1);
  assert(air_loop_depth_of(&li, N + 1) == 0);
  air_loop_info_free(&li);

  air_flow_free(&g);
  free(blocks);
  free(cases);
}

/* 7. AirScev in AirVar mode: const step, scaled address base + iv*4 + 16,
 * stb-style (iv + coeff_group - n0)*4, and constant trip count. */
static void test_scev_const_step_and_scaled_addr(void) {
  /* Var 0: iv (i64); Var 1: base (u64); Var 2: coeff_group (i64); Var 3: n0 (i64)
   * bb0 (preheader):
   *   0: ARG(0) -> base
   *   1: VSET var1 = 0
   *   2: ARG(1) -> coeff_group
   *   3: VSET var2 = 2
   *   4: ARG(2) -> n0
   *   5: VSET var3 = 4
   *   6: IMM 0
   *   7: VSET var0 = 6
   *   JMP -> bb1
   * bb1 (header):
   *   8: VGET var0 (iv)
   *   9: IMM 10
   *  10: ICMP SLT(8, 9)
   *  11: ZERO(10)          (exit when !(iv < 10))
   *   JNZ 11 -> bb3 (exit), fall -> bb2
   * bb2 (body + latch):
   *  12: VGET var0 (iv)
   *  13: VGET var1 (base)
   *  14: IMM 2
   *  15: SHL(12, 14)        (iv * 4)
   *  16: ADD(13, 15)        (base + iv * 4)
   *  17: IMM 16
   *  18: ADD(16, 17)        (base + iv * 4 + 16)
   *  19: VGET var2 (coeff_group)
   *  20: VGET var3 (n0)
   *  21: ADD(12, 19)        (iv + coeff_group)
   *  22: SUB(21, 20)        (iv + coeff_group - n0)
   *  23: IMM 4
   *  24: MUL(22, 23)        ((iv + coeff_group - n0) * 4)
   *  25: ADD(13, 24)        (base + (iv + coeff_group - n0) * 4)
   *  26: IMM 2
   *  27: ADD(12, 26)        (iv + 2)
   *  28: VSET var0 = 27
   *   JMP -> bb1
   * bb3 (exit):
   *  29: VGET var0
   *   RET 29 */
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0}, /* 0 */
    {
      .op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 1
    }, /* 1 */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 1}, /* 2 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 2, .imm = 2
    }, /* 3 */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 2}, /* 4 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 4, .imm = 3
    }, /* 5 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0}, /* 6 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 6, .imm = 0
    }, /* 7 */
    /* bb1 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 8 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 10}, /* 9 */
    {
      .op = AIR_ICMP, .type = AIR_BOOL, .a = 8, .b = 9, .aux = AIR_CC_SLT
    }, /* 10 */
    {.op = AIR_ZERO, .type = AIR_BOOL, .a = 10}, /* 11 */
    /* bb2 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 12 */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1}, /* 13 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 2}, /* 14 */
    {.op = AIR_SHL, .type = AIR_I64, .a = 12, .b = 14}, /* 15 */
    {.op = AIR_ADD, .type = AIR_U64, .a = 13, .b = 15}, /* 16 */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 16}, /* 17 */
    {.op = AIR_ADD, .type = AIR_U64, .a = 16, .b = 17}, /* 18 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 2}, /* 19 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 3}, /* 20 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 12, .b = 19}, /* 21 */
    {.op = AIR_SUB, .type = AIR_I64, .a = 21, .b = 20}, /* 22 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 4}, /* 23 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 22, .b = 23}, /* 24 */
    {.op = AIR_ADD, .type = AIR_U64, .a = 13, .b = 24}, /* 25 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 2}, /* 26 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 12, .b = 26}, /* 27 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 27, .imm = 0
    }, /* 28 */
    /* bb3 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 29 */
  };
  AirBlock blk[] = {
    {
      .start = 0, .end = 8, .exit = AIR_JMP, .target = 1
    },
    {
      .start = 8, .end = 12, .result = 11, .exit = AIR_JNZ, .target = 3
    },
    {
      .start = 12, .end = 29, .exit = AIR_JMP, .target = 1
    },
    {
      .start = 29, .end = 30, .result = 29, .exit = AIR_RET
    },
  };
  AirVar vars[] = {
    {.type = AIR_I64}, {.type = AIR_U64}, {.type = AIR_I64}, {.type = AIR_I64},
  };
  uint8_t p64[3] = {0, 0, 0};
  AirFunction f = {
    AIR_LITERAL(v, blk), .vars = vars, .nvars = 4, .argc = 3, .param_f64 = p64
  };
  assert(air_valid(&f));

  AirFlow g;
  build_flow(&f, &g);
  AirLoopInfo li;
  assert(air_loop_info_build(&f, &g, &li));
  assert(li.nloops == 1);

  AirScev sc;
  assert(air_scev_init_air(&sc, &f, &li));

  /* IV slot 0: {0, +, 2}_L0 */
  uint32_t iv = air_scev_get_slot(&sc, 0, 0);
  const AirScevNode *ivn = air_scev_node(&sc, iv);
  assert(ivn && ivn->kind == AIR_SCEV_ADD_REC && ivn->loop_id == 0);
  assert(air_scev_node(&sc, ivn->a)->kind == AIR_SCEV_CONST &&
         air_scev_node(&sc, ivn->a)->imm == 0);
  assert(air_scev_node(&sc, ivn->b)->kind == AIR_SCEV_CONST &&
         air_scev_node(&sc, ivn->b)->imm == 2);
  assert(!air_scev_is_invariant(&sc, 0, iv));
  assert(air_loop_is_invariant_val(&sc, 0, 13)); /* base */

  /* Scaled address: base + iv * 4 + 16 -> stride = 2 * 4 = 8, offset = 16. */
  AirAffineAddr a1;
  assert(air_scev_affine_addr(&sc, 0, 18, &a1));
  assert(a1.has_const_stride && a1.stride == 8);
  assert(a1.offset == 16);
  assert(a1.base_scev != 0);

  /* stb-style address: base + (iv + coeff_group - n0) * 4 -> stride = 8. */
  AirAffineAddr a2;
  assert(air_scev_affine_addr(&sc, 0, 25, &a2));
  assert(a2.has_const_stride && a2.stride == 8);
  assert(a2.base_scev != 0);

  /* Constant trip count: 0, 2, 4, 6, 8 -> 5 iterations. */
  AirTripCount tc;
  assert(air_scev_trip_count(&sc, 0, &tc));
  assert(tc.loop_id == 0 && tc.exiting_block == 1 && tc.exit_block == 3);
  assert(tc.cc == AIR_CC_SLT && tc.step == 2 && tc.post_tested == 0);
  assert(tc.has_const_trip == 1 && tc.const_trip == 5);

  /* Also verify air_loop_depths_for_fn on this function. */
  uint8_t *fd = air_loop_depths_for_fn(&f, 6u);
  assert(fd && fd[0] == 0 && fd[1] == 1 && fd[2] == 1 && fd[3] == 0);
  free(fd);

  air_scev_free(&sc);
  air_loop_info_free(&li);
  air_flow_free(&g);
}

/* 8. Loop-invariant step + post-tested countdown loop + 32-bit SEXT flag. */
static void test_scev_invariant_step_and_countdown(void) {
  /* 8a: Invariant step `i += stride` and `addr = base + i * 4`. */
  AirValue v1[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0}, /* 0: start */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0
    }, /* 1 */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 1}, /* 2: stride */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 2, .imm = 1
    }, /* 3 */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 2}, /* 4: base */
    {
      .op = AIR_VSET, .type = AIR_U64, .a = 4, .imm = 2
    }, /* 5 */
    /* bb1 (single-block loop): */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 6: iv */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 1}, /* 7: stride */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2}, /* 8: base */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 4}, /* 9 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 6, .b = 9}, /* 10: iv * 4 */
    {.op = AIR_ADD, .type = AIR_U64, .a = 8, .b = 10}, /* 11: base + iv * 4 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 6, .b = 7}, /* 12: iv + stride */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 12, .imm = 0
    }, /* 13 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 100}, /* 14 */
    {
      .op = AIR_ICMP, .type = AIR_BOOL, .a = 12, .b = 14, .aux = AIR_CC_SLT
    }, /* 15 */
    /* bb2 (exit) */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 16 */
  };
  AirBlock b1[] = {
    {
      .start = 0, .end = 6, .exit = AIR_JMP, .target = 1
    },
    {
      .start = 6, .end = 16, .result = 15, .exit = AIR_JNZ, .target = 1
    },
    {
      .start = 16, .end = 17, .result = 16, .exit = AIR_RET
    },
  };
  AirVar vars1[] = {
    {.type = AIR_I64}, {.type = AIR_I64}, {.type = AIR_U64}
  };
  uint8_t p1[3] = {0, 0, 0};
  AirFunction f1 = {
    AIR_LITERAL(v1, b1), .vars = vars1, .nvars = 3, .argc = 3, .param_f64 = p1
  };
  assert(air_valid(&f1));

  AirFlow g1;
  build_flow(&f1, &g1);
  AirLoopInfo li1;
  assert(air_loop_info_build(&f1, &g1, &li1));
  AirScev sc1;
  assert(air_scev_init_air(&sc1, &f1, &li1));

  uint32_t iv1 = air_scev_get(&sc1, 0, 6);
  const AirScevNode *n1 = air_scev_node(&sc1, iv1);
  assert(n1 && n1->kind == AIR_SCEV_ADD_REC && n1->loop_id == 0);
  assert(air_scev_node(&sc1, n1->a)->kind == AIR_SCEV_INVARIANT);
  assert(air_scev_node(&sc1, n1->b)->kind == AIR_SCEV_INVARIANT);

  AirAffineAddr aa1;
  assert(air_scev_affine_addr(&sc1, 0, 11, &aa1));
  assert(!aa1.has_const_stride); /* step = stride * 4 (invariant, non-const) */
  assert(aa1.step_scev != 0 && air_scev_is_invariant(&sc1, 0, aa1.step_scev));

  air_scev_free(&sc1);
  air_loop_info_free(&li1);
  air_flow_free(&g1);

  /* 8b: Post-tested countdown loop: i = 8; do { i -= 1; } while (i > 0); -> 8 trips. */
  AirValue v2[] = {
    {.op = AIR_IMM, .type = AIR_I64, .imm = 8}, /* 0 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0
    }, /* 1 */
    /* bb1: */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 2 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1}, /* 3 */
    {.op = AIR_SUB, .type = AIR_I64, .a = 2, .b = 3}, /* 4: i - 1 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 4, .imm = 0
    }, /* 5 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0}, /* 6 */
    {
      .op = AIR_ICMP, .type = AIR_BOOL, .a = 4, .b = 6, .aux = AIR_CC_SGT
    }, /* 7 */
    /* bb2: */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 8 */
  };
  AirBlock b2[] = {
    {
      .start = 0, .end = 2, .exit = AIR_JMP, .target = 1
    },
    {
      .start = 2, .end = 8, .result = 7, .exit = AIR_JNZ, .target = 1
    },
    {
      .start = 8, .end = 9, .result = 8, .exit = AIR_RET
    },
  };
  AirVar vars2[] = {{.type = AIR_I64}};
  AirFunction f2 = {AIR_LITERAL(v2, b2), .vars = vars2, .nvars = 1};
  assert(air_valid(&f2));

  AirFlow g2;
  build_flow(&f2, &g2);
  AirLoopInfo li2;
  assert(air_loop_info_build(&f2, &g2, &li2));
  AirScev sc2;
  assert(air_scev_init_air(&sc2, &f2, &li2));

  AirTripCount tc2;
  assert(air_scev_trip_count(&sc2, 0, &tc2));
  assert(tc2.post_tested == 1 && tc2.step == -1 && tc2.cc == AIR_CC_SGT);
  assert(tc2.has_const_trip == 1 && tc2.const_trip == 8);

  air_scev_free(&sc2);
  air_loop_info_free(&li2);
  air_flow_free(&g2);

  /* 8c: 32-bit sign-extended IV (`i = sext32(i + 1)`) preserves AIR_SCEV_SEXT32. */
  AirValue v3[] = {
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0}, /* 0 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0
    }, /* 1 */
    /* bb1: */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 2 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1}, /* 3 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 2, .b = 3}, /* 4 */
    {
      .op = AIR_SEXT, .type = AIR_I64, .a = 4, .aux = 4
    }, /* 5: sext32(i + 1) */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 5, .imm = 0
    }, /* 6 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 8}, /* 7 */
    {
      .op = AIR_ICMP, .type = AIR_BOOL, .a = 5, .b = 7, .aux = AIR_CC_SLT
    }, /* 8 */
    /* bb2: */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 9 */
  };
  AirBlock b3[] = {
    {
      .start = 0, .end = 2, .exit = AIR_JMP, .target = 1
    },
    {
      .start = 2, .end = 9, .result = 8, .exit = AIR_JNZ, .target = 1
    },
    {
      .start = 9, .end = 10, .result = 9, .exit = AIR_RET
    },
  };
  AirVar vars3[] = {{.type = AIR_I64}};
  AirFunction f3 = {AIR_LITERAL(v3, b3), .vars = vars3, .nvars = 1};
  assert(air_valid(&f3));

  AirFlow g3;
  build_flow(&f3, &g3);
  AirLoopInfo li3;
  assert(air_loop_info_build(&f3, &g3, &li3));
  AirScev sc3;
  assert(air_scev_init_air(&sc3, &f3, &li3));

  uint32_t iv3 = air_scev_get_slot(&sc3, 0, 0);
  const AirScevNode *n3 = air_scev_node(&sc3, iv3);
  assert(n3 && n3->kind == AIR_SCEV_ADD_REC && (n3->flags & AIR_SCEV_SEXT32) &&
         n3->width_bits == 32u);

  air_scev_free(&sc3);
  air_loop_info_free(&li3);
  air_flow_free(&g3);
}

/* 9. AirScev over AirCross SSA phis. */
static void test_scev_air_cross_ssa(void) {
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0}, /* 0: base */
    {
      .op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 1
    }, /* 1 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0}, /* 2: iv = 0 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 2, .imm = 0
    }, /* 3 */
    /* bb1: header */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 4: iv */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 16}, /* 5 */
    {
      .op = AIR_ICMP, .type = AIR_BOOL, .a = 4, .b = 5, .aux = AIR_CC_SLT
    }, /* 6 */
    {.op = AIR_ZERO, .type = AIR_BOOL, .a = 6}, /* 7 */
    /* bb2: body */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 8: iv */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1}, /* 9: base */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 4}, /* 10 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 8, .b = 10}, /* 11: iv * 4 */
    {.op = AIR_ADD, .type = AIR_U64, .a = 9, .b = 11}, /* 12: base + iv * 4 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1}, /* 13 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 8, .b = 13}, /* 14: iv + 1 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 14, .imm = 0
    }, /* 15 */
    /* bb3: exit */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 16 */
  };
  AirBlock blk[] = {
    {
      .start = 0, .end = 4, .exit = AIR_JMP, .target = 1
    },
    {
      .start = 4, .end = 8, .result = 7, .exit = AIR_JNZ, .target = 3
    },
    {
      .start = 8, .end = 16, .exit = AIR_JMP, .target = 1
    },
    {
      .start = 16, .end = 17, .result = 16, .exit = AIR_RET
    },
  };
  AirVar vars[] = {{.type = AIR_I64}, {.type = AIR_U64}};
  uint8_t p64[1] = {0};
  AirFunction f = {
    AIR_LITERAL(v, blk), .vars = vars, .nvars = 2, .argc = 1, .param_f64 = p64
  };
  assert(air_valid(&f));

  AirCross x = {0};
  AirCrossRequest req = {0};
  assert(air_cross_build_slots(&x, &f, &req, 0, 1));

  AirLoopInfo li;
  assert(air_loop_info_build(&f, &x.graph, &li));
  assert(li.nloops == 1);

  AirScevSsaView view = {
    .max_id = x.max_id,
    .root_of = air_cross_scev_root,
    .block_of = air_cross_scev_block,
    .phi_inputs = air_cross_scev_phi_inputs,
    .ctx = &x,
  };
  AirScev sc;
  assert(air_scev_init_ssa(&sc, &f, &li, &view));

  /* 1-based SSA id for value 12 (base + iv * 4) is 13. */
  AirAffineAddr aa;
  assert(air_scev_affine_addr(&sc, 0, 13u, &aa));
  assert(aa.has_const_stride && aa.stride == 4 && aa.offset == 0);

  AirTripCount tc;
  assert(air_scev_trip_count(&sc, 0, &tc));
  assert(tc.has_const_trip && tc.const_trip == 16 && tc.step == 1);

  air_scev_free(&sc);
  air_loop_info_free(&li);
  air_cross_free(&x);
}

/* 10. Non-IV rejections: geometric, multi-write, nonlinear, zero-step, conditional write. */
static void test_scev_non_iv_rejections(void) {
  /* Var 0: geometric (i = i * 2)
   * Var 1: multi-write (j = j + 1; j = j + 2)
   * Var 2: zero-step (z = z + 0)
   * Var 3: data-dependent step (k = k + load(base))
   * Var 4: genuine IV (m = m + 1) used to test nonlinear m * m */
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0}, /* 0: base */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1}, /* 1 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 1, .imm = 0
    }, /* 2 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 1, .imm = 1
    }, /* 3 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 1, .imm = 2
    }, /* 4 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 1, .imm = 3
    }, /* 5 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 1, .imm = 4
    }, /* 6 */
    {
      .op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 5
    }, /* 7 */
    /* bb1 (loop): */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 8: geo */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 2}, /* 9 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 8, .b = 9}, /* 10: geo * 2 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 10, .imm = 0
    }, /* 11 */

    {.op = AIR_VGET, .type = AIR_I64, .imm = 1}, /* 12: multi */
    {.op = AIR_ADD, .type = AIR_I64, .a = 12, .b = 9}, /* 13 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 13, .imm = 1
    }, /* 14 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 1}, /* 15 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 15, .b = 9}, /* 16 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 16, .imm = 1
    }, /* 17 */

    {.op = AIR_VGET, .type = AIR_I64, .imm = 2}, /* 18: zero-step */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0}, /* 19 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 18, .b = 19}, /* 20 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 20, .imm = 2
    }, /* 21 */

    {.op = AIR_VGET, .type = AIR_I64, .imm = 3}, /* 22: load-step */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 5}, /* 23: base */
    {
      .op = AIR_LOAD, .type = AIR_I64, .a = 23, .aux = 8
    }, /* 24 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 22, .b = 24}, /* 25 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 25, .imm = 3
    }, /* 26 */

    {.op = AIR_VGET, .type = AIR_I64, .imm = 4}, /* 27: real IV */
    {.op = AIR_MUL, .type = AIR_I64, .a = 27, .b = 27}, /* 28: iv * iv */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1}, /* 29 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 27, .b = 29}, /* 30 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 30, .imm = 4
    }, /* 31 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 10}, /* 32 */
    {
      .op = AIR_ICMP, .type = AIR_BOOL, .a = 30, .b = 32, .aux = AIR_CC_SLT
    }, /* 33 */
    /* bb2 (exit): */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 4}, /* 34 */
  };
  AirBlock blk[] = {
    {
      .start = 0, .end = 8, .exit = AIR_JMP, .target = 1
    },
    {
      .start = 8, .end = 34, .result = 33, .exit = AIR_JNZ, .target = 1
    },
    {
      .start = 34, .end = 35, .result = 34, .exit = AIR_RET
    },
  };
  AirVar vars[] = {
    {.type = AIR_I64}, {.type = AIR_I64}, {.type = AIR_I64},
    {.type = AIR_I64}, {.type = AIR_I64}, {.type = AIR_U64},
  };
  uint8_t p64[1] = {0};
  AirFunction f = {
    AIR_LITERAL(v, blk), .vars = vars, .nvars = 6, .argc = 1, .param_f64 = p64
  };
  assert(air_valid(&f));

  AirFlow g;
  build_flow(&f, &g);
  AirLoopInfo li;
  assert(air_loop_info_build(&f, &g, &li));
  AirScev sc;
  assert(air_scev_init_air(&sc, &f, &li));

  assert(air_scev_get_slot(&sc, 0, 0) == 0); /* geometric rejected */
  assert(air_scev_get_slot(&sc, 0, 1) == 0); /* multi-write rejected */
  assert(air_scev_get_slot(&sc, 0, 2) == 0); /* zero-step rejected */
  assert(air_scev_get_slot(&sc, 0, 3) == 0); /* data-dependent step rejected */
  assert(air_scev_get_slot(&sc, 0, 4) != 0); /* genuine IV accepted */
  assert(air_scev_get(&sc, 0, 28) == 0); /* nonlinear iv * iv rejected */

  air_scev_free(&sc);
  air_loop_info_free(&li);
  air_flow_free(&g);

  /* Conditional update (VSET inside one arm of a diamond, does not dominate latch). */
  AirValue vc[] = {
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0}, /* 0 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0
    }, /* 1 */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0}, /* 2 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 2, .imm = 1
    }, /* 3 */
    /* bb1 (header -> if-arm 2 or latch 3) */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 1}, /* 4 */
    /* bb2 (conditional arm updating var 0) */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 5 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1}, /* 6 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 5, .b = 6}, /* 7 */
    {
      .op = AIR_VSET, .type = AIR_I64, .a = 7, .imm = 0
    }, /* 8 */
    /* bb3 (latch) */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 9 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 10}, /* 10 */
    {
      .op = AIR_ICMP, .type = AIR_BOOL, .a = 9, .b = 10, .aux = AIR_CC_SLT
    }, /* 11 */
    /* bb4 (exit) */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 12 */
  };
  AirBlock bc[] = {
    {
      .start = 0, .end = 4, .exit = AIR_JMP, .target = 1
    },
    {
      .start = 4, .end = 5, .result = 4, .exit = AIR_JNZ, .target = 3
    },
    {
      .start = 5, .end = 9, .exit = AIR_JMP, .target = 3
    },
    {
      .start = 9, .end = 12, .result = 11, .exit = AIR_JNZ, .target = 1
    },
    {
      .start = 12, .end = 13, .result = 12, .exit = AIR_RET
    },
  };
  AirVar varsc[] = {{.type = AIR_I64}, {.type = AIR_I64}};
  AirFunction fc = {
    AIR_LITERAL(vc, bc), .vars = varsc, .nvars = 2, .argc = 1, .param_f64 = p64
  };
  assert(air_valid(&fc));

  AirFlow gc;
  build_flow(&fc, &gc);
  AirLoopInfo lic;
  assert(air_loop_info_build(&fc, &gc, &lic));
  AirScev scc;
  assert(air_scev_init_air(&scc, &fc, &lic));
  assert(air_scev_get_slot(&scc, 0, 0) == 0); /* conditional update rejected */
  air_scev_free(&scc);
  air_loop_info_free(&lic);
  air_flow_free(&gc);
}

/* 11. AIR_FLAG_NSW -> AIR_SCEV_NSW propagation and validation. */
static void test_scev_nsw_flag(void) {
  uint8_t p64[1] = {0};
  /* Reject unknown flags or wrap flags on non-wrap/non-integer ops. */
  {
    AirValue bad1[] = {
      {
        .op = AIR_IMM, .type = AIR_I64, .imm = 1, .flags = AIR_FLAG_NSW
      }
    };
    AirBlock b1[] = {
      {
        .start = 0, .end = 1, .result = 0, .exit = AIR_RET
      }
    };
    AirFunction f1 = {AIR_LITERAL(bad1, b1)};
    assert(!air_valid(&f1));

    AirValue bad2[] = {
      {.op = AIR_IMM, .type = AIR_I64, .imm = 1},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 2},
      {
        .op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1, .flags = 8u
      },
    };
    AirBlock b2[] = {
      {
        .start = 0, .end = 3, .result = 2, .exit = AIR_RET
      }
    };
    AirFunction f2 = {AIR_LITERAL(bad2, b2)};
    assert(!air_valid(&f2));
  }

  /* Counted 32-bit int loop: i = sext32(i + 1), addr_idx = sext32(i) * 4.
   * mode=0: no flags -> *4 stays MUL_CONST.
   * mode=1: 64-bit AIR_FLAG_NSW only -> does NOT prove 32-bit no-wrap -> stays MUL_CONST.
   * mode=2: AIR_FLAG_NSW | AIR_FLAG_NSW32 -> proves 32-bit no-wrap -> distributes *4 into {0, +, 4}. */
  for (int mode = 0; mode <= 2; ++mode) {
    uint8_t add_flags = mode == 2 ? (uint8_t)(AIR_FLAG_NSW | AIR_FLAG_NSW32)
    : mode == 1 ? (uint8_t)AIR_FLAG_NSW : 0u;
    AirValue v[] = {
      /* bb0: i = 0 */
      {.op = AIR_IMM, .type = AIR_I64, .imm = 0}, /* 0 */
      {
        .op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0
      }, /* 1 */
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0}, /* 2 */
      {
        .op = AIR_VSET, .type = AIR_I64, .a = 2, .imm = 1
      }, /* 3 */
      /* bb1 (header/body/latch): scaled = sext32(i) * 4; i = sext32(i + 1) */
      {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 4: i */
      {
        .op = AIR_SEXT, .type = AIR_I64, .a = 4, .aux = 4
      }, /* 5: sext32(i) */
      {.op = AIR_IMM, .type = AIR_I64, .imm = 4}, /* 6 */
      {.op = AIR_MUL, .type = AIR_I64, .a = 5, .b = 6}, /* 7: sext32(i)*4 */
      {.op = AIR_IMM, .type = AIR_I64, .imm = 1}, /* 8 */
      {
        .op = AIR_ADD, .type = AIR_I64, .a = 4, .b = 8,
        .flags = add_flags
      }, /* 9: i + 1 */
      {
        .op = AIR_SEXT, .type = AIR_I64, .a = 9, .aux = 4
      }, /* 10: sext32(i+1) */
      {
        .op = AIR_VSET, .type = AIR_I64, .a = 10, .imm = 0
      }, /* 11 */
      {.op = AIR_VGET, .type = AIR_I64, .imm = 1}, /* 12: n */
      {
        .op = AIR_ICMP, .type = AIR_BOOL, .a = 10, .b = 12, .aux = AIR_CC_SLT
      }, /* 13 */
      /* bb2 (exit) */
      {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 14 */
    };
    AirBlock b[] = {
      {
        .start = 0, .end = 4, .exit = AIR_JMP, .target = 1
      },
      {
        .start = 4, .end = 14, .result = 13, .exit = AIR_JNZ, .target = 1,
        .target_false = 2, .flags = AIR_BLOCK_EXPLICIT_FALSE
      },
      {
        .start = 14, .end = 15, .result = 14, .exit = AIR_RET
      },
    };
    AirVar vars[] = {{.type = AIR_I64}, {.type = AIR_I64}};
    AirFunction f = {
      AIR_LITERAL(v, b), .vars = vars, .nvars = 2,
      .argc = 1, .param_f64 = p64
    };
    assert(air_valid(&f));

    AirFlow g;
    build_flow(&f, &g);
    AirLoopInfo li;
    assert(air_loop_info_build(&f, &g, &li));
    AirScev sc;
    assert(air_scev_init_air(&sc, &f, &li));

    uint32_t iv_sc = air_scev_get_slot(&sc, 0, 0);
    assert(iv_sc != 0 && sc.nodes[iv_sc].kind == AIR_SCEV_ADD_REC);
    if (mode == 2) {
      assert((sc.nodes[iv_sc].flags & AIR_SCEV_NSW) != 0);
    } else {
      assert((sc.nodes[iv_sc].flags & AIR_SCEV_NSW) == 0);
    }

    uint32_t scaled_sc = air_scev_get(&sc, 0, 7);
    assert(scaled_sc != 0);
    if (mode == 2) {
      const AirScevNode *sn = air_scev_node(&sc, scaled_sc);
      assert(sn->kind == AIR_SCEV_ADD_REC);
      assert(air_scev_node(&sc, sn->b)->kind == AIR_SCEV_CONST &&
             air_scev_node(&sc, sn->b)->imm == 4);
    } else {
      assert(air_scev_node(&sc, scaled_sc)->kind == AIR_SCEV_MUL_CONST);
    }

    air_scev_free(&sc);
    air_loop_info_free(&li);
    air_flow_free(&g);
  }
}

/* A diamond with a doubled incoming edge and one unreachable predecessor.
 * A write on only one arm must not initialize the slot on the join. */
static void test_loop_flow_queries(void) {
  AirBlock b[] = {
    {.start = 0, .end = 1}, {.start = 1, .end = 3},
    {
      .start = 3, .end = 5, .exit = AIR_JMP, .target = 3
    },
    {
      .start = 5, .end = 6, .exit = AIR_RET, .result = 5
    },
    {
      .start = 6, .end = 6, .exit = AIR_JMP, .target = 3
    },
  };
  air_block_set_jnz(&b[0], 0, 1, 2);
  air_block_set_jnz(&b[1], 1, 3, 3);
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_U64},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 9},
    {.op = AIR_VSET, .type = AIR_U64, .a = 1},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 17},
    {
      .op = AIR_VSET, .type = AIR_U64, .a = 3, .imm = 1
    },
    {.op = AIR_IMM, .type = AIR_U64},
  };
  AirVar slots[] = {{.type = AIR_U64}, {.type = AIR_U64}};
  AirFunction f = {
    .v = v, .nv = 6, .block = b, .nb = 5, .vars = slots,
    .nvars = 2, .argc = 1
  };
  assert(air_valid(&f));
  AirFlow g;
  build_flow(&f, &g);
  assert(air_flow_only_reachable_pred(&g, 1, 0));
  assert(!air_flow_only_reachable_pred(&g, 0, 0));
  assert(!air_flow_only_reachable_pred(&g, 3, 1));
  assert(air_flow_only_reachable_preds2(&g, 3, 2, 1));
  assert(!air_flow_only_reachable_preds2(&g, 3, 1, 4));
  assert(!air_flow_only_reachable_preds2(&g, 1, 0, 0));
  assert(!air_flow_slot_defined_at(&f, &g, 3, 0));
  v[4].imm = 0;
  assert(air_flow_slot_defined_at(&f, &g, 3, 0));
  assert(!air_flow_slot_defined_at(&f, &g, 3, 2));
  for (unsigned i = 0; i < g.n; ++i) assert(!g.queued[i]);
  air_flow_free(&g);
}

int main(void) {
  test_loop_flow_queries();
  test_acyclic();
  test_simple_loop();
  test_nested_loops();
  test_latches_preheaders_exits();
  test_irreducible_scc();
  test_large_switch_and_budget();
  test_scev_const_step_and_scaled_addr();
  test_scev_invariant_step_and_countdown();
  test_scev_air_cross_ssa();
  test_scev_non_iv_rejections();
  test_scev_nsw_flag();
  printf("test_air_loop_info: all 12 suites passed\n");
  return 0;
}
