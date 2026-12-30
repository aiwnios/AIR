/* Explicit 2-target AIR_JNZ(cond, yes, no) regression and integration tests.
 *
 * Covers:
 *   1. Non-adjacent target_false across x64 SysV JIT, scalar interpreter,
 *      bytecode VM, AIRBC v1.2 rejection/acceptance, LLVM IR emission, and
 *      AArch64/RV64/s390x/Wasm32/Wasm64/E2K code generation.
 *   2. target_false == 0 loop reentry (preserving incoming argument registers).
 *   3. False-edge backedge through CFG analysis, SCCP, optimize, renumber,
 *      interpreter, bytecode VM, LLVM IR, and x64 JIT.
 *   4. AIR text parser 3-arg `jnz cond yes no` + legacy 2-arg roundtrip.
 *   5. CFG jump threading, block compaction, and constant folding of explicit
 *      target_false branches.
 *   6. C23 frontend trampoline elimination check (when airc23-fe path is passed).
 */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/bc_vm.h"
#include "air/block_cfg.h"
#include "air/block_ir.h"
#include "air/block_renumber.h"
#include "air/block_sccp.h"
#include "air/bytecode.h"
#include "air/interpret.h"
#include "air/llvm_emit.h"
#include "air/text.h"

#if defined(__unix__)
#include <unistd.h>
#endif

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
static uint64_t jit1(AirFunction *f, uint64_t a0) {
  AirMachineCode mc = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, f, &mc));
  assert(mc.size > 0);
  void *p = mmap(NULL, mc.size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, mc.bytes, mc.size);
  assert(!mprotect(p, mc.size, PROT_READ | PROT_EXEC));
  uint64_t (*fn)(uint64_t) = p;
  uint64_t r = fn(a0);
  assert(!munmap(p, mc.size));
  air_machine_code_dispose(&mc);
  return r;
}

static uint64_t jit2(AirFunction *f, uint64_t a0, uint64_t a1) {
  AirMachineCode mc = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, f, &mc));
  assert(mc.size > 0);
  void *p = mmap(NULL, mc.size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, mc.bytes, mc.size);
  assert(!mprotect(p, mc.size, PROT_READ | PROT_EXEC));
  uint64_t (*fn)(uint64_t, uint64_t) = p;
  uint64_t r = fn(a0, a1);
  assert(!munmap(p, mc.size));
  air_machine_code_dispose(&mc);
  return r;
}
#endif

static uint64_t interp1(const AirFunction *f, uint64_t a0) {
  uint64_t out = 0;
  AirInterpretStatus s = air_interpret_scalar(f, &a0, 1, 10000, &out);
  assert(s == AIR_INTERPRET_OK);
  return out;
}

static uint64_t vm1(const AirFunction *f, uint64_t a0) {
  AirVmConfig cfg = {0};
  cfg.mode = AIR_VM_MODE_INTERPRET;
  AirInterpretStatus err = AIR_INTERPRET_OK;
  AirBcVm *vm = air_vm_create(&cfg, &err);
  assert(vm && err == AIR_INTERPRET_OK);
  AirType arg_t = AIR_I64;
  unsigned idx = 0;
  assert(air_vm_add_function(vm, f, "fn", &arg_t, AIR_I64, &idx) == AIR_INTERPRET_OK);
  uint64_t out = 0;
  assert(air_vm_exec(vm, idx, &a0, 1, 10000, &out, NULL) == AIR_INTERPRET_OK);
  air_vm_free(vm);
  return out;
}

static void check_all_targets_compile(const AirFunction *f) {
  static const AirTarget targets[] = {
    AIR_TARGET_X64_SYSV,
    AIR_TARGET_X64_WIN64,
    AIR_TARGET_AARCH64,
    AIR_TARGET_RV64,
    AIR_TARGET_S390X,
    AIR_TARGET_WASM32,
    AIR_TARGET_WASM64,
#if defined(AIR_ENABLE_E2K_BACKEND) && AIR_ENABLE_E2K_BACKEND
    AIR_TARGET_E2K,
#endif
  };
  for (size_t t = 0; t < sizeof targets / sizeof *targets; t++) {
    AirMachineCode mc = {0};
    int ok = air_compile_copy(targets[t], f, &mc);
    if (!ok) {
      fprintf(stderr, "compile failed for target %d\n", (int)targets[t]);
    }
    assert(ok && mc.size > 0);
    air_machine_code_dispose(&mc);
  }
}

