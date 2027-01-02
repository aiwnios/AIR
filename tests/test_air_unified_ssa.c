/* Comprehensive verification suite for Unified SSA AirFunction, CISC/z ops,
 * cheap tombstone edits/compaction, direct SSA optimizers (SCCP/GVN/MemOpt/LICM/DCE),
 * VPlan-lite SSA recognition & safe SETVL tails, direct SSA AX allocation
 * (parallel PHI swaps & duplicate edges), s390x native CISC/Z encoding, and
 * CPU SIMD AirCoprocOps shared provider slot. */
#undef NDEBUG
#define _POSIX_C_SOURCE 200809L
#include "air/air.h"
#include "air/block_ir.h"
#include "air/op_meta.h"
#include "air/ssa_builder.h"
#include "air/ssa_edit.h"
#include "air/ssa_opt.h"
#include "air/ssa_lower_ops.h"
#include "air/ssa_vplan.h"
#include "air/ssa_row32.h"
#include "air/coproc.h"
#include "air/cpu_coproc.h"
#include "air/emitters/s390x.h"
#include "air/interpret.h"
#include "air/tier.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

_Static_assert(sizeof(AirBlock) == 32, "AirBlock must be 32 bytes (8 x u32)");
_Static_assert(sizeof(AirValue32) == 32, "AirValue32 candidate must be 32 bytes");
_Static_assert(sizeof(AirValue) == 56, "AirValue must remain 56 bytes");

typedef uint64_t (*Fn1)(uint64_t);
typedef uint64_t (*Fn2)(uint64_t, uint64_t);
typedef uint64_t (*Fn3)(uint64_t, uint64_t, uint64_t);

static void init_ssa_fn(AirFunction *f, AirSsaBuilder *b, unsigned argc) {
  memset(f, 0, sizeof *f);
  f->argc = argc;
  if (argc) {
    f->param_f64 = (uint8_t *)calloc(argc, 1);
    f->param_cap = argc;
    assert(f->param_f64);
  }
  f->is_aot = 1;
  air_ssa_b_init(b, f);
}

static uint32_t emit_imm(AirSsaBuilder *b, AirType ty, uint64_t imm) {
  return air_ssa_b_emit(b, AIR_IMM, 0, ty, AIR_FORM_IMM, 0, 0, 0, 0, imm);
}

static void *jit_compile_x64(AirFunction *f, size_t *sz_out) {
  AirMachineCode mc = {0};
  AirCompileError err = {0};
  if (!air_compile_detailed(AIR_TARGET_X64_SYSV, f, &mc, NULL, &err)) {
    fprintf(stderr, "JIT compile failed: %s (line %u)\n",
            err.message ? err.message : "(null)", err.line);
    assert(0);
  }
  assert(mc.size > 0);
  void *mem = mmap(NULL, mc.size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  memcpy(mem, mc.bytes, mc.size);
  assert(mprotect(mem, mc.size, PROT_READ | PROT_EXEC) == 0);
  *sz_out = mc.size;
  air_machine_code_dispose(&mc);
  return mem;
}

static void jit_free(void *mem, size_t sz) {
  if (mem && sz) munmap(mem, sz);
}

/* 1. Producer API + Verifier (positive & negative dominance/arity/tombstone checks) */
static void test_builder_and_verifier(void) {
  AirFunction f;
  AirSsaBuilder b;
  init_ssa_fn(&f, &b, 2);

  uint32_t b_entry = air_ssa_b_reserve_block_id(&b);
  uint32_t b_head  = air_ssa_b_reserve_block_id(&b);
  uint32_t b_done  = air_ssa_b_reserve_block_id(&b);

  /* Entry: if (n != 0) goto head(p, n, 0) else done(p, 0) */
  assert(air_ssa_b_begin_block_id(&b, b_entry, NULL, NULL, 0, NULL, 10) == b_entry);
  uint32_t p = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
  uint32_t n = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
  uint32_t z0 = emit_imm(&b, AIR_U64, 0);
  uint32_t c0 = air_ssa_b_emit(&b, AIR_ICMP, 0, AIR_BOOL, AIR_FORM_REG, n, z0, 0, AIR_CC_NE, 0);
  uint32_t e0_false[2] = {p, z0};
  uint32_t e0_true[3] = {p, n, z0};
  assert(air_ssa_b_end_jnz(&b, c0, b_done, e0_false, 2, b_head, e0_true, 3));

  /* Head(q, left, sum) */
  AirType head_tys[3] = {AIR_U64, AIR_U64, AIR_U64};
  uint32_t hparams[3];
  assert(air_ssa_b_begin_block_id(&b, b_head, head_tys, NULL, 3, hparams, 20) == b_head);
  uint32_t q = hparams[0], left = hparams[1], sum = hparams[2];
  uint32_t x = air_ssa_b_emit(&b, AIR_LOAD, 0, AIR_U64, AIR_FORM_REG, q, 0, 0, 1, 0);
  uint32_t one = emit_imm(&b, AIR_U64, 1);
  uint32_t q1 = air_ssa_b_emit(&b, AIR_ADDR_INDEX, 0, AIR_U64,
                               air_form_pack(AIR_FORM_BASE_DISP, 0, AIR_IDX_EXT_NONE, 0),
                               q, 0, 0, 0, 1);
  uint32_t s1 = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, sum, x, 0, 0, 0);
  uint32_t r1 = air_ssa_b_emit(&b, AIR_SUB, 0, AIR_U64, AIR_FORM_REG, left, one, 0, 0, 0);
  uint32_t z1 = emit_imm(&b, AIR_U64, 0);
  uint32_t c1 = air_ssa_b_emit(&b, AIR_ICMP, 0, AIR_BOOL, AIR_FORM_REG, r1, z1, 0, AIR_CC_NE, 0);
  uint32_t e1_false[2] = {q1, s1};
  uint32_t e1_true[3] = {q1, r1, s1};
  assert(air_ssa_b_end_jnz(&b, c1, b_done, e1_false, 2, b_head, e1_true, 3));

  /* Done(end, total) */
  AirType done_tys[2] = {AIR_U64, AIR_U64};
  uint32_t dparams[2];
  assert(air_ssa_b_begin_block_id(&b, b_done, done_tys, NULL, 2, dparams, 30) == b_done);
  assert(air_ssa_b_end_ret(&b, dparams[1]));

  assert(air_ssa_b_seal(&b));
  assert(f.ssa_mode == 1);
  assert(air_ssa_fn_verify(&f));

  /* Negative verifier test 1: edge tuple arity mismatch. */
  AirFunction bad;
  assert(air_function_clone(&f, &bad));
  bad.edge_arg_off[1] = 1;
  assert(!air_ssa_fn_verify(&bad));
  air_function_free(&bad);

  /* Negative verifier test 2: live reference to tombstoned AIR_NOP. */
  assert(air_function_clone(&f, &bad));
  air_make_nop(&bad.v[z0]);
  assert(!air_ssa_fn_verify(&bad));
  air_function_free(&bad);

  /* Negative verifier test 3: dominance violation (entry uses value defined in head). */
  assert(air_function_clone(&f, &bad));
  bad.v[c0].b = s1;
  assert(!air_ssa_fn_verify(&bad));
  air_function_free(&bad);

  /* Compile and execute natively on x86-64! */
  uint8_t data[8] = {10, 20, 30, 40, 5, 15, 25, 35};
  size_t sz = 0;
  Fn2 fn = (Fn2)jit_compile_x64(&f, &sz);
  assert(fn((uint64_t)(uintptr_t)data, 8) == 180);
  assert(fn((uint64_t)(uintptr_t)data, 0) == 0);
  jit_free((void *)fn, sz);
  air_function_free(&f);
  puts("  [PASS] builder, verifier (pos+neg), and counted-loop execution");
}

