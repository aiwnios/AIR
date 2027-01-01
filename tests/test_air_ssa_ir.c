/* Unit tests for canonical cross-block SSA mid-end IR (block_ssa_ir.h):
 *   1. Diamond CFG build -> verify -> destroy -> interpret & x64 JIT execute
 *   2. Nested loops with multiple IVs/accumulators + AirScev integration
 *   3. Swap phis (cyclic parallel-move `(a, b) = (b, a)` & Fibonacci)
 *   4. Critical edges: explicit 2-target AIR_JNZ & duplicate-target AIR_SWITCH
 *   5. Dead phi cycles, entry-exposed opaque slots, and verifier rejection checks
 */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/block_ssa_ir.h"
#include "air/interpret.h"

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
static uint64_t jit_run2(const AirFunction *f, uint64_t a0, uint64_t a1) {
  AirMachineCode mc = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, f, &mc));
  assert(mc.size > 0);
  void *p = mmap(NULL, mc.size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, mc.bytes, mc.size);
  assert(!mprotect(p, mc.size, PROT_READ | PROT_EXEC));
  uint64_t (*fn)(uint64_t, uint64_t) = (uint64_t (*)(uint64_t, uint64_t))p;
  uint64_t r = fn(a0, a1);
  assert(!munmap(p, mc.size));
  air_machine_code_dispose(&mc);
  return r;
}
#endif

static uint64_t interp_run(const AirFunction *f, const uint64_t *args,
                           size_t argc) {
  uint64_t res = 0;
  AirInterpretStatus st = air_interpret_scalar(f, args, argc, 100000u, &res);
  assert(st == AIR_INTERPRET_OK);
  return res;
}

static void check_roundtrip_all_targets(const AirFunction *orig,
                                        const AirFunction *lowered) {
  assert(air_valid(orig));
  assert(air_valid(lowered));
  AirMachineCode mc = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, lowered, &mc));
  assert(mc.size > 0);
  air_machine_code_dispose(&mc);
  assert(air_compile_copy(AIR_TARGET_AARCH64, lowered, &mc));
  assert(mc.size > 0);
  air_machine_code_dispose(&mc);
  assert(air_compile_copy(AIR_TARGET_RV64, lowered, &mc));
  assert(mc.size > 0);
  air_machine_code_dispose(&mc);
}

