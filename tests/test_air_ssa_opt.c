/* Unit tests for unified canonical AirSsa fixpoint optimizer (block_ssa_opt.h
 * + block_mem_opt.h):
 *   1. Cross-guard GVN: reuse `r << 5` across `if (cond) return 0;` guard
 *   2. SCCP constant propagation + branch/switch folding + dead edge pruning
 *   3. Unified SSA LICM: hoist loop-invariant pure op & invariant load (with
 *      lazy split preheader on zero-trip guarded loop)
 *   4. Dominated load forwarding across guards (`p->seg`) + store-to-load + DSE
 *   5. Alias safety: calls, volatile accesses, aliasing stores, and loop-backedge
 *      clobbers MUST block load forwarding!
 */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/block_ssa_opt.h"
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

static uint64_t interp_mem(const AirFunction *f, const uint64_t *args,
                           size_t argc) {
  uint64_t res = 0;
  AirInterpretStatus st = air_interpret_memory(f, args, argc, 100000u, 4096u, &res);
  assert(st == AIR_INTERPRET_OK);
  return res;
}

static unsigned count_op(const AirFunction *f, AirOp op) {
  unsigned n = 0;
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == op) n++;
  return n;
}

/* 1. Cross-guard GVN:
 *    t1 = r << 5;
 *    if (t1 == 0) return 0;
 *    t2 = r << 5;   // MUST be reused from t1!
 *    return t2 + 7;
 */
static void test_cross_guard_gvn(void) {
  uint8_t pf[] = {0};
  AirVar vars[] = {{.type = AIR_U64}};
  AirValue v[] = {
      /* b0: var0 = arg0; t1 = arg0 << 5; jnz(t1, b2, b1) */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 5},
      {.op = AIR_SHL, .type = AIR_U64, .a = 0, .b = 2},
      /* b1 (early return 0) */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      /* b2 (after guard): recompute r << 5 with fresh VGET and fresh IMM(5) */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 5},
      {.op = AIR_SHL, .type = AIR_U64, .a = 5, .b = 6},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 7},
      {.op = AIR_ADD, .type = AIR_U64, .a = 7, .b = 8},
  };
  AirBlock b[] = {
      {.start = 0, .end = 4, .exit = AIR_JNZ, .result = 3, .target = 2, .target_false = 1, .flags = AIR_BLOCK_EXPLICIT_FALSE},
      {.start = 4, .end = 5, .exit = AIR_RET, .result = 4},
      {.start = 5, .end = 10, .exit = AIR_RET, .result = 9},
  };
  AirFunction f = {
      AIR_LITERAL(v, b),
      .vars = vars, .nvars = 1,
      .argc = 1, .param_f64 = pf,
  };
  assert(air_valid(&f));
  assert(count_op(&f, AIR_SHL) == 2);

  /* A fresh-prune witness is true only immediately after a changing final
   * round. A later unchanged pass must invalidate it. Verify the sealed
   * fast path against ordinary destruction, which still prunes new edits. */
  AirSsaOptConfig one = {.max_rounds = 1, .enable_gvn = 1};
  AirSsa quick;
  AirSsaOptStats qs;
  int freshly_pruned = -1;
  assert(air_ssa_build(&f, &quick));
  assert(air_ssa_optimize_impl(&quick, &one, &qs, &freshly_pruned));
  assert(freshly_pruned && air_ssa_verify(&quick));
  AirFunction fast, slow;
  assert(air_ssa_destroy_impl(&quick, &fast, freshly_pruned));
  assert(!air_ssa_optimize_impl(&quick, &one, &qs, &freshly_pruned));
  assert(!freshly_pruned);
  assert(air_ssa_add_inst(&quick, 0, (AirSsaVal){.op = AIR_IMM,
                    .type = AIR_U64, .imm = UINT64_C(0xbadc0ffee)}));
  assert(air_ssa_destroy(&quick, &slow));
  assert(fast.nv == slow.nv && fast.nb == slow.nb);
  for (unsigned i = 0; i < slow.nv; i++) {
    assert(fast.v[i].op == slow.v[i].op && fast.v[i].imm == slow.v[i].imm);
    assert(slow.v[i].op != AIR_IMM || slow.v[i].imm != UINT64_C(0xbadc0ffee));
  }
  air_ssa_destroy_free(&fast); air_ssa_destroy_free(&slow); air_ssa_free(&quick);

  AirSsa ssa;
  assert(air_ssa_build(&f, &ssa));
  AirSsaOptStats st = {0};
  assert(air_ssa_optimize(&ssa, NULL, &st));
  assert(st.gvn_reused >= 1);
  assert(air_ssa_verify(&ssa));

  AirFunction out;
  assert(air_ssa_destroy(&ssa, &out));
  assert(count_op(&out, AIR_SHL) == 1); /* second `r << 5` eliminated! */

  uint64_t cases[] = {0, 1, 3, 100};
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    uint64_t exp = interp_mem(&f, &cases[i], 1);
    assert(interp_mem(&out, &cases[i], 1) == exp);
  }

  air_ssa_destroy_free(&out);
  air_ssa_free(&ssa);
}

/* 2. SCCP constant propagation + JNZ branch folding + unreachable block pruning. */
static void test_sccp_branch_fold(void) {
  uint8_t pf[] = {0};
  AirVar vars[] = {{.type = AIR_U64}};
  AirValue v[] = {
      /* b0: x = 42; cond = (x == 42); jnz(cond, b2, b1) */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 42},
      {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 42},
      {.op = AIR_ICMP, .type = AIR_U64, .a = 0, .b = 2, .aux = AIR_CC_EQ},
      /* b1 (dead false arm): x = arg0 + 999 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 999},
      {.op = AIR_ADD, .type = AIR_U64, .a = 4, .b = 5},
      {.op = AIR_VSET, .type = AIR_U64, .a = 6, .imm = 0},
      /* b2 (live true arm): x = x + 8 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 8},
      {.op = AIR_ADD, .type = AIR_U64, .a = 8, .b = 9},
      {.op = AIR_VSET, .type = AIR_U64, .a = 10, .imm = 0},
      /* b3 (join): return x * 2 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 2},
      {.op = AIR_MUL, .type = AIR_U64, .a = 12, .b = 13},
  };
  AirBlock b[] = {
      {.start = 0, .end = 4, .exit = AIR_JNZ, .result = 3, .target = 2, .target_false = 1, .flags = AIR_BLOCK_EXPLICIT_FALSE},
      {.start = 4, .end = 8, .exit = AIR_JMP, .target = 3},
      {.start = 8, .end = 12, .exit = AIR_JMP, .target = 3},
      {.start = 12, .end = 15, .exit = AIR_RET, .result = 14},
  };
  AirFunction f = {
      AIR_LITERAL(v, b),
      .vars = vars, .nvars = 1,
      .argc = 1, .param_f64 = pf,
  };
  assert(air_valid(&f));

  AirSsa ssa;
  assert(air_ssa_build(&f, &ssa));
  AirSsaOptStats st = {0};
  assert(air_ssa_optimize(&ssa, NULL, &st));
  assert(st.sccp_branches >= 1);
  assert(st.sccp_consts >= 2);
  assert(!ssa.flow.reachable[1]); /* b1 pruned! */
  assert(air_ssa_verify(&ssa));

  AirFunction out;
  assert(air_ssa_destroy(&ssa, &out));
  assert(out.nb == 3); /* b1 dropped! */
  assert(count_op(&out, AIR_MUL) == 0); /* folded to 100! */
  uint64_t a0 = 12345;
  assert(interp_mem(&f, &a0, 1) == 100u);
  assert(interp_mem(&out, &a0, 1) == 100u);

  air_ssa_destroy_free(&out);
  air_ssa_free(&ssa);
}

/* Constant-phi and successor terminator folding must preserve one
 * consistent snapshot of the SSA analysis. Exercise branch and switch,
 * with either matching or non-matching constant, under both inputs. */
