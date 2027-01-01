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
static void test_positional_aa_invalidation(void) {
  TestLoopFn t; make_loop_fn(&t);
  AirPassState ps; air_pass_state_init(&ps, &t.f);
  const AirAaFacts *aa = air_ps_aa(&ps);
  assert(aa && air_aa_facts_root(aa, 0) == 1 && air_aa_facts_root(aa, 1) == 2);
  /* Swap two immutable arguments, remapping their uses. Same number of
   * blocks, values and variables, but the root vectors must also switch. */
  AirValue tmp = t.v[0]; t.v[0] = t.v[1]; t.v[1] = tmp; t.v[3].a = 1;
  air_pass_invalidate(&ps, AIR_MUT_VALUES);
  aa = air_ps_aa(&ps);
  assert(aa && air_aa_facts_root(aa, 0) == 2 && air_aa_facts_root(aa, 1) == 1);
  air_pass_invalidate(&ps, AIR_MUT_CFG);
  assert(!(ps.valid & AIR_CACHE_AA)); assert(air_ps_aa(&ps));
  air_pass_invalidate(&ps, AIR_MUT_SLOTS);
  assert(!(ps.valid & AIR_CACHE_AA)); air_pass_state_dispose(&ps);
}

static void test_surgical_invalidation(void) {
  TestLoopFn t;
  make_loop_fn(&t);
  /* This arm checks retention of non-positional AA proofs. The separate
   * mutation test below covers value- and slot-indexed facts. */
  t.f.param_restrict = NULL;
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

/* 4. Value growth beyond flow_vcap preserves the exact indexed topology. */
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
  const uint32_t *to = g->to, *idom = g->idom, *component = g->component;
  AirFlow *g2 = air_ps_flow(&ps);
  assert(g2 != NULL && ps.flow_vcap == 22 && g2->block[21] == 4);
  assert(ps.rebuilds == r0);
  assert(g2->to == to && g2->idom == idom && g2->component == component);
  assert((ps.valid & AIR_CACHE_LOOPS) != 0);
  assert(air_ps_loops(&ps) != NULL && ps.rebuilds == r0);

  /* Same edge count is not enough: a request that grows the slab and
   * redirects the latch to the exit has no backedge. Do not retain the old
   * natural loop or frequency even if only value mutation was declared. */
  assert(air_ps_freq(&ps) && (ps.valid & AIR_CACHE_FREQ));
  t.v[22] = (AirValue){.op = AIR_NOP, .type = AIR_U64};
  t.b[4].end = t.f.nv = 23;
  t.b[3].target = 4;
  air_pass_invalidate(&ps, AIR_MUT_VALUES);
  assert(air_ps_flow(&ps) && ps.flow.block[22] == 4);
  assert(!(ps.valid & (AIR_CACHE_LOOPS | AIR_CACHE_FREQ)));
  assert(air_ps_loops(&ps) && !ps.loops.nloops);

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

/* 5. CIR-to-AIR provenance carry-through (AirObjFact + AirCallEffect):
 *    - AIR_OBJ_PARAM (NOALIAS + ZEXT) seeds air_ps_aa and air_ps_known.
 *    - AIR_OBJ_FRAME (NON_ESCAPED) proves private disjointness even when
 *      another local in the same function escapes (frame_no_escape == 0).
 *    - AIR_CALL_EFF_NOCAPTURE + PURE/READONLY preserves restrict cleanliness
 *      and redundant-load forwarding across calls! */
static void test_cir_provenance_carry_through(void) {
  /* Block 0:
   *   0: ARG 0 (restrict ptr dst via AirObjFact, NOT param_restrict!)
   *   1: ARG 1 (restrict ptr src via AirObjFact)
   *   2: ARG 2 (u8 param via AIR_OBJ_ZEXT ext_bytes=1)
   *   3: LOAD4 [v1]           (first read of *src)
   *   4: CALL helper(v1)      (pure + readonly + nocapture)
   *   5: STORE4 [v0] = v4     (write to *dst — disjoint from *src!)
   *   6: LOAD4 [v1]           (second read of *src — RLE-forwardable!)
   *   7: FRAME_ADDR -8        (non-escaped local A)
   *   8: FRAME_ADDR -16       (escaped local B, passed to opaque call or returned)
   *   9: LOAD4 [v7]           (access to non-escaped local A)
   *  10: STORE4 [v0] = v8     (escapes local B's address -> frame_no_escape == 0)
   *  11: ADD(v6, v9)
   *  RET v11
   */
  AirValue v[12] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
    {.op = AIR_LOAD, .type = AIR_I64, .a = 1, .aux = 4},
    {.op = AIR_CALL, .type = AIR_I64, .aux = 0},
    {.op = AIR_STORE, .type = AIR_I64, .a = 0, .b = 4, .aux = 4},
    {.op = AIR_LOAD, .type = AIR_I64, .a = 1, .aux = 4},
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8},
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-16},
    {.op = AIR_LOAD, .type = AIR_I64, .a = 7, .aux = 4},
    {.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = 8, .aux = 8},
    {.op = AIR_ADD, .type = AIR_I64, .a = 6, .b = 9},
  };
  AirBlock b[1] = {{.start = 0, .end = 12, .exit = AIR_RET, .result = 11}};
  AirCall calls[1] = {{.arg_start = 0, .nargs = 1, .is_short = 1}};
  AirCallArg cargs[1] = {{.val = 1}};
  uint8_t pf64[3] = {0, 0, 0};
  AirObjFact ofacts[3] = {
    {.offset = 0, .size = 0, .kind = AIR_OBJ_PARAM, .flags = AIR_OBJ_NOALIAS},
    {.offset = 0, .size = 1, .kind = AIR_OBJ_PARAM, .flags = AIR_OBJ_NOALIAS},
    {.offset = 0, .size = 2, .kind = AIR_OBJ_PARAM, .ext_bytes = 1, .flags = AIR_OBJ_ZEXT},
  };
  AirObjFact ofacts_with_frame[4] = {
    ofacts[0], ofacts[1], ofacts[2],
    {.offset = -8, .size = 8, .kind = AIR_OBJ_FRAME, .flags = AIR_OBJ_NON_ESCAPED},
  };
  AirCallEffect ceffs[1] = {{
    .flags = AIR_CALL_EFF_PURE | AIR_CALL_EFF_READONLY |
             AIR_CALL_EFF_NO_FRAME_WRITE | AIR_CALL_EFF_NOCAPTURE,
  }};

  AirFunction f;
  air_function_init(&f);
  f.v = v; f.nv = 12; f.vcap = 12;
  f.block = b; f.nb = 1; f.bcap = 1;
  f.calls = calls; f.ncalls = 1; f.callcap = 1;
  f.call_args = cargs; f.ncall_args = 1; f.call_argcap = 1;
  f.argc = 3; f.param_f64 = pf64;
  f.frame_size = 16;
  f.obj_facts = ofacts_with_frame; f.nobj_facts = 4;
  f.call_effects = ceffs; f.ncall_effects = 1;

  AirPassState ps;
  air_pass_state_init(&ps, &f);

  /* Known-bits seeded from AIR_OBJ_PARAM AIR_OBJ_ZEXT(1) on arg 2! */
  const AirKnownState *ks = air_ps_known(&ps);
  assert(ks != NULL);
  assert(air_kb_is_zext(air_ps_known_of(ks, 2), 1));
  assert((air_ps_known_flags(ks, 2) & AIR_KB_FLAG_ZEXT8) != 0);

  /* AA seeded from AIR_OBJ_NOALIAS + AIR_CALL_EFF_NOCAPTURE:
   * - Local B escaped so whole-frame frame_no_escape == 0,
   * - Yet local A (-8, size 8) has AIR_OBJ_NON_ESCAPED so load v9 is frame_private == 1
   *   and disjoint from store v5 (non-frame ptr)!
   * - Arg 1 passed to nocapture call v4 remains root_clean == 1 so load v6 is disjoint
   *   from store v5! */
  const AirAaFacts *aa = air_ps_aa(&ps);
  assert(aa != NULL);
  assert(aa->frame_no_escape == 0);
  assert(air_aa_facts_root(aa, 0) == 1 && air_aa_facts_clean(aa, 1));
  assert(air_aa_facts_root(aa, 1) == 2 && air_aa_facts_clean(aa, 2));

  AirAaAccess acc_st5, acc_ld6, acc_ld9;
  assert(air_aa_access(aa, &f, 5, &acc_st5));
  assert(air_aa_access(aa, &f, 6, &acc_ld6));
  assert(air_aa_access(aa, &f, 9, &acc_ld9));
  assert(air_aa_access_disjoint(&acc_st5, &acc_ld6));
  assert(acc_ld9.frame_private == 1);
  assert(air_aa_access_disjoint(&acc_st5, &acc_ld9));

  /* RLE forwards load v6 from load v3 across BOTH the pure/readonly/nocapture call v4
   * AND the disjoint restrict store v5! */
  unsigned forwarded = 0;
  assert(air_aa_eliminate_redundant_loads(&f, aa, &forwarded));
  assert(forwarded == 1);
  assert(f.v[6].op == AIR_NOP || (f.v[6].op == AIR_COPY && f.v[6].a == 3));
  assert(f.v[11].a == 3 || (f.v[6].op == AIR_COPY && f.v[6].a == 3));

  /* Cache hit reuse on repeated air_ps_aa(&ps) */
  uint32_t h0 = ps.hits, r0 = ps.rebuilds;
  assert(air_ps_aa(&ps) == aa);
  assert(ps.hits == h0 + 1 && ps.rebuilds == r0);

  air_pass_state_dispose(&ps);

  /* Negative soundness regression: if an AIR_OBJ_FRAME | AIR_OBJ_NON_ESCAPED
   * local's AIR_FRAME_ADDR flows into a non-entry AirVar (AIR_VSET in block 1,
   * AIR_VGET in block 2), air_aa_facts_build MUST poison that object's
   * obj_frame_private bit so direct frame.known==1 accesses are NEVER declared
   * disjoint from untracked frame.known==0 accesses to the same local. */
  AirValue nv[6] = {
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1},
    {.op = AIR_FRAME_ADDR, .type = AIR_U64, .imm = (uint64_t)-8},
    {.op = AIR_VSET, .type = AIR_U64, .a = 1, .imm = 0},
    {.op = AIR_STORE, .type = AIR_I64, .a = 1, .b = 0, .aux = 4},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
    {.op = AIR_LOAD, .type = AIR_I64, .a = 4, .aux = 4},
  };
  AirBlock nb[3] = {
    {.start = 0, .end = 1, .exit = AIR_JMP, .target = 1},
    {.start = 1, .end = 4, .exit = AIR_JMP, .target = 2},
    {.start = 4, .end = 6, .exit = AIR_RET, .result = 5},
  };
  AirVar nvars[1] = {{.type = AIR_U64, .uses = 2}};
  AirObjFact nofacts[1] = {
    {.offset = -8, .size = 4, .kind = AIR_OBJ_FRAME, .flags = AIR_OBJ_NON_ESCAPED},
  };
  AirFunction nf;
  air_function_init(&nf);
  nf.v = nv; nf.nv = 6; nf.vcap = 6;
  nf.block = nb; nf.nb = 3; nf.bcap = 3;
  nf.vars = nvars; nf.nvars = 1; nf.varcap = 1;
  nf.frame_size = 8;
  nf.obj_facts = nofacts; nf.nobj_facts = 1;

  AirPassState nps;
  air_pass_state_init(&nps, &nf);
  const AirAaFacts *naa = air_ps_aa(&nps);
  assert(naa != NULL);
  assert(naa->frame_no_escape == 0);
  AirAaAccess acc_dir, acc_vget;
  assert(air_aa_access(naa, &nf, 3, &acc_dir));
  assert(air_aa_access(naa, &nf, 5, &acc_vget));
  assert(acc_dir.frame.known == 1 && acc_vget.frame.known == 0);
  assert(acc_dir.frame_private == 0);
  assert(!air_aa_access_disjoint(&acc_dir, &acc_vget));
  air_pass_state_dispose(&nps);
}