/* 1. Explicit non-adjacent target_false (both forward skip and inverted-next). */
static void test_non_adjacent_false_targets(void) {
  /* Case A: b0 -> true=b3, false=b2 (skipping b1). */
  AirValue v[10] = {
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},                          /* 0 (b0) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=10},                         /* 1 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=0, .b=1, .aux=AIR_CC_SGT},   /* 2 */
    {.op=AIR_IMM, .type=AIR_I64, .imm=999},                        /* 3 (b1, dead) */
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},                          /* 4 (b2, false) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=100},                        /* 5 */
    {.op=AIR_ADD, .type=AIR_I64, .a=4, .b=5},                      /* 6 */
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},                          /* 7 (b3, true) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=200},                        /* 8 */
    {.op=AIR_ADD, .type=AIR_I64, .a=7, .b=8},                      /* 9 */
  };
  AirBlock b[4] = {
    {.start=0, .end=3},
    {.start=3, .end=4, .exit=AIR_RET, .result=3},
    {.start=4, .end=7, .exit=AIR_RET, .result=6},
    {.start=7, .end=10, .exit=AIR_RET, .result=9},
  };
  air_block_set_jnz(&b[0], 2, 3, 2);
  uint8_t abi[1] = {0};
  AirFunction f = {.v=v, .nv=10, .block=b, .nb=4, .argc=1, .param_f64=abi};
  assert(air_valid(&f));
  assert(air_jnz_false(&b[0], 0) == 2);

  /* AIRBC v1.2 rejects non-adjacent target_false cleanly. */
  AirBytecodeBuffer bc = {0};
  AirBytecodeError bce = {0};
  assert(air_bytecode_encode(&f, &bc, &bce) == AIR_BYTECODE_UNSUPPORTED);
  air_bytecode_buffer_dispose(&bc);

  /* LLVM IR emits explicit target_false label %b2. */
  AirLlvmOptions lopts;
  air_llvm_options_init(&lopts);
  lopts.fn_name = "jnz_non_adj";
  char *ir = NULL;
  size_t ir_len = 0;
  assert(!air_emit_llvm_fn_str(&ir, &ir_len, &f, &lopts, NULL));
  assert(ir && strstr(ir, "br i1 %jc0, label %b3, label %b2") != NULL);
  free(ir);

  /* All native/Wasm backends compile cleanly. */
  check_all_targets_compile(&f);

  const int64_t xs[] = {-5, 0, 10, 11, 42};
  for (size_t i = 0; i < sizeof xs / sizeof *xs; i++) {
    uint64_t x = (uint64_t)xs[i];
    uint64_t want = xs[i] > 10 ? x + 200 : x + 100;
    assert(interp1(&f, x) == want);
    assert(vm1(&f, x) == want);
#if defined(__linux__) && defined(__x86_64__)
    assert(jit1(&f, x) == want);
#endif
  }

  /* Case B: b0 -> true=b1 (physically next -> x64 inverts condition!), false=b2. */
  AirBlock b2[3] = {
    {.start=0, .end=3},
    {.start=7, .end=10, .exit=AIR_RET, .result=9},
    {.start=4, .end=7, .exit=AIR_RET, .result=6},
  };
  /* Remap values into block order [0..3), [3..6), [6..9) for valid layout. */
  AirValue v2[9] = {
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},                          /* 0 (b0) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=10},                         /* 1 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=0, .b=1, .aux=AIR_CC_SGT},   /* 2 */
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},                          /* 3 (b1, true) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=200},                        /* 4 */
    {.op=AIR_ADD, .type=AIR_I64, .a=3, .b=4},                      /* 5 */
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},                          /* 6 (b2, false) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=100},                        /* 7 */
    {.op=AIR_ADD, .type=AIR_I64, .a=6, .b=7},                      /* 8 */
  };
  b2[0] = (AirBlock){.start=0, .end=3};
  b2[1] = (AirBlock){.start=3, .end=6, .exit=AIR_RET, .result=5};
  b2[2] = (AirBlock){.start=6, .end=9, .exit=AIR_RET, .result=8};
  air_block_set_jnz(&b2[0], 2, 1, 2);
  AirFunction f2 = {.v=v2, .nv=9, .block=b2, .nb=3, .argc=1, .param_f64=abi};
  assert(air_valid(&f2));
  check_all_targets_compile(&f2);
  for (size_t i = 0; i < sizeof xs / sizeof *xs; i++) {
    uint64_t x = (uint64_t)xs[i];
    uint64_t want = xs[i] > 10 ? x + 200 : x + 100;
    assert(interp1(&f2, x) == want);
    assert(vm1(&f2, x) == want);
#if defined(__linux__) && defined(__x86_64__)
    assert(jit1(&f2, x) == want);
#endif
  }

  /* Adjacent explicit target_false == k + 1 IS accepted by AIRBC v1.2. */
  air_block_set_jnz(&b2[0], 2, 2, 1);
  assert(air_bytecode_encode(&f2, &bc, &bce) == AIR_BYTECODE_OK && bc.size > 0);
  air_bytecode_buffer_dispose(&bc);
}