static void test_sccp_phi_successor(void) {
  uint8_t pf[] = {0};
  AirVar vars[] = {{.type = AIR_U64}};
  for (unsigned mode = 0; mode < 2; mode++)
    for (unsigned c = 0; c < 2; c++) {
      AirValue v[] = {
        {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
        {.op = AIR_IMM, .type = AIR_U64, .imm = c},
        {.op = AIR_VSET, .type = AIR_U64, .a = 1, .imm = 0},
        {.op = AIR_IMM, .type = AIR_U64, .imm = c},
        {.op = AIR_VSET, .type = AIR_U64, .a = 3, .imm = 0},
        {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
        {.op = AIR_IMM, .type = AIR_U64, .imm = 10},
        {.op = AIR_IMM, .type = AIR_U64, .imm = 20},
      };
      AirBlock b[] = {
        {.start=0, .end=1, .exit=AIR_JNZ, .result=0, .target=1,
         .target_false=2, .flags=AIR_BLOCK_EXPLICIT_FALSE},
        {.start=1, .end=3, .exit=AIR_JMP, .target=3},
        {.start=3, .end=5, .exit=AIR_JMP, .target=3},
        {.start=5, .end=5, .exit=AIR_JMP, .target=4},
        {.start=5, .end=6, .exit=AIR_JNZ, .result=5, .target=6,
         .target_false=5, .flags=AIR_BLOCK_EXPLICIT_FALSE},
        {.start=6, .end=7, .exit=AIR_RET, .result=6},
        {.start=7, .end=8, .exit=AIR_RET, .result=7},
      };
      AirSwitch sw = {.start=0, .count=1, .default_block=5};
      AirSwitchCase sc = {.key=1, .block=6};
      AirFunction f = {
        AIR_LITERAL(v,b), .vars=vars, .nvars=1,
        .argc=1, .param_f64=pf,
      };
      if (mode) {
        b[4].exit=AIR_SWITCH; b[4].target=0;
        b[4].target_false=0; b[4].flags=0;
        f.switches=&sw; f.nswitches=1; f.switchcap=1;
        f.switch_cases=&sc; f.nswitch_cases=1; f.switch_casecap=1;
      }
      assert(air_valid(&f));
      AirSsa ssa;
      assert(air_ssa_build(&f, &ssa));
      AirSsaOptStats st={0};
      assert(air_ssa_sccp_pass(&ssa, &st) > 0);
      assert(st.sccp_branches >= 1);
      assert(ssa.blocks[4].exit == AIR_JMP);
      assert(ssa.blocks[4].target == (c ? 6u : 5u));
      assert(air_ssa_verify(&ssa));
      AirFunction out;
      assert(air_ssa_destroy(&ssa, &out));
      for (uint64_t arg=0; arg<2; arg++) {
        /* The scalar interpreter intentionally excludes AIR_SWITCH. */
        if (!mode) assert(interp_mem(&f, &arg, 1) == (c ? 20u : 10u));
        assert(interp_mem(&out, &arg, 1) == (c ? 20u : 10u));
#if defined(__linux__) && defined(__x86_64__)
        assert(jit_run2(&f, arg, 0) == (c ? 20u : 10u));
        assert(jit_run2(&out, arg, 0) == (c ? 20u : 10u));
#endif
      }
      air_ssa_destroy_free(&out);
      air_ssa_free(&ssa);
    }
}

/* A switch reached on one side of a dynamic diamond must contribute its
 * own live input to the exit phi. Exercise an immediate and a later-resolved
 * bool phi, both case and default, plus a nonconstant selector control. */
static void test_sccp_bool_switch_edges(void) {
  uint8_t pf[] = {0, 0};
  for (unsigned mode=0; mode<3u; mode++)
    for (unsigned key=0; key<=1u; key++) {
      AirVar vars[] = {{.type=AIR_U64}, {.type=AIR_BOOL}};
      AirValue v[] = {
        {.op=AIR_ARG,.type=AIR_U64,.imm=0},                         /* b0 */
        {.op=AIR_IMM,.type=AIR_U64,.imm=11},                        /* b1 */
        {.op=AIR_VSET,.type=AIR_U64,.imm=0,.a=1},
        {.op=AIR_ARG,.type=AIR_U64,.imm=1},                         /* b2 */
        {.op=AIR_IMM,.type=AIR_BOOL,.imm=key},                      /* b3 */
        {.op=AIR_VSET,.type=AIR_BOOL,.imm=1,.a=4},
        {.op=AIR_IMM,.type=AIR_BOOL,.imm=mode==2u ? !key : key},    /* b4 */
        {.op=AIR_VSET,.type=AIR_BOOL,.imm=1,.a=6},
        {.op=AIR_IMM,.type=AIR_U64,.imm=23},                        /* b5 */
        {.op=AIR_VSET,.type=AIR_U64,.imm=0,.a=8},
        {.op=mode ? AIR_VGET : AIR_IMM,.type=AIR_BOOL,.imm=mode ? 1u : key},
        {.op=AIR_VGET,.type=AIR_U64,.imm=0},                        /* b6 */
        {.op=AIR_IMM,.type=AIR_U64,.imm=42},                        /* b7 */
      };
      AirBlock b[] = {
        {.start=0,.end=1,.exit=AIR_JNZ,.result=0,.target=2},
        {.start=1,.end=3,.exit=AIR_JMP,.target=6},
        {.start=3,.end=4,.exit=AIR_JNZ,.result=3,.target=4},
        {.start=4,.end=6,.exit=AIR_JMP,.target=5},
        {.start=6,.end=8,.exit=AIR_JMP,.target=5},
        {.start=8,.end=11,.exit=AIR_SWITCH,.result=10,.target=0},
        {.start=11,.end=12,.exit=AIR_RET,.result=11},
        {.start=12,.end=13,.exit=AIR_RET,.result=12},
      };
      AirSwitch sw={.count=1,.default_block=key ? 7u : 6u};
      AirSwitchCase sc={.key=1,.block=key ? 6u : 7u};
      AirFunction f={AIR_LITERAL(v,b),.argc=2,.param_f64=pf,.param_cap=2,
                     .vars=vars,.nvars=2,.varcap=2,.switches=&sw,.nswitches=1,
                     .switchcap=1,.switch_cases=&sc,.nswitch_cases=1,.switch_casecap=1};
      assert(air_valid(&f));
      AirSsa ssa;
      assert(air_ssa_build(&f,&ssa));
      if(mode) assert(ssa.blocks[5].first_phi);
      AirSsaOptStats st={0};
      (void)air_ssa_sccp_pass(&ssa,&st);
      assert(air_ssa_verify(&ssa));
      if(mode<2u) assert(ssa.blocks[5].exit==AIR_JMP && ssa.blocks[5].target==6);
      else assert(ssa.blocks[5].exit==AIR_SWITCH);
      AirFunction out;
      assert(air_ssa_destroy(&ssa,&out));
#if defined(__linux__) && defined(__x86_64__)
      for(unsigned x=0;x<2u;x++) for(unsigned y=0;y<2u;y++){
        unsigned expected=!x ? 11u : mode==2u && y ? 42u : 23u;
        assert(jit_run2(&f,x,y)==expected);
        assert(jit_run2(&out,x,y)==expected);
      }
#endif
      air_ssa_destroy_free(&out);
      air_ssa_free(&ssa);
    }
}

/* 3. Unified SSA LICM: zero-trip guarded loop computing invariant `a1 * 7`
 *    inside body -> hoisted to lazy split preheader! */
static void test_ssa_licm_split_preheader(void) {
  uint8_t pf[] = {0, 0};
  /* vars: 0=i, 1=sum, 2=n, 3=k */
  AirVar vars[] = {
      {.type = AIR_U64}, {.type = AIR_U64},
      {.type = AIR_U64}, {.type = AIR_U64},
  };
  AirValue v[] = {
      /* b0 (zero-trip guard): if (a0 > 0) goto b1 else goto b2 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 2, .imm = 0}, /* i = 0 */
      {.op = AIR_VSET, .type = AIR_U64, .a = 2, .imm = 1}, /* sum = 0 */
      {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 2}, /* n = a0 */
      {.op = AIR_VSET, .type = AIR_U64, .a = 1, .imm = 3}, /* k = a1 */
      {.op = AIR_ICMP, .type = AIR_U64, .a = 0, .b = 2, .aux = AIR_CC_UGT},
      /* b1 (loop header/body): sum += (k * 7) + i; i++; if (i < n) goto b1 else b2 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 3},         /* 8: k */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 7},          /* 9: 7 */
      {.op = AIR_MUL, .type = AIR_U64, .a = 8, .b = 9},    /* 10: INVARIANT k*7 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},         /* 11: i */
      {.op = AIR_ADD, .type = AIR_U64, .a = 10, .b = 11},  /* 12 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},         /* 13: sum */
      {.op = AIR_ADD, .type = AIR_U64, .a = 13, .b = 12},  /* 14 */
      {.op = AIR_VSET, .type = AIR_U64, .a = 14, .imm = 1},/* 15 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},          /* 16 */
      {.op = AIR_ADD, .type = AIR_U64, .a = 11, .b = 16},  /* 17: i+1 */
      {.op = AIR_VSET, .type = AIR_U64, .a = 17, .imm = 0},/* 18 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 2},         /* 19: n */
      {.op = AIR_ICMP, .type = AIR_U64, .a = 17, .b = 19, .aux = AIR_CC_ULT}, /* 20 */
      /* b2 (exit): return sum */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
  };
  AirBlock b[] = {
      {.start = 0, .end = 8, .exit = AIR_JNZ, .result = 7, .target = 1, .target_false = 2, .flags = AIR_BLOCK_EXPLICIT_FALSE},
      {.start = 8, .end = 21, .exit = AIR_JNZ, .result = 20, .target = 1, .target_false = 2, .flags = AIR_BLOCK_EXPLICIT_FALSE},
      {.start = 21, .end = 22, .exit = AIR_RET, .result = 21},
  };
  AirFunction f = {
      AIR_LITERAL(v, b),
      .vars = vars, .nvars = 4,
      .argc = 2, .param_f64 = pf,
  };
  assert(air_valid(&f));

  AirSsa ssa;
  assert(air_ssa_build(&f, &ssa));
  AirSsaOptStats st = {0};
  assert(air_ssa_optimize(&ssa, NULL, &st));
  assert(st.licm_hoists >= 1);
  assert(st.licm_splits >= 1); /* split preheader created for b0->b1! */
  assert(air_ssa_verify(&ssa));

  AirFunction out;
  assert(air_ssa_destroy(&ssa, &out));
  /* Verify MUL moved OUT of loop block 1 into split preheader! */
  unsigned mul_in_b1 = 0;
  for (unsigned i = out.block[1].start; i < out.block[1].end; i++)
    if (out.v[i].op == AIR_MUL) mul_in_b1++;
  assert(mul_in_b1 == 0);
  assert(count_op(&out, AIR_MUL) == 1);

  uint64_t cases[][2] = {{0, 11}, {1, 11}, {5, 11}, {10, 3}};
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    uint64_t exp = interp_mem(&f, cases[i], 2);
    assert(interp_mem(&out, cases[i], 2) == exp);
#if defined(__linux__) && defined(__x86_64__)
    assert(jit_run2(&out, cases[i][0], cases[i][1]) == exp);
#endif
  }

  air_ssa_destroy_free(&out);
  air_ssa_free(&ssa);
}