/* A cheap direct-only fixture missed a failure on native computed goto: the
 * frequency getter discarded the physical dispatch graph supplied by SSA. */
static void test_indirect_derived_cache(void) {
  TestLoopFn t;
  make_loop_fn(&t);
  t.b[0].exit = AIR_JMPI;
  t.b[0].result = 0;
  const unsigned targets[] = {1, 4};
  AirPassState ps;
  air_pass_state_init(&ps, &t.f);
  AirFlow *g = air_ps_flow_targets(&ps, targets, 2, 1);
  assert(g && g->off[1] == 2 && g->to[0] == 1 && g->to[1] == 4);
  const unsigned *to = g->to;
  unsigned builds = ps.rebuild_by[AIR_CACHE_IDX_FLOW];
  assert(air_ps_freq_mode(&ps, 1) && ps.freq.consistent);
  assert(air_ps_loops(&ps) && ps.loops.nloops);
  assert(g->to == to && g->idom && ps.flow_has_indirect);
  assert(ps.rebuild_by[AIR_CACHE_IDX_FLOW] == builds);
  /* A compressed analysis request cannot be passed to a consumer that depends
   * on one executable machine edge per target. Decline without destroying it. */
  air_pass_invalidate(&ps, AIR_MUT_CFG);
  g = air_ps_flow_targets(&ps, targets, 2, 0);
  assert(g && ps.flow_compressed && g->n == t.f.nb + 1);
  to = g->to;
  const unsigned *idom = g->idom;
  t.v[21]=(AirValue){.op=AIR_NOP,.type=AIR_U64};
  t.b[4].end=t.f.nv=22;
  air_pass_invalidate(&ps,AIR_MUT_VALUES);
  g=air_ps_flow_targets(&ps,targets,2,0);
  assert(g&&g->to==to&&g->idom==idom&&ps.flow_compressed&&g->block[21]==4);
  assert(!air_ps_freq_mode(&ps, 1) && g->to == to);
  g = air_ps_flow_targets(&ps, targets, 2, 1);
  assert(g && !ps.flow_compressed && air_ps_freq_mode(&ps, 1));
  const unsigned changed_targets[] = {2,4};
  t.v[22]=(AirValue){.op=AIR_NOP,.type=AIR_U64};
  t.b[4].end=t.f.nv=23;
  air_pass_invalidate(&ps,AIR_MUT_VALUES);
  g=air_ps_flow_targets(&ps,changed_targets,2,1);
  assert(g&&g->to[0]==2&&g->to[1]==4&&g->block[22]==4);
  assert(!(ps.valid&(AIR_CACHE_LOOPS|AIR_CACHE_FREQ)));
  air_pass_state_dispose(&ps);
}