/* 2. target_false == 0 loop reentry preserving incoming argument registers. */
static void test_target_false_entry_reentry(void) {
  /* fn(uint64_t *state, uint64_t step):
   *   b0: acc = state[0] + step; state[0] = acc; v0 = acc;
   *       cnt = state[1] - 1; state[1] = cnt;
   *       jnz (cnt == 0), b1, b0   <-- false edge re-enters entry block 0!
   *   b1: ret v0 */
  AirValue v[15] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},                          /* 0: state */
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},                          /* 1: step */
    {.op=AIR_LOAD, .type=AIR_U64, .a=0, .aux=8},                   /* 2: state[0] */
    {.op=AIR_ADD, .type=AIR_U64, .a=2, .b=1},                      /* 3: acc */
    {.op=AIR_STORE, .type=AIR_U64, .a=0, .b=3, .aux=8},            /* 4: state[0]=acc */
    {.op=AIR_VSET, .type=AIR_U64, .a=3, .imm=0},                   /* 5: v0=acc */
    {.op=AIR_IMM, .type=AIR_U64, .imm=8},                          /* 6 */
    {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=6},                      /* 7: &state[1] */
    {.op=AIR_LOAD, .type=AIR_U64, .a=7, .aux=8},                   /* 8: cnt */
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},                          /* 9 */
    {.op=AIR_SUB, .type=AIR_U64, .a=8, .b=9},                      /* 10: cnt-1 */
    {.op=AIR_STORE, .type=AIR_U64, .a=7, .b=10, .aux=8},           /* 11: state[1]=cnt-1 */
    {.op=AIR_IMM, .type=AIR_U64, .imm=0},                          /* 12 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=10, .b=12, .aux=AIR_CC_EQ},  /* 13: cnt==0 */
    {.op=AIR_VGET, .type=AIR_U64, .imm=0},                         /* 14 (b1): v0 */
  };
  AirVar vars[1] = {{.type=AIR_U64, .uses=2}};
  AirBlock b[2] = {
    {.start=0, .end=14},
    {.start=14, .end=15, .exit=AIR_RET, .result=14},
  };
  air_block_set_jnz(&b[0], 13, 1, 0);
  uint8_t abi[2] = {0, 0};
  AirFunction f = {.v=v, .nv=15, .block=b, .nb=2, .vars=vars, .nvars=1,
                   .argc=2, .param_f64=abi};
  assert(air_valid(&f));
  assert(air_block_targets_entry(&b[0], 0));
  assert(air_block_has_backedge(&b[0], 0));

  AirCfg cfg;
  assert(air_cfg_analyze(&f, &cfg));
  assert((cfg.headers & air_cfg_bit(0)) != 0);

  check_all_targets_compile(&f);