/* 4. Dominated load forwarding across guard (`p->seg`) + disjoint store + DSE:
 *    b0: store 8B(p+0, a1); x = load 8B(p+16); store 8B(p+8, 99);
 *        if (x == 0) return 0;
 *    b2: y = load 8B(p+16);   // MUST forward from x (p+8 is disjoint from p+16!)
 *        z = load 8B(p+0);    // MUST forward from a1 (store-to-load!)
 *        store 8B(p+8, 99);   // redundant same-value store -> eliminated!
 *        return y + z;
 */
static void test_dominated_load_forwarding(void) {
  uint8_t pf[] = {0, 0};
  AirVar vars[] = {{.type = AIR_U64}};
  AirValue v[] = {
      /* b0: 0..11 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},          /* 0: p */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},          /* 1: a1 */
      {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0}, /* 2: var0 = p */
      {.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = 1, .aux = 8}, /* 3: *(p+0)=a1 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 16},         /* 4 */
      {.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = 4},    /* 5: p+16 */
      {.op = AIR_LOAD, .type = AIR_U64, .a = 5, .aux = 8}, /* 6: x = *(p+16) */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 8},          /* 7 */
      {.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = 7},    /* 8: p+8 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 99},         /* 9 */
      {.op = AIR_STORE, .type = AIR_U64, .a = 8, .b = 9, .aux = 8}, /* 10: *(p+8)=99 */
      /* b1: return 0 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},          /* 11 */
      /* b2: reload *(p+16) and *(p+0), redundant store *(p+8)=99 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},         /* 12: p */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 16},         /* 13 */
      {.op = AIR_ADD, .type = AIR_U64, .a = 12, .b = 13},  /* 14: p+16 */
      {.op = AIR_LOAD, .type = AIR_U64, .a = 14, .aux = 8},/* 15: y = *(p+16) */
      {.op = AIR_LOAD, .type = AIR_U64, .a = 12, .aux = 8},/* 16: z = *(p+0) */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 8},          /* 17 */
      {.op = AIR_ADD, .type = AIR_U64, .a = 12, .b = 17},  /* 18: p+8 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 99},         /* 19 */
      {.op = AIR_STORE, .type = AIR_U64, .a = 18, .b = 19, .aux = 8}, /* 20 */
      {.op = AIR_ADD, .type = AIR_U64, .a = 15, .b = 16},  /* 21: y + z */
  };
  AirBlock b[] = {
      {.start = 0, .end = 11, .exit = AIR_JNZ, .result = 6, .target = 2, .target_false = 1, .flags = AIR_BLOCK_EXPLICIT_FALSE},
      {.start = 11, .end = 12, .exit = AIR_RET, .result = 11},
      {.start = 12, .end = 22, .exit = AIR_RET, .result = 21},
  };
  AirFunction f = {
      AIR_LITERAL(v, b),
      .vars = vars, .nvars = 1,
      .argc = 2, .param_f64 = pf,
  };
  assert(air_valid(&f));
  assert(count_op(&f, AIR_LOAD) == 3);
  assert(count_op(&f, AIR_STORE) == 3);

  AirSsa ssa;
  assert(air_ssa_build(&f, &ssa));
  AirSsaOptStats st = {0};
  assert(air_ssa_optimize(&ssa, NULL, &st));
  assert(st.mem_loads_fwd == 2); /* both y=*(p+16) and z=*(p+0) forwarded! */
  assert(st.mem_store_to_load == 1);
  assert(st.mem_stores_dead >= 1); /* redundant *(p+8)=99 removed! */
  assert(air_ssa_verify(&ssa));

  AirFunction out;
  assert(air_ssa_destroy(&ssa, &out));
  assert(count_op(&out, AIR_LOAD) == 1);
  assert(count_op(&out, AIR_STORE) == 2);

  /* Execute with real host memory buffer via x64 JIT! */
#if defined(__linux__) && defined(__x86_64__)
  uint64_t buf[4] = {0, 0, 55, 0};
  assert(jit_run2(&out, (uint64_t)(uintptr_t)buf, 123) == 55u + 123u);
  assert(buf[0] == 123u && buf[1] == 99u);
  buf[2] = 0;
  assert(jit_run2(&out, (uint64_t)(uintptr_t)buf, 77) == 0u);
#endif

  air_ssa_destroy_free(&out);
  air_ssa_free(&ssa);
}

/* 5. Alias safety (negative tests):
 *    (a) May-alias store through second pointer q MUST block forwarding!
 *    (b) Volatile load MUST NOT be forwarded!
 *    (c) Loop backedge store MUST block forwarding from preheader into loop!
 *    (d) Clobbering call in one diamond arm MUST block forwarding at join! */
