/* Cross-dialect equivalence proof: C23 and HolyC express the same typed,
 * effectful, hazard-tracked operations through the single shared Apter CIR
 * (air/cir.h + air/cir_holyc.h) and lower identically through air_cir_lower_node(). */
#include "air/cir.h"
#include "air/cir_holyc.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <string.h>

typedef struct {
  AirValue v[64];
  unsigned n;
} EmitLog;

static unsigned record_emit(void *ctx, AirValue v) {
  EmitLog *log = (EmitLog *)ctx;
  assert(log->n < 64u);
  unsigned id = log->n++;
  log->v[id] = v;
  return id;
}

static bool same_type(AirCirType a, AirCirType b) {
  return a.kind == b.kind && a.flags == b.flags && a.abi == b.abi &&
         a.addr_space == b.addr_space && a.bits == b.bits &&
         a.size == b.size && a.align == b.align;
}

static bool same_effects(AirCirEffects a, AirCirEffects b) {
  return a.mem == b.mem && a.mem_order == b.mem_order &&
         a.ctrl == b.ctrl && a.hazard_flags == b.hazard_flags &&
         a.reg.gpr_read == b.reg.gpr_read &&
         a.reg.gpr_write == b.reg.gpr_write &&
         a.reg.gpr_clobber == b.reg.gpr_clobber &&
         a.reg.fpr_read == b.reg.fpr_read &&
         a.reg.fpr_write == b.reg.fpr_write &&
         a.reg.fpr_clobber == b.reg.fpr_clobber &&
         a.reg.flags_read == b.reg.flags_read &&
         a.reg.flags_write == b.reg.flags_write &&
         a.reg.special == b.reg.special;
}

/* Build the same typed function body from C23 vs HolyC producer inputs:
 *   x = *home1;           (private I64 home)
 *   y = *home2;           (disjoint private I64 home)
 *   sum = (x + y) ^ (x * y);
 *   q = sum / y;          (may-trap signed div)
 *   *home1 = q;           (WAR with ld home1, independent of home2)
 *   *p = q;               (aliased unknown pointer store)
 *   z = *p;               (RAW with *p = q)
 *   lock_store(ap, z);    (seq_cst atomic store: C23 _Atomic vs HolyC ICF_LOCK_EXPR)
 *   pause();              (volatile compiler memory barrier)
 *   fa = ld1 + ld2;       (floating-point add: both dialects emit AIR_FADD/F64)
 *   return z;
 */
typedef struct {
  unsigned calls, value;
  AirCirSwitchDesc desc;
  AirCirSwitchCase cases[4];
} EquivSwitchLog;

static bool equiv_switch(void *ctx, unsigned value, const AirCirSwitchDesc *desc,
                         const AirCirSwitchCase *cases) {
  EquivSwitchLog *log = (EquivSwitchLog *)ctx;
  log->calls++;
  log->value = value;
  log->desc = *desc;
  for (uint32_t k = 0; k < desc->count && k < 4u; ++k)
    log->cases[k] = cases[k];
  return true;
}

typedef struct {
  unsigned calls, callee, args[4];
  AirCirCallDesc desc;
} EquivCallLog;

static bool equiv_call(void *ctx, const AirCirCallDesc *desc,
                       const unsigned *arg_values, const uint8_t *arg_abi,
                       const AirCirType *arg_types, AirCirType result_type,
                       unsigned callee, unsigned *result_out) {
  (void)arg_types;
  (void)arg_abi;
  (void)result_type;
  EquivCallLog *log = (EquivCallLog *)ctx;
  log->calls++;
  log->callee = callee;
  log->desc = *desc;
  for (uint32_t k = 0; k < desc->nargs && k < 4u; ++k)
    log->args[k] = arg_values[k];
  *result_out = 123;
  return true;
}