/* 1. Diamond CFG: if (a0) x = a1 + 10; else x = a1 * 3; return x + 1; */
static void test_diamond(void) {
  uint8_t pf[] = {0, 0};
  AirVar vars[] = {{.type = AIR_U64}};
  AirValue v[] = {
      /* b0: 0..1 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      /* b1 (false): 2..6 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
      {.op = AIR_MUL, .type = AIR_U64, .a = 2, .b = 3},
      {.op = AIR_VSET, .type = AIR_U64, .a = 4, .imm = 0},
      /* b2 (true): 6..9 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 10},
      {.op = AIR_ADD, .type = AIR_U64, .a = 6, .b = 7},
      {.op = AIR_VSET, .type = AIR_U64, .a = 8, .imm = 0},
      /* b3 (join): 10..12 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
      {.op = AIR_ADD, .type = AIR_U64, .a = 10, .b = 11},
  };
  AirBlock b[] = {
      {.start = 0, .end = 2, .exit = AIR_JNZ, .result = 0, .target = 2, .target_false = 1, .flags = AIR_BLOCK_EXPLICIT_FALSE},
      {.start = 2, .end = 6, .exit = AIR_JMP, .target = 3},
      {.start = 6, .end = 10, .exit = AIR_JMP, .target = 3},
      {.start = 10, .end = 13, .exit = AIR_RET, .result = 12},
  };
  AirFunction f = {
      AIR_LITERAL(v, b),
      .vars = vars, .nvars = 1,
      .argc = 2, .param_f64 = pf,
  };
  assert(air_valid(&f));

  AirSsa ssa;
  assert(air_ssa_build(&f, &ssa));
  assert(ssa.promoted_slots == 1);
  assert(ssa.nphis == 1);
  assert(air_ssa_verify(&ssa));
  assert(air_ssa_rebuild_uses(&ssa));

  AirFunction out;
  assert(air_ssa_destroy(&ssa, &out));
  check_roundtrip_all_targets(&f, &out);

  uint64_t cases[][2] = {{0, 7}, {1, 7}, {0, 0}, {5, 42}};
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    uint64_t exp = cases[i][0] ? (cases[i][1] + 10u + 1u) : (cases[i][1] * 3u + 1u);
    assert(interp_run(&f, cases[i], 2) == exp);
    assert(interp_run(&out, cases[i], 2) == exp);
#if defined(__linux__) && defined(__x86_64__)
    assert(jit_run2(&out, cases[i][0], cases[i][1]) == exp);
#endif
  }

  air_ssa_destroy_free(&out);
  air_ssa_free(&ssa);
}

/* 2. Nested loops: sum_{i=0..a0-1} sum_{j=0..a1-1} (i + j) */
static void test_nested_loops(void) {
  uint8_t pf[] = {0, 0};
  /* vars: 0=i, 1=j, 2=sum, 3=n, 4=m */
  AirVar vars[] = {
      {.type = AIR_U64}, {.type = AIR_U64}, {.type = AIR_U64},
      {.type = AIR_U64}, {.type = AIR_U64},
  };
  AirValue v[] = {
      /* b0 (entry): 0..5 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 2, .imm = 0}, /* i = 0 */
      {.op = AIR_VSET, .type = AIR_U64, .a = 2, .imm = 2}, /* sum = 0 */
      {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 3}, /* n = a0 */
      {.op = AIR_VSET, .type = AIR_U64, .a = 1, .imm = 4}, /* m = a1 */
      /* b1 (outer header): 7..9 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 3},
      {.op = AIR_ICMP, .type = AIR_U64, .a = 7, .b = 8, .aux = AIR_CC_ULT},
      /* b2 (outer body -> inner init): 10..11 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 10, .imm = 1}, /* j = 0 */
      /* b3 (inner header): 12..14 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 4},
      {.op = AIR_ICMP, .type = AIR_U64, .a = 12, .b = 13, .aux = AIR_CC_ULT},
      /* b4 (inner body): 15..23 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 2}, /* sum */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0}, /* i */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1}, /* j */
      {.op = AIR_ADD, .type = AIR_U64, .a = 16, .b = 17},
      {.op = AIR_ADD, .type = AIR_U64, .a = 15, .b = 18},
      {.op = AIR_VSET, .type = AIR_U64, .a = 19, .imm = 2},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
      {.op = AIR_ADD, .type = AIR_U64, .a = 17, .b = 21},
      {.op = AIR_VSET, .type = AIR_U64, .a = 22, .imm = 1},
      /* b5 (outer latch): 24..27 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
      {.op = AIR_ADD, .type = AIR_U64, .a = 24, .b = 25},
      {.op = AIR_VSET, .type = AIR_U64, .a = 26, .imm = 0},
      /* b6 (exit): 28 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
  };
  AirBlock b[] = {
      {.start = 0, .end = 7, .exit = AIR_JMP, .target = 1},
      {.start = 7, .end = 10, .exit = AIR_JNZ, .result = 9, .target = 2, .target_false = 6, .flags = AIR_BLOCK_EXPLICIT_FALSE},
      {.start = 10, .end = 12, .exit = AIR_JMP, .target = 3},
      {.start = 12, .end = 15, .exit = AIR_JNZ, .result = 14, .target = 4, .target_false = 5, .flags = AIR_BLOCK_EXPLICIT_FALSE},
      {.start = 15, .end = 24, .exit = AIR_JMP, .target = 3},
      {.start = 24, .end = 28, .exit = AIR_JMP, .target = 1},
      {.start = 28, .end = 29, .exit = AIR_RET, .result = 28},
  };
  AirFunction f = {
      AIR_LITERAL(v, b),
      .vars = vars, .nvars = 5,
      .argc = 2, .param_f64 = pf,
  };
  assert(air_valid(&f));

  AirSsa ssa;
  assert(air_ssa_build(&f, &ssa));
  assert(ssa.promoted_slots == 5);
  assert(ssa.nphis == 4); /* i, sum at b1; j, sum at b3 */
  assert(air_ssa_verify(&ssa));

  /* Verify AirLoopInfo + AirScev work directly on AirSsa via air_ssa_scev_view. */
  AirLoopInfo li;
  assert(air_loop_info_build(&f, &ssa.flow, &li));
  assert(li.nloops == 2);
  AirScevSsaView view = air_ssa_scev_view(&ssa);
  AirScev sc;
  assert(air_scev_init_ssa(&sc, &f, &li, &view));
  AirTripCount tc;
  assert(air_scev_trip_count(&sc, 1u, &tc));
  assert(tc.step == 1);
  air_scev_free(&sc);
  air_loop_info_free(&li);

  AirFunction out;
  assert(air_ssa_destroy(&ssa, &out));
  check_roundtrip_all_targets(&f, &out);

  uint64_t cases[][2] = {{0, 0}, {0, 5}, {5, 0}, {4, 6}, {10, 7}};
  for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
    uint64_t exp = 0;
    for (uint64_t i = 0; i < cases[c][0]; i++)
      for (uint64_t j = 0; j < cases[c][1]; j++)
        exp += i + j;
    assert(interp_run(&f, cases[c], 2) == exp);
    assert(interp_run(&out, cases[c], 2) == exp);
#if defined(__linux__) && defined(__x86_64__)
    assert(jit_run2(&out, cases[c][0], cases[c][1]) == exp);
#endif
  }

  air_ssa_destroy_free(&out);
  air_ssa_free(&ssa);
}

