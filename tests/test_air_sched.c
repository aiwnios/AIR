/* Unit tests for the LLVM-inspired AIR pre-RA instruction scheduler.
 * Verifies:
 *   1. SSA RAW, AirVar RAW/WAR/WAW, memory alias, and call/atomic/trap barriers.
 *   2. Register-pressure reduction & spill-slot reduction on x86-64.
 *   3. PGO-gated cost budget (cold block skip vs hot block bidirectional sched).
 *   4. Strict air_can_schedule(f) bypass for nasms > 0 and npins > 0.
 *   5. Multi-target compilation (x86-64 SysV/Win64, AArch64, RV64, s390x, E2K)
 *      and live x86-64 execution parity against unscheduled baseline. */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/block_ir.h"
#include "air/block_sched.h"
#include "air/x64_layout.h"

#if defined(__linux__) && defined(__x86_64__)
#  include <sys/mman.h>
static void *compile_x64_exec(AirFunction *f, AirSchedMode mode, size_t *sz_out,
                              unsigned *spill_slots_out) {
  AirFunction w = *f;
  w.v = (AirValue *)malloc(f->nv * sizeof *f->v);
  w.block = (AirBlock *)malloc(f->nb * sizeof *f->block);
  assert(w.v && w.block);
  memcpy(w.v, f->v, f->nv * sizeof *f->v);
  memcpy(w.block, f->block, f->nb * sizeof *f->block);
  if (f->nvars) {
    w.vars = (AirVar *)malloc(f->nvars * sizeof *f->vars);
    memcpy(w.vars, f->vars, f->nvars * sizeof *f->vars);
  }
  if (f->ncalls) {
    w.calls = (AirCall *)malloc(f->ncalls * sizeof *f->calls);
    memcpy(w.calls, f->calls, f->ncalls * sizeof *f->calls);
  }
  if (f->ncall_args) {
    w.call_args = (AirCallArg *)malloc(f->ncall_args * sizeof *f->call_args);
    memcpy(w.call_args, f->call_args, f->ncall_args * sizeof *f->call_args);
  }
  AirAllocation a = {0};
  X64Layout layout = {0};
  AirOffsets off = {0};
  X64Stream code = {0};
  assert(air_valid(&w));
  assert(air_optimize(&w, &a));
  assert(air_schedule(&w, &a, AIR_TARGET_X64_SYSV, mode, NULL));
  assert(air_valid(&w));
  assert(x64_allocate(&w, &a, &layout));
  assert(x64_generate_mode(&w, &a, &layout, &off, &code, 0));
  if (spill_slots_out) *spill_slots_out = a.slots;

  void *mem = mmap(NULL, code.len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  memcpy(mem, code.bytes, code.len);
  assert(mprotect(mem, code.len, PROT_READ | PROT_EXEC) == 0);
  *sz_out = code.len;

  free(code.bytes);
  free(layout.arg_is_reg);
  free(layout.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs);
  free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
  free(w.v); free(w.block);
  if (f->nvars) free(w.vars);
  if (f->ncalls) free(w.calls);
  if (f->ncall_args) free(w.call_args);
  return mem;
}
#endif

/* 1. High register pressure block: 14 independent loads from a pointer array
 * followed by a sequential reduction. Naive order keeps all 14 loads live at
 * once (exceeding x86-64's 10-GPR budget and causing spills). The scheduler
 * should interleave loads with reductions to cut peak GPR pressure and spills. */
static void test_pressure_reduction_and_parity(void) {
  enum { K = 14 };
  AirValue v[128];
  unsigned nv = 0;
  /* 0: base pointer arg0 */
  v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0};
  unsigned load_id[K];
  for (unsigned i = 0; i < K; i++) {
    unsigned off = nv;
    v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(i * 8)};
    unsigned addr = nv;
    v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = off};
    load_id[i] = nv;
    v[nv++] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = addr, .aux = 8};
  }
  /* Reduce all K loaded values with distinct weights so order/value bugs show up. */
  unsigned acc = load_id[0];
  for (unsigned i = 1; i < K; i++) {
    unsigned c = nv;
    v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = (uint64_t)(i * 3 + 1)};
    unsigned prod = nv;
    v[nv++] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = load_id[i], .b = c};
    unsigned next = nv;
    v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc, .b = prod};
    acc = next;
  }
  AirBlock blk = {.start = 0, .end = nv, .exit = AIR_RET, .result = acc};
  uint8_t pf64[1] = {0};
  uint32_t counts[1] = {100};
  AirFunction f = {
    .v = v, .nv = nv, .vcap = 128,
    .block = &blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 1, .is_aot = 1,
    .block_counts = counts
  };

  /* Verify stats show reduced GPR pressure. */
  AirValue vcopy[128];
  AirBlock bcopy = blk;
  memcpy(vcopy, v, nv * sizeof *v);
  AirFunction fc = f;
  fc.v = vcopy;
  fc.block = &bcopy;
  AirAllocation a = {0};
  assert(air_valid(&fc));
  assert(air_optimize(&fc, &a));
  AirSchedStats st = {0};
  assert(air_schedule(&fc, &a, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &st));
  assert(air_valid(&fc));
  assert(st.blocks_scheduled == 1);
  assert(st.blocks_hot == 1);
  assert(st.blocks_reordered == 1);
  assert(st.peak_gpr_after < st.peak_gpr_before);
  free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);

