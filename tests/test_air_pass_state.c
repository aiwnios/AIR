/* Unit tests for AirPassState lazy cached analysis manager (include/air/pass_state.h). */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/pass_state.h"

/* Helper: build a small loop function with restrict args, AirVar slot,
 * narrow ZEXT/AND/SHL/VSET/VGET ops, and a natural loop. */
typedef struct {
  AirValue v[24];
  AirBlock b[5];
  AirVar vars[2];
  uint8_t param_f64[2];
  uint8_t param_restrict[2];
  AirFunction f;
} TestLoopFn;

static void make_loop_fn(TestLoopFn *t) {
  memset(t, 0, sizeof *t);
  /* Block 0 (entry / preheader):
   *   0: ARG 0 (restrict ptr p)
   *   1: ARG 1 (restrict ptr q)
   *   2: IMM 0xff
   *   3: AND(v0, v2) -> known upper 56 bits zero (zext8)
   *   4: VSET slot 0 = v3
   *   5: IMM 4
   *   6: SHL(v3, v5) -> known low 4 bits zero, upper 52 bits zero
   *   7: VSET slot 1 = v6
   *   JMP -> 1
   */
  t->v[0] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0};
  t->v[1] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 1};
  t->v[2] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0xffu};
  t->v[3] = (AirValue){.op = AIR_AND, .type = AIR_U64, .a = 0, .b = 2};
  t->v[4] = (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = 3, .imm = 0};
  t->v[5] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 4u};
  t->v[6] = (AirValue){.op = AIR_SHL, .type = AIR_U64, .a = 3, .b = 5};
  t->v[7] = (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = 6, .imm = 1};
  t->b[0] = (AirBlock){.start = 0, .end = 8, .exit = AIR_JMP, .target = 1};

  /* Block 1 (header):
   *   8: VGET slot 0
   *   9: IMM 0
   *  10: ICMP NE(v8, v9) -> bool
   *  JNZ v10 -> target 2 (body), fallthrough 4? Wait: JNZ fallthrough is k+1 (2), target is 4 (exit).
   */
  t->v[8]  = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 0};
  t->v[9]  = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0};
  t->v[10] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = 8, .b = 9, .aux = AIR_CC_EQ};
  t->b[1]  = (AirBlock){.start = 8, .end = 11, .exit = AIR_JNZ, .result = 10, .target = 4};

  /* Block 2 (body):
   *  11: VGET slot 0
   *  12: VGET slot 1
   *  13: ADD(v11, v12) -> low 0 bits (v11 has no trailing zeros, v12 has 4)
   *  14: IMM 1
   *  15: AND(v13, v14) -> bool
   *  16: VSET slot 0 = v15
   *  NEXT -> 3
   */
  t->v[11] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 0};
  t->v[12] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 1};
  t->v[13] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = 11, .b = 12};
  t->v[14] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 1u};
  t->v[15] = (AirValue){.op = AIR_AND, .type = AIR_U64, .a = 13, .b = 14};
  t->v[16] = (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = 15, .imm = 0};
  t->b[2]  = (AirBlock){.start = 11, .end = 17, .exit = AIR_NEXT};

  /* Block 3 (latch):
   *  17: IMM 8
   *  18: IMM 16
   *  19: ADD(v17, v18) -> exact const 24
   *  JMP -> 1
   */
  t->v[17] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 8u};
  t->v[18] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 16u};
  t->v[19] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = 17, .b = 18};
  t->b[3]  = (AirBlock){.start = 17, .end = 20, .exit = AIR_JMP, .target = 1};

  /* Block 4 (exit):
   *  20: VGET slot 1
   *  RET v20
   */
  t->v[20] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 1};
  t->b[4]  = (AirBlock){.start = 20, .end = 21, .exit = AIR_RET, .result = 20};

  t->vars[0] = (AirVar){.type = AIR_U64, .uses = 4};
  t->vars[1] = (AirVar){.type = AIR_U64, .uses = 3};
  t->param_restrict[0] = 1;
  t->param_restrict[1] = 1;

  air_function_init(&t->f);
  t->f.v = t->v;
  t->f.nv = 21;
  t->f.vcap = 24;
  t->f.block = t->b;
  t->f.nb = 5;
  t->f.bcap = 5;
  t->f.vars = t->vars;
  t->f.nvars = 2;
  t->f.varcap = 2;
  t->f.argc = 2;
  t->f.param_f64 = t->param_f64;
  t->f.param_restrict = t->param_restrict;
}

