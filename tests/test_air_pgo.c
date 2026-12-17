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
#include "air/risc64_layout.h"
#include "air/x64_frame_promotion.h"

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

int main(void) {
  test_pgo_helpers();
  test_pgo_regalloc_and_frame_weights();
  test_f64_inline_and_pgo();
  test_wasm_runtime_profile();
  return 0;
}