#if defined(__linux__) && defined(__x86_64__)
  uint64_t state[2] = {10, 7};
  uint64_t r = jit2(&f, (uint64_t)(uintptr_t)state, 13);
  assert(r == 10 + 7 * 13 && state[0] == r && state[1] == 0);
  state[0] = 3; state[1] = 1;
  r = jit2(&f, (uint64_t)(uintptr_t)state, 99);
  assert(r == 102 && state[0] == 102 && state[1] == 0);
#endif

  /* Also verify via AirBcVm guest memory. */
  AirVmConfig vcfg = {0};
  vcfg.mode = AIR_VM_MODE_INTERPRET;
  AirInterpretStatus err = AIR_INTERPRET_OK;
  AirBcVm *vm = air_vm_create(&vcfg, &err);
  assert(vm && err == AIR_INTERPRET_OK);
  AirType arg_ts[2] = {AIR_U64, AIR_U64};
  unsigned fidx = 0;
  assert(air_vm_add_function(vm, &f, "reentry", arg_ts, AIR_U64, &fidx) == AIR_INTERPRET_OK);
  uint64_t gstate[2] = {5, 9};
  uint64_t gaddr = 0;
  assert(air_vm_add_data(vm, gstate, sizeof gstate, 8, NULL, &gaddr) == AIR_INTERPRET_OK);
  uint64_t vargs[2] = {gaddr, 11};
  uint64_t vout = 0;
  assert(air_vm_exec(vm, fidx, vargs, 2, 10000, &vout, NULL) == AIR_INTERPRET_OK);
  assert(vout == 5 + 9 * 11);
  air_vm_free(vm);
}

/* 3. False-edge backedge (non-entry loop header) through CFG, SCCP, optimize, renumber. */
static void test_false_edge_backedge_and_opts(void) {
  /* sum(1..n) with b1: jnz (i == 0), exit=b2, backedge=b1 */
  static const AirValue init_v[14] = {
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},                          /* 0 (b0) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=0},                          /* 1 */
    {.op=AIR_VSET, .type=AIR_I64, .a=1, .imm=0},                   /* 2: sum=0 */
    {.op=AIR_VSET, .type=AIR_I64, .a=0, .imm=1},                   /* 3: i=n */
    {.op=AIR_VGET, .type=AIR_I64, .imm=0},                         /* 4 (b1): sum */
    {.op=AIR_VGET, .type=AIR_I64, .imm=1},                         /* 5: i */
    {.op=AIR_ADD, .type=AIR_I64, .a=4, .b=5},                      /* 6: sum+i */
    {.op=AIR_VSET, .type=AIR_I64, .a=6, .imm=0},                   /* 7 */
    {.op=AIR_IMM, .type=AIR_I64, .imm=1},                          /* 8 */
    {.op=AIR_SUB, .type=AIR_I64, .a=5, .b=8},                      /* 9: i-1 */
    {.op=AIR_VSET, .type=AIR_I64, .a=9, .imm=1},                   /* 10 */
    {.op=AIR_IMM, .type=AIR_I64, .imm=0},                          /* 11 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=9, .b=11, .aux=AIR_CC_EQ},   /* 12: i-1==0 */
    {.op=AIR_VGET, .type=AIR_I64, .imm=0},                         /* 13 (b2): sum */
  };
  AirValue v[14];
  memcpy(v, init_v, sizeof v);
  AirVar vars[2] = {{.type=AIR_I64, .uses=4}, {.type=AIR_I64, .uses=4}};
  AirBlock b[3] = {
    {.start=0, .end=4, .exit=AIR_NEXT},
    {.start=4, .end=13},
    {.start=13, .end=14, .exit=AIR_RET, .result=13},
  };
  air_block_set_jnz(&b[1], 12, 2, 1);
  uint8_t abi[1] = {0};
  AirFunction f = {.v=v, .nv=14, .block=b, .nb=3, .vars=vars, .nvars=2,
                   .argc=1, .param_f64=abi};
  assert(air_valid(&f));
  assert(air_block_has_backedge(&b[1], 1));

  AirCfg cfg;
  assert(air_cfg_analyze(&f, &cfg));
  assert((cfg.headers & air_cfg_bit(1)) != 0);
  assert(cfg.members[1] == air_cfg_bit(1));

  /* Verify SCCP does not mis-fold the false-edge loop. */
  (void)air_sccp(&f);
  assert(air_valid(&f));

  /* Verify optimize + renumber preserve exact semantics with zero trampolines. */
  AirAllocation alloc = {0};
  assert(air_optimize(&f, &alloc) && air_valid(&f));
  free(alloc.last); free(alloc.reg); free(alloc.spill);
  free(alloc.var_reg); free(alloc.var_slot);
  assert(air_renumber_blocks_postorder(&f) == 1 && air_valid(&f));
  assert(f.nb == 3);

  check_all_targets_compile(&f);

  for (uint64_t n = 1; n <= 20; n++) {
    uint64_t want = n * (n + 1) / 2;
    assert(interp1(&f, n) == want);
    assert(vm1(&f, n) == want);
#if defined(__linux__) && defined(__x86_64__)
    assert(jit1(&f, n) == want);
#endif
  }
}