/* 1. Lazy initialization: init allocates nothing, getters populate on demand. */
static void test_lazy_init_and_reuse(void) {
  TestLoopFn t;
  make_loop_fn(&t);
  AirPassState ps;
  air_pass_state_init(&ps, &t.f);

  assert(ps.valid == 0);
  assert(ps.hits == 0 && ps.rebuilds == 0);
  assert(ps.flow.off == NULL && ps.loops.loops == NULL &&
         ps.aa.value_root == NULL && ps.known.val == NULL &&
         ps.freq.freq == NULL && ps.analysis.slab == NULL);

  /* First analysis fetch -> rebuild 1 */
  const AirAnalysis *an = air_ps_analysis(&ps);
  assert(an != NULL);
  assert(an->nv == 21 && an->nb == 5 && an->nvars == 2);
  assert(an->has_backedge == 1 && an->has_indirect == 0);
  assert(an->var_defs[0] == 2 && an->var_uses[0] == 2);
  assert(an->var_defs[1] == 1 && an->var_uses[1] == 2);
  assert(ps.valid == AIR_CACHE_ANALYSIS);
  assert(ps.rebuilds == 1 && ps.hits == 0);

  /* Repeated analysis fetch -> hit */
  assert(air_ps_analysis(&ps) == an);
  assert(ps.rebuilds == 1 && ps.hits == 1);

  /* First loops fetch lazily builds flow + loops (2 rebuilds) */
  const AirLoopInfo *li = air_ps_loops(&ps);
  assert(li != NULL && li->nloops == 1);
  assert(li->loops[0].header == 1 && li->loops[0].preheader == 0);
  assert(air_loop_depth_of(li, 1) == 1 && air_loop_depth_of(li, 0) == 0);
  assert(ps.valid == (AIR_CACHE_ANALYSIS | AIR_CACHE_FLOW | AIR_CACHE_LOOPS));
  assert(ps.rebuilds == 3 && ps.hits == 1);

  /* Subsequent flow and loops fetches -> both hits! */
  AirFlow *g = air_ps_flow(&ps);
  assert(g != NULL && g->idom != NULL);
  assert(air_ps_loops(&ps) == li);
  assert(ps.rebuilds == 3 && ps.hits == 3);

  /* Freq reuses cached flow (flow hit + freq rebuild) */
  const X64RegionFreq *rf = air_ps_freq(&ps);
  assert(rf != NULL && rf->depth[1] == 1 && rf->depth[0] == 0);
  assert(ps.rebuilds == 4 && ps.hits == 4);
  assert(air_ps_freq(&ps) == rf);
  assert(ps.rebuilds == 4 && ps.hits == 5);

  /* AA fetch -> rebuild, then hit */
  const AirAaFacts *aa = air_ps_aa(&ps);
  assert(aa != NULL && aa->nroots == 2);
  assert(air_aa_facts_root(aa, 0) == 1);
  assert(air_aa_facts_root(aa, 1) == 2);
  assert(ps.rebuilds == 5 && ps.hits == 5);
  assert(air_ps_aa(&ps) == aa);
  assert(ps.rebuilds == 5 && ps.hits == 6);

  /* Known-bits fetch -> rebuild, then hit */
  const AirKnownState *ks = air_ps_known(&ps);
  assert(ks != NULL && ks->nv == 21);
  assert(ps.rebuilds == 6 && ps.hits == 6);
  assert(air_ps_known(&ps) == ks);
  assert(ps.rebuilds == 6 && ps.hits == 7);
  assert(ps.valid == AIR_CACHE_ALL);

  air_pass_state_dispose(&ps);
  /* Safe to dispose twice */
  air_pass_state_dispose(&ps);
}