/* 2. Cheap Tombstone Edits: replace_uses, erase, erase_phi, compact, CAS preservation */
static void test_tombstone_edits_and_cas_preservation(void) {
  AirFunction f;
  AirSsaBuilder b;
  init_ssa_fn(&f, &b, 3);

  uint32_t b0 = air_ssa_b_reserve_block_id(&b);
  uint32_t b1 = air_ssa_b_reserve_block_id(&b);

  assert(air_ssa_b_begin_block_id(&b, b0, NULL, NULL, 0, NULL, 1) == b0);
  uint32_t ptr = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
  uint32_t exp = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
  uint32_t des = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 2);
  uint32_t c10 = emit_imm(&b, AIR_U64, 10);
  uint32_t dead_add = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, exp, c10, 0, 0, 0);
  uint32_t dup_add  = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, exp, c10, 0, 0, 0);
  uint32_t cas_old  = air_ssa_b_emit(&b, AIR_ATOMIC_CAS, 0, AIR_U64, AIR_FORM_REG, ptr, exp, des, 8, 0);
  uint32_t cas_ok   = air_ssa_b_result(&b, cas_old, 1, AIR_BOOL);
  uint32_t zero     = emit_imm(&b, AIR_U64, 0);
  uint32_t cond     = air_ssa_b_emit(&b, AIR_ICMP, 0, AIR_BOOL, AIR_FORM_REG, exp, zero, 0, AIR_CC_NE, 0);
  uint32_t ea[2] = {cas_old, c10};
  uint32_t eb[2] = {cas_old, exp};
  assert(air_ssa_b_end_jnz(&b, cond, b1, ea, 2, b1, eb, 2));

  AirType jt[2] = {AIR_U64, AIR_U64};
  uint32_t jp[2];
  assert(air_ssa_b_begin_block_id(&b, b1, jt, NULL, 2, jp, 2) == b1);
  uint32_t p_live = jp[0], p_dead = jp[1];
  uint32_t retv = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, p_live, dup_add, 0, 0, 0);
  assert(air_ssa_b_end_ret(&b, retv));

  assert(air_ssa_b_seal(&b));

  /* Dropping cas_ok (RESULT(1)) must succeed, while erasing CAS itself MUST FAIL! */
  assert(air_ssa_erase(&f, cas_ok));
  assert(f.v[cas_ok].op == AIR_NOP);
  assert(!air_ssa_erase(&f, cas_old));

  /* Replace dup_add with dead_add in-place and tombstone dup_add. */
  assert(air_ssa_replace_uses(&f, NULL, dup_add, dead_add));
  assert(air_ssa_erase(&f, dup_add));
  assert(f.v[dup_add].op == AIR_NOP);

  /* Erase dead PHI column 1 from EVERY incoming edge simultaneously. */
  assert(air_ssa_erase_phi(&f, b1, 1));
  assert(f.v[p_dead].op == AIR_NOP);
  assert(air_ssa_fn_verify(&f));

  /* Compact tombstones and PHI holes in one pass. */
  uint32_t before_nv = f.nv;
  assert(air_ssa_compact(&f));
  assert(f.nv < before_nv);
  assert(air_block_nparams(&f.block[b1]) == 1);
  assert(air_ssa_fn_verify(&f));

  /* Execute natively: CAS must still run and update *slot! */
  uint64_t slot = 42;
  size_t sz = 0;
  Fn3 fn = (Fn3)jit_compile_x64(&f, &sz);
  uint64_t r = fn((uint64_t)(uintptr_t)&slot, 42, 99);
  assert(slot == 99);
  assert(r == 42 + (42 + 10));
  jit_free((void *)fn, sz);
  air_function_free(&f);
  puts("  [PASS] tombstone edits, erase_phi, compact, and CAS side-effect preservation");
}

/* 3. Direct SSA Mid-End Optimizers: SCCP + GVN + MemOpt + LICM + DCE */
static void test_direct_ssa_optimizers(void) {
  AirFunction f;
  AirSsaBuilder b;
  init_ssa_fn(&f, &b, 3);

  uint32_t b_ent  = air_ssa_b_reserve_block_id(&b);
  uint32_t b_dead = air_ssa_b_reserve_block_id(&b);
  uint32_t b_pre  = air_ssa_b_reserve_block_id(&b);
  uint32_t b_hdr  = air_ssa_b_reserve_block_id(&b);
  uint32_t b_ex   = air_ssa_b_reserve_block_id(&b);

  assert(air_ssa_b_begin_block_id(&b, b_ent, NULL, NULL, 0, NULL, 1) == b_ent);
  uint32_t x = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
  uint32_t y = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
  uint32_t n = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 2);
  uint32_t c0 = emit_imm(&b, AIR_U64, 0);
  uint32_t c1 = emit_imm(&b, AIR_U64, 1);
  uint32_t c7 = emit_imm(&b, AIR_U64, 7);
  uint32_t always_true = air_ssa_b_emit(&b, AIR_ICMP, 0, AIR_BOOL, AIR_FORM_REG, c7, c1, 0, AIR_CC_UGT, 0);
  assert(air_ssa_b_end_jnz(&b, always_true, b_dead, NULL, 0, b_pre, NULL, 0));

  assert(air_ssa_b_begin_block_id(&b, b_dead, NULL, NULL, 0, NULL, 2) == b_dead);
  uint32_t c999 = emit_imm(&b, AIR_U64, 999);
  assert(air_ssa_b_end_ret(&b, c999));

  assert(air_ssa_b_begin_block_id(&b, b_pre, NULL, NULL, 0, NULL, 3) == b_pre);
  uint32_t gvn1 = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, x, y, 0, 0, 0);
  uint32_t gvn2 = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, y, x, 0, 0, 0);
  uint32_t gvn_sum = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, gvn1, gvn2, 0, 0, 0);
  uint32_t pre_args[2] = {c0, c0};
  assert(air_ssa_b_end_jmp(&b, b_hdr, pre_args, 2));

  AirType ht[2] = {AIR_U64, AIR_U64};
  uint32_t hp[2];
  assert(air_ssa_b_begin_block_id(&b, b_hdr, ht, NULL, 2, hp, 4) == b_hdr);
  uint32_t iv = hp[0], acc = hp[1];
  uint32_t inv = air_ssa_b_emit(&b, AIR_MUL, 0, AIR_U64, AIR_FORM_REG, x, c7, 0, 0, 0);
  uint32_t acc1 = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, acc, inv, 0, 0, 0);
  uint32_t iv1 = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, iv, c1, 0, 0, 0);
  uint32_t cmp = air_ssa_b_emit(&b, AIR_ICMP, 0, AIR_BOOL, AIR_FORM_REG, iv1, n, 0, AIR_CC_ULT, 0);
  uint32_t back_args[2] = {iv1, acc1};
  assert(air_ssa_b_end_jnz(&b, cmp, b_ex, NULL, 0, b_hdr, back_args, 2));

  assert(air_ssa_b_begin_block_id(&b, b_ex, NULL, NULL, 0, NULL, 5) == b_ex);
  uint32_t fin = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, acc1, gvn_sum, 0, 0, 0);
  assert(air_ssa_b_end_ret(&b, fin));

  assert(air_ssa_b_seal(&b));

  AirDirectSsaOptStats st = {0};
  assert(air_direct_ssa_optimize(&f, NULL, &st));
  assert(st.sccp_branches >= 1);
  assert(st.blocks_pruned >= 1);
  assert(st.gvn_reused >= 1);
  assert(st.licm_hoists >= 1);
  assert(air_ssa_fn_verify(&f));

  /* Verify result via BOTH interpreter AND native x86-64 execution! */
  uint64_t args[3] = {5, 3, 10};
  uint64_t interp_res = 0;
  assert(air_interpret_scalar(&f, args, 3, 10000, &interp_res) == AIR_INTERPRET_OK);
  uint64_t expected = 10 * (5 * 7) + 2 * (5 + 3);
  assert(interp_res == expected);

  size_t sz = 0;
  Fn3 fn = (Fn3)jit_compile_x64(&f, &sz);
  assert(fn(5, 3, 10) == expected);
  jit_free((void *)fn, sz);
  air_function_free(&f);
  printf("  [PASS] direct SSA opt (sccp_br=%u pruned=%u gvn=%u licm=%u)\n",
         st.sccp_branches, st.blocks_pruned, st.gvn_reused, st.licm_hoists);
}