/* 4. Text parser 3-argument `jnz cond yes no` + legacy 2-argument roundtrip. */
static void test_text_roundtrip(void) {
  static const char src_explicit[] =
    "air 3\n"
    "fn sum_backedge i64 i64\n"
    "slot i64\n"
    "slot i64\n"
    "block 0\n"
    "0 = arg i64 0 0 0 0 0\n"
    "1 = imm i64 0 0 0 0 0\n"
    "2 = vset i64 1 0 0 0 0\n"
    "3 = vset i64 0 0 0 0 1\n"
    "next\n"
    "block 1\n"
    "4 = vget i64 0 0 0 0 0\n"
    "5 = vget i64 0 0 0 0 1\n"
    "6 = add i64 4 5 0 0 0\n"
    "7 = vset i64 6 0 0 0 0\n"
    "8 = imm i64 0 0 0 0 1\n"
    "9 = sub i64 5 8 0 0 0\n"
    "10 = vset i64 9 0 0 0 1\n"
    "11 = imm i64 0 0 0 0 0\n"
    "12 = icmp bool 9 11 0 0 0\n"
    "jnz 12 2 1\n"
    "block 2\n"
    "13 = vget i64 0 0 0 0 0\n"
    "ret 13\n";

  AirTextError te = {0};
  AirTextProgram *p = air_text_parse(src_explicit, sizeof(src_explicit) - 1, &te);
  assert(p != NULL);
  AirFunction *f = air_text_function(p);
  assert(air_valid(f));
  assert(f->block[1].exit == AIR_JNZ);
  assert(f->block[1].target == 2);
  assert(air_jnz_false(&f->block[1], 1) == 1);
  assert((f->block[1].flags & AIR_BLOCK_EXPLICIT_FALSE) != 0);
  for (uint64_t n = 1; n <= 12; n++) {
    uint64_t want = n * (n + 1) / 2;
    assert(interp1(f, n) == want);
#if defined(__linux__) && defined(__x86_64__)
    assert(jit1(f, n) == want);
#endif
  }
  air_text_free(p);

  /* Legacy 2-argument jnz still defaults false target to k + 1. */
  static const char src_legacy[] =
    "air 3\n"
    "fn legacy i64 i64\n"
    "block 0\n"
    "0 = arg i64 0 0 0 0 0\n"
    "jnz 0 2\n"
    "block 1\n"
    "1 = imm i64 0 0 0 0 11\n"
    "ret 1\n"
    "block 2\n"
    "2 = imm i64 0 0 0 0 22\n"
    "ret 2\n";
  p = air_text_parse(src_legacy, sizeof(src_legacy) - 1, &te);
  assert(p != NULL);
  f = air_text_function(p);
  assert(air_valid(f));
  assert(air_jnz_false(&f->block[0], 0) == 1);
  assert(interp1(f, 0) == 11 && interp1(f, 1) == 22);
  air_text_free(p);
}