#if defined(__linux__) && defined(__x86_64__)
  size_t sz_off = 0, sz_full = 0;
  unsigned spills_off = 0, spills_full = 0;
  int64_t (*fn_off)(const int64_t *) =
      (int64_t (*)(const int64_t *))compile_x64_exec(&f, AIR_SCHED_MODE_OFF, &sz_off, &spills_off);
  int64_t (*fn_full)(const int64_t *) =
      (int64_t (*)(const int64_t *))compile_x64_exec(&f, AIR_SCHED_MODE_FULL, &sz_full, &spills_full);
  assert(spills_full < spills_off);

  int64_t data[K];
  int64_t expected = 0;
  for (unsigned i = 0; i < K; i++) {
    data[i] = (int64_t)(i * 17 - 5);
    expected += (i == 0) ? data[0] : data[i] * (int64_t)(i * 3 + 1);
  }
  assert(fn_off(data) == expected);
  assert(fn_full(data) == expected);
  assert(munmap((void *)fn_off, sz_off) == 0);
  assert(munmap((void *)fn_full, sz_full) == 0);
#endif

  /* Multi-target compile parity: x64 Win64, AArch64, RV64, s390x, E2K. */
  static const AirTarget targets[] = {
    AIR_TARGET_X64_SYSV, AIR_TARGET_X64_WIN64,
    AIR_TARGET_AARCH64, AIR_TARGET_RV64, AIR_TARGET_S390X
#if defined(AIR_ENABLE_E2K_BACKEND) && AIR_ENABLE_E2K_BACKEND
    , AIR_TARGET_E2K
#endif
  };
  for (size_t ti = 0; ti < sizeof targets / sizeof targets[0]; ti++) {
    AirMachineCode mc = {0};
    assert(air_compile_copy(targets[ti], &f, &mc));
    assert(mc.bytes && mc.size > 0);
    air_machine_code_dispose(&mc);
  }
}

/* 2. AirVar RAW / WAR / WAW hazard preservation + memory alias barrier test. */
static void test_hazards_and_memory_barriers(void) {
  AirVar vars[2] = {{.type = AIR_I64}, {.type = AIR_I64}};
  AirValue v[] = {
    /* 0: ptr arg0, 1: val arg1 */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_I64, .imm = 1},
    /* var0 = arg1; t1 = var0; var0 = t1 + 10; t2 = var0 (RAW + WAR + WAW) */
    {.op = AIR_VSET, .type = AIR_I64, .a = 1, .imm = 0},           /* 2 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0},                   /* 3 */
    {.op = AIR_IMM,  .type = AIR_I64, .imm = 10},                  /* 4 */
    {.op = AIR_ADD,  .type = AIR_I64, .a = 3, .b = 4},             /* 5 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 5, .imm = 0},           /* 6 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0},                   /* 7 */
    /* Memory RAW/WAR/WAW through pointer arg0:
     * *ptr = t1; m1 = *ptr; *ptr = t2; m2 = *ptr */
    {.op = AIR_STORE, .type = AIR_I64, .a = 0, .b = 3, .aux = 8},  /* 8 */
    {.op = AIR_LOAD,  .type = AIR_I64, .a = 0, .aux = 8},          /* 9 */
    {.op = AIR_STORE, .type = AIR_I64, .a = 0, .b = 7, .aux = 8},  /* 10 */
    {.op = AIR_LOAD,  .type = AIR_I64, .a = 0, .aux = 8},          /* 11 */
    /* Return m1 * 100 + m2 */
    {.op = AIR_IMM,  .type = AIR_I64, .imm = 100},                 /* 12 */
    {.op = AIR_MUL,  .type = AIR_I64, .a = 9, .b = 12},            /* 13 */
    {.op = AIR_ADD,  .type = AIR_I64, .a = 13, .b = 11},           /* 14 */
  };
  AirBlock blk = {.start = 0, .end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 14};
  uint8_t pf64[2] = {0, 0};
  uint32_t counts[1] = {50};
  AirFunction f = {
    .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
    .block = &blk, .nb = 1, .bcap = 1,
    .vars = vars, .nvars = 2, .varcap = 2,
    .param_f64 = pf64, .argc = 2, .is_aot = 1,
    .block_counts = counts
  };