/* 4. Parallel PHI swap & Duplicate Edges with Unequal Tuples via Direct SSA AX */
static void test_parallel_phi_swap_and_dup_edges(void) {
  /* 4a. Fibonacci swap loop: (a, b, i) -> (b, a+b, i-1) */
  {
    AirFunction f;
    AirSsaBuilder b;
    init_ssa_fn(&f, &b, 3);
    uint32_t b0 = air_ssa_b_reserve_block_id(&b);
    uint32_t bh = air_ssa_b_reserve_block_id(&b);
    uint32_t bd = air_ssa_b_reserve_block_id(&b);

    assert(air_ssa_b_begin_block_id(&b, b0, NULL, NULL, 0, NULL, 1) == b0);
    uint32_t a0 = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
    uint32_t b0v = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
    uint32_t n0 = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 2);
    uint32_t z = emit_imm(&b, AIR_U64, 0);
    uint32_t one = emit_imm(&b, AIR_U64, 1);
    uint32_t go = air_ssa_b_emit(&b, AIR_ICMP, 0, AIR_BOOL, AIR_FORM_REG, n0, z, 0, AIR_CC_NE, 0);
    uint32_t e0f[1] = {a0}, e0t[3] = {a0, b0v, n0};
    assert(air_ssa_b_end_jnz(&b, go, bd, e0f, 1, bh, e0t, 3));

    AirType ht[3] = {AIR_U64, AIR_U64, AIR_U64};
    uint32_t hp[3];
    assert(air_ssa_b_begin_block_id(&b, bh, ht, NULL, 3, hp, 2) == bh);
    uint32_t pa = hp[0], pb = hp[1], pn = hp[2];
    uint32_t sum = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, pa, pb, 0, 0, 0);
    uint32_t rem = air_ssa_b_emit(&b, AIR_SUB, 0, AIR_U64, AIR_FORM_REG, pn, one, 0, 0, 0);
    uint32_t cont = air_ssa_b_emit(&b, AIR_ICMP, 0, AIR_BOOL, AIR_FORM_REG, rem, z, 0, AIR_CC_NE, 0);
    uint32_t ehf[1] = {pb}, eht[3] = {pb, sum, rem};
    assert(air_ssa_b_end_jnz(&b, cont, bd, ehf, 1, bh, eht, 3));

    AirType dt[1] = {AIR_U64};
    uint32_t dp[1];
    assert(air_ssa_b_begin_block_id(&b, bd, dt, NULL, 1, dp, 3) == bd);
    assert(air_ssa_b_end_ret(&b, dp[0]));

    assert(air_ssa_b_seal(&b));
    size_t sz = 0;
    Fn3 fn = (Fn3)jit_compile_x64(&f, &sz);
    assert(fn(0, 1, 0) == 0);
    assert(fn(0, 1, 1) == 1);
    assert(fn(0, 1, 10) == 55);
    assert(fn(0, 1, 20) == 6765);
    jit_free((void *)fn, sz);
    air_function_free(&f);
  }

  /* 4b. Duplicate edges with unequal tuples: JNZ cond, join(x, y), join(y, x) */
  {
    AirFunction f;
    AirSsaBuilder b;
    init_ssa_fn(&f, &b, 3);
    uint32_t b0 = air_ssa_b_reserve_block_id(&b);
    uint32_t b1 = air_ssa_b_reserve_block_id(&b);

    assert(air_ssa_b_begin_block_id(&b, b0, NULL, NULL, 0, NULL, 1) == b0);
    uint32_t c = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
    uint32_t x = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
    uint32_t y = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 2);
    uint32_t z = emit_imm(&b, AIR_U64, 0);
    uint32_t nz = air_ssa_b_emit(&b, AIR_ICMP, 0, AIR_BOOL, AIR_FORM_REG, c, z, 0, AIR_CC_NE, 0);
    uint32_t ef[2] = {x, y}, et[2] = {y, x};
    assert(air_ssa_b_end_jnz(&b, nz, b1, ef, 2, b1, et, 2));

    AirType jt[2] = {AIR_U64, AIR_U64};
    uint32_t jp[2];
    assert(air_ssa_b_begin_block_id(&b, b1, jt, NULL, 2, jp, 2) == b1);
    uint32_t c10 = emit_imm(&b, AIR_U64, 10);
    uint32_t mul = air_ssa_b_emit(&b, AIR_MUL, 0, AIR_U64, AIR_FORM_REG, jp[0], c10, 0, 0, 0);
    uint32_t res = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, mul, jp[1], 0, 0, 0);
    assert(air_ssa_b_end_ret(&b, res));

    assert(air_ssa_b_seal(&b));
    size_t sz = 0;
    Fn3 fn = (Fn3)jit_compile_x64(&f, &sz);
    assert(fn(0, 3, 7) == 37);
    assert(fn(1, 3, 7) == 73);
    jit_free((void *)fn, sz);
    air_function_free(&f);
  }
  puts("  [PASS] parallel PHI swap and duplicate edges with unequal tuples on AX");
}