static void build_c23_program(AirCirArena *a, int32_t ids[16]) {
  air_cir_init(a, AIR_CIR_DIALECT_C23);
  uint32_t b1 = air_cir_block_add(a, 1);
  uint32_t b2 = air_cir_block_add(a, 2);
  uint32_t b3 = air_cir_block_add(a, 3);
  AirCirType i64 = air_cir_type_int(64, false);
  AirCirType ptr = air_cir_type_ptr();
  AirCirType ai64 = i64;
  ai64.flags |= AIR_CIR_TF_ATOMIC;

  uint32_t h1 = air_cir_home_add(a, (AirCirStorageHome){
      .kind = AIR_CIR_HOME_LOCAL_FRAME, .is_private = 1,
      .storage_type = i64, .frame_offset = -8, .name = "x"});
  uint32_t h2 = air_cir_home_add(a, (AirCirStorageHome){
      .kind = AIR_CIR_HOME_LOCAL_FRAME, .is_private = 1,
      .storage_type = i64, .frame_offset = -16, .name = "y"});

  AirCirNode *p = air_cir_new(a, AIR_CIR_OP_PARAM, ptr);
  p->block = b1; air_cir_emit(a, p);
  AirCirNode *ap = air_cir_new(a, AIR_CIR_OP_PARAM, ptr);
  ap->block = b1; air_cir_emit(a, ap);
  AirCirNode *l1 = air_cir_new(a, AIR_CIR_OP_LOCAL, ptr);
  l1->block = b1; l1->home_id = h1; air_cir_emit(a, l1);
  AirCirNode *l2 = air_cir_new(a, AIR_CIR_OP_LOCAL, ptr);
  l2->block = b1; l2->home_id = h2; air_cir_emit(a, l2);

  AirCirNode *ld1 = air_cir_new(a, AIR_CIR_OP_LOAD, i64);
  ld1->block = b1; ld1->a = l1->idx; ld1->storage_type = i64; ld1->home_id = h1;
  air_cir_emit(a, ld1);

  AirCirNode *ld2 = air_cir_new(a, AIR_CIR_OP_LOAD, i64);
  ld2->block = b1; ld2->a = l2->idx; ld2->storage_type = i64; ld2->home_id = h2;
  air_cir_emit(a, ld2);

  AirCirNode *add = air_cir_new(a, AIR_CIR_OP_ADD, i64);
  add->block = b1; add->a = ld1->idx; add->b = ld2->idx;
  air_cir_emit(a, add);

  AirCirNode *mul = air_cir_new(a, AIR_CIR_OP_MUL, i64);
  mul->block = b1; mul->a = ld1->idx; mul->b = ld2->idx;
  air_cir_emit(a, mul);

  AirCirNode *xr = air_cir_new(a, AIR_CIR_OP_XOR, i64);
  xr->block = b1; xr->a = add->idx; xr->b = mul->idx;
  air_cir_emit(a, xr);

  AirCirNode *dv = air_cir_new(a, AIR_CIR_OP_DIV, i64);
  dv->block = b1; dv->a = xr->idx; dv->b = ld2->idx;
  air_cir_emit(a, dv);

  AirCirNode *st1 = air_cir_new(a, AIR_CIR_OP_STORE, air_cir_type_void());
  st1->block = b1; st1->a = l1->idx; st1->b = dv->idx;
  st1->storage_type = i64; st1->home_id = h1;
  air_cir_emit(a, st1);

  AirCirNode *stp = air_cir_new(a, AIR_CIR_OP_STORE, air_cir_type_void());
  stp->block = b1; stp->a = p->idx; stp->b = dv->idx; stp->storage_type = i64;
  air_cir_emit(a, stp);

  AirCirNode *ldp = air_cir_new(a, AIR_CIR_OP_LOAD, i64);
  ldp->block = b1; ldp->a = p->idx; ldp->storage_type = i64;
  air_cir_emit(a, ldp);

  AirCirNode *ast = air_cir_new(a, AIR_CIR_OP_STORE, air_cir_type_void());
  ast->block = b1; ast->a = ap->idx; ast->b = ldp->idx;
  ast->storage_type = ai64; ast->mem_order = AIR_CIR_ORD_SEQ_CST;
  air_cir_emit(a, ast);

  AirCirNode *ps = air_cir_new(a, AIR_CIR_OP_X64_PAUSE, air_cir_type_void());
  ps->block = b1; air_cir_emit(a, ps);

  AirCirNode *fa = air_cir_new(a, AIR_CIR_OP_ADD, air_cir_type_float(64));
  fa->block = b1; fa->a = ld1->idx; fa->b = ld2->idx;
  air_cir_emit(a, fa);

  AirCirSwitchCase scases[2] = {
    {.key = 0, .span = 1, .target_block = b2},
    {.key = 5, .span = 2, .target_block = b3},
  };
  uint32_t swid = air_cir_switch_add(a, b3, scases, 2);
  AirCirNode *swn = air_cir_new(a, AIR_CIR_OP_SWITCH, air_cir_type_void());
  swn->block = b2; swn->a = ld1->idx; swn->aux_index = swid; swn->imm = 2;
  air_cir_emit(a, swn);

  uint32_t cargs[2] = {(uint32_t)ld1->idx, (uint32_t)l2->idx};
  AirCirType ctypes[2] = {i64, ptr};
  uint32_t cid = air_cir_call_add(a, (AirCirCallDesc){
      .callee_sym = "callee", .nargs = 2, .nfixed = 1,
      .flags = AIR_CIR_CALL_VARIADIC}, cargs, ctypes);
  AirCirNode *cl = air_cir_new(a, AIR_CIR_OP_CALL, i64);
  cl->block = b3; cl->a = p->idx; cl->aux_index = cid;
  air_cir_emit(a, cl);

  AirCirNode *ret = air_cir_new(a, AIR_CIR_OP_RETURN, air_cir_type_void());
  ret->block = b1; ret->a = ldp->idx; air_cir_emit(a, ret);
  air_cir_block_seal(a, b1, ret->idx, 0, 0, 0);

  int32_t out[16] = {
    ld1->idx, ld2->idx, add->idx, mul->idx, xr->idx, dv->idx,
    st1->idx, stp->idx, ldp->idx, ast->idx, ps->idx, ret->idx, l1->idx, fa->idx,
    swn->idx, cl->idx
  };
  memcpy(ids, out, sizeof(out));
}

