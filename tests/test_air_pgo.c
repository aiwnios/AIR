#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/block_inline.h"
#include "air/block_ir.h"
#include "air/pgo.h"
#include "air/risc64_layout.h"
#include "air/x64_frame_promotion.h"

#if defined(__linux__)
#  include <pthread.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

#if defined(__linux__) && defined(__x86_64__)
#  include <sys/mman.h>
static void *compile_x64_mmap(AirFunction *f, size_t *sz_out) {
  AirMachineCode code = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, f, &code));
  assert(code.bytes && code.size);
  void *p = mmap(NULL, code.size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, code.bytes, code.size);
  assert(!mprotect(p, code.size, PROT_READ | PROT_EXEC));
  *sz_out = code.size;
  air_machine_code_dispose(&code);
  return p;
}
#endif

static void test_pgo_helpers(void) {
  uint16_t probs[4] = {65000, 1000, 32768, 62258};
  AirBlock blocks[4] = {{0}};
  AirFunction f = {.block = blocks, .nb = 4, .branch_prob = probs};
  assert(air_pgo_branch_biased(&f, 0) == 1); /* > 95% */
  assert(air_pgo_branch_biased(&f, 1) == 1); /* < 5% */
  assert(air_pgo_branch_biased(&f, 2) == 0); /* 50% */
  assert(air_pgo_branch_biased(&f, 3) == 0); /* exactly 62258 (~95%) */
  assert(air_pgo_branch_biased(&f, 9) == 0); /* out-of-range guard */
  f.branch_prob = NULL;
  assert(air_pgo_branch_biased(&f, 0) == 0);
  assert(air_pgo_add_sat(UINT32_MAX - 5, 10) == UINT32_MAX);
  assert(air_pgo_add_sat(100, 200) == 300);
}

/* Frame-promotion and AirVar PGO weighting: make the second slot hot and the
 * first slot cold, verify layout prioritizes the hot slot and execution is exact. */
static void test_pgo_regalloc_and_frame_weights(void) {
  /* Loop accumulating into two frame slots (-8 cold, -16 hot) depending on branch. */
  AirValue v[] = {
    /* block 0: init both frame slots */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
    {.op = AIR_FRAME_ADDR, .type = AIR_I64, .imm = (uint64_t)-8},
    {.op = AIR_STORE, .type = AIR_I64, .a = 2, .b = 1, .aux = 8},
    {.op = AIR_FRAME_ADDR, .type = AIR_I64, .imm = (uint64_t)-16},
    {.op = AIR_STORE, .type = AIR_I64, .a = 4, .b = 1, .aux = 8},
    {.op = AIR_VSET, .type = AIR_I64, .a = 1, .imm = 0}, /* i = 0 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 1, .imm = 1}, /* cold_var = 0 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 1, .imm = 2}, /* hot_var = 0 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 3}, /* n = arg0 */

    /* block 1: loop header (i >= n -> exit) */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 10 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 3}, /* 11 */
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 10, .b = 11, .aux = AIR_CC_SGE}, /* 12 */

    /* block 2: dispatch on (i & 1) */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 13 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1},  /* 14 */
    {.op = AIR_AND, .type = AIR_I64, .a = 13, .b = 14}, /* 15 */

    /* block 3: cold arm (updates -8 and cold_var) */
    {.op = AIR_FRAME_ADDR, .type = AIR_I64, .imm = (uint64_t)-8}, /* 16 */
    {.op = AIR_LOAD, .type = AIR_I64, .a = 16, .aux = 8}, /* 17 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 3}, /* 18 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 17, .b = 18}, /* 19 */
    {.op = AIR_STORE, .type = AIR_I64, .a = 16, .b = 19, .aux = 8}, /* 20 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 1}, /* 21 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 21, .b = 18}, /* 22 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 22, .imm = 1}, /* 23 */

    /* block 4: hot arm (updates -16 and hot_var) */
    {.op = AIR_FRAME_ADDR, .type = AIR_I64, .imm = (uint64_t)-16}, /* 24 */
    {.op = AIR_LOAD, .type = AIR_I64, .a = 24, .aux = 8}, /* 25 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 5}, /* 26 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 25, .b = 26}, /* 27 */
    {.op = AIR_STORE, .type = AIR_I64, .a = 24, .b = 27, .aux = 8}, /* 28 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 2}, /* 29 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 29, .b = 26}, /* 30 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 30, .imm = 2}, /* 31 */

    /* block 5: latch (i++) */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0}, /* 32 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1},  /* 33 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 32, .b = 33}, /* 34 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 34, .imm = 0}, /* 35 */

    /* block 6: exit sum = slot[-8] + slot[-16] + cold_var + hot_var */
    {.op = AIR_FRAME_ADDR, .type = AIR_I64, .imm = (uint64_t)-8}, /* 36 */
    {.op = AIR_LOAD, .type = AIR_I64, .a = 36, .aux = 8}, /* 37 */
    {.op = AIR_FRAME_ADDR, .type = AIR_I64, .imm = (uint64_t)-16}, /* 38 */
    {.op = AIR_LOAD, .type = AIR_I64, .a = 38, .aux = 8}, /* 39 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 37, .b = 39}, /* 40 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 1}, /* 41 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 2}, /* 42 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 41, .b = 42}, /* 43 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 40, .b = 43}, /* 44 */
  };
  AirBlock b[] = {
    {.start = 0,  .end = 10, .exit = AIR_NEXT},
    {.start = 10, .end = 13, .exit = AIR_JNZ,  .result = 12, .target = 6},
    {.start = 13, .end = 16, .exit = AIR_JNZ,  .result = 15, .target = 4},
    {.start = 16, .end = 24, .exit = AIR_JMP,  .target = 5},
    {.start = 24, .end = 32, .exit = AIR_NEXT},
    {.start = 32, .end = 36, .exit = AIR_JMP,  .target = 1},
    {.start = 36, .end = 45, .exit = AIR_RET,  .result = 44},
  };
  AirVar vars[] = {{.type = AIR_I64}, {.type = AIR_I64}, {.type = AIR_I64}, {.type = AIR_I64}};
  uint8_t abi[1] = {0};
  const uint32_t counts[7] = {10, 1000, 990, 2, 988, 990, 10};
  const uint16_t probs[7] = {0, 655, 64880, 0, 0, 65535, 0};

  AirFunction f = {
    .v = v, .nv = AIR_ARRAY_COUNT(v),
    .block = b, .nb = AIR_ARRAY_COUNT(b),
    .vars = vars, .nvars = 4,
    .argc = 1, .param_f64 = abi,
    .frame_size = 16,
    .block_counts = counts,
    .branch_prob = probs,
  };
  assert(air_valid(&f));

  /* Verify RISC frame promotion orders hot slot (-16) before cold slot (-8). */
  for (int rv = 0; rv <= 1; rv++) {
    AirAllocation a = {0};
    AirOffsets off = {0};
    AirRiscCode code = {.rv = rv};
    assert(air_optimize(&f, &a));
    RiscLayout l = {.s = &code, .f = &f, .a = &a, .off = &off};
    assert(risc_offsets(&off, &f, 0) && risc_allocate(&l));
    assert(l.nframe_regs == 2);
    assert(l.frame_regs[0].offset == -16);
    assert(l.frame_regs[1].offset == -8);
    unsigned x64_weights[X64_FRAME_WORDS] = {0};
    uint64_t mask = x64_frame_weights(&f, &a, x64_weights);
    assert((mask & 3u) == 3u && x64_weights[1] > x64_weights[0]);
    free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
    free(off.value); free(off.end); free(off.block); free(off.blob_refs); free(off.labels);
    free(code.bytes);
  }

  /* Verify cross-target compilation both with and without PGO hints. */
  AirTarget targets[] = {AIR_TARGET_X64_SYSV, AIR_TARGET_X64_WIN64,
                         AIR_TARGET_AARCH64, AIR_TARGET_RV64, AIR_TARGET_WASM64_AUX};
  for (size_t ti = 0; ti < AIR_ARRAY_COUNT(targets); ti++) {
    AirMachineCode out_pgo = {0}, out_static = {0};
    assert(air_compile_copy(targets[ti], &f, &out_pgo));
    AirFunction f_static = f;
    f_static.block_counts = NULL;
    f_static.branch_prob = NULL;
    assert(air_compile_copy(targets[ti], &f_static, &out_static));
    assert(out_pgo.size > 0 && out_static.size > 0);
    air_machine_code_dispose(&out_pgo);
    air_machine_code_dispose(&out_static);
  }