/* 5. CISC & z/Architecture Operations: ADDC, SUBB, MULWIDE, DIVREM, BIT/FIELD/ROT/CMP3,
 *    Indexed LOAD/STORE, MEM.copy_forward, MEM.compare_lex, MEMLOGIC */
static void test_cisc_and_z_ops_native_x64(void) {
  /* 5a. ADDC + RESULT(1) carry-out */
  {
    AirFunction f;
    AirSsaBuilder b;
    init_ssa_fn(&f, &b, 3);
    assert(air_ssa_b_block(&b, NULL, 0, NULL) == 0);
    uint32_t x = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
    uint32_t y = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
    uint32_t cin = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 2);
    uint32_t sum = air_ssa_b_emit(&b, AIR_ADDC, 0, AIR_U64, AIR_FORM_REG, x, y, cin, 0, 0);
    uint32_t cout = air_ssa_b_result(&b, sum, 1, AIR_U64);
    uint32_t sh = emit_imm(&b, AIR_U64, 32);
    uint32_t hi = air_ssa_b_emit(&b, AIR_SHL, 0, AIR_U64, AIR_FORM_REG, cout, sh, 0, 0, 0);
    uint32_t mask = emit_imm(&b, AIR_U64, 0xffffffffULL);
    uint32_t lo = air_ssa_b_emit(&b, AIR_AND, 0, AIR_U64, AIR_FORM_REG, sum, mask, 0, 0, 0);
    uint32_t pack = air_ssa_b_emit(&b, AIR_OR, 0, AIR_U64, AIR_FORM_REG, hi, lo, 0, 0, 0);
    assert(air_ssa_b_end_ret(&b, pack));
    assert(air_ssa_b_seal(&b));
    size_t sz = 0;
    Fn3 fn = (Fn3)jit_compile_x64(&f, &sz);
    assert(fn(UINT64_MAX, 1, 0) == (UINT64_C(1) << 32));
    assert(fn(UINT64_MAX, 0, 1) == (UINT64_C(1) << 32));
    assert(fn(10, 20, 1) == 31);
    jit_free((void *)fn, sz);
    air_function_free(&f);
  }

  /* 5b. MULWIDE + DIVREM + ROT + FIELD + CMP3 + MIN + ANDN */
  {
    AirFunction f;
    AirSsaBuilder b;
    init_ssa_fn(&f, &b, 2);
    assert(air_ssa_b_block(&b, NULL, 0, NULL) == 0);
    uint32_t x = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
    uint32_t y = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
    uint32_t mw_lo = air_ssa_b_emit(&b, AIR_MULWIDE, AIR_MODE_UNSIGNED, AIR_U64, AIR_FORM_REG, x, y, 0, 0, 0);
    uint32_t mw_hi = air_ssa_b_result(&b, mw_lo, 1, AIR_U64);
    uint32_t c13 = emit_imm(&b, AIR_U64, 13);
    uint32_t dq = air_ssa_b_emit(&b, AIR_DIVREM, AIR_MODE_UNSIGNED, AIR_U64, AIR_FORM_REG, x, c13, 0, 0, 0);
    uint32_t dr = air_ssa_b_result(&b, dq, 1, AIR_U64);
    uint32_t rot = air_ssa_b_emit(&b, AIR_ROT, AIR_ROT_LEFT, AIR_U64, AIR_FORM_REG, y, c13, 0, 0, 0);
    uint32_t fld = air_ssa_b_emit(&b, AIR_FIELD, AIR_FIELD_EXTRACT_U, AIR_U64, AIR_FORM_REG, x, 0, 0, 0, (8u << 8) | 4u);
    uint32_t cmp3 = air_ssa_b_emit(&b, AIR_CMP3, AIR_MODE_UNSIGNED, AIR_I64, AIR_FORM_REG, x, y, 0, 0, 0);
    uint32_t mn = air_ssa_b_emit(&b, AIR_MIN, AIR_MODE_UNSIGNED, AIR_U64, AIR_FORM_REG, x, y, 0, 0, 0);
    uint32_t an = air_ssa_b_emit(&b, AIR_ANDN, 0, AIR_U64, AIR_FORM_REG, x, y, 0, 0, 0);
    uint32_t t1 = air_ssa_b_emit(&b, AIR_XOR, 0, AIR_U64, AIR_FORM_REG, mw_hi, dr, 0, 0, 0);
    uint32_t t2 = air_ssa_b_emit(&b, AIR_XOR, 0, AIR_U64, AIR_FORM_REG, t1, rot, 0, 0, 0);
    uint32_t t3 = air_ssa_b_emit(&b, AIR_XOR, 0, AIR_U64, AIR_FORM_REG, t2, fld, 0, 0, 0);
    uint32_t t4 = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, t3, cmp3, 0, 0, 0);
    uint32_t t5 = air_ssa_b_emit(&b, AIR_XOR, 0, AIR_U64, AIR_FORM_REG, t4, mn, 0, 0, 0);
    uint32_t t6 = air_ssa_b_emit(&b, AIR_XOR, 0, AIR_U64, AIR_FORM_REG, t5, an, 0, 0, 0);
    assert(air_ssa_b_end_ret(&b, t6));
    assert(air_ssa_b_seal(&b));
    size_t sz = 0;
    Fn2 fn = (Fn2)jit_compile_x64(&f, &sz);
    uint64_t xv = UINT64_C(0x123456789abcdef0), yv = UINT64_C(0xfedcba9876543210);
    uint64_t exp_hi = (uint64_t)(((__uint128_t)xv * (__uint128_t)yv) >> 64);
    uint64_t exp_dr = xv % 13u;
    uint64_t exp_rot = (yv << 13) | (yv >> 51);
    uint64_t exp_fld = (xv >> 4) & 0xffu;
    uint64_t exp_cmp3 = (xv < yv) ? (uint64_t)-1 : (xv > yv ? 1u : 0u);
    uint64_t exp_mn = xv < yv ? xv : yv;
    uint64_t exp_an = (~xv) & yv;
    uint64_t exp = ((((exp_hi ^ exp_dr) ^ exp_rot) ^ exp_fld) + exp_cmp3) ^ exp_mn ^ exp_an;
    assert(fn(xv, yv) == exp);
    jit_free((void *)fn, sz);
    air_function_free(&f);
  }

  /* 5c. Indexed LOAD `[base + zext(i)*4 + 12]` */
  {
    AirFunction f;
    AirSsaBuilder b;
    init_ssa_fn(&f, &b, 2);
    assert(air_ssa_b_block(&b, NULL, 0, NULL) == 0);
    uint32_t base = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
    uint32_t idx  = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
    AirMemAccess acc = {.width = 1};
    uint32_t ld = air_ssa_b_load_indexed(&b, AIR_U64, base, idx, 2 /* scale=4 */, AIR_IDX_EXT_ZEXT32, 12, acc);
    assert(air_ssa_b_end_ret(&b, ld));
    assert(air_ssa_b_seal(&b));
    uint16_t aid = f.v[ld].access_id;
    assert(aid && air_val_access(&f, &f.v[ld]));
    f.v[ld].access_id = (uint16_t)(aid + 1);
    assert(!air_ssa_fn_verify(&f) && !air_valid(&f));
    f.v[ld].access_id = aid;
    f.accesses[aid].order = AIR_ORD_ACQUIRE;
    assert(!air_ssa_fn_verify(&f));
    f.accesses[aid].order = AIR_ORD_NONE;
    f.accesses[aid].flags = AIR_ACCESS_VOLATILE;
    assert(!air_ssa_fn_verify(&f));
    f.accesses[aid] = acc;
    assert(air_ssa_fn_verify(&f));
    size_t sz = 0;
    Fn2 fn = (Fn2)jit_compile_x64(&f, &sz);
    uint8_t arr[64];
    for (unsigned k = 0; k < 64; k++) arr[k] = (uint8_t)(k + 100);
    uint64_t bad_hi_idx = (UINT64_C(0xdeadbeef) << 32) | 5u;
    assert(fn((uint64_t)(uintptr_t)arr, bad_hi_idx) == arr[12 + 5 * 4]);
    jit_free((void *)fn, sz);
    air_function_free(&f);
  }

  /* 5d. MEM.copy_forward (overlapping byte propagation like Z MVC!) + MEM.compare_lex + MEMLOGIC.xor */
  {
    AirFunction f;
    AirSsaBuilder b;
    init_ssa_fn(&f, &b, 2);
    assert(air_ssa_b_block(&b, NULL, 0, NULL) == 0);
    uint32_t dst = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
    uint32_t src = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
    air_ssa_b_emit(&b, AIR_MEMORY, 0, AIR_U64, AIR_FORM_MEM_MEM, dst, src, 0,
                   air_memory_aux(AIR_MEM_COPY_FORWARD, 0), 7);
    assert(air_ssa_b_end_ret(&b, dst));
    assert(air_ssa_b_seal(&b));
    size_t sz = 0;
    Fn2 fn = (Fn2)jit_compile_x64(&f, &sz);
    uint8_t buf[8] = {0x5a, 1, 2, 3, 4, 5, 6, 7};
    fn((uint64_t)(uintptr_t)(buf + 1), (uint64_t)(uintptr_t)buf);
    for (int k = 0; k < 8; k++) assert(buf[k] == 0x5a);
    jit_free((void *)fn, sz);
    air_function_free(&f);
  }
  {
    AirFunction f;
    AirSsaBuilder b;
    init_ssa_fn(&f, &b, 2);
    assert(air_ssa_b_block(&b, NULL, 0, NULL) == 0);
    uint32_t p1 = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
    uint32_t p2 = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
    uint32_t cmp = air_ssa_b_emit(&b, AIR_MEMORY, 0, AIR_I64, AIR_FORM_MEM_MEM, p1, p2, 0,
                                  air_memory_aux(AIR_MEM_COMPARE_LEX, 0), 4);
    assert(air_ssa_b_end_ret(&b, cmp));
    assert(air_ssa_b_seal(&b));
    size_t sz = 0;
    Fn2 fn = (Fn2)jit_compile_x64(&f, &sz);
    uint8_t a[4] = {1, 2, 0x80, 4};
    uint8_t c[4] = {1, 2, 0x7f, 9};
    assert((int64_t)fn((uint64_t)(uintptr_t)a, (uint64_t)(uintptr_t)c) == 1);
    assert((int64_t)fn((uint64_t)(uintptr_t)c, (uint64_t)(uintptr_t)a) == -1);
    assert((int64_t)fn((uint64_t)(uintptr_t)a, (uint64_t)(uintptr_t)a) == 0);
    jit_free((void *)fn, sz);
    air_function_free(&f);
  }
  {
    AirFunction f;
    AirSsaBuilder b;
    init_ssa_fn(&f, &b, 2);
    assert(air_ssa_b_block(&b, NULL, 0, NULL) == 0);
    uint32_t p1 = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
    uint32_t p2 = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
    air_ssa_b_emit(&b, AIR_MEMLOGIC, AIR_MEMLOGIC_XOR, AIR_U64, AIR_FORM_MEM_MEM, p1, p2, 0, 0, 16);
    assert(air_ssa_b_end_ret(&b, p1));
    assert(air_ssa_b_seal(&b));
    size_t sz = 0;
    Fn2 fn = (Fn2)jit_compile_x64(&f, &sz);
    uint8_t d[16], s[16];
    for (int k = 0; k < 16; k++) { d[k] = (uint8_t)(k * 3); s[k] = 0xa5; }
    fn((uint64_t)(uintptr_t)d, (uint64_t)(uintptr_t)s);
    for (int k = 0; k < 16; k++) assert(d[k] == (uint8_t)((k * 3) ^ 0xa5));
    jit_free((void *)fn, sz);
    air_function_free(&f);
  }
  puts("  [PASS] CISC/z ops (ADDC, MULWIDE, DIVREM, ROT, FIELD, CMP3, indexed LOAD, MEM.copy_forward, MEM.compare_lex, MEMLOGIC)");
}