/* 3. Swap phis: loop n times executing (a, b) = (b, a) via pure parallel phis!
 * Tests that air_ssa_destroy parallel-move Phase 1/2 never loses a value. */
static void test_swap_phis(void) {
  uint8_t pf[] = {0, 0};
  /* vars: 0=a, 1=b, 2=cnt */
  AirVar vars[] = {{.type = AIR_U64}, {.type = AIR_U64}, {.type = AIR_U64}};
  AirValue v[] = {
      /* b0 (entry): a = 100, b = a1, cnt = a0 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 100},
      {.op = AIR_VSET, .type = AIR_U64, .a = 2, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 1, .imm = 1},
      {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 2},
      /* b1 (header): 6..8 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_ICMP, .type = AIR_U64, .a = 6, .b = 7, .aux = AIR_CC_UGT},
      /* b2 (body): tmp_a = a; tmp_b = b; a = tmp_b; b = tmp_a; cnt--; */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
      {.op = AIR_VSET, .type = AIR_U64, .a = 10, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 9, .imm = 1},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
      {.op = AIR_SUB, .type = AIR_U64, .a = 13, .b = 14},
      {.op = AIR_VSET, .type = AIR_U64, .a = 15, .imm = 2},
      /* b3 (exit): return a * 1000 + b */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1000},
      {.op = AIR_MUL, .type = AIR_U64, .a = 17, .b = 18},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
      {.op = AIR_ADD, .type = AIR_U64, .a = 19, .b = 20},
  };
  AirBlock b[] = {
      {.start = 0, .end = 6, .exit = AIR_JMP, .target = 1},
      {.start = 6, .end = 9, .exit = AIR_JNZ, .result = 8, .target = 2, .target_false = 3, .flags = AIR_BLOCK_EXPLICIT_FALSE},
      {.start = 9, .end = 17, .exit = AIR_JMP, .target = 1},
      {.start = 17, .end = 22, .exit = AIR_RET, .result = 21},
  };
  AirFunction f = {
      AIR_LITERAL(v, b),
      .vars = vars, .nvars = 3,
      .argc = 2, .param_f64 = pf,
  };
  assert(air_valid(&f));

  AirSsa ssa;
  assert(air_ssa_build(&f, &ssa));
  assert(ssa.nphis == 3);
  assert(air_ssa_verify(&ssa));

  AirFunction out;
  assert(air_ssa_destroy(&ssa, &out));
  check_roundtrip_all_targets(&f, &out);

  for (uint64_t n = 0; n <= 7; n++) {
    uint64_t args[2] = {n, 77};
    uint64_t a = (n & 1u) ? 77u : 100u;
    uint64_t bv = (n & 1u) ? 100u : 77u;
    uint64_t exp = a * 1000u + bv;
    assert(interp_run(&f, args, 2) == exp);
    assert(interp_run(&out, args, 2) == exp);
#if defined(__linux__) && defined(__x86_64__)
    assert(jit_run2(&out, args[0], args[1]) == exp);
#endif
  }

  air_ssa_destroy_free(&out);
  air_ssa_free(&ssa);
}

#include "flow_projection_cases.h"