#if defined(__linux__) && defined(__x86_64__)
  size_t sz_pgo = 0, sz_static = 0;
  void *fn_pgo_mem = compile_x64_mmap(&f, &sz_pgo);
  AirFunction f_static = f;
  f_static.block_counts = NULL;
  f_static.branch_prob = NULL;
  void *fn_static_mem = compile_x64_mmap(&f_static, &sz_static);
  int64_t (*fn_pgo)(int64_t) = (int64_t (*)(int64_t))fn_pgo_mem;
  int64_t (*fn_static)(int64_t) = (int64_t (*)(int64_t))fn_static_mem;
  for (int64_t n = 0; n <= 20; n++) {
    int64_t even = (n + 1) / 2;
    int64_t odd = n / 2;
    int64_t want = 2 * (even * 3 + odd * 5);
    assert(fn_pgo(n) == want);
    assert(fn_static(n) == want);
  }
  assert(!munmap(fn_pgo_mem, sz_pgo));
  assert(!munmap(fn_static_mem, sz_static));
#endif
}

/* F64 leaf inlining, recursion guard, and PGO call-site hotness scaling. */
static void test_f64_inline_and_pgo(void) {
  /* Callee: double fma_clamp(double x, double y) { return (x > 10.0) ? 10.0 : x * y + 1.5; } */
  uint64_t ten_bits, add_bits;
  double ten = 10.0, addv = 1.5;
  memcpy(&ten_bits, &ten, 8);
  memcpy(&add_bits, &addv, 8);
  AirValue cv[] = {
    {.op = AIR_ARG,  .type = AIR_F64, .imm = 0},
    {.op = AIR_IMM,  .type = AIR_F64, .imm = ten_bits},
    {.op = AIR_FCMP, .type = AIR_BOOL, .a = 0, .b = 1, .aux = AIR_CC_SGT},
    /* block 1 (false): return x*y + 1.5 */
    {.op = AIR_ARG,  .type = AIR_F64, .imm = 0},
    {.op = AIR_ARG,  .type = AIR_F64, .imm = 1},
    {.op = AIR_FMUL, .type = AIR_F64, .a = 3, .b = 4},
    {.op = AIR_IMM,  .type = AIR_F64, .imm = add_bits},
    {.op = AIR_FADD, .type = AIR_F64, .a = 5, .b = 6},
    /* block 2 (true): return 10.0 */
    {.op = AIR_IMM,  .type = AIR_F64, .imm = ten_bits},
  };
  AirBlock cb[] = {
    {.start = 0, .end = 3, .exit = AIR_JNZ, .result = 2, .target = 2},
    {.start = 3, .end = 8, .exit = AIR_RET, .result = 7},
    {.start = 8, .end = 9, .exit = AIR_RET, .result = 8},
  };
  uint8_t cabi[2] = {1, 1};
  AirFunction callee = {
    .v = cv, .nv = AIR_ARRAY_COUNT(cv),
    .block = cb, .nb = AIR_ARRAY_COUNT(cb),
    .argc = 2, .param_f64 = cabi, .ret_f64 = 1,
  };
  AirInlineLeaf leaf;
  assert(air_inline_extract(&callee, &leaf));
  assert(leaf.value[leaf.result].type == AIR_F64);

  /* Test recursion guard. */
  {
    AirValue rv[8] = {
      {.op = AIR_ARG, .type = AIR_F64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_F64, .imm = 1},
      {.op = AIR_CALL, .type = AIR_F64, .aux = 0},
    };
    AirBlock rb = {.start = 0, .end = 3, .exit = AIR_RET, .result = 2};
    AirCall rcall = {.nargs = 2, .ret_f64 = 1, .is_short = 1};
    AirCallArg rargs[2] = {{.val = 0, .is_f64 = 1}, {.val = 1, .is_f64 = 1}};
    AirFunction rf = {
      .v = rv, .nv = 3, .vcap = 8, .block = &rb, .nb = 1,
      .argc = 2, .param_f64 = cabi, .ret_f64 = 1,
      .calls = &rcall, .ncalls = 1, .call_args = rargs, .ncall_args = 2,
    };
    /* Self-recursion rejected, depth >= max_depth rejected. */
    assert(!air_inline_splice_guarded(&rf, 0, 2, &leaf, 512, &rf, &rf, 0, 4));
    assert(!air_inline_splice_guarded(&rf, 0, 2, &leaf, 512, &rf, &callee, 4, 4));
    assert(rv[2].op == AIR_CALL);
    /* Cold call site with PGO counts declined. */
    uint32_t cold_counts[2] = {100, 0};
    AirBlock rb2[2] = {
      {.start = 0, .end = 2, .exit = AIR_JNZ, .result = 0, .target = 1},
      {.start = 2, .end = 3, .exit = AIR_RET, .result = 2},
    };
    (void)rb2;
    rf.block_counts = cold_counts;
    /* Note: block 0 has entry count 100; put call in block 1 with count 0. */
    AirValue rv2[16] = {
      {.op = AIR_ARG, .type = AIR_F64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_F64, .imm = 1},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
      {.op = AIR_CALL, .type = AIR_F64, .aux = 0},
    };
    AirBlock rb_cold[2] = {
      {.start = 0, .end = 3, .exit = AIR_JNZ, .result = 2, .target = 1},
      {.start = 3, .end = 4, .exit = AIR_RET, .result = 3},
    };
    AirFunction rf_cold = rf;
    rf_cold.v = rv2;
    rf_cold.nv = 4;
    rf_cold.vcap = 16;
    rf_cold.block = rb_cold;
    rf_cold.nb = 2;
    rf_cold.block_counts = cold_counts;
    assert(!air_inline_splice(&rf_cold, 1, 3, &leaf));
    assert(rv2[3].op == AIR_CALL);
    /* Hot call site scales budget up from 512 to 1024 (test with nv=600). */
    assert(air_inline_pgo_budget(&rf_cold, 1, 512) == 0);
    uint32_t hot_counts[2] = {1, 200};
    rf_cold.block_counts = hot_counts;
    assert(air_inline_pgo_budget(&rf_cold, 1, 512) == 1024);
  }

  /* Execute spliced F64 leaf across x64, AArch64, RV64, Wasm64 codegen. */
  AirValue caller_vals[32] = {
    {.op = AIR_ARG, .type = AIR_F64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_F64, .imm = 1},
    {.op = AIR_CALL, .type = AIR_F64, .aux = 0},
  };
  AirBlock caller_blk = {.start = 0, .end = 3, .exit = AIR_RET, .result = 2};
  AirCall call = {.nargs = 2, .ret_f64 = 1, .is_short = 1};
  AirCallArg cargs[2] = {{.val = 0, .is_f64 = 1}, {.val = 1, .is_f64 = 1}};
  uint32_t caller_counts[1] = {500};
  AirFunction caller = {
    .v = caller_vals, .nv = 3, .vcap = 32, .block = &caller_blk, .nb = 1,
    .argc = 2, .param_f64 = cabi, .ret_f64 = 1,
    .calls = &call, .ncalls = 1, .call_args = cargs, .ncall_args = 2,
    .block_counts = caller_counts,
  };
  assert(air_inline_splice_guarded(&caller, 0, 2, &leaf, 512, &caller, &callee, 0, 4));
  assert(air_valid(&caller));
  assert(caller_vals[caller_blk.result].op == AIR_COPY);

  AirTarget targets[] = {AIR_TARGET_X64_SYSV, AIR_TARGET_AARCH64, AIR_TARGET_RV64, AIR_TARGET_WASM64_AUX};
  for (size_t ti = 0; ti < AIR_ARRAY_COUNT(targets); ti++) {
    AirMachineCode out = {0};
    assert(air_compile_copy(targets[ti], &caller, &out));
    assert(out.size > 0);
    air_machine_code_dispose(&out);
  }

#if defined(__linux__) && defined(__x86_64__)
  size_t csz = 0;
  void *cmem = compile_x64_mmap(&caller, &csz);
  double (*fn)(double, double) = (double (*)(double, double))cmem;
  assert(fabs(fn(2.0, 3.0) - 7.5) < 1e-12);
  assert(fabs(fn(11.0, 3.0) - 10.0) < 1e-12);
  assert(fabs(fn(-2.0, 3.0) - (-4.5)) < 1e-12);
  assert(!munmap(cmem, csz));
#endif
}