/* 6. IBM z/Architecture (s390x) native CISC & VLL/VSTL safe-prefix emitter checks */
static void test_s390x_z_emitters(void) {
  uint8_t sbuf[256] = {0};
  AirS390xCode buf = {.bytes = sbuf, .cap = sizeof sbuf};
  s390x_nc(&buf, 16, 2, 0, 3, 0);
  assert(buf.len == 6 && buf.bytes[0] == 0xD4 && buf.bytes[1] == 15);
  size_t off_oc = buf.len;
  s390x_oc(&buf, 16, 2, 0, 3, 0);
  assert(buf.bytes[off_oc] == 0xD6 && buf.bytes[off_oc + 1] == 15);
  size_t off_bxhg = buf.len;
  s390x_bxhg(&buf, 2, 4, 3, 8);
  assert(buf.bytes[off_bxhg] == 0xEB && buf.bytes[off_bxhg + 5] == 0x44);
  size_t off_bxleg = buf.len;
  s390x_bxleg(&buf, 2, 4, 3, 8);
  assert(buf.bytes[off_bxleg] == 0xEB && buf.bytes[off_bxleg + 5] == 0x45);
  size_t off_vll = buf.len;
  s390x_vll_safe_prefix(&buf, 0, 2, 5, 3);
  assert(buf.len > off_vll + 10);
  assert(buf.bytes[buf.len - 6] == 0xE7 && buf.bytes[buf.len - 1] == 0x37);
  size_t off_vstl = buf.len;
  s390x_vstl_safe_prefix(&buf, 0, 2, 5, 3);
  assert(buf.len > off_vstl + 10);
  assert(buf.bytes[buf.len - 6] == 0xE7 && buf.bytes[buf.len - 1] == 0x3F);

  /* Full AIR -> s390x compilation of MEM.copy_forward + MEMLOGIC.xor + FENCE */
  AirFunction f;
  AirSsaBuilder b;
  init_ssa_fn(&f, &b, 2);
  assert(air_ssa_b_block(&b, NULL, 0, NULL) == 0);
  uint32_t dst = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
  uint32_t src = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
  air_ssa_b_emit(&b, AIR_MEMORY, 0, AIR_U64, AIR_FORM_MEM_MEM, dst, src, 0,
                 air_memory_aux(AIR_MEM_COPY_FORWARD, 0), 32);
  air_ssa_b_emit(&b, AIR_MEMLOGIC, AIR_MEMLOGIC_XOR, AIR_U64, AIR_FORM_MEM_MEM, dst, src, 0, 0, 32);
  air_ssa_b_emit(&b, AIR_FENCE, AIR_ORD_SEQ_CST, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
  assert(air_ssa_b_end_ret(&b, dst));
  assert(air_ssa_b_seal(&b));

  AirMachineCode mc = {0};
  AirCompileError err = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f, &mc, NULL, &err));
  assert(mc.size >= 16);
  int found_mvc = 0, found_xc = 0, found_bcr14 = 0;
  for (size_t i = 0; i + 1 < mc.size; i += 2) {
    if (mc.bytes[i] == 0xD2 && mc.bytes[i + 1] == 31) found_mvc = 1;
    if (mc.bytes[i] == 0xD7 && mc.bytes[i + 1] == 31) found_xc = 1;
    if (mc.bytes[i] == 0x07 && mc.bytes[i + 1] == 0xE0) found_bcr14 = 1;
  }
  assert(found_mvc && found_xc && found_bcr14);
  air_machine_code_dispose(&mc);
  air_function_free(&f);
  puts("  [PASS] s390x native MVC/XC/NC/OC/BXHG/BXLEG/VLL/VSTL/FENCE emission");
}