static void test_alias_safety(void) {
  uint8_t pf[] = {0, 0};

  /* (a) May-alias store through arg1 (q) between two loads of arg0 (p). */
  {
    AirValue v[] = {
        {.op = AIR_ARG, .type = AIR_U64, .imm = 0}, /* 0: p */
        {.op = AIR_ARG, .type = AIR_U64, .imm = 1}, /* 1: q */
        {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8},
        {.op = AIR_IMM, .type = AIR_U64, .imm = 777},
        {.op = AIR_STORE, .type = AIR_U64, .a = 1, .b = 3, .aux = 8}, /* *q = 777 */
        {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8},          /* MUST NOT forward! */
        {.op = AIR_ADD, .type = AIR_U64, .a = 2, .b = 5},
    };
    AirBlock b[] = {{.start = 0, .end = 7, .exit = AIR_RET, .result = 6}};
    AirFunction f = {AIR_LITERAL(v, b), .argc = 2, .param_f64 = pf};
    AirSsa ssa;
    assert(air_ssa_build(&f, &ssa));
    AirSsaOptStats st = {0};
    air_ssa_optimize(&ssa, NULL, &st);
    assert(st.mem_loads_fwd == 0);
    AirFunction out;
    assert(air_ssa_destroy(&ssa, &out));
    assert(count_op(&out, AIR_LOAD) == 2);
#if defined(__linux__) && defined(__x86_64__)
    uint64_t cell = 10;
    /* Pass p == q == &cell: result MUST be 10 + 777 = 787! */
    assert(jit_run2(&out, (uint64_t)(uintptr_t)&cell, (uint64_t)(uintptr_t)&cell) == 787u);
#endif
    air_ssa_destroy_free(&out);
    air_ssa_free(&ssa);
  }

  /* (b) Volatile load MUST NOT be forwarded or hoisted. */
  {
    AirValue v[] = {
        {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
        {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8 | AIR_MEM_VOLATILE},
        {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8 | AIR_MEM_VOLATILE},
        {.op = AIR_ADD, .type = AIR_U64, .a = 1, .b = 2},
    };
    AirBlock b[] = {{.start = 0, .end = 4, .exit = AIR_RET, .result = 3}};
    AirFunction f = {AIR_LITERAL(v, b), .argc = 1, .param_f64 = pf};
    AirSsa ssa;
    assert(air_ssa_build(&f, &ssa));
    AirSsaOptStats st = {0};
    air_ssa_optimize(&ssa, NULL, &st);
    assert(st.mem_loads_fwd == 0);
    AirFunction out;
    assert(air_ssa_destroy(&ssa, &out));
    assert(count_op(&out, AIR_LOAD) == 2);
    air_ssa_destroy_free(&out);
    air_ssa_free(&ssa);
  }

  /* (c) Loop backedge store clobbers *p: preheader load of *p MUST NOT
   *     be forwarded into loop header load of *p! */
  {
    AirVar vars[] = {{.type = AIR_U64}, {.type = AIR_U64}, {.type = AIR_U64}};
    AirValue v[] = {
        /* b0 (preheader): x = *p; sum = 0; i = a1; p_var = p; */
        {.op = AIR_ARG, .type = AIR_U64, .imm = 0},          /* 0: p */
        {.op = AIR_ARG, .type = AIR_U64, .imm = 1},          /* 1: n */
        {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8}, /* 2: pre *p */
        {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0}, /* 3: var0 = p */
        {.op = AIR_VSET, .type = AIR_U64, .a = 1, .imm = 1}, /* 4: var1 = i */
        {.op = AIR_VSET, .type = AIR_U64, .a = 2, .imm = 2}, /* 5: var2 = sum */
        /* b1 (loop): y = *p; sum += y; *p = y + 1; i--; if (i) goto b1 else b2 */
        {.op = AIR_VGET, .type = AIR_U64, .imm = 0},         /* 6: p */
        {.op = AIR_LOAD, .type = AIR_U64, .a = 6, .aux = 8}, /* 7: MUST NOT forward from 2! */
        {.op = AIR_VGET, .type = AIR_U64, .imm = 2},         /* 8: sum */
        {.op = AIR_ADD, .type = AIR_U64, .a = 8, .b = 7},    /* 9 */
        {.op = AIR_VSET, .type = AIR_U64, .a = 9, .imm = 2}, /* 10 */
        {.op = AIR_IMM, .type = AIR_U64, .imm = 1},          /* 11 */
        {.op = AIR_ADD, .type = AIR_U64, .a = 7, .b = 11},   /* 12: y+1 */
        {.op = AIR_STORE, .type = AIR_U64, .a = 6, .b = 12, .aux = 8}, /* 13: *p = y+1 */
        {.op = AIR_VGET, .type = AIR_U64, .imm = 1},         /* 14: i */
        {.op = AIR_SUB, .type = AIR_U64, .a = 14, .b = 11},  /* 15: i-1 */
        {.op = AIR_VSET, .type = AIR_U64, .a = 15, .imm = 1},/* 16 */
        /* b2 (exit): return sum */
        {.op = AIR_VGET, .type = AIR_U64, .imm = 2},         /* 17 */
    };
    AirBlock b[] = {
        {.start = 0, .end = 6, .exit = AIR_JMP, .target = 1},
        {.start = 6, .end = 17, .exit = AIR_JNZ, .result = 15, .target = 1, .target_false = 2, .flags = AIR_BLOCK_EXPLICIT_FALSE},
        {.start = 17, .end = 18, .exit = AIR_RET, .result = 17},
    };
    AirFunction f = {
        AIR_LITERAL(v, b),
        .vars = vars, .nvars = 3,
        .argc = 2, .param_f64 = pf,
    };
    AirSsa ssa;
    assert(air_ssa_build(&f, &ssa));
    AirSsaOptStats st = {0};
    air_ssa_optimize(&ssa, NULL, &st);
    assert(st.mem_loads_fwd == 0);
    assert(st.licm_loads == 0);
    AirFunction out;
    assert(air_ssa_destroy(&ssa, &out));
    assert(count_op(&out, AIR_LOAD) == 2);
#if defined(__linux__) && defined(__x86_64__)
    uint64_t cell = 1;
    /* preheader loads 1; iter1 loads 1 -> sum=2, *p=2; iter2 loads 2 -> sum=4, *p=3; iter3 loads 3 -> sum=7, *p=4 */
    assert(jit_run2(&out, (uint64_t)(uintptr_t)&cell, 3) == 7u);
    assert(cell == 4u);
#endif
    air_ssa_destroy_free(&out);
    air_ssa_free(&ssa);
  }

  /* (d) Non-readonly call in one diamond arm MUST block load forwarding at join! */
  {
    AirVar vars[] = {{.type = AIR_U64}};
    AirCall calls[] = {{.nargs = 0, .arg_start = 0, .is_short = 0, .mem_read_only = 0}};
    AirValue v[] = {
        /* b0: x = *p; jnz(a1, b1, b2) */
        {.op = AIR_ARG, .type = AIR_U64, .imm = 0},          /* 0: p */
        {.op = AIR_ARG, .type = AIR_U64, .imm = 1},          /* 1: fn_or_cond */
        {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0}, /* 2 */
        {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8}, /* 3: *p */
        /* b1: indirect call(arg1) clobbers memory! */
        {.op = AIR_ARG, .type = AIR_U64, .imm = 1},          /* 4 */
        {.op = AIR_CALL, .type = AIR_U64, .a = 4, .aux = 0}, /* 5 */
        /* b2: empty arm */
        /* b3 (join): reload *p -> MUST NOT forward from b0! */
        {.op = AIR_VGET, .type = AIR_U64, .imm = 0},         /* 6 */
        {.op = AIR_LOAD, .type = AIR_U64, .a = 6, .aux = 8}, /* 7 */
    };
    AirBlock b[] = {
        {.start = 0, .end = 4, .exit = AIR_JNZ, .result = 1, .target = 1, .target_false = 2, .flags = AIR_BLOCK_EXPLICIT_FALSE},
        {.start = 4, .end = 6, .exit = AIR_JMP, .target = 3},
        {.start = 6, .end = 6, .exit = AIR_JMP, .target = 3},
        {.start = 6, .end = 8, .exit = AIR_RET, .result = 7},
    };
    AirFunction f = {
        AIR_LITERAL(v, b),
        .vars = vars, .nvars = 1,
        .calls = calls, .ncalls = 1,
        .argc = 2, .param_f64 = pf,
    };
    assert(air_valid(&f));
    AirSsa ssa;
    assert(air_ssa_build(&f, &ssa));
    AirSsaOptStats st = {0};
    air_ssa_optimize(&ssa, NULL, &st);
    assert(st.mem_loads_fwd == 0); /* blocked by call in b1! */
    assert(air_ssa_verify(&ssa));
    AirFunction out;
    assert(air_ssa_destroy(&ssa, &out));
    assert(count_op(&out, AIR_LOAD) == 2);
    air_ssa_destroy_free(&out);
    air_ssa_free(&ssa);
  }
}

/* The source-ID callback is independent of SSA slot numbering. A debug
 * build must optimize this guard too, with genuine locations on emitted ops,
 * and no fake locations for rematerialized values/edge moves. */
typedef struct { size_t pc[32]; unsigned id[32], n; } SsaDebugRows;
static void ssa_debug_row(void *ctx, size_t pc, unsigned id) {
  SsaDebugRows *r = ctx;
  if (pc == SIZE_MAX) { r->n = 0; return; }
  assert(r->n < 32);
  r->pc[r->n] = pc; r->id[r->n++] = id;
}
static void ssa_debug_cfi(void *ctx, size_t pc, int reg, int off) {
  (void)ctx; (void)pc; (void)reg; (void)off;
}
static void test_debug_line_ownership(void) {
  uint8_t pf[] = {0};
  AirVar vars[] = {{.type=AIR_U64}};
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0,.line=10,.debug_location=101},
    {.op=AIR_VSET,.type=AIR_U64,.a=0,.imm=0,.line=10,.debug_location=101},
    {.op=AIR_IMM,.type=AIR_U64,.imm=5,.line=11,.debug_location=102},
    {.op=AIR_SHL,.type=AIR_U64,.a=0,.b=2,.line=11,.debug_location=102},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0,.line=12,.debug_location=103},
    {.op=AIR_VGET,.type=AIR_U64,.imm=0,.line=13,.debug_location=104},
    {.op=AIR_IMM,.type=AIR_U64,.imm=5,.line=13,.debug_location=104},
    {.op=AIR_SHL,.type=AIR_U64,.a=5,.b=6,.line=13,.debug_location=104},
    {.op=AIR_IMM,.type=AIR_U64,.imm=7,.line=14,.debug_location=105},
    {.op=AIR_ADD,.type=AIR_U64,.a=7,.b=8,.line=14,.debug_location=105},
  };
  AirBlock b[] = {
    {.start=0,.end=4,.exit=AIR_JNZ,.result=3,.target=2,.target_false=1,.flags=AIR_BLOCK_EXPLICIT_FALSE},
    {.start=4,.end=5,.exit=AIR_RET,.result=4},
    {.start=5,.end=10,.exit=AIR_RET,.result=9},
  };
  SsaDebugRows rows={0};
  AirFunction f={AIR_LITERAL(v,b),.vars=vars,.nvars=1,.argc=1,.param_f64=pf,
                 .is_aot=1,.x64_debug=ssa_debug_row,.x64_debug_context=&rows};
  AirSsa ssa;
  assert(air_valid(&f) && air_ssa_build(&f,&ssa));
  AirSsaOptStats st={0};
  assert(air_ssa_optimize(&ssa,NULL,&st) && st.gvn_reused);
  AirFunction out={0};
  /* A bogus inherited ID must not escape to the producer callback. */
  AirSsaVal *marked=NULL;
  for (AirValueId i=1;i<=ssa.nvals;i++)
    if (!ssa.vals[i].dead && ssa.vals[i].debug_location) {marked=&ssa.vals[i];break;}
  assert(marked); unsigned old=marked->debug_location;
  marked->debug_location=999;
  assert(!air_ssa_destroy(&ssa,&out)); marked->debug_location=old;
  assert(air_ssa_destroy(&ssa,&out));
  assert(count_op(&out,AIR_SHL)==1);
  assert(out.x64_debug==f.x64_debug && out.x64_debug_context==&rows);
  for(unsigned i=0;i<out.nv;i++) if(out.v[i].debug_location) {
    assert(out.v[i].debug_location>=101 && out.v[i].debug_location<=105);
    assert(out.v[i].line==(int)out.v[i].debug_location-91);
  }