/* 4. Critical edges: JNZ directly to phi join + SWITCH with duplicate target to phi join. */
static void test_critical_edges(void) {
  uint8_t pf[] = {0, 0};
  AirVar vars[] = {{.type = AIR_U64}};
  AirSwitchCase swc[] = {
      {.key = 1, .block = 3, .span = 0},
      {.key = 2, .block = 3, .span = 0}, /* duplicate edge b0 -> b3 */
      {.key = 3, .block = 1, .span = 0},
  };
  AirSwitch sw[] = {{.start = 0, .count = 3, .default_block = 2}};
  AirValue v[] = {
      /* b0 (switch): x = a1 + 5; switch(a0) -> {1,2: b3 (critical!), 3: b1, def: b2} */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 5},
      {.op = AIR_ADD, .type = AIR_U64, .a = 1, .b = 2},
      {.op = AIR_VSET, .type = AIR_U64, .a = 3, .imm = 0},
      /* b1: x = x + 100; jnz(a1) -> b3 (critical!) else b2 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 100},
      {.op = AIR_ADD, .type = AIR_U64, .a = 5, .b = 6},
      {.op = AIR_VSET, .type = AIR_U64, .a = 7, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      /* b2: x = 999; jmp b3 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 999},
      {.op = AIR_VSET, .type = AIR_U64, .a = 10, .imm = 0},
      /* b3 (join): return x */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
  };
  AirBlock b[] = {
      {.start = 0, .end = 5, .exit = AIR_SWITCH, .result = 0, .target = 0},
      {.start = 5, .end = 10, .exit = AIR_JNZ, .result = 9, .target = 3, .target_false = 2, .flags = AIR_BLOCK_EXPLICIT_FALSE},
      {.start = 10, .end = 12, .exit = AIR_JMP, .target = 3},
      {.start = 12, .end = 13, .exit = AIR_RET, .result = 12},
  };
  AirFunction f = {
      AIR_LITERAL(v, b),
      .vars = vars, .nvars = 1,
      .switches = sw, .nswitches = 1,
      .switch_cases = swc, .nswitch_cases = 3,
      .argc = 2, .param_f64 = pf,
  };
  assert(air_valid(&f));

  AirSsa ssa;
  assert(air_ssa_build(&f, &ssa));
  assert(ssa.nphis == 1);
  assert(air_ssa_verify(&ssa));

  AirFunction out;
  AirSsaLowering lower = {0};
  assert(air_ssa_destroy_mapped(&ssa, &out, 0, &lower));
  check_projection(&ssa.flow, &lower.cfg, &out);
  air_ssa_lowering_free(&lower);
  assert(ssa.nsplits >= 2); /* b0->b3 (deduped) and b1->b3 critical edges split */
  check_roundtrip_all_targets(&f, &out);

  uint64_t cases[][2] = {{1, 10}, {2, 10}, {3, 10}, {3, 0}, {99, 10}};
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    uint64_t a0 = cases[i][0], a1 = cases[i][1];
    uint64_t exp = (a0 == 1 || a0 == 2) ? (a1 + 5u)
                 : (a0 == 3 && a1 != 0) ? (a1 + 105u)
                                        : 999u;
#if defined(__linux__) && defined(__x86_64__)
    assert(jit_run2(&f, a0, a1) == exp);
    assert(jit_run2(&out, a0, a1) == exp);
#else
    (void)exp;
#endif
  }

  air_ssa_destroy_free(&out);
  air_ssa_free(&ssa);
}