/* 2. Surgical invalidation matrix: NONE, VALUES, SLOTS, CFG, MEM. */
static void test_surgical_invalidation(void) {
  TestLoopFn t;
  make_loop_fn(&t);
  AirPassState ps;
  air_pass_state_init(&ps, &t.f);

  /* Populate all 6 caches */
  assert(air_ps_analysis(&ps) != NULL);
  assert(air_ps_loops(&ps) != NULL);
  assert(air_ps_freq_mode(&ps, 1) != NULL);
  assert(air_ps_aa(&ps) != NULL);
  assert(air_ps_known(&ps) != NULL);
  assert(ps.valid == AIR_CACHE_ALL);
  uint32_t base_rebuilds = ps.rebuilds;
  uint32_t base_hits = ps.hits;

  /* AIR_MUT_NONE invalidates nothing */
  air_pass_invalidate(&ps, AIR_MUT_NONE);
  assert(ps.valid == AIR_CACHE_ALL);
  assert(air_ps_analysis(&ps) != NULL);
  assert(air_ps_flow(&ps) != NULL);
  assert(air_ps_loops(&ps) != NULL);
  assert(air_ps_aa(&ps) != NULL);
  assert(air_ps_known(&ps) != NULL);
  assert(air_ps_freq(&ps) != NULL);
  assert(ps.rebuilds == base_rebuilds);
  assert(ps.hits == base_hits + 6);

  /* AIR_MUT_VALUES preserves FLOW | LOOPS | FREQ | AA; invalidates ANALYSIS | KNOWN */
  air_pass_invalidate(&ps, AIR_MUT_VALUES);
  assert(ps.valid == (AIR_CACHE_FLOW | AIR_CACHE_LOOPS | AIR_CACHE_FREQ | AIR_CACHE_AA));
  uint32_t r0 = ps.rebuilds, h0 = ps.hits;
  /* Flow refreshes value->block map without rebuilding CSR/idom/SCC -> HIT! */
  assert(air_ps_flow(&ps) != NULL);
  assert(air_ps_loops(&ps) != NULL);
  assert(air_ps_freq(&ps) != NULL);
  assert(air_ps_aa(&ps) != NULL);
  assert(ps.rebuilds == r0);
  assert(ps.hits == h0 + 4);
  /* Analysis & Known rebuild */
  assert(air_ps_analysis(&ps) != NULL);
  assert(air_ps_known(&ps) != NULL);
  assert(ps.rebuilds == r0 + 2);

  /* AIR_MUT_SLOTS preserves FLOW | LOOPS | FREQ | AA; invalidates ANALYSIS | KNOWN */
  air_pass_invalidate(&ps, AIR_MUT_SLOTS);
  assert(ps.valid == (AIR_CACHE_FLOW | AIR_CACHE_LOOPS | AIR_CACHE_FREQ | AIR_CACHE_AA));
  r0 = ps.rebuilds; h0 = ps.hits;
  assert(air_ps_flow(&ps) != NULL);
  assert(air_ps_loops(&ps) != NULL);
  assert(air_ps_freq(&ps) != NULL);
  assert(air_ps_aa(&ps) != NULL);
  assert(ps.rebuilds == r0 && ps.hits == h0 + 4);
  assert(air_ps_analysis(&ps) != NULL);
  assert(air_ps_known(&ps) != NULL);
  assert(ps.rebuilds == r0 + 2);

  /* AIR_MUT_CFG invalidates FLOW | LOOPS | FREQ | ANALYSIS | KNOWN, preserves AA! */
  air_pass_invalidate(&ps, AIR_MUT_CFG);
  assert(ps.valid == AIR_CACHE_AA);
  r0 = ps.rebuilds; h0 = ps.hits;
  assert(air_ps_aa(&ps) != NULL);
  assert(ps.rebuilds == r0 && ps.hits == h0 + 1);
  /* Re-requesting loops rebuilds flow + loops */
  assert(air_ps_loops(&ps) != NULL);
  assert(ps.rebuilds == r0 + 2);

  /* AIR_MUT_MEM invalidates AA | ANALYSIS | KNOWN, preserves FLOW | LOOPS | FREQ! */
  assert(air_ps_freq(&ps) != NULL);
  assert(air_ps_analysis(&ps) != NULL);
  assert(air_ps_known(&ps) != NULL);
  air_pass_invalidate(&ps, AIR_MUT_MEM);
  assert(ps.valid == (AIR_CACHE_FLOW | AIR_CACHE_LOOPS | AIR_CACHE_FREQ));
  r0 = ps.rebuilds; h0 = ps.hits;
  assert(air_ps_flow(&ps) != NULL);
  assert(air_ps_loops(&ps) != NULL);
  assert(air_ps_freq(&ps) != NULL);
  assert(ps.rebuilds == r0 && ps.hits == h0 + 3);
  assert(air_ps_aa(&ps) != NULL);
  assert(ps.rebuilds == r0 + 1);

  air_pass_state_dispose(&ps);
}