#if defined(__linux__) && defined(__x86_64__)
  assert(jit_run2(&out,3,0)==103);
  assert(rows.n>0);
  for(unsigned i=0;i<rows.n;i++) {
    assert(rows.id[i]>=101 && rows.id[i]<=105);
    if(i) assert(rows.pc[i]>=rows.pc[i-1]);
  }
#endif
  air_ssa_destroy_free(&out); air_ssa_free(&ssa);
  assert(air_ssa_run_canonical(&f,NULL,&out,&st));
  assert(st.gvn_reused && count_op(&out,AIR_SHL)==1);
  air_ssa_destroy_free(&out);
#if defined(__linux__) && defined(__x86_64__)
  assert(jit_run2(&f,3,0)==103);
  assert(jit_run2(&f,0,0)==0);
  assert(rows.n>0);
#endif
  f.x64_cfi=ssa_debug_cfi;
  assert(!air_ssa_build(&f,&ssa));
  f.x64_cfi=NULL;
  uint32_t counts[]={1,1,1}; f.block_counts=counts;
  assert(!air_ssa_build(&f,&ssa));
}

/* Root lookup must keep the original validity/forwarding contract, including
 * a malformed chain. A path cache may reuse topology but not alias answers. */
static void test_root_and_path_cache(void) {
  AirSsaVal vals[7] = {0};
  vals[1].root = 2; vals[2].root = 3; vals[3].root = 3;
  vals[4].root = 7; vals[5].root = 6; vals[6].root = 5;
  AirSsa ssa = {.nvals = 6, .vals = vals};
  assert(air_ssa_root(&ssa, 1) == 3 && vals[1].root == 3 && vals[2].root == 3);
  assert(air_ssa_root(&ssa, 3) == 3);
  assert(!air_ssa_root(&ssa, 0) && !air_ssa_root(&ssa, 7));
  assert(!air_ssa_root(&ssa, 4) && vals[4].root == 7);
  assert(!air_ssa_root(&ssa, 5) && vals[5].root == 6 && vals[6].root == 5);

  enum { N = 67 };
  uint32_t roff[N + 1], enter[N], leave[N], offsets[N + 1], stamps[N] = {0};
  AirBlockId from[N], queue[N];
  uint8_t reachable[N], all[N] = {0}, nonframe[N] = {0};
  unsigned edges = 0;
  for (unsigned b = 0; b < N; ++b) {
    roff[b] = edges;
    if (b) from[edges++] = b - 1;
    enter[b] = b; leave[b] = N; reachable[b] = 1;
    offsets[b] = b > 2;
  }
  roff[N] = edges; offsets[N] = 1;
  nonframe[1] = 1;
  AirMemStoreRec store = {.key = {.base_kind = AIR_MEM_BASE_FRAME,
                                    .width = 8, .offset = -16}};
  AirSsa graph = {.nb = N, .flow = {.n = N, .roff = roff, .from = from,
                                   .reachable = reachable, .enter = enter, .leave = leave}};
  AirMemSummary ms = {.clobber_all = all, .clobber_nonframe = nonframe,
                      .st_off = offsets, .stores = &store, .nstores = 1,
                      .vis_stamp = stamps, .vis_queue = queue, .epoch = UINT32_MAX};
  AirMemKey disjoint = {.base_kind = AIR_MEM_BASE_FRAME, .width = 8, .offset = -32};
  AirMemKey alias = store.key;
  AirMemKey nonlocal = {.base_kind = AIR_MEM_BASE_DATA, .width = 8};
  assert(air_mem_path_unclobbered(&graph, NULL, &ms, 0, 3, &disjoint, 0));
  assert(!air_mem_path_unclobbered(&graph, NULL, &ms, 0, 3, &alias, 0));
  assert(!air_mem_path_unclobbered(&graph, NULL, &ms, 0, 3, &nonlocal, 0));
  assert(air_mem_path_unclobbered(&graph, NULL, &ms, 0, 3, &disjoint, 0));
  /* Exactly 64 visited blocks are permitted, 65 are not, even when
   * all intervening memory effects are disjoint from this query. */
  assert(air_mem_path_unclobbered(&graph, NULL, &ms, 0, 65, &disjoint, 0));
  assert(!air_mem_path_unclobbered(&graph, NULL, &ms, 0, 66, &disjoint, 0));
  assert(!air_mem_path_unclobbered(&graph, NULL, &ms, 0, 66, &disjoint, 0));
  assert(air_mem_path_unclobbered(&graph, NULL, &ms, 1, 3, &disjoint, 0));
  assert(!air_mem_path_unclobbered(&graph, NULL, &ms, 1, 3, &alias, 0));
}

/* The solver's in-place meet is equivalent to the shared by-value lattice
 * even for unseen/overdefined cells containing nonzero logical fields. */
static void test_lattice_merge_equivalence(void) {
  const uint64_t bits[] = {0, 1, UINT64_MAX, UINT64_C(0x80000000),
                            UINT64_C(0x8000000000000000), UINT64_C(0x1020304050607080)};
  for (unsigned k = 0; k <= AIR_CLAT_OVER; ++k)
    for (unsigned t = 0; t < AIR_TYPE_COUNT; ++t)
      for (unsigned x = 0; x < sizeof bits / sizeof *bits; ++x)
        for (unsigned m = 0; m <= AIR_CLAT_OVER; ++m)
          for (unsigned u = 0; u < AIR_TYPE_COUNT; ++u)
            for (unsigned y = 0; y < sizeof bits / sizeof *bits; ++y) {
              AirConstLat a = {.kind = k, .type = (AirType)t, .imm = bits[x]};
              AirConstLat b = {.kind = m, .type = (AirType)u, .imm = bits[y]};
              AirConstLat expected = air_clat_meet(a, b), actual = a;
              int changed = air_ssa_clat_merge(&actual, &b);
              assert(expected.kind == actual.kind && expected.type == actual.type &&
                     expected.imm == actual.imm);
              assert(changed == (a.kind != expected.kind || a.type != expected.type ||
                                 a.imm != expected.imm));
            }
}

/* 6. Range-Check Combining: (x < 100 && x >= 0) -> ((u64)x <= 99),
 *    unsigned 32-bit (c >= 0x20 && c <= 0x7e) -> ((u32)(c - 0x20) <= 0x5e),
 *    and De Morgan OR (x < -10 || x > 5) -> !((u64)(x + 10) <= 15). */