/* 5. Dead phi cycle pruning + verifier rejection of corrupted dominance. */
static void test_dead_phi_and_verify_negative(void) {
  uint8_t pf[] = {0};
  /* var 0: live loop counter; var 1: dead self-incrementing cycle */
  AirVar vars[] = {{.type = AIR_U64}, {.type = AIR_U64}};
  AirValue v[] = {
      /* b0 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 1, .imm = 1},
      /* b1 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_ICMP, .type = AIR_U64, .a = 4, .b = 5, .aux = AIR_CC_UGT},
      /* b2 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
      {.op = AIR_SUB, .type = AIR_U64, .a = 7, .b = 8},
      {.op = AIR_VSET, .type = AIR_U64, .a = 9, .imm = 0},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
      {.op = AIR_ADD, .type = AIR_U64, .a = 11, .b = 8},
      {.op = AIR_VSET, .type = AIR_U64, .a = 12, .imm = 1},
      /* b3 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
  };
  AirBlock b[] = {
      {.start = 0, .end = 4, .exit = AIR_JMP, .target = 1},
      {.start = 4, .end = 7, .exit = AIR_JNZ, .result = 6, .target = 2, .target_false = 3, .flags = AIR_BLOCK_EXPLICIT_FALSE},
      {.start = 7, .end = 14, .exit = AIR_JMP, .target = 1},
      {.start = 14, .end = 15, .exit = AIR_RET, .result = 14},
  };
  AirFunction f = {
      AIR_LITERAL(v, b),
      .vars = vars, .nvars = 2,
      .argc = 1, .param_f64 = pf,
  };
  AirSsa ssa;
  assert(air_ssa_build(&f, &ssa));
  assert(ssa.nphis == 1); /* dead phi cycle for var 1 was pruned! */
  assert(air_ssa_verify(&ssa));

  /* Negative verifier check: point b3's return result to an instruction in b2
   * (which does NOT dominate b3). Verifier MUST reject. */
  AirValueId saved_res = ssa.blocks[3].result;
  AirValueId b2_inst = ssa.blocks[2].first_inst;
  assert(b2_inst != 0);
  ssa.blocks[3].result = b2_inst;
  assert(!air_ssa_verify(&ssa));
  ssa.blocks[3].result = saved_res;
  assert(air_ssa_verify(&ssa));

  AirFunction out;
  assert(air_ssa_destroy(&ssa, &out));
  uint64_t arg = 5;
  assert(interp_run(&out, &arg, 1) == 0);
  air_ssa_destroy_free(&out);
  air_ssa_free(&ssa);
}

/* Initial contiguous IDs must remain separate lists across empty and
 * unreachable blocks; a singleton has no predecessor or successor. */
static void test_initial_range_links(void) {
  uint8_t pf[] = {0};
  AirValue v[] = {{.op = AIR_ARG, .type = AIR_U64},
                  {.op = AIR_IMM, .type = AIR_U64, .imm = 99},
                  {.op = AIR_ARG, .type = AIR_U64},
                  {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
                  {.op = AIR_ADD, .type = AIR_U64, .a = 2, .b = 3}};
  AirBlock b[] = {{.start = 0, .end = 1, .exit = AIR_JNZ, .result = 0,
                   .target = 3, .target_false = 1, .flags = AIR_BLOCK_EXPLICIT_FALSE},
                  {.start = 1, .end = 1, .exit = AIR_JMP, .target = 3},
                  {.start = 1, .end = 2, .exit = AIR_RET, .result = 1},
                  {.start = 2, .end = 5, .exit = AIR_RET, .result = 4}};
  AirFunction f = {AIR_LITERAL(v,b), .argc = 1, .param_f64 = pf};
  AirSsa s;
  assert(air_valid(&f) && air_ssa_build(&f, &s) && air_ssa_verify(&s));
  assert(s.blocks[0].first_inst == 1 && s.blocks[0].last_inst == 1);
  assert(!s.vals[1].prev && !s.vals[1].next);
  assert(!s.blocks[1].first_inst && !s.blocks[1].last_inst);
  assert(!s.blocks[2].first_inst && !s.blocks[2].last_inst);
  assert(s.blocks[3].first_inst == 3 && s.blocks[3].last_inst == 5);
  assert(!s.vals[3].prev && s.vals[3].next == 4 && s.vals[4].prev == 3);
  assert(s.vals[4].next == 5 && s.vals[5].prev == 4 && !s.vals[5].next);
  air_ssa_free(&s);
}

static void test_call_effect_handoff(void) {
  AirValue v[]={{.op=AIR_IMM,.type=AIR_U64,.imm=0x1000},
                {.op=AIR_CALL,.type=AIR_U64,.a=0,.aux=0}};
  AirBlock b[]={{.start=0,.end=2,.exit=AIR_RET,.result=1}};
  for(unsigned ro=0;ro<2;ro++){
    AirCall call={0};
    AirCallEffect effect={.flags=ro ? AIR_CALL_EFF_READONLY : AIR_CALL_EFF_NO_FRAME_WRITE};
    AirFunction f={AIR_LITERAL(v,b),.calls=&call,.ncalls=1,.callcap=1,
      .call_effects=&effect,.ncall_effects=1};
    AirSsa s;
    assert(air_valid(&f) && air_ssa_build(&f,&s) && air_ssa_verify(&s));
    assert(s.calls[0].desc.mem_read_only==ro && s.calls[0].desc.frame_read_only);
    /* Both the descriptor and argument-effect record survive coalescing. */
    AirFunction out;
    assert(air_ssa_destroy(&s,&out) && out.ncalls==1);
    assert(out.ncall_effects==1 && out.call_effects[0].flags==effect.flags);
    assert(out.calls[0].mem_read_only==ro && out.calls[0].frame_read_only);
    air_ssa_destroy_free(&out);
    air_ssa_free(&s);
  }
}

/* Compare deferred AOT closure and the ordinary eager path on the
 * same slot event streams. Preserve color IDs/typed homes, not just counts. */
static void test_packed_coalesce_exact(void) {
  static const unsigned nvals[] = {7, 16, 31, 63, 64, 65, 77, 127, 128};
  uint32_t state = 0x9b7101u;
  for (unsigned ni = 0; ni < sizeof nvals / sizeof *nvals; ni++) {
    unsigned n = nvals[ni];
    for (unsigned base = 0; base+1 < n; base += 7) {
      enum { NB = 11, EVENTS = 83, PER = EVENTS + 2 };
      AirBlock blocks[NB];
      AirVar vars[2][128] = {0}; AirValue vals[2][NB*PER];
      memset(vals,0,sizeof vals);
      for (unsigned s=0; s<n; s++)
        vars[0][s].type = (s%3==0) ? AIR_U32 : AIR_U64;
      for (unsigned b=0;b<NB;b++) {
        unsigned lo=b*PER,hi=lo+PER;
        vals[0][lo]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=b+1};
        vals[0][lo+1]=(AirValue){.op=AIR_IMM,.type=AIR_U32,.imm=b+2};
        for(unsigned j=lo+2;j<hi;j++) {
          state=state*1664525u+1013904223u;
          unsigned s=(state>>9)%n;
          vals[0][j]=(AirValue){.op=(state&8)?AIR_VGET:AIR_VSET,
                .type=vars[0][s].type,.a=lo+(vars[0][s].type==AIR_U32),.imm=s};
        }
        blocks[b]=(AirBlock){.start=lo,.end=hi,.result=lo,.exit=AIR_RET};
        if(b+1<NB) {
          blocks[b].exit=AIR_JNZ; blocks[b].target=(b*5+3)%NB;
          blocks[b].target_false=b+1; blocks[b].flags=AIR_BLOCK_EXPLICIT_FALSE;
        }
      }
      memcpy(vars[1],vars[0],sizeof vars[0]); memcpy(vals[1],vals[0],sizeof vals[0]);
      AirFunction f[2]={{0}};
      for(unsigned j=0;j<2;j++) {
        f[j].v=vals[j];f[j].nv=NB*PER;f[j].vars=vars[j];f[j].nvars=n;
        f[j].block=blocks;f[j].nb=NB; f[j].is_aot=j;
        air_ssa_coalesce_vars(&f[j],base);
      }
      assert(f[0].nvars==f[1].nvars);
      for(unsigned j=0;j<f[0].nvars;j++)
        assert(vars[0][j].type==vars[1][j].type && vars[0][j].uses==vars[1][j].uses);
      for(unsigned j=0;j<NB*PER;j++) assert(vals[0][j].imm==vals[1][j].imm);
    }
  }
}

#if defined(__linux__) && defined(__x86_64__)
/* Two disjoint live groups plus an accumulator spanning both, including
 * slots on both sides of the 64-bit boundary. The taken bypasses preserve
 * simultaneous liveness of every member of each group. */
static void test_certified_row_stride(void) {
  enum { N=67, ACC=N-1, CUT=34, CAP=6*N+32 };
  AirVar slots[N]; AirValue v[CAP]; AirBlock b[5]; uint8_t param[]={0};
  uint64_t (*rows)[4]=mmap(NULL,sizeof *rows*N,PROT_READ|PROT_WRITE,
                           MAP_ANONYMOUS|MAP_PRIVATE,-1,0);
  assert(rows!=MAP_FAILED);
  for(unsigned i=0;i<N;i++) {
    slots[i]=(AirVar){.type=AIR_U64,.uses=3};
    rows[i][0]=rows[i][1]=0;
    for(unsigned j=0;j<N;j++)
      if(i==ACC || j==ACC || (i<CUT)==(j<CUT))
        rows[i][j>>6]|=UINT64_C(1)<<(j&63u);
    rows[i][1]|=~UINT64_C(7);  /* logical tail is also poison */
    rows[i][2]=UINT64_C(0xa32a5522c0f1b347)^i;
    rows[i][3]=~rows[i][2];
  }
  assert(!mprotect(rows,sizeof *rows*N,PROT_READ));
  unsigned n=0;
  for(unsigned g=0;g<2;g++) {
    unsigned bi=2*g,start=n,lo=g?CUT:0,hi=g?ACC:CUT;
    unsigned arg=n;v[n++]=(AirValue){.op=AIR_ARG,.type=AIR_U64};
    unsigned root=arg;
    if(g==0) v[n++]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.imm=ACC,.a=arg};
    else {
      unsigned sum=n;v[n++]=(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=ACC};
      for(unsigned j=0;j<CUT;j++) {
        unsigned x=n;v[n++]=(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=j};
        v[n++]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=sum,.b=x};sum=x+1;
      }
      v[n++]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.imm=ACC,.a=sum};
      root=sum; /* No second-group definition can precede the last first-group read. */
    }
    for(unsigned j=lo;j<hi;j++) {
      unsigned k=n;v[n++]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=3+5*j};
      v[n++]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=k,.b=root};
      v[n++]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.imm=j,.a=k+1};
    }
    b[bi]=(AirBlock){.start=start,.end=n,.exit=AIR_JNZ,.result=arg,
      .target=bi+2,.target_false=bi+1,.flags=AIR_BLOCK_EXPLICIT_FALSE};
    start=n;v[n++]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=9+g};
    v[n++]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.imm=lo,.a=start};
    b[bi+1]=(AirBlock){.start=start,.end=n,.exit=AIR_NEXT};
  }
  unsigned start=n,sum=n;
  v[n++]=(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=ACC};
  for(unsigned j=CUT;j<ACC;j++) {
    unsigned x=n;v[n++]=(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=j};
    v[n++]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=sum,.b=x};sum=x+1;
  }
  b[4]=(AirBlock){.start=start,.end=n,.exit=AIR_RET,.result=sum};
  AirFunction f={.v=v,.nv=n,.vcap=CAP,.block=b,.nb=5,.bcap=5,.vars=slots,
                 .nvars=N,.varcap=N,.argc=1,.param_f64=param,.is_aot=1};
  const AirTarget targets[]={AIR_TARGET_AARCH64,AIR_TARGET_RV64};
  for(unsigned i=0;i<2;i++) {
    AirMachineCode ref={0}, borrowed={0};
    f.precomputed_interf=NULL;f.precomputed_interf_nv=0;
    assert(air_compile_copy(targets[i],&f,&ref));
    f.precomputed_interf=rows;f.precomputed_interf_nv=N|0x80000000u;
    assert(air_compile_copy(targets[i],&f,&borrowed));
    assert(ref.size==borrowed.size && !memcmp(ref.bytes,borrowed.bytes,ref.size));
    air_machine_code_dispose(&ref);air_machine_code_dispose(&borrowed);
  }
  assert(!munmap(rows,sizeof *rows*N));
}