static void test_wasm_runtime_profile(void) {
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 100},
    {.op = AIR_CALL, .type = AIR_I64, .a = 1, .aux = 0},
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 2},
  };
  AirBlock b = {.start = 0, .end = 4, .exit = AIR_RET, .result = 3};
  AirCall call = {.nargs = 1};
  AirCallArg carg = {.val = 0};
  uint8_t abi = 0;
  AirFunction f = {
    .v = v, .nv = 4, .block = &b, .nb = 1,
    .argc = 1, .param_f64 = &abi,
    .calls = &call, .ncalls = 1, .call_args = &carg, .ncall_args = 1,
  };
  AirWasmRuntimeProfile prof = {
    .fixed_word_argc = 8,
    .import_module = "host_mod",
    .ffi_sym = "host_ffi_call",
    .ffi_suspend_sym = "host_ffi_susp",
    .jit_call_sym = "host_jit_call",
    .memory_sym = "host_mem",
    .scratch_sym = "host_scratch",
    .table_sym = "host_tbl",
    .table_index_sym = "host_tidx",
    .bundle_import_base = 7,
  };
  AirWasmJitOptions opt = {
    .flag = 64, .check = 1, .yield = 2, .guest_base = 1024, .profile = &prof,
  };
  AirMachineCode code = {0};
  AirCompileError err = {0};
  assert(air_compile_wasm_jit_runtime(&f, &code, NULL, &err, &opt));
  assert(code.bytes && code.size > 8);
  assert(memmem(code.bytes, code.size, "host_mod", 8) != NULL);
  assert(memmem(code.bytes, code.size, "host_ffi_call", 13) != NULL);
  assert(memmem(code.bytes, code.size, "__aiwn_", 7) == NULL);
  air_machine_code_dispose(&code);

  AirMachineCode body = {0};
  assert(air_compile_wasm_bundle_body_ex(&f, &body, NULL, &err, &prof, 1024));
  assert(body.bytes && body.size > 0);
  air_machine_code_dispose(&body);
}

static void test_pgo_profile_container_and_merge(void) {
  AirPgoProfile prof;
  air_pgo_profile_init(&prof);

  uint64_t c1[3] = {10, UINT64_MAX - 5u, 7};
  uint64_t c2[3] = {5, 10, 3};
  assert(air_pgo_profile_add(&prof, "alpha", c1, 3));
  assert(air_pgo_profile_add(&prof, "alpha", c2, 3));
  uint64_t got[3] = {0};
  assert(air_pgo_profile_find(&prof, "alpha", 3, got));
  assert(got[0] == 15u);
  assert(got[1] == UINT64_MAX); /* saturating uint64 accumulation */
  assert(got[2] == 10u);
  assert(!air_pgo_profile_find(&prof, "alpha", 4, NULL));
  assert(!air_pgo_profile_find(&prof, "missing", 3, NULL));

  /* Cached branch probabilities merge weighted by block execution count,
   * not last-writer-wins: (100*10000 + 300*50000) / 400 == 40000. */
  const uint64_t w_a[1] = {100}, w_b[1] = {300};
  const uint16_t p_a[1] = {10000}, p_b[1] = {50000};
  assert(air_pgo_profile_add_ex(&prof, "weighted", 0, w_a, 1, p_a));
  assert(air_pgo_profile_add_ex(&prof, "weighted", 0, w_b, 1, p_b));
  uint64_t w_got[1] = {0};
  uint16_t p_got[1] = {0};
  int has_prob = 0;
  assert(air_pgo_profile_find_ex(&prof, "weighted", 0, 1, w_got, p_got, &has_prob));
  assert(has_prob && w_got[0] == 400u && p_got[0] == 40000u);
  /* A zero-weight sample never overrides a measured one. */
  const uint64_t w_zero[1] = {0};
  const uint16_t p_zero[1] = {65535};
  assert(air_pgo_profile_add_ex(&prof, "weighted", 0, w_zero, 1, p_zero));
  assert(air_pgo_profile_find_ex(&prof, "weighted", 0, 1, w_got, p_got, &has_prob));
  assert(p_got[0] == 40000u);

  char path1[256], path2[256];
#if defined(__linux__)
  unsigned long pid = (unsigned long)getpid();
#else
  unsigned long pid = 12345ul;
#endif
  snprintf(path1, sizeof path1, "/tmp/test_air_pgo_1_%lu.aipgo", pid);
  snprintf(path2, sizeof path2, "/tmp/test_air_pgo_2_%lu.aipgo", pid);
  remove(path1);
  remove(path2);

  assert(air_pgo_profile_merge_save(&prof, path1));

  /* Second run merges additional counts + new function into existing file. */
  AirPgoProfile run2;
  air_pgo_profile_init(&run2);
  uint64_t c3[3] = {25, 0, 30};
  uint64_t b_cnt[2] = {42, 42};
  assert(air_pgo_profile_add(&run2, "alpha", c3, 3));
  assert(air_pgo_profile_add(&run2, "beta", b_cnt, 2));
  assert(air_pgo_profile_merge_save(&run2, path1));

  AirPgoProfile loaded;
  air_pgo_profile_init(&loaded);
  assert(air_pgo_profile_load(&loaded, path1));
  uint64_t a_got[3] = {0};
  uint64_t b_got[2] = {0};
  assert(air_pgo_profile_find(&loaded, "alpha", 3, a_got));
  assert(air_pgo_profile_find(&loaded, "beta", 2, b_got));
  assert(a_got[0] == 40u && a_got[1] == UINT64_MAX && a_got[2] == 40u);
  assert(b_got[0] == 42u && b_got[1] == 42u);

  /* Deterministic serialization: saving empty delta produces identical bytes. */
  AirPgoProfile empty;
  air_pgo_profile_init(&empty);
  assert(air_pgo_profile_merge_save(&loaded, path2));
  assert(air_pgo_profile_merge_save(&empty, path2));

  FILE *f1 = fopen(path1, "rb");
  FILE *f2 = fopen(path2, "rb");
  assert(f1 && f2);
  unsigned char buf1[4096], buf2[4096];
  size_t n1 = fread(buf1, 1, sizeof buf1, f1);
  size_t n2 = fread(buf2, 1, sizeof buf2, f2);
  fclose(f1);
  fclose(f2);
  assert(n1 > 24 && n1 == n2);
  assert(memcmp(buf1, AIR_PGO_MAGIC, AIR_PGO_MAGIC_LEN) == 0);
  assert(memcmp(buf1, buf2, n1) == 0);

  /* Legacy v1 profiles carry no build identity and must be rejected. */
  char path_bad[256];
  snprintf(path_bad, sizeof path_bad, "/tmp/test_air_pgo_bad_%lu.aipgo", pid);
  FILE *fbad = fopen(path_bad, "wb");
  assert(fbad != NULL);
  unsigned char v1_rec[24 + 16 + 4 + 8 + 2] = {
    'A', 'I', 'P', 'G', 'O', '0', '0', '1',
    1, 0, 0, 0, /* version = 1 */
    1, 0, 0, 0, /* nfuncs = 1 */
    1, 0, 0, 0, 0, 0, 0, 0, /* total_execs = 1 */
    0, 0, 0, 0, 0, 0, 0, 0, /* cfg_hash = 0 */
    1, 0, 0, 0, /* nb = 1 */
    4, 0,       /* name_len = 4 */
    0, 0,       /* flags = 0 */
    'a', 'b', 'c', 'd',
    1, 0, 0, 0, 0, 0, 0, 0, /* raw_counts[0] */
    0, 0x80, /* branch_prob[0] */
  };
  assert(fwrite(v1_rec, 1, sizeof v1_rec, fbad) == sizeof v1_rec);
  fclose(fbad);
  AirPgoProfile bad_prof;
  air_pgo_profile_init(&bad_prof);
  assert(!air_pgo_profile_load(&bad_prof, path_bad));

  /* Corrupt v2 record with embedded NUL in function name must be rejected. */
  fbad = fopen(path_bad, "wb");
  assert(fbad != NULL);
  unsigned char bad_rec[AIR_PGO_HEADER_SIZE + 16 + 4 + 8 + 2] = {
    'A', 'I', 'P', 'G', 'O', '0', '0', '1',
    2, 0, 0, 0, /* version = 2 */
    1, 0, 0, 0, /* nfuncs = 1 */
    1, 0, 0, 0, 0, 0, 0, 0, /* total_execs = 1 */
    0, 0, 0, 0, 0, 0, 0, 0, /* build_id = 0 */
    0, 0, 0, 0, 0, 0, 0, 0, /* reserved = 0 */
    0, 0, 0, 0, 0, 0, 0, 0, /* cfg_hash = 0 */
    1, 0, 0, 0, /* nb = 1 */
    4, 0,       /* name_len = 4 */
    0, 0,       /* flags = 0 */
    'a', '\0', 'b', 'c', /* embedded NUL in name */
    1, 0, 0, 0, 0, 0, 0, 0, /* raw_counts[0] */
    0, 0x80, /* branch_prob[0] */
  };
  assert(fwrite(bad_rec, 1, sizeof bad_rec, fbad) == sizeof bad_rec);
  fclose(fbad);
  assert(!air_pgo_profile_load(&bad_prof, path_bad));
  air_pgo_profile_free(&bad_prof);
  remove(path_bad);

  remove(path1);
  remove(path2);
  air_pgo_profile_free(&prof);
  air_pgo_profile_free(&run2);
  air_pgo_profile_free(&loaded);
  air_pgo_profile_free(&empty);
}