/* 5. CFG jump threading, block compaction, and constant folding. */
static void test_cfg_thread_compact_and_constfold(void) {
  /* Part A: explicit false edge through empty AIR_JMP forwarder -> compacted away. */
  AirValue v[3] = {
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},   /* 0 (b0) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=42},  /* 1 (b2) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=99},  /* 2 (b3) */
  };
  AirBlock b[4] = {
    {.start=0, .end=1},
    {.start=1, .end=1, .exit=AIR_JMP, .target=2},
    {.start=1, .end=2, .exit=AIR_RET, .result=1},
    {.start=2, .end=3, .exit=AIR_RET, .result=2},
  };
  air_block_set_jnz(&b[0], 0, 3, 1);
  uint8_t abi[1] = {0};
  AirFunction f = {.v=v, .nv=3, .block=b, .nb=4, .argc=1, .param_f64=abi};
  assert(air_valid(&f));

  unsigned pruned = 0;
  unsigned rw = air_cfg_thread_jumps(&f, 16, &pruned);
  assert(rw >= 1);
  assert(air_jnz_false(&f.block[0], 0) == 2);
  assert(air_valid(&f));

  AirAllocation a = {0};
  assert(air_optimize(&f, &a) && air_valid(&f));
  free(a.last); free(a.reg); free(a.spill);
  free(a.var_reg); free(a.var_slot);
  assert(f.nb == 3); /* unreachable forwarder block 1 compacted away */
  assert(interp1(&f, 0) == 42 && interp1(&f, 1) == 99);
#if defined(__linux__) && defined(__x86_64__)
  assert(jit1(&f, 0) == 42 && jit1(&f, 1) == 99);
#endif

  /* Part B: constant-fold AIR_JNZ(0, yes=1, no=2) -> collapses to AIR_JMP 2. */
  AirValue vc[3] = {
    {.op=AIR_IMM, .type=AIR_I64, .imm=0},   /* 0 (b0) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=13},  /* 1 (b1, dead) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=77},  /* 2 (b2, taken via false) */
  };
  AirBlock bc[3] = {
    {.start=0, .end=1},
    {.start=1, .end=2, .exit=AIR_RET, .result=1},
    {.start=2, .end=3, .exit=AIR_RET, .result=2},
  };
  air_block_set_jnz(&bc[0], 0, 1, 2);
  AirFunction fc = {.v=vc, .nv=3, .block=bc, .nb=3, .argc=1, .param_f64=abi};
  assert(air_valid(&fc));
  AirAllocation ac = {0};
  assert(air_optimize(&fc, &ac) && air_valid(&fc));
  free(ac.last); free(ac.reg); free(ac.spill);
  free(ac.var_reg); free(ac.var_slot);
  assert(fc.block[0].exit != AIR_JNZ);
  assert((fc.block[0].flags & AIR_BLOCK_EXPLICIT_FALSE) == 0);
  assert(interp1(&fc, 0) == 77);
#if defined(__linux__) && defined(__x86_64__)
  assert(jit1(&fc, 0) == 77);
#endif
}