static void build_holyc_program(AirCirArena *a, int32_t ids[16]) {
  air_cir_init(a, AIR_CIR_DIALECT_HOLYC);
  uint32_t b1 = air_cir_block_add(a, 1);
  uint32_t b2 = air_cir_block_add(a, 2);
  uint32_t b3 = air_cir_block_add(a, 3);
  AirCirType i64 = air_cir_type_from_holyc_raw(AIR_CIR_HC_RT_I64i);
  AirCirType ptr = air_cir_type_from_holyc_raw(AIR_CIR_HC_RT_PTR);

  uint32_t h1 = air_cir_home_add(a, (AirCirStorageHome){
      .kind = AIR_CIR_HOME_LOCAL_FRAME, .is_private = 1,
      .storage_type = i64, .frame_offset = -8, .name = "x"});
  uint32_t h2 = air_cir_home_add(a, (AirCirStorageHome){
      .kind = AIR_CIR_HOME_LOCAL_FRAME, .is_private = 1,
      .storage_type = i64, .frame_offset = -16, .name = "y"});

  AirCirNode *p = air_cir_new(a, AIR_CIR_OP_PARAM, ptr);
  p->block = b1; air_cir_emit(a, p);
  AirCirNode *ap = air_cir_new(a, AIR_CIR_OP_PARAM, ptr);
  ap->block = b1; air_cir_emit(a, ap);

  AirCirNode *l1 = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 1, .op = AIR_CIR_HC_IC_BASE_PTR, .raw = AIR_CIR_HC_RT_PTR}, 0, 0, h1);
  AirCirNode *l2 = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 2, .op = AIR_CIR_HC_IC_BASE_PTR, .raw = AIR_CIR_HC_RT_PTR}, 0, 0, h2);
  AirCirNode *ld1 = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 3, .op = AIR_CIR_HC_IC_LOAD, .raw = AIR_CIR_HC_RT_I64i}, l1->idx, 0, h1);
  AirCirNode *ld2 = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 4, .op = AIR_CIR_HC_IC_LOAD, .raw = AIR_CIR_HC_RT_I64i}, l2->idx, 0, h2);
  AirCirNode *add = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 5, .op = AIR_CIR_HC_IC_ADD, .raw = AIR_CIR_HC_RT_I64i}, ld1->idx, ld2->idx, 0);
  AirCirNode *mul = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 6, .op = AIR_CIR_HC_IC_MUL, .raw = AIR_CIR_HC_RT_I64i}, ld1->idx, ld2->idx, 0);
  AirCirNode *xr = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 7, .op = AIR_CIR_HC_IC_XOR, .raw = AIR_CIR_HC_RT_I64i}, add->idx, mul->idx, 0);
  AirCirNode *dv = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 8, .op = AIR_CIR_HC_IC_DIV, .raw = AIR_CIR_HC_RT_I64i}, xr->idx, ld2->idx, 0);
  AirCirNode *st1 = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 9, .op = AIR_CIR_HC_IC_STORE, .raw = AIR_CIR_HC_RT_I64i}, l1->idx, dv->idx, h1);
  AirCirNode *stp = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 10, .op = AIR_CIR_HC_IC_STORE, .raw = AIR_CIR_HC_RT_I64i}, p->idx, dv->idx, 0);
  AirCirNode *ldp = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 11, .op = AIR_CIR_HC_IC_LOAD, .raw = AIR_CIR_HC_RT_I64i}, p->idx, 0, 0);
  AirCirNode *ast = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 12, .op = AIR_CIR_HC_IC_STORE, .raw = AIR_CIR_HC_RT_I64i,
      .flags = AIR_CIR_HC_ICF_LOCK_EXPR}, ap->idx, ldp->idx, 0);
  AirCirNode *ps = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 13, .op = AIR_CIR_HC_IC_X64_PAUSE, .raw = AIR_CIR_HC_RT_U0}, 0, 0, 0);
  AirCirNode *fa = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 15, .op = AIR_CIR_HC_IC_ADD, .raw = AIR_CIR_HC_RT_F64}, ld1->idx, ld2->idx, 0);
  AirCirSwitchCase scases[2] = {
    {.key = 0, .span = 1, .target_block = b2},
    {.key = 5, .span = 2, .target_block = b3},
  };
  AirCirNode *swn = air_cir_stage_holyc_node(a, b2, (AirCirHolycNodeDesc){
      .idx = 17, .op = AIR_CIR_HC_IC_BOUNDED_SWITCH, .raw = AIR_CIR_HC_RT_U0,
      .switch_cases = scases, .switch_count = 2, .switch_fallback = b3},
      ld1->idx, 0, 0);
  uint32_t cargs[2] = {(uint32_t)ld1->idx, (uint32_t)l2->idx};
  AirCirType ctypes[2] = {i64, ptr};
  AirCirNode *cl = air_cir_stage_holyc_node(a, b3, (AirCirHolycNodeDesc){
      .idx = 18, .op = AIR_CIR_HC_IC_CALL, .raw = AIR_CIR_HC_RT_I64i,
      .call_sym = "callee", .call_args = cargs, .call_arg_types = ctypes,
      .call_nargs = 2, .call_nfixed = 1, .call_flags = AIR_CIR_CALL_VARIADIC}, p->idx, 0, 0);
  AirCirNode *ret = air_cir_stage_holyc_node(a, b1, (AirCirHolycNodeDesc){
      .idx = 14, .op = AIR_CIR_HC_IC_RET, .raw = AIR_CIR_HC_RT_U0}, ldp->idx, 0, 0);
  air_cir_block_seal(a, b1, ret->idx, 0, 0, 0);

  int32_t out[16] = {
    ld1->idx, ld2->idx, add->idx, mul->idx, xr->idx, dv->idx,
    st1->idx, stp->idx, ldp->idx, ast->idx, ps->idx, ret->idx, l1->idx, fa->idx,
    swn->idx, cl->idx
  };
  memcpy(ids, out, sizeof(out));
}