/* A merged profile header must keep describing exactly the build its counts
 * came from: anonymous counts are not spliced into an identified file, and an
 * anonymous destination is not stamped with the incoming identity. */
static void test_pgo_merge_identity(void) {
  char path[256], path_anon[256];
#if defined(__linux__)
  snprintf(path, sizeof path, "/tmp/test_air_pgo_ident_%lu.aipgo", (unsigned long)getpid());
  snprintf(path_anon, sizeof path_anon, "/tmp/test_air_pgo_anon_%lu.aipgo", (unsigned long)getpid());
#else
  snprintf(path, sizeof path, "test_air_pgo_ident.aipgo");
  snprintf(path_anon, sizeof path_anon, "test_air_pgo_anon.aipgo");
#endif
  remove(path); remove(path_anon);
  const uint64_t c_a[2] = {5, 6}, c_b[2] = {1, 2}, c_c[2] = {7, 8};

  /* A fresh destination adopts the incoming identity. */
  AirPgoProfile id;
  air_pgo_profile_init(&id);
  air_pgo_profile_set_build_id(&id, 0xABCDu);
  assert(air_pgo_profile_add_ex(&id, "f", 0x11u, c_a, 2, NULL));
  assert(air_pgo_profile_merge_save(&id, path));

  /* Anonymous counts must not join an identified profile. */
  AirPgoProfile anon;
  air_pgo_profile_init(&anon);
  assert(air_pgo_profile_add(&anon, "f", c_b, 2));
  assert(!air_pgo_profile_merge_save(&anon, path));

  /* Nor may a different identity, as before. */
  AirPgoProfile other;
  air_pgo_profile_init(&other);
  air_pgo_profile_set_build_id(&other, 0xBEEFu);
  assert(air_pgo_profile_add_ex(&other, "f", 0x11u, c_c, 2, NULL));
  assert(!air_pgo_profile_merge_save(&other, path));

  /* The rejected merges left the destination untouched. */
  AirPgoProfile loaded;
  air_pgo_profile_init(&loaded);
  assert(air_pgo_profile_load(&loaded, path));
  assert(air_pgo_profile_get_build_id(&loaded) == 0xABCDu);
  uint64_t got[2] = {0};
  assert(air_pgo_profile_find_ex(&loaded, "f", 0x11u, 2, got, NULL, NULL));
  assert(got[0] == 5 && got[1] == 6);

  /* Anonymous files still merge with each other. */
  assert(air_pgo_profile_merge_save(&anon, path_anon));
  AirPgoProfile anon2;
  air_pgo_profile_init(&anon2);
  assert(air_pgo_profile_add(&anon2, "f", c_b, 2));
  assert(air_pgo_profile_merge_save(&anon2, path_anon));
  AirPgoProfile anon_loaded;
  air_pgo_profile_init(&anon_loaded);
  assert(air_pgo_profile_load(&anon_loaded, path_anon));
  assert(air_pgo_profile_get_build_id(&anon_loaded) == 0u);
  assert(air_pgo_profile_find(&anon_loaded, "f", 2, got));
  assert(got[0] == 2 && got[1] == 4);

  air_pgo_profile_free(&id);
  air_pgo_profile_free(&anon);
  air_pgo_profile_free(&anon2);
  air_pgo_profile_free(&other);
  air_pgo_profile_free(&loaded);
  air_pgo_profile_free(&anon_loaded);
  remove(path); remove(path_anon);
}