static void test_ssa_mem(void) {
  AirFunction f;
  AirSsaBuilder b;
  init_ssa_fn(&f, &b, 2);
  assert(air_ssa_b_block(&b, NULL, 0, NULL) == 0);
  uint32_t p = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
  uint32_t x = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
  air_ssa_b_emit(&b, AIR_STORE, 0, AIR_U64, AIR_FORM_REG, p, x, 0, 1, 0);
  uint32_t y = air_ssa_b_emit(&b, AIR_LOAD, 0, AIR_U64, AIR_FORM_REG, p, 0, 0, 1, 0);
  assert(air_ssa_b_end_ret(&b, y));
  assert(air_ssa_b_seal(&b));
  size_t sz;
  Fn2 fn = (Fn2)jit_compile_x64(&f, &sz);
  uint64_t buf = 0;
  uint64_t r = fn((uintptr_t)&buf, 0x1234);
  assert(buf == 0x34 && r == 0x34);
  jit_free((void *)fn, sz);
  air_function_free(&f);

  /* Equal addresses and widths do not imply equal extension modes. */
  init_ssa_fn(&f, &b, 1);
  assert(air_ssa_b_block(&b, NULL, 0, NULL) == 0);
  p = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
  x = air_ssa_b_emit(&b, AIR_LOAD, 0, AIR_U64, AIR_FORM_REG, p, 0, 0, 1, 0);
  y = air_ssa_b_emit(&b, AIR_LOAD, 0, AIR_U64, AIR_FORM_REG, p, 0, 0, 1 | 16, 0);
  uint32_t diff = air_ssa_b_emit(&b, AIR_SUB, 0, AIR_U64, AIR_FORM_REG, x, y, 0, 0, 0);
  assert(air_ssa_b_end_ret(&b, diff));
  assert(air_ssa_b_seal(&b));
  Fn1 extend = (Fn1)jit_compile_x64(&f, &sz);
  uint8_t byte = 0xff;
  assert(extend((uintptr_t)&byte) == 256);
  byte = 127;
  assert(extend((uintptr_t)&byte) == 0);
  jit_free((void *)extend, sz);
  air_function_free(&f);
}
static void test_ssa_fence(void) {
  AirFunction f;
  AirSsaBuilder b;
  init_ssa_fn(&f, &b, 1);
  assert(air_ssa_b_block(&b, NULL, 0, NULL) == 0);
  uint32_t x = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
  air_ssa_b_emit(&b, AIR_FENCE, AIR_ORD_SEQ_CST, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
  assert(air_ssa_b_end_ret(&b, x));
  assert(air_ssa_b_seal(&b));
  size_t sz;
  unsigned char *fn = jit_compile_x64(&f, &sz);
  int found = 0;
  for (size_t i = 0; i + 2 < sz; i++)
    if (fn[i] == 0x0f && fn[i + 1] == 0xae && fn[i + 2] == 0xf0)
      found = 1;
  assert(found);
  jit_free(fn, sz);
  air_function_free(&f);
}
static void test_ssa_select(void) {
  AirFunction f;
  AirSsaBuilder b;
  init_ssa_fn(&f, &b, 2);
  for (unsigned i = 0; i < 4; i++)
    assert(air_ssa_b_reserve_block_id(&b) == i);
  assert(air_ssa_b_begin_block_id(&b, 0, NULL, NULL, 0, NULL, 1) == 0);
  uint32_t a = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
  uint32_t x = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
  uint32_t z = emit_imm(&b, AIR_U64, 0), one = emit_imm(&b, AIR_U64, 1);
  uint32_t c = air_ssa_b_emit(&b, AIR_ICMP, 0, AIR_BOOL, AIR_FORM_REG, a, z, 0, AIR_CC_NE, 0);
  uint32_t sel = air_ssa_b_emit(&b, AIR_ICMP, 0, AIR_BOOL, AIR_FORM_REG, x, z, 0, AIR_CC_NE, 0);
  uint32_t u = emit_imm(&b, AIR_U64, 17), v = emit_imm(&b, AIR_U64, 23),
           w = emit_imm(&b, AIR_U64, 7);
  uint32_t s = air_ssa_b_emit(&b, AIR_SELECT, 0, AIR_U64, AIR_FORM_REG, sel, u, v, 0, 0);
  assert(air_ssa_b_end_jnz(&b, c, 1, NULL, 0, 2, NULL, 0));
  assert(air_ssa_b_begin_block_id(&b, 1, NULL, NULL, 0, NULL, 2) == 1);
  assert(air_ssa_b_end_jmp(&b, 3, &w, 1));
  assert(air_ssa_b_begin_block_id(&b, 2, NULL, NULL, 0, NULL, 3) == 2);
  assert(air_ssa_b_end_jmp(&b, 3, &s, 1));
  AirType t = AIR_U64;
  uint32_t phi;
  assert(air_ssa_b_begin_block_id(&b, 3, &t, NULL, 1, &phi, 4) == 3);
  uint32_t r = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, phi, one, 0, 0, 0);
  assert(air_ssa_b_end_ret(&b, r));
  assert(air_ssa_b_seal(&b));
  assert(air_valid(&f));
  uint32_t keep = f.block[2].edge_first;
  f.block[2].edge_first = f.block[1].edge_first;
  assert(!air_ssa_fn_verify(&f));
  f.block[2].edge_first = keep;
  assert(air_ssa_fn_verify(&f));
  size_t sz;
  Fn2 fn = (Fn2)jit_compile_x64(&f, &sz);
  assert(fn(0, 0) == 8 && fn(0, 1) == 8);
  assert(fn(1, 0) == 24 && fn(1, 1) == 18);
  jit_free((void *)fn, sz);
  air_function_free(&f);
}