/* The final compare is a shared operation, but dialect operand legalization
 * and result carriers are not interchangeable. Current HolyC air_emit_cmp
 * uses either-unsigned for mixed integer operands and performs FP conversions
 * first. Only homogeneous, already-legalized operands are admitted here.
 * RT_FUNC ordered comparisons are also excluded: the adapter represents a
 * function pointer as unsigned while the legacy raw_unsigned omits RT_FUNC.
 */
static void check_homogeneous_scalar_compare(void) {
  static const struct {
    int raw;
    unsigned bits;
    bool uns, fp, ptr;
  } types[] = {
    {AIR_CIR_HC_RT_I8i, 8, false, false, false},
    {AIR_CIR_HC_RT_U8i, 8, true, false, false},
    {AIR_CIR_HC_RT_I16i, 16, false, false, false},
    {AIR_CIR_HC_RT_U16i, 16, true, false, false},
    {AIR_CIR_HC_RT_I32i, 32, false, false, false},
    {AIR_CIR_HC_RT_U32i, 32, true, false, false},
    {AIR_CIR_HC_RT_I64i, 64, false, false, false},
    {AIR_CIR_HC_RT_U64i, 64, true, false, false},
    {AIR_CIR_HC_RT_PTR, 64, true, false, true},
    {AIR_CIR_HC_RT_F64, 64, false, true, false},
  };
  static const struct {
    AirCirOp op;
    int hc_op, signed_cc, unsigned_cc;
  } comparisons[] = {
    {AIR_CIR_OP_EQ, AIR_CIR_HC_IC_EQ_EQ, AIR_CC_EQ, AIR_CC_EQ},
    {AIR_CIR_OP_NE, AIR_CIR_HC_IC_NE, AIR_CC_NE, AIR_CC_NE},
    {AIR_CIR_OP_LT, AIR_CIR_HC_IC_LT, AIR_CC_SLT, AIR_CC_ULT},
    {AIR_CIR_OP_LE, AIR_CIR_HC_IC_LE, AIR_CC_SLE, AIR_CC_ULE},
    {AIR_CIR_OP_GT, AIR_CIR_HC_IC_GT, AIR_CC_SGT, AIR_CC_UGT},
    {AIR_CIR_OP_GE, AIR_CIR_HC_IC_GE, AIR_CC_SGE, AIR_CC_UGE},
  };
  AirCirLowerPolicy cp = air_cir_policy_c23_x64();
  AirCirLowerPolicy hp = air_cir_policy_holyc_x64();
  for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); ++t) {
    AirCirType ct = types[t].fp ? air_cir_type_float(types[t].bits)
                  : types[t].ptr ? air_cir_type_ptr()
                  : air_cir_type_int(types[t].bits, types[t].uns);
    AirCirType ht = air_cir_type_from_holyc_raw(types[t].raw);
    assert(same_type(ct, ht));
    for (size_t k = 0; k < sizeof(comparisons) / sizeof(comparisons[0]); ++k) {
      AirCirArena c, h;
      air_cir_init(&c, AIR_CIR_DIALECT_C23);
      air_cir_init(&h, AIR_CIR_DIALECT_HOLYC);
      uint32_t cb = air_cir_block_add(&c, 1), hb = air_cir_block_add(&h, 1);
      AirCirNode *ca = air_cir_new(&c, AIR_CIR_OP_PARAM, ct);
      AirCirNode *cc = air_cir_new(&c, AIR_CIR_OP_PARAM, ct);
      AirCirNode *ha = air_cir_new(&h, AIR_CIR_OP_PARAM, ht);
      AirCirNode *hh = air_cir_new(&h, AIR_CIR_OP_PARAM, ht);
      ca->block = cc->block = cb; air_cir_emit(&c, ca); air_cir_emit(&c, cc);
      ha->block = hh->block = hb; air_cir_emit(&h, ha); air_cir_emit(&h, hh);
      AirCirNode *cn = air_cir_new(&c, comparisons[k].op, air_cir_type_int(32, false));
      cn->block = cb; cn->a = ca->idx; cn->b = cc->idx; air_cir_emit(&c, cn);
      AirCirNode *hn = air_cir_stage_holyc_node(&h, hb,
          (AirCirHolycNodeDesc){.idx = 43, .op = comparisons[k].hc_op,
                               .raw = AIR_CIR_HC_RT_I64i},
          ha->idx, hh->idx, 0);
      assert(hn && hn->source_id == 43 && hn->a == ha->idx && hn->b == hh->idx);
      assert(cn->op == hn->op);
      assert(same_effects(air_cir_compute_effects(&c, cn),
                          air_cir_compute_effects(&h, hn)));
      EmitLog cl = {0}, hl = {0};
      unsigned cr = 999, hr = 999;
      assert(air_cir_lower_node(&cl, record_emit, &cp, cn, ct, 21, 22, 0, &cr));
      assert(air_cir_lower_node(&hl, record_emit, &hp, hn, ht, 21, 22, 0, &hr));
      assert(cl.n == 1 && hl.n == 1 && cr == hr);
      AirValue cv = cl.v[0], hv = hl.v[0];
      int expected = types[t].uns ? comparisons[k].unsigned_cc : comparisons[k].signed_cc;
      assert(cv.op == (types[t].fp ? AIR_FCMP : AIR_ICMP) && hv.op == cv.op);
      assert(cv.aux == expected && hv.aux == expected);
      assert(cv.a == 21 && hv.a == cv.a && cv.b == 22 && hv.b == cv.b);
      assert(cv.type == AIR_U64 && hv.type == AIR_I64);
      air_cir_free(&c); air_cir_free(&h);
    }
  }
}