static void test_pgo_derive_hints_and_attach(void) {
  /* Diamond CFG: b0 (JNZ -> b2) -> b1 (JMP b3) / b2 (NEXT b3) -> b3 (RET). */
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 2},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 3},
  };
  AirBlock b[] = {
    {.start = 0, .end = 1, .exit = AIR_JNZ, .result = 0, .target = 2},
    {.start = 1, .end = 2, .exit = AIR_JMP, .target = 3},
    {.start = 2, .end = 3, .exit = AIR_NEXT},
    {.start = 3, .end = 4, .exit = AIR_RET, .result = 3},
  };
  uint8_t abi[1] = {0};
  AirFunction f = {
    .v = v, .nv = AIR_ARRAY_COUNT(v),
    .block = b, .nb = AIR_ARRAY_COUNT(b),
    .argc = 1, .param_f64 = abi,
  };
  assert(air_valid(&f));

  /* 99% hot taken branch -> prob > 64000 */
  uint64_t hot_raw[4] = {1000, 10, 990, 1000};
  AirPgoHints hints = {0};
  assert(air_pgo_derive_hints(&f, hot_raw, 4, &hints));
  assert(hints.nb == 4);
  assert(hints.block_counts[0] == 1000 && hints.block_counts[1] == 10 &&
         hints.block_counts[2] == 990 && hints.block_counts[3] == 1000);
  assert(hints.branch_prob[0] > 64000u);
  assert(hints.branch_prob[1] == AIR_PGO_PROB_NEUTRAL);
  air_pgo_hints_free(&hints);

  /* 1% cold taken branch -> prob < 1000 */
  uint64_t cold_raw[4] = {1000, 990, 10, 1000};
  assert(air_pgo_derive_hints(&f, cold_raw, 4, &hints));
  assert(hints.branch_prob[0] < 1000u);
  air_pgo_hints_free(&hints);

  /* Zero counts -> clean neutral fallback */
  uint64_t zero_raw[4] = {0, 0, 0, 0};
  assert(air_pgo_derive_hints(&f, zero_raw, 4, &hints));
  assert(hints.branch_prob[0] == AIR_PGO_PROB_NEUTRAL);
  air_pgo_hints_free(&hints);

  /* Saturation beyond UINT32_MAX */
  uint64_t huge_raw[4] = {UINT64_MAX, 1, UINT64_MAX - 1u, UINT64_MAX};
  assert(air_pgo_derive_hints(&f, huge_raw, 4, &hints));
  assert(hints.block_counts[0] == UINT32_MAX);
  assert(hints.block_counts[1] == 1u);
  assert(hints.branch_prob[0] > 65000u);
  air_pgo_hints_free(&hints);

  /* Profile attach: exact cfg_hash match, cfg_hash==0 wildcard, and mismatch reject */
  AirPgoProfile prof;
  air_pgo_profile_init(&prof);
  assert(air_pgo_profile_add(&prof, "diamond", hot_raw, 4));
  assert(air_pgo_attach(&f, &prof, "diamond", &hints));
  assert(f.block_counts == hints.block_counts);
  assert(f.branch_prob == hints.branch_prob);
  assert(air_pgo_branch_biased(&f, 0) == 1);
  f.block_counts = NULL;
  f.branch_prob = NULL;
  air_pgo_hints_free(&hints);

  /* Non-zero mismatched fingerprint must NOT attach via wildcard fallback. */
  uint64_t f_fp = air_pgo_fn_fingerprint(&f, "other", 0);
  assert(air_pgo_profile_add_ex(&prof, "other", f_fp ^ 0x1234u, hot_raw, 4, NULL));
  assert(!air_pgo_attach(&f, &prof, "other", &hints));
  assert(f.block_counts == NULL && f.branch_prob == NULL);
  assert(air_pgo_profile_add_ex(&prof, "other", f_fp, hot_raw, 4, NULL));
  assert(air_pgo_attach(&f, &prof, "other", &hints));
  f.block_counts = NULL;
  f.branch_prob = NULL;
  air_pgo_hints_free(&hints);

  /* nblocks > AIR_MAX_BLOCKS rejected cleanly */
  assert(!air_pgo_profile_add(&prof, "too_big", hot_raw, AIR_MAX_BLOCKS + 1u));
  air_pgo_profile_free(&prof);
}

/* A CFG hash used as a profile key must distinguish exits that the block
 * struct encodes outside target/fallthrough (RET vs JMPI vs SWITCH) and the
 * switch case/default topology. */
static void test_pgo_cfg_hash_exits(void) {
  AirValue v[2] = {{.op = AIR_ARG, .type = AIR_I64, .imm = 0},
                   {.op = AIR_ARG, .type = AIR_I64, .imm = 0}};
  AirBlock ret = {.start = 0, .end = 2, .exit = AIR_RET, .result = 0};
  AirBlock jmpi = {.start = 0, .end = 2, .exit = AIR_JMPI, .result = 0};
  AirSwitch sw_a = {.start = 0, .count = 1, .default_block = 0};
  AirSwitch sw_b = {.start = 0, .count = 1, .default_block = 1};
  AirSwitchCase cases_a[1] = {{.key = 7, .block = 0, .span = 0}};
  AirSwitchCase cases_c[1] = {{.key = 7, .block = 1, .span = 0}};
  AirBlock sw = {.start = 0, .end = 2, .exit = AIR_SWITCH, .target = 0};
  AirFunction f_ret = {.v = v, .nv = 2, .block = &ret, .nb = 1};
  AirFunction f_jmpi = {.v = v, .nv = 2, .block = &jmpi, .nb = 1};
  AirFunction f_sw = {.v = v, .nv = 2, .block = &sw, .nb = 1,
                      .switches = &sw_a, .nswitches = 1,
                      .switch_cases = cases_a, .nswitch_cases = 1};
  AirFunction f_sw_b = {.v = v, .nv = 2, .block = &sw, .nb = 1,
                        .switches = &sw_b, .nswitches = 1,
                        .switch_cases = cases_a, .nswitch_cases = 1};
  AirFunction f_sw_c = {.v = v, .nv = 2, .block = &sw, .nb = 1,
                        .switches = &sw_a, .nswitches = 1,
                        .switch_cases = cases_c, .nswitch_cases = 1};
  uint64_t h_ret = air_pgo_cfg_hash(&f_ret);
  uint64_t h_jmpi = air_pgo_cfg_hash(&f_jmpi);
  uint64_t h_sw = air_pgo_cfg_hash(&f_sw);
  assert(h_ret != h_jmpi && h_ret != h_sw && h_jmpi != h_sw);
  assert(h_sw != air_pgo_cfg_hash(&f_sw_b));           /* default edge */
  assert(h_sw != air_pgo_cfg_hash(&f_sw_c));           /* case edge */
  assert(h_ret == air_pgo_cfg_hash(&f_ret));           /* deterministic */
}

/* 4-block diamond whose only source-dependent constant is v[1].imm.
 * Changing it leaves the CFG topology (and thus air_pgo_cfg_hash) identical. */
static AirFunction make_diamond_fn(AirValue v[4], AirBlock b[4], uint8_t abi[1],
                                   uint64_t imm1) {
  v[0] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  v[1] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = imm1};
  v[2] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 2};
  v[3] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 3};
  b[0] = (AirBlock){.start = 0, .end = 1, .exit = AIR_JNZ, .result = 0, .target = 2};
  b[1] = (AirBlock){.start = 1, .end = 2, .exit = AIR_JMP, .target = 3};
  b[2] = (AirBlock){.start = 2, .end = 3, .exit = AIR_NEXT};
  b[3] = (AirBlock){.start = 3, .end = 4, .exit = AIR_RET, .result = 3};
  *abi = 0;
  return (AirFunction){
      .v = v, .nv = 4, .block = b, .nb = 4, .argc = 1, .param_f64 = abi};
}

/* Train on one source, then refuse the profile for a changed source (same CFG)
 * and for a different build identity; verify the matching profile still works. */