/* 6. x64 -O3 entry fast-guard with non-adjacent target_false and decoy b[1] AIR_RET. */
static void test_x64_entry_fast_guard_non_adjacent_false(void) {
  /* Case A (fe_xf_index shape):
   *   b0: cmp arg0 == 4 -> jnz true=b2, false=b3 (neither is fast-ret)
   *   b1: decoy AIR_RET 0 (reached only from b2 when arg1 == 1)
   *   b2: cmp arg1 == 1 -> jnz true=b1, false=b4
   *   b3: ret arg0 * 3 + 7 (non-adjacent false target of b0)
   *   b4: ret arg0 + 100
   * Frame size > 0 + heavy_opt + is_aot forces x64_emit_entry_fast_guard to run.
   * Before the fix, it inspected physical b[1] (AIR_RET 0) instead of b0's
   * explicit target_false (b3), miscompiling arg0 != 4 to return 0! */
  AirValue v[16] = {
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},                          /* 0 (b0) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=4},                          /* 1 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=0, .b=1, .aux=AIR_CC_EQ},    /* 2 */
    {.op=AIR_IMM, .type=AIR_I64, .imm=0},                          /* 3 (b1: decoy AIR_RET 0) */
    {.op=AIR_ARG, .type=AIR_I64, .imm=1},                          /* 4 (b2) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=1},                          /* 5 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=4, .b=5, .aux=AIR_CC_EQ},    /* 6 */
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},                          /* 7 (b3: false arm) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=3},                          /* 8 */
    {.op=AIR_MUL, .type=AIR_I64, .a=7, .b=8},                      /* 9 */
    {.op=AIR_IMM, .type=AIR_I64, .imm=7},                          /* 10 */
    {.op=AIR_ADD, .type=AIR_I64, .a=9, .b=10},                     /* 11 */
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},                          /* 12 (b4) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=100},                        /* 13 */
    {.op=AIR_ADD, .type=AIR_I64, .a=12, .b=13},                    /* 14 */
    {.op=AIR_FRAME_ADDR, .type=AIR_U64, .imm=0},                   /* 15 (unused) */
  };
  AirBlock b[5] = {
    {.start=0, .end=3},
    {.start=3, .end=4, .exit=AIR_RET, .result=3},
    {.start=4, .end=7},
    {.start=7, .end=12, .exit=AIR_RET, .result=11},
    {.start=12, .end=15, .exit=AIR_RET, .result=14},
  };
  air_block_set_jnz(&b[0], 2, 2, 3);
  air_block_set_jnz(&b[2], 6, 1, 4);
  uint8_t abi[2] = {0, 0};
  AirFunction f = {.v=v, .nv=15, .block=b, .nb=5, .argc=2, .param_f64=abi,
                   .frame_size=32, .is_aot=1, .heavy_opt=1};
  assert(air_valid(&f));
#if defined(__linux__) && defined(__x86_64__)
  assert(jit2(&f, 4, 1) == 0);
  assert(jit2(&f, 4, 0) == 104);
  assert(jit2(&f, 5, 1) == 22);
  assert(jit2(&f, 0, 0) == 7);
  assert(jit2(&f, 10, 0) == 37);
#endif

  /* Case B: b0's explicit target_false (b3) IS a fast-ret (55), while physical
   * b[1] is a decoy AIR_RET 999. Entry fast guard must return 55, not 999! */
  AirValue v2[12] = {
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},                          /* 0 (b0) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=4},                          /* 1 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=0, .b=1, .aux=AIR_CC_EQ},    /* 2 */
    {.op=AIR_IMM, .type=AIR_I64, .imm=999},                        /* 3 (b1: decoy AIR_RET 999) */
    {.op=AIR_ARG, .type=AIR_I64, .imm=1},                          /* 4 (b2) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=1},                          /* 5 */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=4, .b=5, .aux=AIR_CC_EQ},    /* 6 */
    {.op=AIR_IMM, .type=AIR_I64, .imm=55},                         /* 7 (b3: real false fast-ret) */
    {.op=AIR_ARG, .type=AIR_I64, .imm=0},                          /* 8 (b4) */
    {.op=AIR_IMM, .type=AIR_I64, .imm=100},                        /* 9 */
    {.op=AIR_ADD, .type=AIR_I64, .a=8, .b=9},                      /* 10 */
    {.op=AIR_NOP, .type=AIR_I64},                                  /* 11 */
  };
  AirBlock b2[5] = {
    {.start=0, .end=3},
    {.start=3, .end=4, .exit=AIR_RET, .result=3},
    {.start=4, .end=7},
    {.start=7, .end=8, .exit=AIR_RET, .result=7},
    {.start=8, .end=11, .exit=AIR_RET, .result=10},
  };
  air_block_set_jnz(&b2[0], 2, 2, 3);
  air_block_set_jnz(&b2[2], 6, 1, 4);
  AirFunction f2 = {.v=v2, .nv=11, .block=b2, .nb=5, .argc=2, .param_f64=abi,
                    .frame_size=32, .is_aot=1, .heavy_opt=1};
  assert(air_valid(&f2));