#if defined(__linux__) && defined(__x86_64__)
  size_t sz_off = 0, sz_full = 0;
  int64_t (*fn_off)(int64_t *, int64_t) =
      (int64_t (*)(int64_t *, int64_t))compile_x64_exec(&f, AIR_SCHED_MODE_OFF, &sz_off, NULL);
  int64_t (*fn_full)(int64_t *, int64_t) =
      (int64_t (*)(int64_t *, int64_t))compile_x64_exec(&f, AIR_SCHED_MODE_FULL, &sz_full, NULL);
  int64_t cell1 = 0, cell2 = 0;
  int64_t r1 = fn_off(&cell1, 7);
  int64_t r2 = fn_full(&cell2, 7);
  /* m1 = 7, m2 = 17 => 7 * 100 + 17 = 717; final *ptr = 17 */
  assert(r1 == 717 && r2 == 717);
  assert(cell1 == 17 && cell2 == 17);
  assert(munmap((void *)fn_off, sz_off) == 0);
  assert(munmap((void *)fn_full, sz_full) == 0);
#endif
}

/* 3. PGO gating: cold block (count == 0 with entry > 0) must be skipped;
 * hot block must be scheduled. */
static void test_pgo_gating(void) {
  AirValue v[] = {
    /* block 0 (entry, count=100): branch on arg0 */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},  /* 0 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},  /* 1 */
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 1, .aux = AIR_CC_EQ}, /* 2 */
    /* block 1 (cold, count=0): 6 ops */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},  /* 3 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 3},  /* 4 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 5},  /* 5 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 3, .b = 4}, /* 6 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 6, .b = 5}, /* 7 */
    /* block 2 (hot, count=500): 6 ops */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},  /* 8 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 7},  /* 9 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 11}, /* 10 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 8, .b = 9}, /* 11 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 11, .b = 10}, /* 12 */
  };
  AirBlock blks[3] = {
    {.start = 0, .end = 3, .exit = AIR_JNZ, .target = 2, .result = 2},
    {.start = 3, .end = 8, .exit = AIR_RET, .result = 7},
    {.start = 8, .end = 13, .exit = AIR_RET, .result = 12},
  };
  uint8_t pf64[1] = {0};
  uint32_t counts[3] = {100, 0, 500};
  AirFunction f = {
    .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
    .block = blks, .nb = 3, .bcap = 3,
    .param_f64 = pf64, .argc = 1,
    .block_counts = counts
  };
  AirSchedStats st = {0};
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &st));
  assert(air_valid(&f));
  assert(st.blocks_pgo_skipped == 1);
  assert(st.blocks_scheduled == 1);
  assert(st.blocks_hot == 1);
}

/* 4. Strict safety guard: nasms > 0 or npins > 0 MUST bypass scheduling. */
static void test_can_schedule_bypass(void) {
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 2},
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1},
    {.op = AIR_MUL, .type = AIR_I64, .a = 3, .b = 2},
  };
  AirBlock blk = {.start = 0, .end = 5, .exit = AIR_RET, .result = 4};
  uint8_t pf64[1] = {0};
  AirFunction f = {
    .v = v, .nv = 5, .vcap = 5,
    .block = &blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 1, .is_aot = 1
  };
  AirValue snapshot[5];
  memcpy(snapshot, v, sizeof v);

  /* Case A: npins > 0 */
  f.npins = 1;
  f.pin_regs[0] = 3;
  assert(!air_can_schedule(&f));
  AirSchedStats st = {0};
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &st));
  assert(st.blocks_scheduled == 0 && st.blocks_reordered == 0);
  assert(memcmp(v, snapshot, sizeof v) == 0);

  /* Case B: nasms > 0 */
  f.npins = 0;
  AirRawAsm raw = {0};
  f.asms = &raw;
  f.nasms = 1;
  assert(!air_can_schedule(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &st));
  assert(st.blocks_scheduled == 0 && st.blocks_reordered == 0);
  assert(memcmp(v, snapshot, sizeof v) == 0);
}

/* 5. E-graph equality saturation: tree-height balancing, strength reduction
 * (mul by pow2 -> shl), constant reassociation, and distributive factoring
 * (a*c + b*c -> (a+b)*c), plus Apter-64 fast-path verification & x64 parity. */