static void test_range_check_combine(void) {
  uint8_t pf[1] = {0};

  /* (a) Signed 64-bit: x < 100 && x >= 0 -> 1 JNZ with AIR_CC_ULE(x, 99). */
  {
    AirVar vars[] = {{.type = AIR_I64}};
    AirValue v[] = {
        /* b0: if (x < 100) goto b1 else goto b3 */
        {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
        {.op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0},
        {.op = AIR_IMM, .type = AIR_I64, .imm = 100},
        {.op = AIR_ICMP, .type = AIR_U64, .a = 0, .b = 2, .aux = AIR_CC_SLT},
        /* b1: if (x >= 0) goto b2 else goto b3 */
        {.op = AIR_VGET, .type = AIR_I64, .imm = 0},
        {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
        {.op = AIR_ICMP, .type = AIR_U64, .a = 4, .b = 5, .aux = AIR_CC_SGE},
        /* b2: return 1 */
        {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
        /* b3: return 0 */
        {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
    };
    AirBlock b[] = {
        {.start = 0, .end = 4, .exit = AIR_JNZ, .result = 3, .target = 1, .target_false = 3, .flags = AIR_BLOCK_EXPLICIT_FALSE},
        {.start = 4, .end = 7, .exit = AIR_JNZ, .result = 6, .target = 2, .target_false = 3, .flags = AIR_BLOCK_EXPLICIT_FALSE},
        {.start = 7, .end = 8, .exit = AIR_RET, .result = 7},
        {.start = 8, .end = 9, .exit = AIR_RET, .result = 8},
    };
    AirFunction f = {AIR_LITERAL(v, b), .vars = vars, .nvars = 1, .argc = 1, .param_f64 = pf};
    assert(air_valid(&f));
    AirSsa ssa;
    assert(air_ssa_build(&f, &ssa));
    AirSsaOptStats st = {0};
    assert(air_ssa_optimize(&ssa, NULL, &st));
    assert(st.sccp_branches >= 1);
    assert(air_ssa_verify(&ssa));
    AirFunction out;
    assert(air_ssa_destroy(&ssa, &out));
    assert(out.nb == 3); /* b1 eliminated! */
    assert(count_op(&out, AIR_ICMP) == 1);
    assert(count_op(&out, AIR_SUB) == 0); /* lo == 0 needs no SUB! */
#if defined(__linux__) && defined(__x86_64__)
    int64_t cases[] = {INT64_MIN, -1000, -1, 0, 1, 50, 99, 100, 101, INT64_MAX};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      uint64_t got = jit_run2(&out, (uint64_t)cases[i], 0);
      uint64_t exp = (cases[i] >= 0 && cases[i] < 100) ? 1u : 0u;
      assert(got == exp);
    }
#endif
    air_ssa_destroy_free(&out);
    air_ssa_free(&ssa);
  }

  /* (b) Unsigned 32-bit: c >= 0x20 && c <= 0x7e -> (u32)(c - 0x20) <= 0x5e. */
  {
    AirVar vars[] = {{.type = AIR_U32}};
    AirValue v[] = {
        /* b0: c = (u32)arg0; if (c >= 0x20) goto b1 else goto b3 */
        {.op = AIR_ARG, .type = AIR_U32, .imm = 0},
        {.op = AIR_VSET, .type = AIR_U32, .a = 0, .imm = 0},
        {.op = AIR_IMM, .type = AIR_U32, .imm = 0x20},
        {.op = AIR_ICMP, .type = AIR_U64, .a = 0, .b = 2, .aux = AIR_CC_UGE},
        {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
        {.op = AIR_ICMP, .type = AIR_U64, .a = 3, .b = 4, .aux = AIR_CC_NE},
        /* b1: if (c <= 0x7e) goto b2 else goto b3 */
        {.op = AIR_VGET, .type = AIR_U32, .imm = 0},
        {.op = AIR_IMM, .type = AIR_U32, .imm = 0x7e},
        {.op = AIR_ICMP, .type = AIR_U64, .a = 6, .b = 7, .aux = AIR_CC_ULE},
        {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
        {.op = AIR_ICMP, .type = AIR_U64, .a = 8, .b = 9, .aux = AIR_CC_NE},
        /* b2: return 1 */
        {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
        /* b3: return 0 */
        {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
    };
    AirBlock b[] = {
        {.start = 0, .end = 6, .exit = AIR_JNZ, .result = 5, .target = 1, .target_false = 3, .flags = AIR_BLOCK_EXPLICIT_FALSE},
        {.start = 6, .end = 11, .exit = AIR_JNZ, .result = 10, .target = 2, .target_false = 3, .flags = AIR_BLOCK_EXPLICIT_FALSE},
        {.start = 11, .end = 12, .exit = AIR_RET, .result = 11},
        {.start = 12, .end = 13, .exit = AIR_RET, .result = 12},
    };
    AirFunction f = {AIR_LITERAL(v, b), .vars = vars, .nvars = 1, .argc = 1, .param_f64 = pf};
    assert(air_valid(&f));
    AirSsa ssa;
    assert(air_ssa_build(&f, &ssa));
    AirSsaOptStats st = {0};
    assert(air_ssa_optimize(&ssa, NULL, &st));
    assert(st.sccp_branches >= 1);
    assert(air_ssa_verify(&ssa));
    AirFunction out;
    assert(air_ssa_destroy(&ssa, &out));
    assert(out.nb == 3);
    assert(count_op(&out, AIR_ICMP) == 1);
    assert(count_op(&out, AIR_SUB) == 1);
#if defined(__linux__) && defined(__x86_64__)
    uint32_t cases[] = {0, 1, 0x1f, 0x20, 0x21, 0x5c, 0x7e, 0x7f, 0x80, 0x10000, 0xffffffffu};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      uint64_t got = jit_run2(&out, (uint64_t)cases[i], 0);
      uint64_t exp = (cases[i] >= 0x20u && cases[i] <= 0x7eu) ? 1u : 0u;
      assert(got == exp);
    }
#endif
    air_ssa_destroy_free(&out);
    air_ssa_free(&ssa);
  }
}

enum { PHI_ENTRY, PHI_G1, PHI_G2, PHI_GS, PHI_R1, PHI_R2, PHI_RS, PHI_JOIN, PHI_DEF, PHI_N };
typedef struct {
  AirFunction f;
  AirValue v[64];
  AirBlock b[PHI_N];
  AirVar var[3];
  AirSwitch sw;
  AirSwitchCase cases[4];
  uint8_t pf[3];
  unsigned nv;
} PhiRemapFixture;
static unsigned phi_put(PhiRemapFixture *t, AirOp op, AirType ty, unsigned a, unsigned b, int aux,
                        uint64_t imm) {
  unsigned i = t->nv++;
  t->v[i] = (AirValue){.op = op, .type = ty, .a = a, .b = b, .aux = aux, .imm = imm};
  return i;
}
#define I(n) phi_put(t, AIR_IMM, AIR_I64, 0, 0, 0, (uint64_t)(n))
#define ARG(n) phi_put(t, AIR_ARG, AIR_I64, 0, 0, 0, (n))
#define GET(n) phi_put(t, AIR_VGET, AIR_I64, 0, 0, 0, (n))
#define SET(n, v) phi_put(t, AIR_VSET, AIR_I64, (v), 0, 0, (n))
#define CMP(a, b, cc) phi_put(t, AIR_ICMP, AIR_BOOL, (a), (b), (cc), 0)
static void phi_make(PhiRemapFixture *t, const unsigned *order, int duplicate) {
  memset(t, 0, sizeof *t);
  unsigned map[PHI_N];
  for (unsigned k = 0; k < PHI_N; k++)
    map[order[k]] = k;
  for (unsigned k = 0; k < PHI_N; k++) {
    AirBlock *b = &t->b[k];
    b->start = t->nv;
    unsigned x, y, c;
    switch (order[k]) {
    case PHI_ENTRY:
      c = ARG(0);
      x = ARG(1);
      y = ARG(2);
      SET(0, x);
      SET(1, y);
      x = I(0);
      SET(2, x);
      b->exit = AIR_SWITCH;
      b->result = c;
      b->target = 0;
      break;
    case PHI_G1:
      x = GET(0);
      y = I(-4);
      c = CMP(x, y, AIR_CC_SLE);
      air_block_set_jnz(b, c, map[PHI_GS], map[PHI_G2]);
      break;
    case PHI_G2:
      x = GET(0);
      y = GET(1);
      c = CMP(x, y, AIR_CC_SGT);
      air_block_set_jnz(b, c, map[PHI_GS], map[PHI_JOIN]);
      break;
    case PHI_R1:
      x = GET(0);
      y = I(-4);
      c = CMP(x, y, AIR_CC_SLE);
      air_block_set_jnz(b, c, map[PHI_RS], map[PHI_R2]);
      break;
    case PHI_R2:
      x = GET(0);
      y = I(16);
      c = CMP(x, y, AIR_CC_SGT);
      air_block_set_jnz(b, c, map[PHI_RS], map[PHI_JOIN]);
      break;
    case PHI_GS:
    case PHI_RS:
      x = I(1);
      SET(2, x);
      b->exit = AIR_JMP;
      b->target = map[PHI_JOIN];
      break;
    case PHI_JOIN:
      x = GET(2);
      b->exit = AIR_RET;
      b->result = x;
      break;
    case PHI_DEF:
      x = I(-1);
      b->exit = AIR_RET;
      b->result = x;
      break;
    }
    b->end = t->nv;
  }
  t->sw = (AirSwitch){.start = 0, .count = duplicate ? 4 : 2, .default_block = map[PHI_DEF]};
  t->cases[0] = (AirSwitchCase){.key = 'g', .block = map[PHI_G1]};
  t->cases[1] = (AirSwitchCase){.key = 'r', .block = map[PHI_R1]};
  if (duplicate) {
    t->cases[2] = (AirSwitchCase){.key = 'x', .block = map[PHI_JOIN]};
    t->cases[3] = (AirSwitchCase){.key = 'y', .block = map[PHI_JOIN]};
  }
  for (unsigned i = 0; i < 3; i++)
    t->var[i] = (AirVar){.type = AIR_I64, .uses = 4};
  t->f = (AirFunction){.v = t->v,
                       .nv = t->nv,
                       .vcap = t->nv,
                       .block = t->b,
                       .nb = PHI_N,
                       .bcap = PHI_N,
                       .vars = t->var,
                       .nvars = 3,
                       .varcap = 3,
                       .switches = &t->sw,
                       .nswitches = 1,
                       .switchcap = 1,
                       .switch_cases = t->cases,
                       .nswitch_cases = duplicate ? 4 : 2,
                       .switch_casecap = 4,
                       .argc = 3,
                       .param_f64 = t->pf,
                       .param_cap = 3,
                       .is_aot = 1,
                       .heavy_opt = 1,
                       .use_cfg_analysis = 1};
}

#undef I
#undef ARG
#undef GET
#undef SET
#undef CMP

/* Range combining can redirect a predecessor across other incoming phi
 * arguments. Permute every non-entry block and include duplicate switch
 * edges. Verify both incoming edge identity and the exact slot value. */
static void test_range_phi_remap(void) {
  uint64_t rng = UINT64_C(0x9fe0c1679471342b);
  for (int duplicate = 0; duplicate <= 1; duplicate++) {
    unsigned order[PHI_N];
    for (unsigned i = 0; i < PHI_N; i++)
      order[i] = i;
    for (unsigned trial = 0; trial < 500; trial++) {
      if (trial)
        for (unsigned i = PHI_N - 1; i > 1; i--) {
          rng ^= rng << 13;
          rng ^= rng >> 7;
          rng ^= rng << 17;
          unsigned j = 1 + rng % i, tmp = order[i];
          order[i] = order[j];
          order[j] = tmp;
        }
      PhiRemapFixture t;
      phi_make(&t, order, duplicate);
      assert(air_valid(&t.f));
      AirSsa ssa;
      assert(air_ssa_build(&t.f, &ssa));
      assert(air_ssa_verify(&ssa));
      AirSsaOptStats stats = {0};
      assert(air_ssa_range_combine_pass(&ssa, &stats) == 1);
      assert(air_ssa_verify(&ssa));
      const AirFlow *g = &ssa.flow;
      unsigned seen_phi = 0;
      for (unsigned b = 0; b < ssa.nb; b++) {
        if (!g->reachable[b] || order[b] != PHI_JOIN)
          continue;
        for (AirValueId p = ssa.blocks[b].first_phi; p; p = ssa.vals[p].next) {
          const AirSsaVal *v = &ssa.vals[p];
          if (v->dead)
            continue;
          seen_phi++;
          unsigned n = 0;
          for (unsigned pred = 0; pred < ssa.nb; pred++) {
            if (!g->reachable[pred])
              continue;
            for (unsigned e = g->off[pred]; e < g->off[pred + 1]; e++) {
              if (g->to[e] != b)
                continue;
              assert(n < v->arg_count);
              const AirSsaPhiArg *arg = &ssa.phi_args[v->arg_first + n++];
              assert(arg->edge == e && arg->pred == pred);
              const AirSsaVal *root = &ssa.vals[air_ssa_root(&ssa, arg->val)];
              assert(root->op == AIR_IMM);
              assert(root->imm == (unsigned)(order[pred] == PHI_GS || order[pred] == PHI_RS));
            }
          }
          assert(n == v->arg_count);
        }
      }
      assert(seen_phi == 1);
      air_ssa_free(&ssa);
    }
  }
}

/* A missing live incoming value or conflicting parallel values must not
 * produce a partially valid phi that could be collapsed by later passes. */
static void test_phi_remap_declines(void) {
  unsigned order[PHI_N];
  for (unsigned i = 0; i < PHI_N; ++i) order[i] = i;
  for (unsigned ambiguous = 0; ambiguous < 2; ++ambiguous) {
    PhiRemapFixture t;
    phi_make(&t, order, 1);
    AirSsa ssa;
    assert(air_ssa_build(&t.f, &ssa));
    AirValueId p = ssa.blocks[PHI_JOIN].first_phi;
    assert(p && !ssa.vals[p].dead);
    AirSsaVal *phi = &ssa.vals[p];
    AirSsaPhiArg *args = ssa.phi_args + phi->arg_first;
    assert(phi->arg_count >= 4 && args[0].pred == PHI_ENTRY &&
           args[1].pred == PHI_ENTRY);
    if (ambiguous) {
      unsigned i = 2;
      while (i < phi->arg_count && args[i].pred != PHI_GS) ++i;
      assert(i < phi->arg_count);
      args[1].val = args[i].val;
    } else {
      args[0].pred = args[1].pred = PHI_DEF;
    }
    assert(air_ssa_remap_phi_inputs(&ssa, phi, PHI_JOIN) < 0);
    air_ssa_free(&ssa);
  }
}

/* Summary growth must not change block boundaries, record order, or the
 * conservative result for the 33rd retained store. Dead and unreachable
 * stores do not consume the cap; a volatile store is a barrier, not a key. */
static void test_memory_summary_store_bounds(void) {
  for (unsigned count = 0; count <= 35; count++) {
    enum { NB = 3, MAX = 128 };
    AirSsaVal vals[MAX] = {0};
    AirSsaBlock blocks[NB] = {0};
    uint8_t reachable[] = {1, 0, 1};
    uint32_t ids[MAX] = {0}, off[NB + 1];
    unsigned n = 2, total = 0;
    vals[1] = (AirSsaVal){.op = AIR_FRAME_ADDR, .root = 1, .type = AIR_U64};
    vals[2] = (AirSsaVal){.op = AIR_IMM, .root = 2, .type = AIR_U64};
    for (unsigned b = 0; b < NB; ++b) {
      off[b] = total;
      for (unsigned j = 0; j < count; ++j) {
        unsigned id = ++n;
        vals[id] = (AirSsaVal){.op = AIR_STORE, .root = id, .a = 1, .b = 2,
                               .orig_id = id, .aux = 8, .imm = id};
        if (b == 2 && j == 0) vals[id].dead = 1;
        if (b == 2 && j == 1) vals[id].aux |= AIR_MEM_VOLATILE;
        if (j) vals[id - 1].next = id; else blocks[b].first_inst = id;
        if (reachable[b] && !vals[id].dead && vals[id].aux == 8 &&
            total - off[b] < 32u) ids[total++] = id;
      }
    }
    off[NB] = total;
    AirSsa s = {.nb = NB, .nvals = n, .blocks = blocks, .vals = vals,
                .flow = {.reachable = reachable}};
    AirMemSummary ms;
    assert(air_mem_summary_build(&s, NULL, &ms));
    assert(ms.nstores == total && !memcmp(ms.st_off, off, sizeof off));
    assert(ms.clobber_all[0] == (count > 32) && !ms.clobber_all[1] &&
           ms.clobber_all[2] == (count >= 2));
    for (unsigned j = 0; j < total; ++j) {
      assert(ms.stores[j].orig_id == ids[j]);
      assert(ms.stores[j].key.base_kind == AIR_MEM_BASE_FRAME &&
             ms.stores[j].key.width == 8 && ms.stores[j].key.type_tag == ids[j]);
    }
    air_mem_summary_free(&ms);
  }
}

static void test_sccp_result_fields(void) {
  AirConstLat lat[4] = {0};
  AirSsaVal op = {.op = AIR_ARG, .type = AIR_U64};
  assert(air_ssa_sccp_update_inst(&op, lat, 3));
  assert(lat[3].kind == AIR_CLAT_OVER && lat[3].type == AIR_I64 && !lat[3].imm);
  assert(!air_ssa_sccp_update_inst(&op, lat, 3));
  lat[3] = (AirConstLat){0};
  op.op = AIR_ADD; op.a = 1; op.b = 2;
  assert(!air_ssa_sccp_update_inst(&op, lat, 3));
  assert(lat[3].kind == AIR_CLAT_UNSEEN && !lat[3].imm);
  lat[1] = lat[2] = (AirConstLat){.kind = AIR_CLAT_CONST, .type = AIR_U64, .imm = 5};
  assert(air_ssa_sccp_update_inst(&op, lat, 3));
  assert(lat[3].kind == AIR_CLAT_CONST && lat[3].type == AIR_U64 && lat[3].imm == 10);
  assert(!air_ssa_sccp_update_inst(&op, lat, 3));
  lat[2].imm = 7;
  assert(air_ssa_sccp_update_inst(&op, lat, 3));
  assert(lat[3].kind == AIR_CLAT_OVER && lat[3].type == AIR_I64 && !lat[3].imm);
}


/* Frame loop cells: two initialized, full-width cells, with an entered
 * self-loop and a separate zero-trip path. A pointer to cell A is written
 * into an ordinary frame home, so whole-frame no-escape is deliberately
 * not available. The write-through pass keeps every store. */
static void test_frame_loop_cells(void) {
  uint8_t pf[] = {0, 0};
  AirVar vars[] = {{.type=AIR_U64}};
  AirValue base[] = {
    /* b0: initialize A,B and the pointer home; n==0 skips the loop. */
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},                          /* 0 n */
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},                          /* 1 seed */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-16},       /* 2 A */
    {.op=AIR_STORE,.type=AIR_U64,.a=2,.b=1,.aux=8},             /* 3 */
    {.op=AIR_IMM,.type=AIR_U64,.imm=7},                         /* 4 */
    {.op=AIR_ADD,.type=AIR_U64,.a=1,.b=4},                      /* 5 seed+7 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},        /* 6 B */
    {.op=AIR_STORE,.type=AIR_U64,.a=6,.b=5,.aux=8},             /* 7 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-24},       /* 8 P */
    {.op=AIR_STORE,.type=AIR_U64,.a=8,.b=2,.aux=8},             /* 9 P=A */
    {.op=AIR_VSET,.type=AIR_U64,.a=0,.imm=0},                   /* 10 */
    /* b1: dedicated entered preheader */
    {.op=AIR_NOP,.type=AIR_U64},                               /* 11 */
    /* b2: one block, 2 scalar frame read/modify/write recurrences */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-16},       /* 12 */
    {.op=AIR_LOAD,.type=AIR_U64,.a=12,.aux=8},                  /* 13 old A */
    {.op=AIR_IMM,.type=AIR_U64,.imm=3},                         /* 14 */
    {.op=AIR_ADD,.type=AIR_U64,.a=13,.b=14},                    /* 15 new A */
    {.op=AIR_STORE,.type=AIR_U64,.a=12,.b=15,.aux=8},           /* 16 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},        /* 17 */
    {.op=AIR_LOAD,.type=AIR_U64,.a=17,.aux=8},                  /* 18 old B */
    {.op=AIR_IMM,.type=AIR_U64,.imm=5},                         /* 19 */
    {.op=AIR_XOR,.type=AIR_U64,.a=18,.b=19},                    /* 20 new B */
    {.op=AIR_STORE,.type=AIR_U64,.a=17,.b=20,.aux=8},           /* 21 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-24},       /* 22 */
    {.op=AIR_LOAD,.type=AIR_U64,.a=22,.aux=8},                  /* 23 P */
    {.op=AIR_NOP,.type=AIR_U64},                               /* 24 alias veto slot */
    {.op=AIR_VGET,.type=AIR_U64,.imm=0},                        /* 25 n */
    {.op=AIR_IMM,.type=AIR_U64,.imm=1},                         /* 26 */
    {.op=AIR_SUB,.type=AIR_U64,.a=25,.b=26},                    /* 27 n-1 */
    {.op=AIR_VSET,.type=AIR_U64,.a=27,.imm=0},                  /* 28 */
    /* b3: read the actual memory state (also on zero trips). */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-16},       /* 29 */
    {.op=AIR_LOAD,.type=AIR_U64,.a=29,.aux=8},                  /* 30 */
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},        /* 31 */
    {.op=AIR_LOAD,.type=AIR_U64,.a=31,.aux=8},                  /* 32 */
    {.op=AIR_XOR,.type=AIR_U64,.a=30,.b=32},                    /* 33 */
  };
  AirBlock b[] = {
    {.start=0,.end=11,.exit=AIR_JNZ,.result=0,.target=1,.target_false=3,.flags=AIR_BLOCK_EXPLICIT_FALSE},
    {.start=11,.end=12,.exit=AIR_JMP,.target=2},
    {.start=12,.end=29,.exit=AIR_JNZ,.result=27,.target=2,.target_false=3,.flags=AIR_BLOCK_EXPLICIT_FALSE},
    {.start=29,.end=34,.exit=AIR_RET,.result=33},
  };
  for(unsigned arm=0;arm<6;arm++){
    AirValue v[sizeof base/sizeof *base];memcpy(v,base,sizeof v);
    if(arm==1) v[24]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=23,.b=20,.aux=8}; /* exact alias through loaded pointer */
    if(arm==2) v[24]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=12,.b=20,.aux=4}; /* overlapping partial store */
    if(arm==3) v[13].aux|=AIR_MEM_VOLATILE;
    if(arm==4) v[3]=(AirValue){.op=AIR_NOP,.type=AIR_U64}; /* no reaching init: proof only */
    AirFunction f={AIR_LITERAL(v,b),.vars=vars,.nvars=1,.argc=2,.param_f64=pf,.frame_size=24,.is_aot=1};
    SsaDebugRows rows={0};
    if(arm==5){
      /* Original source IDs belong to surviving instructions, not new phis. */
      v[13].debug_location=101;v[13].line=10;
      v[18].debug_location=102;v[18].line=11;
      v[16].debug_location=103;v[16].line=12;
      f.x64_debug=ssa_debug_row;f.x64_debug_context=&rows;
    }
    assert(air_valid(&f));
    AirAaFacts fa={0};assert(air_aa_facts_build(&f,&fa));
    assert(!fa.frame_no_escape); /* pointer is stored into a memory home */
    AirSsa ssa;assert(air_ssa_build(&f,&ssa));
    unsigned n=air_ssa_frame_loop_cells_pass(&ssa,&fa);
    assert(n==((arm==0||arm==5)?2u:0u));
    assert(air_ssa_prune_dead(&ssa)&&air_ssa_verify(&ssa));
    AirFunction out;assert(air_ssa_destroy(&ssa,&out));
    assert(count_op(&out,AIR_STORE)==count_op(&f,AIR_STORE));
    if(arm==0||arm==5){
      assert(count_op(&out,AIR_LOAD)==count_op(&f,AIR_LOAD)-2u); /* only the two carried reads removed */
    }
    if(arm==5){
      unsigned source_rows=0;
      for(unsigned i=0;i<out.nv;i++)if(out.v[i].debug_location){
        assert(out.v[i].debug_location==103&&out.v[i].line==12&&out.v[i].op==AIR_STORE);
        ++source_rows;
      }
      assert(source_rows==1);
    }