/* No positional facts survive canonical destruction. Only a requested,
 * exact post-lowering CFG may consume its borrowed graph projection. */
static void test_deferred_lowering(void) {
  for (unsigned mode = 0; mode < 6; mode++) {
    AirBlock before[3] = {0}, after[4] = {0};
    for (unsigned b = 0; b < 3; b++) {
      before[b].start = b; before[b].end = b + 1u;
    }
    air_block_set_jnz(&before[0], 0, 1, 2);
    before[1].exit = AIR_JMP; before[1].target = 2;
    before[2].exit = AIR_RET;
    memcpy(after, before, sizeof before);
    air_block_set_jnz(&after[0], 0, 1, 3);
    after[3] = (AirBlock){.start=3, .end=4, .exit=AIR_JMP, .target=2};
    AirFunction a = {.block=before, .nb=3, .nv=3};
    AirFunction b = {.block=after, .nb=4, .nv=4};
    unsigned map[] = {0, 1, 2}, split[] = {4, 0, 0};
    AirFlowRemap m = {map, split, 3, 1};
    AirFlow source = {0};
    AirFlowPending p = {&source, &m};
    AirPassState ps;
    air_pass_state_init(&ps, &a);
    assert(air_ps_flow(&ps));
    air_ps_defer_lowering(&ps, &b, &p);
    assert(!ps.valid && ps.flow_values_dirty == AIR_FLOW_PENDING && source.idom);
    air_pass_invalidate(&ps, AIR_MUT_VALUES | AIR_MUT_MEM);
    if (mode == 0) {
      air_pass_state_dispose(&ps); /* no demand */
    } else if (mode == 1) {
      air_pass_state_rebind(&ps, &a);
      assert(!ps.flow.off && ps.flow_values_dirty == 0);
    } else if (mode == 2) {
      air_pass_invalidate(&ps, AIR_MUT_CFG);
      assert(!ps.flow.off && ps.flow_values_dirty == 0);
    } else if (mode == 3) {
      assert(air_ps_flow(&ps) && ps.flow.idom[3] == 0);
      assert(ps.rebuild_by[AIR_CACHE_IDX_FLOW] == 1); /* projected */
    } else if (mode == 4) {
      after[0].target = 2; /* equal count, different ordered successor */
      assert(air_ps_flow(&ps) && ps.flow.to[1] == 2);
      assert(ps.rebuild_by[AIR_CACHE_IDX_FLOW] == 2); /* ordinary index */
    } else {
      after[0] = before[0]; b.nb = b.nv = 3; m.splits = 0; split[0] = 0;
      unsigned *original = source.idom;
      assert(air_ps_flow(&ps) && !source.off && ps.flow.idom == original);
    }
    air_pass_state_dispose(&ps);
    air_flow_free(&source);
  }
}

int main(void) {
  test_deferred_lowering();
  test_indirect_derived_cache();
  test_lazy_init_and_reuse();
  test_surgical_invalidation();
  test_positional_aa_invalidation();
  test_known_bits_propagation();
  test_value_growth_and_rebind();
  test_cir_provenance_carry_through();
  printf("test_air_pass_state: all 6 suites passed\n");
  return 0;
}