int main(void) {
  check_homogeneous_scalar_compare();
  AirCirArena c23, hc;
  int32_t c_ids[16], h_ids[16];
  build_c23_program(&c23, c_ids);
  build_holyc_program(&hc, h_ids);

  assert(air_cir_validate(&c23, NULL));
  assert(air_cir_validate(&hc, NULL));
  assert(air_cir_analyze_hazards(&c23));
  assert(air_cir_analyze_hazards(&hc));

  /* Both producers produce the exact same node count, opcodes, value/storage
   * types, per-op effects, and hazard graphs! */
  assert(c23.n == hc.n);
  assert(c23.n_order == hc.n_order);
  assert(c23.nhazards == hc.nhazards);

  for (int32_t pos = 1; pos < c23.n_order; ++pos) {
    const AirCirNode *cn = air_cir_node(&c23, c23.order[pos]);
    const AirCirNode *hn = air_cir_node(&hc, hc.order[pos]);
    assert(cn->dialect == AIR_CIR_DIALECT_C23);
    assert(hn->dialect == AIR_CIR_DIALECT_HOLYC);
    assert(cn->op == hn->op);
    assert(same_type(cn->value_type, hn->value_type));
    assert(same_type(cn->storage_type, hn->storage_type));
    assert(cn->mem_effect == hn->mem_effect);
    assert(cn->mem_order == hn->mem_order);
    assert(cn->ctrl_effect == hn->ctrl_effect);
    assert(cn->hazard_flags == hn->hazard_flags);
    assert(same_effects(air_cir_compute_effects(&c23, cn),
                        air_cir_compute_effects(&hc, hn)));
  }

  for (uint32_t e = 0; e < c23.nhazards; ++e) {
    assert(c23.hazards[e].from == hc.hazards[e].from);
    assert(c23.hazards[e].to == hc.hazards[e].to);
    assert(c23.hazards[e].kinds == hc.hazards[e].kinds);
    assert(c23.hazards[e].min_order == hc.hazards[e].min_order);
    assert(c23.hazards[e].alias_kind == hc.hazards[e].alias_kind);
  }

  /* Variable-arity side tables staged from each dialect agree as well. */
  assert(c23.nswitches == hc.nswitches && c23.nswitch_cases == hc.nswitch_cases);
  for (uint32_t i = 0; i < c23.nswitches; ++i) {
    assert(c23.switches[i].case_start == hc.switches[i].case_start);
    assert(c23.switches[i].count == hc.switches[i].count);
    assert(c23.switches[i].fallback_block == hc.switches[i].fallback_block);
  }
  for (uint32_t i = 0; i < c23.nswitch_cases; ++i) {
    assert(c23.switch_cases[i].key == hc.switch_cases[i].key);
    assert(c23.switch_cases[i].span == hc.switch_cases[i].span);
    assert(c23.switch_cases[i].target_block == hc.switch_cases[i].target_block);
  }
  assert(c23.ncalls == hc.ncalls && c23.ncall_args == hc.ncall_args);
  for (uint32_t i = 0; i < c23.ncalls; ++i) {
    assert(c23.calls[i].nargs == hc.calls[i].nargs);
    assert(c23.calls[i].nfixed == hc.calls[i].nfixed);
    assert(c23.calls[i].flags == hc.calls[i].flags);
    assert(c23.calls[i].vararg_gpr == hc.calls[i].vararg_gpr);
    assert(c23.calls[i].vararg_fpr == hc.calls[i].vararg_fpr);
    assert(c23.calls[i].vararg_stack == hc.calls[i].vararg_stack);
    assert(c23.calls[i].callee_sym && hc.calls[i].callee_sym &&
           !strcmp(c23.calls[i].callee_sym, hc.calls[i].callee_sym));
  }
  for (uint32_t i = 0; i < c23.ncall_args; ++i) {
    assert(c23.call_args[i] == hc.call_args[i]);
    assert(same_type(c23.call_arg_types[i], hc.call_arg_types[i]));
    assert(c23.call_arg_abi[i] == hc.call_arg_abi[i]);
  }

  /* Verify key hazard facts hold identically on both C23 and HolyC graphs:
   * - ld1 and ld2 (disjoint private homes) may reorder.
   * - ld1 -> st1 (same home WAR) cannot reorder.
   * - stp -> ldp (unknown pointer RAW) cannot reorder.
   * - ast (C23 _Atomic / HolyC ICF_LOCK_EXPR) has SEQ_CST atomic barrier with pause. */
  assert(air_cir_may_reorder(&c23, c_ids[0], c_ids[1]));
  assert(air_cir_may_reorder(&hc,  h_ids[0], h_ids[1]));
  assert(!air_cir_may_reorder(&c23, c_ids[0], c_ids[6]));
  assert(!air_cir_may_reorder(&hc,  h_ids[0], h_ids[6]));
  assert((air_cir_direct_hazard_kinds(&c23, c_ids[0], c_ids[6]) & AIR_CIR_DEP_MEM_WAR) != 0);
  assert((air_cir_direct_hazard_kinds(&hc,  h_ids[0], h_ids[6]) & AIR_CIR_DEP_MEM_WAR) != 0);
  assert((air_cir_direct_hazard_kinds(&c23, c_ids[7], c_ids[8]) & AIR_CIR_DEP_MEM_RAW) != 0);
  assert((air_cir_direct_hazard_kinds(&hc,  h_ids[7], h_ids[8]) & AIR_CIR_DEP_MEM_RAW) != 0);
  assert((air_cir_direct_hazard_kinds(&c23, c_ids[9], c_ids[10]) & (AIR_CIR_DEP_ATOMIC | AIR_CIR_DEP_VOLATILE)) != 0);
  assert((air_cir_direct_hazard_kinds(&hc,  h_ids[9], h_ids[10]) & (AIR_CIR_DEP_ATOMIC | AIR_CIR_DEP_VOLATILE)) != 0);

  /* Lower both C23 and HolyC nodes through the EXACT SAME consumer with the
   * same I64 operations and confirm byte-identical AirValue emission! */
  AirCirLowerPolicy c23_pol = air_cir_policy_c23_x64();
  AirCirLowerPolicy hc_pol = air_cir_policy_holyc_x64();
  const int lowered_indices[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 13};
  for (size_t k = 0; k < sizeof(lowered_indices) / sizeof(lowered_indices[0]); ++k) {
    int idx = lowered_indices[k];
    const AirCirNode *cn = air_cir_node(&c23, c_ids[idx]);
    const AirCirNode *hn = air_cir_node(&hc, h_ids[idx]);
    EmitLog clog = {0}, hlog = {0};
    unsigned cres = 999, hres = 888;
    assert(air_cir_lower_node(&clog, record_emit, &c23_pol, cn, cn->value_type, 21, 22, 0, &cres));
    assert(air_cir_lower_node(&hlog, record_emit, &hc_pol, hn, hn->value_type, 21, 22, 0, &hres));
    assert(clog.n == hlog.n && cres == hres);
    for (unsigned i = 0; i < clog.n; ++i) {
      assert(memcmp(&clog.v[i], &hlog.v[i], sizeof(AirValue)) == 0);
    }
  }

  /* Casts: the same F64->F32 conversion from C23 CIR and the HolyC
   * IC_TYPECAST adapter lowers to one identical AIR_FCONVERT. */
  AirCirNode *ccvt = air_cir_new(&c23, AIR_CIR_OP_CAST, air_cir_type_float(32));
  ccvt->block = 1;
  air_cir_emit(&c23, ccvt);
  AirCirNode *hcvt = air_cir_stage_holyc_node(&hc, 1, (AirCirHolycNodeDesc){
      .idx = 16, .op = AIR_CIR_HC_IC_TYPECAST, .raw = AIR_CIR_HC_RT_F32}, 0, 0, 0);
  assert(hcvt != NULL);
  EmitLog cvt_c = {0}, cvt_h = {0};
  unsigned cvt_cres = 999, cvt_hres = 888;
  assert(air_cir_lower_node(&cvt_c, record_emit, &c23_pol, ccvt,
                            air_cir_type_float(64), 21, 0, 0, &cvt_cres));
  assert(air_cir_lower_node(&cvt_h, record_emit, &hc_pol, hcvt,
                            air_cir_type_float(64), 21, 0, 0, &cvt_hres));
  assert(cvt_c.n == cvt_h.n && cvt_cres == cvt_hres);
  for (unsigned i = 0; i < cvt_c.n; ++i)
    assert(memcmp(&cvt_c.v[i], &cvt_h.v[i], sizeof(AirValue)) == 0);

  /* Switch and call sides lower through the same policy hooks in both
   * dialects, with identical descriptors and operands. */
  AirCirLowerPolicy cspol = air_cir_policy_c23_x64();
  AirCirLowerPolicy hspol = air_cir_policy_holyc_x64();
  cspol.emit_switch = equiv_switch;
  hspol.emit_switch = equiv_switch;
  EquivSwitchLog csw = {0}, hsw = {0};
  const AirCirNode *cswn = air_cir_node(&c23, c_ids[14]);
  const AirCirNode *hswn = air_cir_node(&hc, h_ids[14]);
  assert(air_cir_lower_terminator(&c23, &csw, &cspol, cswn, 33));
  assert(air_cir_lower_terminator(&hc, &hsw, &hspol, hswn, 33));
  assert(csw.calls == 1 && hsw.calls == 1 && csw.value == 33 && hsw.value == 33);
  assert(csw.desc.count == hsw.desc.count &&
         csw.desc.fallback_block == hsw.desc.fallback_block);
  for (uint32_t i = 0; i < csw.desc.count; ++i) {
    assert(csw.cases[i].key == hsw.cases[i].key);
    assert(csw.cases[i].span == hsw.cases[i].span);
    assert(csw.cases[i].target_block == hsw.cases[i].target_block);
  }

  cspol.emit_call = equiv_call;
  hspol.emit_call = equiv_call;
  EquivCallLog ccl = {0}, hcl = {0};
  const AirCirNode *ccln = air_cir_node(&c23, c_ids[15]);
  const AirCirNode *hcln = air_cir_node(&hc, h_ids[15]);
  unsigned lowered_args[2] = {41, 42}, cres = 0, hres = 0;
  assert(air_cir_lower_call(&c23, &ccl, &cspol, ccln, 7, lowered_args, &cres));
  assert(air_cir_lower_call(&hc, &hcl, &hspol, hcln, 7, lowered_args, &hres));
  assert(ccl.calls == 1 && hcl.calls == 1 && cres == 123 && hres == 123);
  assert(ccl.callee == 7 && hcl.callee == 7);
  assert(ccl.desc.nargs == hcl.desc.nargs && ccl.args[0] == hcl.args[0] &&
         ccl.args[1] == hcl.args[1]);

  /* Verify HolyC locked bit-test-and-set (IC_LBTS) maps to atomic RMW with
   * SEQ_CST ordering and memory barrier hazard. */
  AirCirNode *lbts = air_cir_stage_holyc_node(&hc, 1, (AirCirHolycNodeDesc){
      .idx = 99, .op = AIR_CIR_HC_IC_LBTS, .raw = AIR_CIR_HC_RT_I64i}, 0, 0, 0);
  assert(lbts != NULL);
  assert(lbts->op == AIR_CIR_OP_BIT_TEST_SET);
  assert(lbts->mem_order == AIR_CIR_ORD_SEQ_CST);
  assert((lbts->mem_effect & AIR_CIR_MEM_RMW) == AIR_CIR_MEM_RMW);
  assert((lbts->hazard_flags & (AIR_CIR_HAZ_ATOMIC | AIR_CIR_HAZ_MEM_BARRIER)) ==
         (AIR_CIR_HAZ_ATOMIC | AIR_CIR_HAZ_MEM_BARRIER));

  air_cir_free(&c23);
  air_cir_free(&hc);
  return 0;
}