/* A fixed-four-word external row must not be modified, copied with the
 * wrong stride, or consulted after its dimension proof fails. A complete
 * graph (including self/tail bits) is deliberately conservative. */
static void test_certified_packed_rows(void) {
  enum { N = 66, CAP = 6*N+16 };
  AirVar slots[N]; AirValue v[CAP]; AirBlock b[3]; uint8_t param[] = {0};
  uint64_t (*rows)[4] = mmap(NULL, sizeof(uint64_t)*4*N, PROT_READ|PROT_WRITE,
                            MAP_ANONYMOUS|MAP_PRIVATE,-1,0);
  assert(rows != MAP_FAILED);
  memset(rows, 0xff, sizeof(uint64_t)*4*N);
  unsigned n = 0;
  v[n++] = (AirValue){.op=AIR_ARG,.type=AIR_U64};
  for(unsigned i=0;i<N;i++) {
    slots[i]=(AirVar){.type=AIR_U64,.uses=3};
    unsigned k=n;v[n++]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=5u*i+3u};
    v[n++]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=0,.b=k};
    v[n++]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=k+1,.imm=i};
  }
  b[0]=(AirBlock){.start=0,.end=n,.exit=AIR_JNZ,.result=0,.target=2,.target_false=1,.flags=AIR_BLOCK_EXPLICIT_FALSE};
  unsigned s=n;v[n++]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=9};
  v[n++]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=s,.imm=0};
  b[1]=(AirBlock){.start=s,.end=n,.exit=AIR_NEXT};
  s=n;unsigned sum=n;v[n++]=(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=0};
  for(unsigned i=1;i<N;i++){
    unsigned x=n;v[n++]=(AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=i};
    v[n++]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=sum,.b=x};sum=x+1;
  }
  b[2]=(AirBlock){.start=s,.end=n,.exit=AIR_RET,.result=sum};
  AirFunction f={.v=v,.nv=n,.vcap=CAP,.block=b,.nb=3,.bcap=3,.vars=slots,
                 .nvars=N,.varcap=N,.argc=1,.param_f64=param,.is_aot=1};
  const AirTarget targets[]={AIR_TARGET_AARCH64,AIR_TARGET_RV64};
  for(unsigned i=0;i<2;i++){
    AirMachineCode ref={0}, stale={0}, certified={0};
    f.precomputed_interf=NULL;f.precomputed_interf_nv=0;
    assert(air_compile_copy(targets[i],&f,&ref));
    f.precomputed_interf=rows; f.precomputed_interf_nv=N+1u;
    assert(!mprotect(rows,sizeof(uint64_t)*4*N,PROT_NONE));
    assert(air_compile_copy(targets[i],&f,&stale));
    assert(stale.size==ref.size && !memcmp(stale.bytes,ref.bytes,ref.size));
    assert(!mprotect(rows,sizeof(uint64_t)*4*N,PROT_READ));
    f.precomputed_interf_nv=N|0x80000000u;
    assert(air_compile_copy(targets[i],&f,&certified) && certified.size);
    air_machine_code_dispose(&certified);air_machine_code_dispose(&stale);air_machine_code_dispose(&ref);
  }
  assert(!munmap(rows,sizeof(uint64_t)*4*N));
}
#endif