/* 7. Direct SSA VPlan-lite Counted-Loop Recognition, Storage Fill Lowering, and Safe SETVL Tail */
static void test_ssa_vplan_fill(unsigned count, int reversed, int live_out) {
  AirFunction f;
  AirSsaBuilder b;
  init_ssa_fn(&f, &b, 1);
  f.loop_vectorize = 1;

  uint32_t b_pre = air_ssa_b_reserve_block_id(&b);
  uint32_t b_hdr = air_ssa_b_reserve_block_id(&b);
  uint32_t b_ex  = air_ssa_b_reserve_block_id(&b);

  assert(air_ssa_b_begin_block_id(&b, b_pre, NULL, NULL, 0, NULL, 1) == b_pre);
  uint32_t dst = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
  uint32_t z = emit_imm(&b, AIR_U64, 0);
  uint32_t one = emit_imm(&b, AIR_U64, 1);
  uint32_t limit = emit_imm(&b, AIR_U64, count);
  uint32_t fill_b = emit_imm(&b, AIR_U64, 0x3c);
  assert(air_ssa_b_end_jmp(&b, b_hdr, &z, 1));

  AirType ht[1] = {AIR_U64};
  uint32_t hp[1];
  assert(air_ssa_b_begin_block_id(&b, b_hdr, ht, NULL, 1, hp, 2) == b_hdr);
  uint32_t iv = hp[0];
  uint32_t ptr = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, dst, iv, 0, 0, 0);
  air_ssa_b_emit(&b, AIR_STORE, 0, AIR_U64, AIR_FORM_REG, ptr, fill_b, 0, 1, 0);
  uint32_t iv1 = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, iv, one, 0, 0, 0);
  uint32_t cmp = air_ssa_b_emit(&b, AIR_ICMP, 0, AIR_BOOL, AIR_FORM_REG, iv1, limit, 0, AIR_CC_ULT, 0);
  if (reversed)
    assert(air_ssa_b_end_jnz(&b, cmp, b_hdr, &iv1, 1, b_ex, NULL, 0));
  else
    assert(air_ssa_b_end_jnz(&b, cmp, b_ex, NULL, 0, b_hdr, &iv1, 1));

  assert(air_ssa_b_begin_block_id(&b, b_ex, NULL, NULL, 0, NULL, 3) == b_ex);
  assert(air_ssa_b_end_ret(&b, live_out ? ptr : dst));

  assert(air_ssa_b_seal(&b));

  AirPassState ps;
  air_pass_state_init(&ps, &f);
  const AirLoopInfo *li = air_ps_loops(&ps);
  const AirAaFacts *aa = air_ps_aa(&ps);
  AirSsaVpPlan plan;
  assert(air_ssavp_analyze(&f, li, aa, AIR_TARGET_X64_SYSV, &plan) == !reversed);
  if (!reversed) {
    assert(plan.kind == AIR_SSAVP_FILL && plan.elem_width == 1);
    assert(air_ssavp_execute_storage_fill(&f, &plan) == (!live_out && count <= 128));
    assert(air_ssa_fn_verify(&f));
  }
  air_pass_state_dispose(&ps);

  size_t sz = 0;
  Fn1 fn = (Fn1)jit_compile_x64(&f, &sz);
  uint8_t buf[130] = {0};
  unsigned written = reversed ? 1u : count;
  assert(fn((uintptr_t)buf) == (uintptr_t)(buf + (live_out ? written - 1u : 0u)));
  for (unsigned k = 0; k < sizeof buf; k++) assert(buf[k] == (k < written ? 0x3c : 0));
  jit_free((void *)fn, sz);
  air_function_free(&f);

}