/* 3. Persistent known-bits propagation across values and definite-init AirVars. */
static void test_known_bits_propagation(void) {
  TestLoopFn t;
  make_loop_fn(&t);
  AirPassState ps;
  air_pass_state_init(&ps, &t.f);

  const AirKnownState *ks = air_ps_known(&ps);
  assert(ks != NULL);

  /* v3 = v0 & 0xff -> upper 56 bits known 0 (zext8) */
  AirKnownBits kb3 = air_ps_known_of(ks, 3);
  assert(air_kb_is_zext(kb3, 1));
  assert((air_ps_known_flags(ks, 3) & AIR_KB_FLAG_ZEXT8) != 0);

  /* v6 = (v0 & 0xff) << 4 -> low 4 bits 0, upper 52 bits 0 (zext16) */
  AirKnownBits kb6 = air_ps_known_of(ks, 6);
  assert((kb6.zero & 0xfu) == 0xfu);
  assert(air_kb_is_zext(kb6, 2));
  assert(!air_kb_is_zext(kb6, 1));

  /* slot 0 has VSET v3 (zext8) in block 0 and VSET v15 (bool, also zext8) in block 2 ->
   * meet is zext8, so VGET(slot 0) at v8 & v11 proves zext8! */
  assert(air_kb_is_zext(ks->var[0], 1));
  assert(air_kb_is_zext(air_ps_known_of(ks, 8), 1));
  assert(air_kb_is_zext(air_ps_known_of(ks, 11), 1));

  /* slot 1 has sole VSET v6 in block 0 -> VGET(slot 1) at v12 & v20 retains low 4 zero bits! */
  AirKnownBits kb20 = air_ps_known_of(ks, 20);
  assert((kb20.zero & 0xfu) == 0xfu);
  assert(air_kb_is_zext(kb20, 2));

  /* v10 = ICMP -> bool ({0, 1}) */
  assert((air_ps_known_flags(ks, 10) & AIR_KB_FLAG_BOOL) != 0);

  /* v19 = 8 + 16 -> exact const 24 */
  AirKnownBits kb19 = air_ps_known_of(ks, 19);
  assert((air_ps_known_flags(ks, 19) & AIR_KB_FLAG_CONST) != 0);
  assert(kb19.one == 24u && kb19.zero == ~UINT64_C(24));

  air_pass_state_dispose(&ps);
}

/* 4. Value growth beyond flow_vcap safely rebuilds flow without OOB access. */
static void test_value_growth_and_rebind(void) {
  TestLoopFn t;
  make_loop_fn(&t);
  AirPassState ps;
  air_pass_state_init(&ps, &t.f);

  AirFlow *g = air_ps_flow(&ps);
  assert(g != NULL && ps.flow_vcap == 21);
  const AirLoopInfo *li = air_ps_loops(&ps);
  assert(li != NULL && li->nloops == 1);

  /* Append a value into block 4 (exit): nv grows 21 -> 22 (> flow_vcap). */
  t.v[21] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
  t.b[4].end = 22;
  t.f.nv = 22;
  air_pass_invalidate(&ps, AIR_MUT_VALUES);

  /* Flow safely reallocates for nv=22 while preserving loop nest validity! */
  uint32_t r0 = ps.rebuilds;
  AirFlow *g2 = air_ps_flow(&ps);
  assert(g2 != NULL && ps.flow_vcap == 22 && g2->block[21] == 4);
  assert(ps.rebuilds == r0 + 1);
  assert((ps.valid & AIR_CACHE_LOOPS) != 0);
  assert(air_ps_loops(&ps) != NULL && ps.rebuilds == r0 + 1);

  /* Rebinding to a second function invalidates all caches while preserving counters. */
  TestLoopFn t2;
  make_loop_fn(&t2);
  uint32_t prev_hits = ps.hits, prev_rebuilds = ps.rebuilds;
  air_pass_state_rebind(&ps, &t2.f);
  assert(ps.valid == 0 && ps.f == &t2.f);
  assert(ps.hits == prev_hits && ps.rebuilds == prev_rebuilds);
  assert(air_ps_loops(&ps) != NULL);
  assert(ps.rebuilds == prev_rebuilds + 2);

  air_pass_state_dispose(&ps);
}

int main(void) {
  test_lazy_init_and_reuse();
  test_surgical_invalidation();
  test_known_bits_propagation();
  test_value_growth_and_rebind();
  printf("test_air_pass_state: all 4 suites passed\n");
  return 0;
}