#if defined(__linux__) && defined(__x86_64__)
  assert(jit2(&f2, 4, 1) == 999);
  assert(jit2(&f2, 4, 0) == 104);
  assert(jit2(&f2, 5, 1) == 55);
  assert(jit2(&f2, 0, 0) == 55);
#endif
}

/* 7. C23 frontend trampoline elimination check (optional, when airc23-fe passed). */
static void test_c23_trampoline_elimination(const char *airc23_fe) {
#if defined(__unix__)
  char cpath[] = "/tmp/air_jnz_c23_XXXXXX.c";
  char llpath[] = "/tmp/air_jnz_c23_XXXXXX.ll";
  int cfd = mkstemps(cpath, 2);
  int lfd = mkstemps(llpath, 3);
  assert(cfd >= 0 && lfd >= 0);
  FILE *cf = fdopen(cfd, "w");
  assert(cf != NULL);
  fputs("int dispatch_branch(int x, int y, int z) {\n"
        "  int r = 0;\n"
        "  for (int i = 0; i < x; i++) {\n"
        "    if (i & 1) {\n"
        "      if (y > i) r += y - i;\n"
        "      else if (z > i) r += z;\n"
        "      else r -= 1;\n"
        "    } else {\n"
        "      if (y == z) r ^= i;\n"
        "      else r += i * 3;\n"
        "    }\n"
        "  }\n"
        "  return r;\n"
        "}\n", cf);
  fclose(cf);
  close(lfd);

  char cmd[1024];
  int n = snprintf(cmd, sizeof cmd, "\"%s\" --emit-llvm-ir -O2 \"%s\" -o \"%s\"",
                   airc23_fe, cpath, llpath);
  assert(n > 0 && (size_t)n < sizeof cmd);
  int rc = system(cmd);
  assert(rc == 0);

  FILE *lf = fopen(llpath, "r");
  assert(lf != NULL);
  char line[512];
  unsigned cur_blk = UINT32_MAX;
  unsigned non_adj_jnz = 0;
  unsigned total_jnz = 0;
  while (fgets(line, sizeof line, lf)) {
    unsigned bno = 0;
    if (sscanf(line, "b%u:", &bno) == 1) {
      cur_blk = bno;
      continue;
    }
    unsigned jc = 0, yt = 0, ft = 0;
    if (sscanf(line, "  br i1 %%jc%u, label %%b%u, label %%b%u", &jc, &yt, &ft) == 3) {
      total_jnz++;
      if (cur_blk != UINT32_MAX && ft != cur_blk + 1u)
        non_adj_jnz++;
    }
  }
  fclose(lf);
  remove(cpath);
  remove(llpath);
  assert(total_jnz >= 4);
  assert(non_adj_jnz >= 1);
#else
  (void)airc23_fe;
#endif
}

int main(int argc, char **argv) {
  test_non_adjacent_false_targets();
  test_target_false_entry_reentry();
  test_false_edge_backedge_and_opts();
  test_text_roundtrip();
  test_cfg_thread_compact_and_constfold();
  test_x64_entry_fast_guard_non_adjacent_false();
  if (argc > 1 && argv[1] && argv[1][0])
    test_c23_trampoline_elimination(argv[1]);
  printf("test_air_jnz_explicit: all checks passed\n");
  return 0;
}