static void test_ssa_vplan_and_setvl_tail(void) {
  test_ssa_vplan_fill(64, 0, 0);
  test_ssa_vplan_fill(64, 1, 0);
  test_ssa_vplan_fill(64, 0, 1);
  test_ssa_vplan_fill(128, 0, 0);
  test_ssa_vplan_fill(129, 0, 0);

  AirFunction tf;
  AirSsaBuilder tb;
  init_ssa_fn(&tf, &tb, 3);
  assert(air_ssa_b_block(&tb, NULL, 0, NULL) == 0);
  uint32_t sp = air_ssa_b_emit(&tb, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
  uint32_t dp = air_ssa_b_emit(&tb, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
  uint32_t rem = air_ssa_b_emit(&tb, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 2);
  uint32_t vld = air_ssavp_emit_setvl_tail_load(&tb, AIR_I32, sp, rem);
  uint32_t vst = air_ssavp_emit_setvl_tail_store(&tb, AIR_I32, dp, vld, rem);
  assert(air_ssa_b_end_ret(&tb, dp));
  assert(air_ssa_b_seal(&tb));
  assert(tf.v[vld].op == AIR_SVEC_LOAD && air_form_kind(tf.v[vld].form) == AIR_FORM_SPAN);
  assert(tf.v[tf.v[vld].b].op == AIR_SVEC_SETVL);
  assert(tf.v[vst].op == AIR_SVEC_STORE && air_form_kind(tf.v[vst].form) == AIR_FORM_SPAN);
  assert(tf.v[tf.v[vst].c].op == AIR_SVEC_SETVL);
  /* Default SysV uses four i32 lanes. Place both ends against guard pages,
   * including rem=0 where neither pointer is accessible. */
  size_t sz;
  Fn3 tail = (Fn3)jit_compile_x64(&tf, &sz);
  long page = sysconf(_SC_PAGESIZE);
  assert(page >= 64);
  uint8_t *map = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(map != MAP_FAILED);
  assert(mprotect(map + page, page, PROT_NONE) == 0);
  assert(mprotect(map + 3 * page, page, PROT_NONE) == 0);
  for (unsigned n = 0; n <= 5; n++) {
    size_t bytes = (n < 4 ? n : 4) * sizeof(uint32_t);
    uint8_t *src = map + page - bytes, *dst = map + 3 * page - bytes;
    for (size_t j = 0; j < bytes; j++) src[j] = (uint8_t)(j + 1);
    memset(dst - 1, 0xa5, bytes + 1);
    assert(tail((uintptr_t)src, (uintptr_t)dst, n) == (uintptr_t)dst);
    assert(dst[-1] == 0xa5 && (!bytes || !memcmp(src, dst, bytes)));
  }
  assert(munmap(map, 4 * page) == 0);
  jit_free((void *)tail, sz);
  air_function_free(&tf);
  puts("  [PASS] SSA VPlan-lite recognition, storage-fill lowering, and explicit SETVL tails");
}

/* 8. Shared Coproc Provider Slot + CPU SIMD AirCoprocOps + Ready Batching */
static void test_cpu_simd_coproc_and_batch(void) {
  const AirCoprocOps *cpu_ops = air_get_cpu_simd_coproc_ops();
  assert(cpu_ops && cpu_ops->slot_live && cpu_ops->liveness_and_interference &&
         cpu_ops->batch_liveness_and_interference && cpu_ops->csr_fixpoint);
  air_register_coproc_ops(cpu_ops);
  assert(air_get_coproc_ops() == cpu_ops);

  /* Test CPU SIMD dense csr_fixpoint on a 3-block loop (0 -> 1 <-> 1 -> 2). */
  uint32_t off[4] = {0, 1, 3, 3};
  uint32_t to[3] = {1, 1, 2};
  uint64_t def[3] = {1ULL << 0, 1ULL << 1, 0};
  uint64_t use[3] = {0, (1ULL << 0) | (1ULL << 1), 1ULL << 1};
  uint64_t live_in[3] = {0}, live_out[3] = {0};
  int conv = 0;
  assert(cpu_ops->csr_fixpoint(3, 1, 16, off, to, use, def, live_in, live_out, &conv));
  assert(conv);
  assert(live_in[2] == (1ULL << 1));
  assert(live_in[1] == ((1ULL << 0) | (1ULL << 1)));
  assert(live_out[0] == ((1ULL << 0) | (1ULL << 1)));

  /* Test air_compile_batch with non-null CPU SIMD coproc provider! */
  AirFunction fns[2];
  for (int fi = 0; fi < 2; fi++) {
    AirSsaBuilder b;
    init_ssa_fn(&fns[fi], &b, 2);
    assert(air_ssa_b_block(&b, NULL, 0, NULL) == 0);
    uint32_t x = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 0);
    uint32_t y = air_ssa_b_emit(&b, AIR_ARG, 0, AIR_U64, AIR_FORM_REG, 0, 0, 0, 0, 1);
    uint32_t k = emit_imm(&b, AIR_U64, (uint64_t)(fi + 5));
    uint32_t s = air_ssa_b_emit(&b, AIR_ADD, 0, AIR_U64, AIR_FORM_REG, x, y, 0, 0, 0);
    uint32_t r = air_ssa_b_emit(&b, AIR_MUL, 0, AIR_U64, AIR_FORM_REG, s, k, 0, 0, 0);
    assert(air_ssa_b_end_ret(&b, r));
    assert(air_ssa_b_seal(&b));
  }
  AirFunction *ptrs[2] = {&fns[0], &fns[1]};
  AirMachineCode codes[2] = {{0}, {0}};
  AirCompileError errs[2] = {{0}, {0}};
  assert(air_compile_batch(AIR_TARGET_X64_SYSV, ptrs, NULL, codes, NULL, errs, 2));
  assert(codes[0].size > 0 && codes[1].size > 0);
  for (int fi = 0; fi < 2; fi++) {
    air_machine_code_dispose(&codes[fi]);
    air_function_free(&fns[fi]);
  }
  air_register_coproc_ops(NULL);
  puts("  [PASS] shared coproc slot, CPU SIMD dense liveness/interference, and batch compile");
}

/* Physical block order is 0,1,2 but execution order is 0,2,1. Expanding
 * ABS in block 1 shifts the producer in block 2. Never reuse its old ID. */
static void test_late_dominator(void) {
  AirFunction f;
  AirSsaBuilder b;
  init_ssa_fn(&f, &b, 1);
  assert(air_ssa_b_block(&b, NULL, 0, NULL) == 0);
  uint32_t x = air_ssa_b_emit_val(&b, (AirValue){.op=AIR_ARG, .type=AIR_I64});
  uint32_t dead = emit_imm(&b, AIR_I64, 42);
  assert(air_ssa_b_end_jmp(&b, 2, NULL, 0));
  assert(air_ssa_b_block(&b, NULL, 0, NULL) == 1);
  uint32_t use = air_ssa_b_emit_val(&b, (AirValue){.op=AIR_ABS, .type=AIR_I64});
  assert(air_ssa_b_end_ret(&b, use));
  assert(air_ssa_b_block(&b, NULL, 0, NULL) == 2);
  uint32_t def = air_ssa_b_emit_val(&b, (AirValue){.op=AIR_NEG, .type=AIR_I64, .a=x});
  assert(air_ssa_b_end_jmp(&b, 1, NULL, 0));
  f.v[use].a = def;
  assert(air_ssa_b_seal(&b));
  assert(air_ssa_erase(&f, dead));
  assert(air_direct_ssa_optimize(&f, NULL, NULL));
  assert(f.nv == 3 && air_ssa_fn_verify(&f));
  assert(air_ssa_lower_cisc_ops(AIR_TARGET_X64_SYSV, &f));
  assert(air_ssa_fn_verify(&f) && air_valid(&f));
  size_t size;
  Fn1 fn = (Fn1)jit_compile_x64(&f, &size);
  assert(fn(7) == 7 && fn((uint64_t)-13) == 13);
  jit_free((void *)fn, size);
  air_function_free(&f);
}

static void test_mulwide32(void) {
  for (int sign = 0; sign < 2; sign++) {
    AirFunction f;
    AirSsaBuilder b;
    init_ssa_fn(&f, &b, 2);
    assert(air_ssa_b_block(&b, NULL, 0, NULL) == 0);
    AirType t = sign ? AIR_I32 : AIR_U32;
    uint32_t x = air_ssa_b_emit_val(&b, (AirValue){.op=AIR_ARG, .type=t});
    uint32_t y = air_ssa_b_emit_val(&b, (AirValue){.op=AIR_ARG, .type=t, .imm=1});
    uint32_t low = air_ssa_b_emit_val(&b, (AirValue){.op=AIR_MULWIDE, .mode=sign,
                                                     .type=t, .a=x, .b=y});
    uint32_t high = air_ssa_b_result(&b, low, 1, t);
    uint32_t ret = air_ssa_b_emit_val(&b, (AirValue){.op=AIR_ZEXT, .type=AIR_U64, .a=high, .aux=4});
    assert(air_ssa_b_end_ret(&b, ret) && air_ssa_b_seal(&b));
    size_t size;
    Fn2 fn = (Fn2)jit_compile_x64(&f, &size);
    uint64_t cases[] = {0, 1, 0x7fffffffu, 0x80000000u, UINT64_C(0xdeadbeefffffffff)};
    for (unsigned i=0; i<AIR_ARRAY_COUNT(cases); i++)
      for (unsigned j=0; j<AIR_ARRAY_COUNT(cases); j++) {
        uint64_t a = cases[i], c = cases[j];
        uint64_t product = sign ? (uint64_t)((int64_t)(int32_t)a * (int32_t)c)
                                : (uint64_t)(uint32_t)a * (uint32_t)c;
        assert(fn(a,c) == (product >> 32));
      }
    jit_free((void *)fn, size);
    air_function_free(&f);
  }
}

int main(void) {
  puts("test_air_unified_ssa:");
  test_builder_and_verifier();
  test_late_dominator();
  test_mulwide32();
  test_tombstone_edits_and_cas_preservation();
  test_direct_ssa_optimizers();
  test_parallel_phi_swap_and_dup_edges();
  test_cisc_and_z_ops_native_x64();
  test_s390x_z_emitters();
  test_ssa_mem();
  test_ssa_fence();
  test_ssa_select();
  test_ssa_vplan_and_setvl_tail();
  test_cpu_simd_coproc_and_batch();
  puts("ALL UNIFIED SSA TESTS PASSED!");
  return 0;
}