static void test_pgo_stale_profile_rejected(void) {
  AirValue v[4];
  AirBlock b[4];
  uint8_t abi[1];
  AirFunction f = make_diamond_fn(v, b, abi, 1);
  assert(air_valid(&f));

  /* Independent FNV-1a golden for null function, empty name, build 0:
   * revision 1 used native AirOp ordinal ordering before word unification. */
  assert(air_pgo_fn_fingerprint(NULL,NULL,0)==UINT64_C(0xac33e7cd1c386232));
  assert(air_pgo_fn_fingerprint(NULL,NULL,0)!=UINT64_C(0x372a54b57ba1db77));
  assert(air_pgo_fn_fingerprint(NULL,NULL,0)!=UINT64_C(0x992e29255577aaf5));

  const uint64_t build_id = air_pgo_build_id(0x1234u);
  const uint64_t fp = air_pgo_fn_fingerprint(&f, "train_me", build_id);
  assert(fp != 0u);
  assert(air_pgo_fn_fingerprint(&f, "other_name", build_id) != fp);
  assert(air_pgo_fn_fingerprint(&f, "train_me", build_id ^ 1u) != fp);

  AirPgoProfile prof;
  air_pgo_profile_init(&prof);
  air_pgo_profile_set_build_id(&prof, build_id);
  const uint64_t raw[4] = {1000, 10, 990, 1000};
  assert(air_pgo_profile_add_ex(&prof, "train_me", fp, raw, 4, NULL));

  AirPgoHints hints = {0};
  assert(air_pgo_attach(&f, &prof, "train_me", &hints));
  assert(hints.block_counts[0] == 1000u);
  f.block_counts = NULL;
  f.branch_prob = NULL;
  air_pgo_hints_free(&hints);

  /* Source change: one constant differs, topology is byte-for-byte identical. */
  AirValue v2[4];
  AirBlock b2[4];
  uint8_t abi2[1];
  AirFunction f_changed = make_diamond_fn(v2, b2, abi2, 7);
  assert(air_valid(&f_changed));
  assert(air_pgo_cfg_hash(&f_changed) == air_pgo_cfg_hash(&f));
  assert(air_pgo_fn_fingerprint(&f_changed, "train_me", build_id) != fp);
  hints = (AirPgoHints){0};
  assert(!air_pgo_attach(&f_changed, &prof, "train_me", &hints));
  assert(f_changed.block_counts == NULL && f_changed.branch_prob == NULL);

  /* Per-function attribution: same name/nblocks, distinct fingerprints. */
  const uint64_t dup_a[2] = {1, 2}, dup_b[2] = {3, 4};
  assert(air_pgo_profile_add_ex(&prof, "dup", fp ^ 0xAAu, dup_a, 2, NULL));
  assert(air_pgo_profile_add_ex(&prof, "dup", fp ^ 0xBBu, dup_b, 2, NULL));
  uint64_t got[2] = {0};
  assert(air_pgo_profile_find_ex(&prof, "dup", fp ^ 0xAAu, 2, got, NULL, NULL));
  assert(got[0] == 1u && got[1] == 2u);
  assert(air_pgo_profile_find_ex(&prof, "dup", fp ^ 0xBBu, 2, got, NULL, NULL));
  assert(got[0] == 3u && got[1] == 4u);

  /* Round-trip preserves the build id; a session with a different identity
   * rejects the profile instead of silently applying it. */
  char path[256];
#if defined(__linux__)
  snprintf(path, sizeof path, "/tmp/test_air_pgo_stale_%lu.aipgo",
           (unsigned long)getpid());
#else
  snprintf(path, sizeof path, "test_air_pgo_stale.aipgo");
#endif
  remove(path);
  assert(air_pgo_profile_merge_save(&prof, path));

  AirPgoProfile loaded;
  air_pgo_profile_init(&loaded);
  assert(air_pgo_profile_load(&loaded, path));
  assert(air_pgo_profile_get_build_id(&loaded) == build_id);
  air_pgo_profile_free(&loaded);

  AirPgoSession sess;
  air_pgo_session_init(&sess, NULL, 1024u);
  air_pgo_session_set_build_id(&sess, build_id ^ 0x55u);
  assert(air_pgo_session_set_use_path(&sess, path));
  assert(air_pgo_session_use_profile(&sess) != NULL); /* file itself is valid */
  hints = (AirPgoHints){0};
  assert(!air_pgo_session_attach(&sess, &f, "train_me", &hints));
  assert(f.block_counts == NULL && f.branch_prob == NULL);

  air_pgo_session_set_build_id(&sess, build_id);
  assert(air_pgo_session_attach(&sess, &f, "train_me", &hints));
  assert(hints.block_counts[0] == 1000u);
  f.block_counts = NULL;
  f.branch_prob = NULL;
  air_pgo_hints_free(&hints);
  air_pgo_session_free(&sess);

  /* Merging a profile from another build into the same path is refused and
   * leaves the original file intact. */
  AirPgoProfile other;
  air_pgo_profile_init(&other);
  air_pgo_profile_set_build_id(&other, build_id ^ 0x99u);
  const uint64_t one[1] = {1};
  assert(air_pgo_profile_add_ex(&other, "train_me", fp, one, 1, NULL));
  assert(!air_pgo_profile_merge_save(&other, path));
  AirPgoProfile verify;
  air_pgo_profile_init(&verify);
  assert(air_pgo_profile_load(&verify, path));
  assert(air_pgo_profile_get_build_id(&verify) == build_id);
  air_pgo_profile_free(&verify);

  air_pgo_profile_free(&other);
  air_pgo_profile_free(&prof);
  remove(path);
  {
    char lock_path[288];
    snprintf(lock_path, sizeof lock_path, "%s.lock", path);
    remove(lock_path);
  }
}

static int64_t pgo_test_callee(int64_t x) {
  return x * 2 + 1;
}

typedef struct {
  uint64_t *counters;
  unsigned max_blocks;
  int fail_at_block;
} TestCbPgoCtx;

static unsigned test_emit_cb_counter_ptr(void *ctx, AirFunction *f,
                                         unsigned block_idx) {
  TestCbPgoCtx *c = (TestCbPgoCtx *)ctx;
  if (c->fail_at_block >= 0 && block_idx == (unsigned)c->fail_at_block)
    return UINT32_MAX;
  assert(block_idx < c->max_blocks);
  /* Emit two values inside the callback (addr + 0) to verify multi-value
   * emission and dynamic buffer growth work cleanly inside callbacks. */
  unsigned base = air_pgo_emit_value(f, (AirValue){
      .op = AIR_IMM, .type = AIR_U64,
      .imm = (uint64_t)(uintptr_t)&c->counters[block_idx],
  });
  unsigned zero = air_pgo_emit_value(f, (AirValue){
      .op = AIR_IMM, .type = AIR_U64, .imm = 0,
  });
  return air_pgo_emit_value(f, (AirValue){
      .op = AIR_ADD, .type = AIR_U64, .a = base, .b = zero,
  });
}

static void build_branch_loop_call_fn(AirFunction *f) {
  /* int64_t fn(int64_t n, int64_t mode):
   *   b0: acc=0, i=0, n=arg0, mode=arg1 -> b1
   *   b1: if (i >= n) goto b5 else b2
   *   b2: if (mode != 0) goto b4 else b3
   *   b3 (cold/alt): tmp = pgo_test_callee(i); acc += tmp; i++; goto b1
   *   b4 (hot/main): acc += i * 3; i++; goto b1
   *   b5: return acc */
  AirValue v[64];
  unsigned nv = 0;

  unsigned b0_s = nv;
  unsigned z = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 0}; /* acc */
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 1}; /* i */
  unsigned a0 = nv; v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a0, .imm = 2}; /* n */
  unsigned a1 = nv; v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a1, .imm = 3}; /* mode */
  unsigned b0_e = nv;

  unsigned b1_s = nv;
  unsigned b1_i = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
  unsigned b1_n = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 2};
  unsigned b1_cmp = nv; v[nv++] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = b1_i, .b = b1_n, .aux = AIR_CC_SGE};
  unsigned b1_e = nv;

  unsigned b2_s = nv;
  unsigned b2_m = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 3};
  unsigned b2_e = nv;

  unsigned b3_s = nv;
  unsigned b3_i = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
  unsigned b3_fn = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(uintptr_t)pgo_test_callee};
  unsigned b3_call = nv; v[nv++] = (AirValue){.op = AIR_CALL, .type = AIR_I64, .a = b3_fn, .aux = 0};
  unsigned b3_acc = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned b3_nacc = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = b3_acc, .b = b3_call};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = b3_nacc, .imm = 0};
  unsigned b3_one = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1};
  unsigned b3_ni = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = b3_i, .b = b3_one};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = b3_ni, .imm = 1};
  unsigned b3_e = nv;

  unsigned b4_s = nv;
  unsigned b4_i = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
  unsigned b4_three = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 3};
  unsigned b4_prod = nv; v[nv++] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = b4_i, .b = b4_three};
  unsigned b4_acc = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned b4_nacc = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = b4_acc, .b = b4_prod};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = b4_nacc, .imm = 0};
  unsigned b4_one = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1};
  unsigned b4_ni = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = b4_i, .b = b4_one};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = b4_ni, .imm = 1};
  unsigned b4_e = nv;

  unsigned b5_s = nv;
  unsigned b5_ret = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned b5_e = nv;

  AirBlock blk[6] = {
    {.start = b0_s, .end = b0_e, .exit = AIR_NEXT},
    {.start = b1_s, .end = b1_e, .exit = AIR_JNZ, .result = b1_cmp, .target = 5},
    {.start = b2_s, .end = b2_e, .exit = AIR_JNZ, .result = b2_m, .target = 4},
    {.start = b3_s, .end = b3_e, .exit = AIR_JMP, .target = 1},
    {.start = b4_s, .end = b4_e, .exit = AIR_JMP, .target = 1},
    {.start = b5_s, .end = b5_e, .exit = AIR_RET, .result = b5_ret},
  };
  AirVar vars[4] = {
    {.type = AIR_I64, .uses = 6},
    {.type = AIR_I64, .uses = 8},
    {.type = AIR_I64, .uses = 2},
    {.type = AIR_I64, .uses = 2},
  };
  AirCall calls[1] = {{.arg_start = 0, .nargs = 1}};
  AirCallArg cargs[1] = {{.val = b3_i}};
  uint8_t abi[2] = {0, 0};

  memset(f, 0, sizeof *f);
  f->v = (AirValue *)malloc((size_t)nv * sizeof *f->v);
  f->nv = nv; f->vcap = nv;
  memcpy(f->v, v, (size_t)nv * sizeof *f->v);
  f->block = (AirBlock *)malloc(sizeof blk);
  f->nb = 6; f->bcap = 6;
  memcpy(f->block, blk, sizeof blk);
  f->vars = (AirVar *)malloc(sizeof vars);
  f->nvars = 4; f->varcap = 4;
  memcpy(f->vars, vars, sizeof vars);
  f->calls = (AirCall *)malloc(sizeof calls);
  f->ncalls = 1; f->callcap = 1;
  memcpy(f->calls, calls, sizeof calls);
  f->call_args = (AirCallArg *)malloc(sizeof cargs);
  f->ncall_args = 1; f->call_argcap = 1;
  memcpy(f->call_args, cargs, sizeof cargs);
  f->param_f64 = (uint8_t *)malloc(sizeof abi);
  f->argc = 2; f->param_cap = 2;
  memcpy(f->param_f64, abi, sizeof abi);
  assert(air_valid(f));
}