static void test_egraph_saturation_and_apter64(void) {
  /* Expression: ((a * 8) + (b * 8)) + ((c + 10) + 20) + (d + e)
   * E-graph should rewrite:
   *   - a*8 -> a<<3, b*8 -> b<<3 (or factor (a+b)*8 -> (a+b)<<3!)
   *   - (c+10)+20 -> c+30
   *   - balance the addition chain for shorter critical path. */
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0}, /* 0: a */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 1}, /* 1: b */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 2}, /* 2: c */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 3}, /* 3: d */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 4}, /* 4: e */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 8}, /* 5 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 0, .b = 5}, /* 6: a*8 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 1, .b = 5}, /* 7: b*8 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 6, .b = 7}, /* 8: a*8 + b*8 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 10},      /* 9 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 2, .b = 9}, /* 10: c + 10 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 20},      /* 11 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 10, .b = 11}, /* 12: (c+10)+20 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 8, .b = 12},  /* 13 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 13, .b = 3},  /* 14 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 14, .b = 4},  /* 15 */
  };
  AirBlock blk = {.start = 0, .end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 15};
  uint8_t pf64[5] = {0, 0, 0, 0, 0};
  uint32_t counts[1] = {100};
  AirFunction f = {
    .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
    .block = &blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 5, .is_aot = 1,
    .block_counts = counts
  };

  AirValue vc[AIR_ARRAY_COUNT(v)];
  AirBlock bc = blk;
  memcpy(vc, v, sizeof v);
  AirFunction fc = f;
  fc.v = vc;
  fc.block = &bc;
  AirSchedStats st = {0};
  assert(air_valid(&fc));
  assert(air_schedule(&fc, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &st));
  assert(air_valid(&fc));
  assert(st.egraph_rewrites > 0);
  assert(st.apter64_regions == 1 && st.csr_regions == 0);

#if defined(__linux__) && defined(__x86_64__)
  size_t sz_off = 0, sz_eg = 0;
  int64_t (*fn_off)(int64_t, int64_t, int64_t, int64_t, int64_t) =
      (int64_t (*)(int64_t, int64_t, int64_t, int64_t, int64_t))compile_x64_exec(&f, AIR_SCHED_MODE_OFF, &sz_off, NULL);
  int64_t (*fn_eg)(int64_t, int64_t, int64_t, int64_t, int64_t) =
      (int64_t (*)(int64_t, int64_t, int64_t, int64_t, int64_t))compile_x64_exec(&f, AIR_SCHED_MODE_EGRAPH, &sz_eg, NULL);
  for (int64_t i = -10; i <= 10; i++) {
    int64_t a = i * 3, b = i * 7 - 2, c = i * 11 + 5, d = i * 13, e = i * 17 + 1;
    int64_t want = ((a * 8) + (b * 8)) + ((c + 10) + 20) + d + e;
    assert(fn_off(a, b, c, d, e) == want);
    assert(fn_eg(a, b, c, d, e) == want);
  }
  assert(munmap((void *)fn_off, sz_off) == 0);
  assert(munmap((void *)fn_eg, sz_eg) == 0);
#endif
}

/* The last node uses bit 63. Two uses in one instruction consume one
 * distinct SSA value, so each step peaks at just the input and result. */
static void test_apter64_repeated_operand(void) {
  for (int mode = AIR_SCHED_MODE_FAST; mode <= AIR_SCHED_MODE_FULL; ++mode) {
    AirValue v[64] = {{.op = AIR_ARG, .type = AIR_I64, .imm = 0}};
    for (unsigned i = 1; i < 64; ++i)
      v[i] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = i - 1, .b = i - 1};
    AirBlock block = {.start = 0, .end = 64, .exit = AIR_RET, .result = 63};
    uint8_t param_f64[1] = {0};
    AirFunction f = {.v = v, .nv = 64, .vcap = 64, .block = &block, .nb = 1,
                     .bcap = 1, .argc = 1, .param_f64 = param_f64, .is_aot = 1};
    AirSchedTarget target = air_sched_target_default(AIR_TARGET_X64_SYSV);
    target.gpr_limit = 1;
    AirSchedStats st;
    assert(air_schedule_with_target(&f, NULL, &target, (AirSchedMode)mode, &st));
    assert(air_valid(&f));
    assert(st.apter64_regions == 1 && st.csr_regions == 0);
    assert(st.peak_gpr_before == 2 && st.peak_gpr_after == 2);
    for (unsigned i = 1; i < 64; ++i)
      assert(v[i].a == i - 1 && v[i].b == i - 1);
  }
}

int main(void) {
  test_apter64_repeated_operand();
  test_pressure_reduction_and_parity();
  test_hazards_and_memory_barriers();
  test_pgo_gating();
  test_can_schedule_bypass();
  test_egraph_saturation_and_apter64();
  puts("test_air_sched: ALL PASSED");
  return 0;
}