#if defined(__linux__) && defined(__x86_64__)
    /* The small interpreter rejects native frame layouts. Execute both
       real x64 versions, including zero trips and the alias negatives. */
    if(arm<3u)for(uint64_t trips=0;trips<32;trips++){
      uint64_t seed=0x1234+trips;
      uint64_t ref=jit_run2(&f,trips,seed);
      if(arm==0)assert(ref==((seed+3*trips)^((seed+7)^(trips&1u?5u:0u))));
      assert(jit_run2(&out,trips,seed)==ref);
    }
#endif
    air_ssa_destroy_free(&out);
    air_ssa_free(&ssa);
    air_aa_facts_dispose(&fa);
  }
}

/* A canonical overwrite cannot kill the earlier store if an implicit
 * read observes it, even when both stores use exactly the same address. */
static void test_strlen_overwrite(void) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_C(0x636261)},
    {.op=AIR_STORE,.type=AIR_U64,.a=0,.b=1,.aux=8},
    {.op=AIR_STRLEN,.type=AIR_U64,.a=0},
    {.op=AIR_IMM,.type=AIR_U64},
    {.op=AIR_STORE,.type=AIR_U64,.a=0,.b=4,.aux=8},
  };
  AirBlock b[]={{.exit=AIR_NEXT},{.end=6,.exit=AIR_RET,.result=3}};
  uint8_t pf[1]={0};
  AirFunction f={AIR_LITERAL(v,b),.argc=1,.param_f64=pf,.is_aot=1};
  AirSsa s={0};
  assert(air_valid(&f) && air_ssa_build(&f,&s));
  assert(air_mem_dse_block_overwrites(&s,NULL)==0);
  air_ssa_free(&s);
#if defined(__linux__) && defined(__x86_64__)
  uint64_t cell=0;
  assert(jit_run2(&f,(uintptr_t)&cell,0)==3 && cell==0);
#endif
}

int main(void) {
  test_strlen_overwrite();
  test_frame_loop_cells();
  test_memory_summary_store_bounds();
  test_sccp_result_fields();
  test_debug_line_ownership();
  test_cross_guard_gvn();
  test_sccp_branch_fold();
  test_sccp_phi_successor();
  test_sccp_bool_switch_edges();
  test_ssa_licm_split_preheader();
  test_dominated_load_forwarding();
  test_alias_safety();
  test_root_and_path_cache();
  test_lattice_merge_equivalence();
  test_range_check_combine();
  test_range_phi_remap();
  test_phi_remap_declines();
  printf("test_air_ssa_opt: all tests passed\n");
  return 0;
}