static void free_test_air_fn(AirFunction *f) {
  free(f->v);
  free(f->block);
  free(f->vars);
  free(f->calls);
  free(f->call_args);
  free(f->param_f64);
  memset(f, 0, sizeof *f);
}

#if defined(__linux__) && defined(__x86_64__)
/* PGO block layout: cold blocks are sunk out of line, hot fallthroughs stay
 * adjacent, execution is unchanged, and an unprofiled compile emits identical
 * bytes whether or not the layout machinery is present. */
static void test_pgo_block_layout(void) {
  AirFunction f;
  build_branch_loop_call_fn(&f);
  AirX64OptStats st = {0};
  f.x64_opt_stats = &st;
  /* Hot loop b1/b2/b4/b5, cold error/alt block b3 and the exit are kept warm. */
  uint32_t counts[6] = {100, 600, 500, 0, 500, 100};
  f.block_counts = counts;

  size_t sz = 0;
  void *mem = compile_x64_mmap(&f, &sz);
  assert(st.pgo_blocks_moved > 0);
  int64_t (*fn)(int64_t, int64_t);
  memcpy(&fn, &mem, sizeof fn);
  assert(fn(5, 1) == 30);
  assert(fn(8, 1) == 84);
  assert(!munmap(mem, sz));

  f.block_counts = NULL;
  AirX64OptStats st_static = {0};
  f.x64_opt_stats = &st_static;
  size_t sz_a = 0, sz_b = 0;
  void *mem_a = compile_x64_mmap(&f, &sz_a);
  void *mem_b = compile_x64_mmap(&f, &sz_b);
  assert(st_static.pgo_blocks_moved == 0);
  assert(sz_a == sz_b && memcmp(mem_a, mem_b, sz_a) == 0);
  int64_t (*fn_a)(int64_t, int64_t), (*fn_b)(int64_t, int64_t);
  memcpy(&fn_a, &mem_a, sizeof fn_a);
  memcpy(&fn_b, &mem_b, sizeof fn_b);
  assert(fn_a(5, 1) == 30 && fn_b(5, 1) == 30);
  assert(!munmap(mem_a, sz_a));
  assert(!munmap(mem_b, sz_b));
  free_test_air_fn(&f);
}

typedef struct {
  int64_t (*fn)(int64_t, int64_t);
  long iters;
} CounterThreadArg;

static void *counter_thread(void *p) {
  CounterThreadArg *a = (CounterThreadArg *)p;
  for (long i = 0; i < a->iters; i++)
    assert(a->fn(5, 1) == 30);
  return NULL;
}
#endif

static void test_pgo_instrument_direct_and_cb(void) {
  /* 1. Transactional failure leaves IR untouched */
  AirFunction f_fail;
  build_branch_loop_call_fn(&f_fail);
  unsigned orig_nv = f_fail.nv;
  uint64_t fail_ctrs[6] = {0};
  TestCbPgoCtx bad_ctx = {.counters = fail_ctrs, .max_blocks = 6, .fail_at_block = 2};
  assert(!air_pgo_instrument_cb(&f_fail, test_emit_cb_counter_ptr, &bad_ctx));
  assert(f_fail.nv == orig_nv && air_valid(&f_fail));
  free_test_air_fn(&f_fail);

  /* 2. Direct instrumentation */
  AirFunction f_dir;
  build_branch_loop_call_fn(&f_dir);
  uint64_t dir_ctrs[6] = {0};
  unsigned used = 0;
  assert(air_pgo_instrument_direct(&f_dir, dir_ctrs, 6, &used));
  assert(used == 6 && air_valid(&f_dir));

  /* 3. Callback instrumentation */
  AirFunction f_cb;
  build_branch_loop_call_fn(&f_cb);
  uint64_t cb_ctrs[6] = {0};
  TestCbPgoCtx good_ctx = {.counters = cb_ctrs, .max_blocks = 6, .fail_at_block = -1};
  assert(air_pgo_instrument_cb(&f_cb, test_emit_cb_counter_ptr, &good_ctx));
  assert(air_valid(&f_cb));

  AirTarget targets[] = {AIR_TARGET_X64_SYSV, AIR_TARGET_X64_WIN64,
                         AIR_TARGET_AARCH64, AIR_TARGET_RV64, AIR_TARGET_S390X};
  for (size_t ti = 0; ti < AIR_ARRAY_COUNT(targets); ti++) {
    AirMachineCode out1 = {0}, out2 = {0};
    assert(air_compile_copy(targets[ti], &f_dir, &out1));
    assert(air_compile_copy(targets[ti], &f_cb, &out2));
    assert(out1.size > 0 && out2.size > 0);
    air_machine_code_dispose(&out1);
    air_machine_code_dispose(&out2);
  }

#if defined(__linux__) && defined(__x86_64__)
  typedef int64_t (*TestFn)(int64_t, int64_t);
  size_t sz_dir = 0, sz_cb = 0;
  void *m_dir = compile_x64_mmap(&f_dir, &sz_dir);
  void *m_cb = compile_x64_mmap(&f_cb, &sz_cb);
  TestFn fn_dir, fn_cb;
  memcpy(&fn_dir, &m_dir, sizeof fn_dir);
  memcpy(&fn_cb, &m_cb, sizeof fn_cb);

  /* Call 9 times with mode=1 (b4: i*3) and 1 time with mode=0 (b3: callee(i)=2i+1). */
  for (int i = 0; i < 9; i++) {
    assert(fn_dir(5, 1) == 30);
    assert(fn_cb(5, 1) == 30);
  }
  assert(fn_dir(4, 0) == (1 + 3 + 5 + 7));
  assert(fn_cb(4, 0) == (1 + 3 + 5 + 7));

  /* Exact block counts:
   * b0 (entry): 10 calls
   * b1 (header): 9*(5+1) + 1*(4+1) = 59
   * b2 (branch): 9*5 + 1*4 = 49
   * b3 (mode==0): 4
   * b4 (mode!=0): 45
   * b5 (exit): 10 */
  const uint64_t expected[6] = {10, 59, 49, 4, 45, 10};
  for (unsigned k = 0; k < 6; k++) {
    assert(dir_ctrs[k] == expected[k]);
    assert(cb_ctrs[k] == expected[k]);
  }

  /* Concurrent counter updates are atomic: N threads x I calls must add
   * exactly N*I * {1,6,5,0,5,1}, never a lost update. */
  {
    enum { NTH = 4, ITERS = 20000 };
    uint64_t before[6];
    memcpy(before, dir_ctrs, sizeof before);
    pthread_t th[NTH];
    CounterThreadArg arg = {.fn = fn_dir, .iters = ITERS};
    for (int t = 0; t < NTH; t++) assert(pthread_create(&th[t], NULL, counter_thread, &arg) == 0);
    for (int t = 0; t < NTH; t++) assert(pthread_join(th[t], NULL) == 0);
    const uint64_t per_call[6] = {1, 6, 5, 0, 5, 1};
    for (unsigned k = 0; k < 6; k++)
      assert(dir_ctrs[k] - before[k] == (uint64_t)(NTH * ITERS) * per_call[k]);
  }

  AirPgoHints hints = {0};
  assert(air_pgo_derive_hints(&f_dir, dir_ctrs, 6, &hints));
  assert(hints.branch_prob[2] > 60000u); /* 45/49 = 91.8% */
  air_pgo_hints_free(&hints);

  assert(!munmap(m_dir, sz_dir));
  assert(!munmap(m_cb, sz_cb));
#endif

  free_test_air_fn(&f_dir);
  free_test_air_fn(&f_cb);
}