/* CSR use order is the old prepend order, including repeated operands,
 * indirect callee, explicit varargs count, phi edges and exit observers. */
static void test_use_rows(void) {
  _Static_assert(sizeof(AirSsaUse) == 8, "naturally aligned use record");
  AirSsaVal vals[9] = {
    [1]={.kind=AIR_SSA_KIND_INST,.op=AIR_ARG,.root=1,.next=2},
    [2]={.kind=AIR_SSA_KIND_INST,.op=AIR_ARG,.root=2,.next=3},
    [3]={.kind=AIR_SSA_KIND_INST,.op=AIR_COPY,.root=1,.dead=1,.next=5},
    [4]={.kind=AIR_SSA_KIND_PHI,.root=4,.arg_count=2},
    [5]={.kind=AIR_SSA_KIND_INST,.op=AIR_ADD,.root=5,.a=1,.b=1,.next=6},
    [6]={.kind=AIR_SSA_KIND_INST,.op=AIR_CALL,.root=6,.a=3,.call_idx=0,.next=8},
    [7]={.kind=AIR_SSA_KIND_INST,.op=AIR_CALL,.root=7,.a=2,.call_idx=1},
    [8]={.kind=AIR_SSA_KIND_INST,.op=AIR_ADD,.root=8,.a=2,.b=2,.dead=1},
  };
  AirSsaBlock blocks[3]={
    {.exit=AIR_JMP,.target=1,.first_inst=1,.last_inst=8},
    {.exit=AIR_RET,.result=4,.first_phi=4,.last_phi=4,.first_inst=7,.last_inst=7},
  };
  AirSsaPhiArg phi[]={{.pred=0,.val=3},{.pred=2,.val=2}};
  AirSsaCall calls[]={
    {.desc={.nargs=2,.has_vargc_val=1},.vargc_ssa=2},
    {.desc={.is_short=1,.arg_start=2,.nargs=1}},
  };
  AirSsaCallArg args[]={{.val=2},{.val=3},{.val=4}};
  AirBlockId idom[]={0,0,AIR_FLOW_NONE};
  uint8_t reachable[]={1,1,0};
  AirSsa s={.vals=vals,.nvals=8,.vcap=9,.blocks=blocks,.nb=3,
    .phi_args=phi,.nphi_args=2,.calls=calls,.ncalls=2,.call_args=args,
    .ncall_args=3,.flow={.idom=idom,.reachable=reachable}};
  assert(air_ssa_rebuild_uses(&s) && s.uses_valid && s.nuses==9);
  assert(phi[0].val==1 && phi[1].val==2 && vals[6].a==1 && args[1].val==1);
  assert(air_ssa_use_count(&s,1)==5 && air_ssa_use_count(&s,2)==2);
  assert(air_ssa_use_count(&s,3)==0 && air_ssa_use_count(&s,4)==2);
  assert(air_ssa_use_count(&s,5)==0 && air_ssa_use_count(&s,8)==0);
  unsigned users[]={4,6,6,5,5,6,6,0,7};
  unsigned owner[]={1,0,0,0,0,0,0,1,1};
  for(unsigned i=0;i<9;i++){
    assert(s.uses[i].user==users[i] && s.uses[i].block==owner[i]);
  }
  assert(s.use_off[0]==0 && s.use_off[1]==0 && s.use_off[9]==9);
  uint32_t *offsets=s.use_off;
  AirSsaUse *uses=s.uses;
  assert(air_ssa_rebuild_uses(&s) && s.use_off==offsets && s.uses==uses);
  args[1].val=2;
  s.uses_valid=0;
  assert(air_ssa_rebuild_uses(&s) && s.use_off==offsets && s.uses==uses);
  assert(air_ssa_use_count(&s,1)==4 && air_ssa_use_count(&s,2)==3);
  assert(s.uses[s.use_off[1]].user==4);
  assert(s.uses[s.use_off[2]].user==6);
  assert(s.nuses==9);
  free(s.use_off);free(s.uses);
}

int main(void) {
  test_use_rows();
#if defined(__linux__) && defined(__x86_64__)
  test_certified_packed_rows();
  test_certified_row_stride();
#endif
  test_packed_coalesce_exact();
  test_initial_range_links();
  test_call_effect_handoff();
  test_diamond();
  test_nested_loops();
  test_swap_phis();
  test_flow_projection_graphs();
  test_critical_edges();
  test_dead_phi_and_verify_negative();
  printf("test_air_ssa_ir: all tests passed\n");
  return 0;
}