#if defined(__linux__)
typedef struct {
  AirPgoProfile *prof;
  const char *path;
  int stop;
} PgoConcurrentCtx;

static void *pgo_reader_thread(void *arg) {
  PgoConcurrentCtx *ctx = (PgoConcurrentCtx *)arg;
  for (int i = 0; i < 1500; i++) {
    uint64_t counts[3] = {0};
    uint16_t probs[3] = {0};
    int has_prob = 0;
    if (air_pgo_profile_find_ex(ctx->prof, "hot_fn", 0x12345678ULL, 3,
                                counts, probs, &has_prob)) {
      assert(counts[0] >= 1u);
      if (has_prob) assert(probs[0] == 50000u);
    }
    (void)air_pgo_profile_find(ctx->prof, "hot_fn", 3, counts);
  }
  return NULL;
}

static void *pgo_writer_thread(void *arg) {
  PgoConcurrentCtx *ctx = (PgoConcurrentCtx *)arg;
  const uint64_t inc[3] = {1, 2, 3};
  const uint16_t prob[3] = {50000u, AIR_PGO_PROB_NEUTRAL, AIR_PGO_PROB_NEUTRAL};
  for (int i = 0; i < 400; i++) {
    assert(air_pgo_profile_add_ex(ctx->prof, "hot_fn", 0x12345678ULL, inc, 3, prob));
    if ((i & 31) == 0)
      assert(air_pgo_profile_load(ctx->prof, ctx->path));
  }
  return NULL;
}

/* Concurrent merge_save from independent processes must not lose entries:
 * the advisory <profile>.lock serializes load-merge-rename across processes. */
static void test_pgo_cross_process_merge(void) {
  char path[256], lock_path[288];
  snprintf(path, sizeof path, "/tmp/test_air_pgo_xproc_%lu.aipgo",
           (unsigned long)getpid());
  snprintf(lock_path, sizeof lock_path, "%s.lock", path);
  remove(path);
  remove(lock_path);

  enum { NPROC = 6, NENT = 20, NB = 512 };
  uint64_t counts[NB];
  for (unsigned k = 0; k < NB; k++) counts[k] = 1;
  int start_pipe[2];
  assert(pipe(start_pipe) == 0);
  for (int p = 0; p < NPROC; p++) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      close(start_pipe[1]);
      char go;
      /* Synchronize the start so every child competes for the same file. */
      if (read(start_pipe[0], &go, 1) != 1) _exit(4);
      char name[64];
      for (int i = 0; i < NENT; i++) {
        /* One fresh entry per merge keeps the expected count exactly 1; a
         * lost cross-process update shows up as a missing entry. */
        AirPgoProfile prof;
        air_pgo_profile_init(&prof);
        snprintf(name, sizeof name, "proc%d_fn%d", p, i);
        if (!air_pgo_profile_add(&prof, name, counts, NB)) _exit(2);
        if (!air_pgo_profile_merge_save(&prof, path)) _exit(3);
        air_pgo_profile_free(&prof);
      }
      _exit(0);
    }
  }
  close(start_pipe[0]);
  char go[NPROC];
  memset(go, 1, sizeof go);
  assert(write(start_pipe[1], go, sizeof go) == (ssize_t)sizeof go);
  close(start_pipe[1]);
  for (int p = 0; p < NPROC; p++) {
    int st = 0;
    assert(waitpid(-1, &st, 0) > 0);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }

  AirPgoProfile loaded;
  air_pgo_profile_init(&loaded);
  assert(air_pgo_profile_load(&loaded, path));
  char name[64];
  for (int p = 0; p < NPROC; p++)
    for (int i = 0; i < NENT; i++) {
      snprintf(name, sizeof name, "proc%d_fn%d", p, i);
      uint64_t *got = (uint64_t *)calloc(NB, sizeof *got);
      assert(got);
      assert(air_pgo_profile_find(&loaded, name, NB, got));
      assert(got[0] == 1u && got[NB - 1] == 1u);
      free(got);
    }
  air_pgo_profile_free(&loaded);
  remove(path);
  remove(lock_path);
}

static void test_pgo_concurrent_find_load_add(void) {
  char path[256];
  snprintf(path, sizeof path, "/tmp/test_air_pgo_conc_%lu.aipgo", (unsigned long)getpid());
  remove(path);

  AirPgoProfile prof;
  air_pgo_profile_init(&prof);
  const uint64_t seed_cnt[3] = {10, 20, 30};
  const uint16_t seed_prob[3] = {50000u, AIR_PGO_PROB_NEUTRAL, AIR_PGO_PROB_NEUTRAL};
  assert(air_pgo_profile_add_ex(&prof, "hot_fn", 0x12345678ULL, seed_cnt, 3, seed_prob));
  assert(air_pgo_profile_merge_save(&prof, path));

  PgoConcurrentCtx ctx = {.prof = &prof, .path = path, .stop = 0};
  pthread_t readers[4], writers[2];
  for (int i = 0; i < 4; i++)
    assert(pthread_create(&readers[i], NULL, pgo_reader_thread, &ctx) == 0);
  for (int i = 0; i < 2; i++)
    assert(pthread_create(&writers[i], NULL, pgo_writer_thread, &ctx) == 0);
  for (int i = 0; i < 4; i++) assert(pthread_join(readers[i], NULL) == 0);
  for (int i = 0; i < 2; i++) assert(pthread_join(writers[i], NULL) == 0);

  uint64_t final_cnt[3] = {0};
  uint16_t final_prob[3] = {0};
  int has_prob = 0;
  assert(air_pgo_profile_find_ex(&prof, "hot_fn", 0x12345678ULL, 3,
                                 final_cnt, final_prob, &has_prob));
  assert(final_cnt[0] >= 10u && has_prob && final_prob[0] == 50000u);

  air_pgo_profile_free(&prof);
  remove(path);
}
#endif

int main(void) {
  test_pgo_helpers();
  test_pgo_regalloc_and_frame_weights();
  test_f64_inline_and_pgo();
  test_wasm_runtime_profile();
  test_pgo_profile_container_and_merge();
  test_pgo_merge_identity();
  test_pgo_derive_hints_and_attach();
  test_pgo_stale_profile_rejected();
  test_pgo_cfg_hash_exits();
  test_pgo_instrument_direct_and_cb();
#if defined(__linux__) && defined(__x86_64__)
  test_pgo_block_layout();
#endif
#if defined(__linux__)
  test_pgo_cross_process_merge();
  test_pgo_concurrent_find_load_add();
#endif
  return 0;
}
