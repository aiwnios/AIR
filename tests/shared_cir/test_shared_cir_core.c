/* Unit tests for the shared typed, effect-aware Apter CIR (air/cir.h).
 *
 * Covers:
 *   1. Apter 256-node immovable slab allocation across chunk boundaries,
 *      tombstone removal, dense order[] rebuild, and zero-churn reset.
 *   2. Explicit value vs storage types, storage homes, and HolyC/AIR mapping.
 *   3. Full opcode name & effect classification (register, memory, control).
 *   4. Data-hazard analyzer: SSA RAW, exact-home RAW/WAR/WAW, disjoint private
 *      home non-aliasing, unknown-pointer may-alias, volatile serialization,
 *      atomic orderings (relaxed, acquire, release, acq_rel, seq_cst, fences),
 *      pinned register / flags hazards, trap/call/asm barriers, and Apter-64
 *      bitmask projection.
 *   5. Verifier acceptance & rejection cases.
 *   6. Shared lowering consumer (air_cir_lower_node) under C23 and HolyC policies. */
#include "air/memory_ops.h"
#include "air/cir.h"
#include "air/cir_frame_address.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <string.h>

typedef struct {
  AirValue v[64];
  unsigned n;
} EmitLog;

static unsigned test_emit(void *ctx, AirValue v) {
  EmitLog *log = (EmitLog *)ctx;
  assert(log->n < 64u);
  unsigned id = log->n++;
  log->v[id] = v;
  return id;
}

static void test_apter_slabs_and_order(void) {
  AirCirArena a;
  air_cir_init(&a, AIR_CIR_DIALECT_SHARED);
  assert(a.nchunk == 1);
  assert(a.cap == (int32_t)AIR_CIR_CHUNK_SZ);

  /* Allocate >256 nodes to cross slab boundary and verify pointer stability. */
  AirCirNode *first = air_cir_new(&a, AIR_CIR_OP_CONST, air_cir_type_int(64, false));
  first->imm = 42;
  air_cir_emit(&a, first);
  assert(first->idx == 1);
  assert(first->order_pos == 1);

  int32_t middle_id = 0;
  for (int i = 0; i < 300; ++i) {
    AirCirNode *n = air_cir_new(&a, AIR_CIR_OP_CONST, air_cir_type_int(64, false));
    n->imm = (uint64_t)(100 + i);
    air_cir_emit(&a, n);
    if (i == 150)
      middle_id = n->idx;
  }
  assert(a.nchunk == 2);
  assert(a.n == 301);
  /* Immovable slab guarantee: original pointer remains valid after chunk growth. */
  assert(air_cir_node(&a, 1) == first);
  assert(first->imm == 42);

  /* Tombstone middle node and rebuild dense order[]. */
  air_cir_remove(&a, middle_id);
  assert(air_cir_node(&a, middle_id)->op == AIR_CIR_OP_NOP);
  air_cir_rebuild_order(&a);
  assert(a.n_order == 301); /* sentinel + 300 live nodes */
  AirCirVerifyError err = {0};
  assert(air_cir_validate(&a, &err));

  /* Zero-churn reset retains allocated chunks. */
  int32_t prev_chunks = a.nchunk;
  air_cir_reset(&a, AIR_CIR_DIALECT_C23);
  assert(a.nchunk == prev_chunks);
  assert(a.n == 0 && a.n_order == 1);

  air_cir_free(&a);
}

static void test_opcodes_and_effects(void) {
  /* Every opcode must have a non-NULL name. */
  for (uint16_t op = 0; op < AIR_CIR_OP_COUNT; ++op) {
    assert(air_cir_op_name(op) != NULL);
  }
  assert(air_cir_op_name(AIR_CIR_OP_COUNT) == NULL);

  AirCirArena a;
  air_cir_init(&a, AIR_CIR_DIALECT_C23);

  /* Pure integer add: no mem, no ctrl, no barriers. */
  AirCirNode *add = air_cir_new(&a, AIR_CIR_OP_ADD, air_cir_type_int(32, false));
  AirCirEffects fx = air_cir_compute_effects(&a, add);
  assert(fx.mem == AIR_CIR_MEM_NONE);
  assert(fx.ctrl == AIR_CIR_CTRL_NONE);
  assert(fx.hazard_flags == AIR_CIR_HAZ_NONE);

  /* Signed integer div: may trap, ctrl barrier. */
  AirCirNode *sdiv = air_cir_new(&a, AIR_CIR_OP_DIV, air_cir_type_int(64, false));
  fx = air_cir_compute_effects(&a, sdiv);
  assert((fx.ctrl & AIR_CIR_CTRL_MAY_TRAP) != 0);
  assert((fx.hazard_flags & AIR_CIR_HAZ_CTRL_BARRIER) != 0);

  /* Floating-point div: does not set integer trap flag. */
  AirCirNode *fdiv = air_cir_new(&a, AIR_CIR_OP_DIV, air_cir_type_float(64));
  fx = air_cir_compute_effects(&a, fdiv);
  assert((fx.ctrl & AIR_CIR_CTRL_MAY_TRAP) == 0);

  /* SysV vs MS vs TempleOS call clobber masks. */
  uint32_t c_sysv = air_cir_call_add(&a, (AirCirCallDesc){.callee_sym = "f_sysv"}, NULL, NULL);
  AirCirNode *call1 = air_cir_new(&a, AIR_CIR_OP_CALL, air_cir_type_int(64, false));
  call1->aux_index = c_sysv;
  fx = air_cir_compute_effects(&a, call1);
  assert(fx.reg.gpr_clobber == AIR_CIR_X64_SYSV_CALL_CLOBBER);
  /* Independent of the constant: SysV caller-saved = every GPR except
   * RBX(3), RSP(4), RBP(5) and R12..R15(12..15). */
  assert(fx.reg.gpr_clobber ==
         ((UINT64_C(1) << 0) | (UINT64_C(1) << 1) | (UINT64_C(1) << 2) |
          (UINT64_C(1) << 6) | (UINT64_C(1) << 7) | (UINT64_C(0xF) << 8)));
  assert((fx.ctrl & AIR_CIR_CTRL_CALL) != 0);
  assert((fx.hazard_flags & AIR_CIR_HAZ_MEM_BARRIER) != 0);

  uint32_t c_tos = air_cir_call_add(
      &a, (AirCirCallDesc){.callee_sym = "f_tos", .flags = AIR_CIR_CALL_TEMPLEOS_ABI | AIR_CIR_CALL_PURE},
      NULL, NULL);
  AirCirNode *call2 = air_cir_new(&a, AIR_CIR_OP_CALL, air_cir_type_int(64, false));
  call2->aux_index = c_tos;
  fx = air_cir_compute_effects(&a, call2);
  assert(fx.reg.gpr_clobber == AIR_CIR_X64_TEMPLE_CALL_CLOBBER);
  assert(fx.mem == AIR_CIR_MEM_READ); /* pure call does not write memory */

  /* Inline asm: legacy opaque vs extended precise clobber. */
  AirCirNode *asm_legacy = air_cir_new(&a, AIR_CIR_OP_ASM, air_cir_type_void());
  fx = air_cir_compute_effects(&a, asm_legacy);
  assert(fx.reg.gpr_clobber == AIR_CIR_REG_MASK_ALL);
  assert((fx.hazard_flags & (AIR_CIR_HAZ_VOLATILE | AIR_CIR_HAZ_MEM_BARRIER)) ==
         (AIR_CIR_HAZ_VOLATILE | AIR_CIR_HAZ_MEM_BARRIER));

  uint32_t asm_ext_id = air_cir_asm_add(&a, (AirCirAsmDesc){
      .text = "bswap %0",
      .clobber_gpr_mask = UINT64_C(1) << 0,
      .is_extended = 1,
      .is_volatile = 0,
      .clobbers_memory = 0,
      .clobbers_flags = 0,
  });
  AirCirNode *asm_ext = air_cir_new(&a, AIR_CIR_OP_ASM, air_cir_type_void());
  asm_ext->aux_index = asm_ext_id;
  fx = air_cir_compute_effects(&a, asm_ext);
  assert(fx.reg.gpr_clobber == (UINT64_C(1) << 0));
  assert(fx.mem == AIR_CIR_MEM_NONE);
  assert((fx.hazard_flags & AIR_CIR_HAZ_VOLATILE) == 0);

  air_cir_free(&a);
}

static void test_memory_and_ordering_hazards(void) {
  AirCirArena a;
  air_cir_init(&a, AIR_CIR_DIALECT_C23);
  uint32_t b1 = air_cir_block_add(&a, 1);

  /* Two private, disjoint frame homes + one unknown pointer parameter. */
  uint32_t h1 = air_cir_home_add(&a, (AirCirStorageHome){
      .kind = AIR_CIR_HOME_LOCAL_FRAME,
      .is_private = 1,
      .storage_type = air_cir_type_int(32, false),
      .frame_offset = -8,
      .name = "x",
  });
  uint32_t h2 = air_cir_home_add(&a, (AirCirStorageHome){
      .kind = AIR_CIR_HOME_LOCAL_FRAME,
      .is_private = 1,
      .storage_type = air_cir_type_int(32, false),
      .frame_offset = -16,
      .name = "y",
  });

  AirCirNode *p = air_cir_new(&a, AIR_CIR_OP_PARAM, air_cir_type_ptr());
  p->block = b1;
  air_cir_emit(&a, p);
  AirCirNode *loc_x = air_cir_new(&a, AIR_CIR_OP_LOCAL, air_cir_type_ptr());
  loc_x->block = b1; loc_x->home_id = h1;
  air_cir_emit(&a, loc_x);
  AirCirNode *loc_y = air_cir_new(&a, AIR_CIR_OP_LOCAL, air_cir_type_ptr());
  loc_y->block = b1; loc_y->home_id = h2;
  air_cir_emit(&a, loc_y);
  AirCirNode *c1 = air_cir_new(&a, AIR_CIR_OP_CONST, air_cir_type_int(32, false));
  c1->block = b1; c1->imm = 7;
  air_cir_emit(&a, c1);
  AirCirNode *c2 = air_cir_new(&a, AIR_CIR_OP_CONST, air_cir_type_int(32, false));
  c2->block = b1; c2->imm = 9;
  air_cir_emit(&a, c2);

  /* Store x = 7, then store y = 9 (disjoint private homes -> may reorder!). */
  AirCirNode *st_x1 = air_cir_new(&a, AIR_CIR_OP_STORE, air_cir_type_void());
  st_x1->block = b1; st_x1->a = loc_x->idx; st_x1->b = c1->idx;
  st_x1->storage_type = air_cir_type_int(32, false); st_x1->home_id = h1;
  air_cir_emit(&a, st_x1);

  AirCirNode *st_y1 = air_cir_new(&a, AIR_CIR_OP_STORE, air_cir_type_void());
  st_y1->block = b1; st_y1->a = loc_y->idx; st_y1->b = c2->idx;
  st_y1->storage_type = air_cir_type_int(32, false); st_y1->home_id = h2;
  air_cir_emit(&a, st_y1);

  /* Load x (RAW with st_x1, independent of st_y1). */
  AirCirNode *ld_x = air_cir_new(&a, AIR_CIR_OP_LOAD, air_cir_type_int(32, false));
  ld_x->block = b1; ld_x->a = loc_x->idx;
  ld_x->storage_type = air_cir_type_int(32, false); ld_x->home_id = h1;
  air_cir_emit(&a, ld_x);

  /* Second store to x (WAR with ld_x, WAW with st_x1). */
  AirCirNode *st_x2 = air_cir_new(&a, AIR_CIR_OP_STORE, air_cir_type_void());
  st_x2->block = b1; st_x2->a = loc_x->idx; st_x2->b = c2->idx;
  st_x2->storage_type = air_cir_type_int(32, false); st_x2->home_id = h1;
  air_cir_emit(&a, st_x2);

  /* Unknown pointer load + store (may alias each other, NOT private x/y). */
  AirCirNode *ld_p = air_cir_new(&a, AIR_CIR_OP_LOAD, air_cir_type_int(32, false));
  ld_p->block = b1; ld_p->a = p->idx;
  ld_p->storage_type = air_cir_type_int(32, false);
  air_cir_emit(&a, ld_p);

  AirCirNode *st_p = air_cir_new(&a, AIR_CIR_OP_STORE, air_cir_type_void());
  st_p->block = b1; st_p->a = p->idx; st_p->b = c1->idx;
  st_p->storage_type = air_cir_type_int(32, false);
  air_cir_emit(&a, st_p);

  assert(air_cir_analyze_hazards(&a));
  assert(air_cir_validate(&a, NULL));

  /* Disjoint private homes can reorder! */
  assert(air_cir_may_reorder(&a, st_x1->idx, st_y1->idx));
  assert(air_cir_may_reorder(&a, st_y1->idx, ld_x->idx));
  assert(air_cir_may_reorder(&a, st_y1->idx, ld_p->idx));

  /* Exact home RAW / WAR / WAW hazards are detected. */
  assert(!air_cir_may_reorder(&a, st_x1->idx, ld_x->idx));
  assert((air_cir_direct_hazard_kinds(&a, st_x1->idx, ld_x->idx) & AIR_CIR_DEP_MEM_RAW) != 0);
  assert(!air_cir_may_reorder(&a, ld_x->idx, st_x2->idx));
  assert((air_cir_direct_hazard_kinds(&a, ld_x->idx, st_x2->idx) & AIR_CIR_DEP_MEM_WAR) != 0);
  assert(!air_cir_may_reorder(&a, st_x1->idx, st_x2->idx));
  assert((air_cir_direct_hazard_kinds(&a, st_x1->idx, st_x2->idx) & AIR_CIR_DEP_MEM_WAW) != 0);

  /* Unknown pointer WAR hazard is detected. */
  assert(!air_cir_may_reorder(&a, ld_p->idx, st_p->idx));
  assert((air_cir_direct_hazard_kinds(&a, ld_p->idx, st_p->idx) & AIR_CIR_DEP_MEM_WAR) != 0);

  /* Apter-64 columnar bitmask projection matches edge graph. */
  AirCirHazardMasks64 m;
  assert(air_cir_build_hazard_masks64(&a, b1, &m));
  assert(m.count == 11);
  /* st_x1 is slot 5, ld_x is slot 7, st_x2 is slot 8. */
  assert((m.raw[7] & (UINT64_C(1) << 5)) != 0);
  assert((m.war[8] & (UINT64_C(1) << 7)) != 0);
  assert((m.waw[8] & (UINT64_C(1) << 5)) != 0);

  air_cir_free(&a);
}

static void test_volatile_atomic_and_reg_hazards(void) {
  AirCirArena a;
  air_cir_init(&a, AIR_CIR_DIALECT_C23);
  uint32_t b1 = air_cir_block_add(&a, 1);

  AirCirNode *p1 = air_cir_new(&a, AIR_CIR_OP_PARAM, air_cir_type_ptr());
  p1->block = b1; air_cir_emit(&a, p1);
  AirCirNode *p2 = air_cir_new(&a, AIR_CIR_OP_PARAM, air_cir_type_ptr());
  p2->block = b1; air_cir_emit(&a, p2);
  AirCirNode *c0 = air_cir_new(&a, AIR_CIR_OP_CONST, air_cir_type_int(64, false));
  c0->block = b1; c0->imm = 1; air_cir_emit(&a, c0);

  uint32_t h1 = air_cir_home_add(&a, (AirCirStorageHome){
      .kind = AIR_CIR_HOME_LOCAL_FRAME, .is_private = 1, .is_volatile = 1,
      .storage_type = air_cir_type_int(64, false)});
  uint32_t h2 = air_cir_home_add(&a, (AirCirStorageHome){
      .kind = AIR_CIR_HOME_LOCAL_FRAME, .is_private = 1, .is_volatile = 1,
      .storage_type = air_cir_type_int(64, false)});
  uint32_t h3 = air_cir_home_add(&a, (AirCirStorageHome){
      .kind = AIR_CIR_HOME_LOCAL_FRAME, .is_private = 1,
      .storage_type = air_cir_type_int(64, false)});

  /* Two volatile loads to disjoint homes MUST NOT reorder! */
  AirCirType vol_i64 = air_cir_type_int(64, false);
  vol_i64.flags |= AIR_CIR_TF_VOLATILE;
  AirCirNode *vld1 = air_cir_new(&a, AIR_CIR_OP_LOAD, air_cir_type_int(64, false));
  vld1->block = b1; vld1->a = p1->idx; vld1->storage_type = vol_i64;
  vld1->home_id = h1; vld1->mem_order = AIR_CIR_ORD_VOLATILE;
  air_cir_emit(&a, vld1);

  AirCirNode *vld2 = air_cir_new(&a, AIR_CIR_OP_LOAD, air_cir_type_int(64, false));
  vld2->block = b1; vld2->a = p2->idx; vld2->storage_type = vol_i64;
  vld2->home_id = h2; vld2->mem_order = AIR_CIR_ORD_VOLATILE;
  air_cir_emit(&a, vld2);

  /* Atomic acquire load prevents later private load from hoisting above it. */
  AirCirNode *acq = air_cir_new(&a, AIR_CIR_OP_ATOMIC_OP, air_cir_type_int(64, false));
  acq->block = b1; acq->subop = AIR_CIR_ATOMIC_LOAD; acq->a = p1->idx;
  acq->mem_order = AIR_CIR_ORD_ACQUIRE;
  air_cir_emit(&a, acq);

  AirCirNode *priv_ld = air_cir_new(&a, AIR_CIR_OP_LOAD, air_cir_type_int(64, false));
  priv_ld->block = b1; priv_ld->a = p2->idx; priv_ld->home_id = h3;
  air_cir_emit(&a, priv_ld);

  /* Atomic release store prevents earlier private load from sinking below it. */
  AirCirNode *rel = air_cir_new(&a, AIR_CIR_OP_ATOMIC_OP, air_cir_type_void());
  rel->block = b1; rel->subop = AIR_CIR_ATOMIC_STORE; rel->a = p1->idx; rel->b = c0->idx;
  rel->mem_order = AIR_CIR_ORD_RELEASE;
  air_cir_emit(&a, rel);

  /* Pinned register RAW & WAW hazards (GPR 4 = rsp). */
  AirCirNode *rset1 = air_cir_new(&a, AIR_CIR_OP_REG_SET, air_cir_type_void());
  rset1->block = b1; rset1->a = c0->idx; rset1->imm = 4;
  air_cir_emit(&a, rset1);
  AirCirNode *rget = air_cir_new(&a, AIR_CIR_OP_REG_GET, air_cir_type_int(64, true));
  rget->block = b1; rget->imm = 4;
  air_cir_emit(&a, rget);
  AirCirNode *rset2 = air_cir_new(&a, AIR_CIR_OP_REG_SET, air_cir_type_void());
  rset2->block = b1; rset2->a = c0->idx; rset2->imm = 4;
  air_cir_emit(&a, rset2);

  assert(air_cir_analyze_hazards(&a));
  assert(!air_cir_may_reorder(&a, vld1->idx, vld2->idx));
  assert((air_cir_direct_hazard_kinds(&a, vld1->idx, vld2->idx) & AIR_CIR_DEP_VOLATILE) != 0);
  assert(!air_cir_may_reorder(&a, acq->idx, priv_ld->idx));
  assert((air_cir_direct_hazard_kinds(&a, acq->idx, priv_ld->idx) & AIR_CIR_DEP_ATOMIC) != 0);
  assert(!air_cir_may_reorder(&a, priv_ld->idx, rel->idx));
  assert((air_cir_direct_hazard_kinds(&a, priv_ld->idx, rel->idx) & AIR_CIR_DEP_ATOMIC) != 0);
  assert((air_cir_direct_hazard_kinds(&a, rset1->idx, rget->idx) & AIR_CIR_DEP_REG_RAW) != 0);
  assert((air_cir_direct_hazard_kinds(&a, rget->idx, rset2->idx) & AIR_CIR_DEP_REG_WAR) != 0);
  assert((air_cir_direct_hazard_kinds(&a, rset1->idx, rset2->idx) & AIR_CIR_DEP_REG_WAW) != 0);

  air_cir_free(&a);
}

static void test_validator_rejections(void) {
  AirCirArena a;
  air_cir_init(&a, AIR_CIR_DIALECT_C23);
  uint32_t b1 = air_cir_block_add(&a, 1);

  /* Use before def in same block must fail validation. */
  AirCirNode *n1 = air_cir_new(&a, AIR_CIR_OP_ADD, air_cir_type_int(64, false));
  AirCirNode *n2 = air_cir_new(&a, AIR_CIR_OP_CONST, air_cir_type_int(64, false));
  n1->block = b1; n1->a = n2->idx; n1->b = n2->idx;
  n2->block = b1;
  air_cir_emit(&a, n1);
  air_cir_emit(&a, n2);
  AirCirVerifyError err = {0};
  assert(!air_cir_validate(&a, &err));
  assert(err.node_idx == n1->idx);

  /* Instruction after terminator must fail validation. */
  air_cir_reset(&a, AIR_CIR_DIALECT_C23);
  b1 = air_cir_block_add(&a, 1);
  AirCirNode *ret = air_cir_new(&a, AIR_CIR_OP_RETURN, air_cir_type_void());
  ret->block = b1; air_cir_emit(&a, ret);
  AirCirNode *after = air_cir_new(&a, AIR_CIR_OP_CONST, air_cir_type_int(64, false));
  after->block = b1; air_cir_emit(&a, after);
  assert(!air_cir_validate(&a, &err));
  assert(err.node_idx == after->idx);

  /* Conflicting FS+GS flags on load must fail validation. */
  air_cir_reset(&a, AIR_CIR_DIALECT_C23);
  b1 = air_cir_block_add(&a, 1);
  AirCirNode *p = air_cir_new(&a, AIR_CIR_OP_PARAM, air_cir_type_ptr());
  p->block = b1; air_cir_emit(&a, p);
  AirCirNode *ld = air_cir_new(&a, AIR_CIR_OP_LOAD, air_cir_type_int(64, false));
  ld->block = b1; ld->a = p->idx;
  ld->storage_type = air_cir_type_int(64, false);
  ld->storage_type.flags |= AIR_CIR_TF_SEG_FS | AIR_CIR_TF_SEG_GS;
  air_cir_emit(&a, ld);
  assert(!air_cir_validate(&a, &err));
  assert(err.node_idx == ld->idx);

  air_cir_free(&a);
}

static void test_shared_lowering(void) {
  AirCirLowerPolicy c23 = air_cir_policy_c23_x64();
  AirCirLowerPolicy holyc = air_cir_policy_holyc_x64();

  /* 1. Signed 32-bit add: C23 normalizes via SEXT(4), HolyC keeps I64 carrier. */
  AirCirNode n_add = {
    .op = AIR_CIR_OP_ADD,
    .value_type = air_cir_type_int(32, false),
    .storage_type = air_cir_type_int(32, false),
  };
  EmitLog log = {0};
  unsigned res = 99;
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_add, air_cir_type_void(), 10, 11, 0, &res));
  assert(log.n == 2);
  assert(log.v[0].op == AIR_ADD && log.v[0].type == AIR_I64 && log.v[0].a == 10 && log.v[0].b == 11);
  assert(log.v[1].op == AIR_SEXT && log.v[1].type == AIR_I64 && log.v[1].a == 0 && log.v[1].aux == 4);
  assert(res == 1);

  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &holyc, &n_add, air_cir_type_void(), 10, 11, 0, &res));
  assert(log.n == 1);
  assert(log.v[0].op == AIR_ADD && log.v[0].type == AIR_I64);
  assert(res == 0);

  /* A source-local guarded step is a typed fact, not an unsigned wrap mode.
   * The shared lowerer forwards it only on a native unsigned 32-bit ADD. */
  AirCirType u32 = air_cir_type_int(32, true);
  AirCirNode step = {.op=AIR_CIR_OP_ADD,.value_type=u32,.storage_type=u32,
                     .node_flags=AIR_CIR_ARITH_NUW};
  AirCirLowerPolicy native32 = c23;
  native32.native_i32 = 1;
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log,test_emit,&native32,&step,u32,10,11,0,&res));
  assert(log.n == 1 && log.v[0].op == AIR_ADD && log.v[0].type == AIR_U32);
  assert(log.v[0].flags == AIR_FLAG_NUW);
  step.node_flags = 0;
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log,test_emit,&native32,&step,u32,10,11,0,&res));
  assert(log.n == 1 && log.v[0].flags == 0);
  step.node_flags = AIR_CIR_ARITH_NUW;
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log,test_emit,&c23,&step,u32,10,11,0,&res));
  assert(log.n == 2 && !(log.v[0].flags & AIR_FLAG_NUW));
  step.op = AIR_CIR_OP_SUB;
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log,test_emit,&native32,&step,u32,10,11,0,&res));
  assert(log.n == 1 && !(log.v[0].flags & AIR_FLAG_NUW));
  step.op = AIR_CIR_OP_ADD;
  step.value_type = step.storage_type = air_cir_type_int(32, false);
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log,test_emit,&native32,&step,step.value_type,10,11,0,&res));
  assert(log.n == 1 && !(log.v[0].flags & AIR_FLAG_NUW));

  /* 2. Volatile unsigned 16-bit load: sets AIR_MEM_VOLATILE, width=2, no sext. */
  AirCirType vu16 = air_cir_type_int(16, true);
  vu16.flags |= AIR_CIR_TF_VOLATILE;
  AirCirNode n_vld = {
    .op = AIR_CIR_OP_LOAD,
    .value_type = vu16,
    .storage_type = vu16,
    .mem_order = AIR_CIR_ORD_VOLATILE,
  };
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_vld, air_cir_type_void(), 5, 0, 0, &res));
  assert(log.n == 2);
  assert(log.v[0].op == AIR_LOAD && log.v[0].type == AIR_U64 && log.v[0].aux == (2 | AIR_MEM_VOLATILE));
  assert(log.v[1].op == AIR_ZEXT && log.v[1].aux == 2);

  /* 3. Atomic 64-bit load & store via x86-64 atomic ops. */
  AirCirType ai64 = air_cir_type_int(64, false);
  ai64.flags |= AIR_CIR_TF_ATOMIC;
  AirCirNode n_ald = {
    .op = AIR_CIR_OP_LOAD,
    .value_type = ai64,
    .storage_type = ai64,
    .mem_order = AIR_CIR_ORD_SEQ_CST,
  };
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_ald, air_cir_type_void(), 7, 0, 0, &res));
  assert(log.n == 1 && log.v[0].op == AIR_X64_ATOMIC_LOAD && log.v[0].aux == 8);

  AirCirNode n_ast = {
    .op = AIR_CIR_OP_STORE,
    .value_type = ai64,
    .storage_type = ai64,
    .mem_order = AIR_CIR_ORD_SEQ_CST,
  };
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_ast, air_cir_type_void(), 7, 8, 0, &res));
  assert(log.n == 1 && log.v[0].op == AIR_X64_ATOMIC_EXCHANGE && log.v[0].aux == 8 && res == 0);

  /* 4. GS-segment signed 32-bit load. */
  AirCirType gs_i32 = air_cir_type_int(32, false);
  gs_i32.flags |= AIR_CIR_TF_SEG_GS;
  AirCirNode n_gs = {
    .op = AIR_CIR_OP_LOAD,
    .value_type = gs_i32,
    .storage_type = gs_i32,
  };
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_gs, air_cir_type_void(), 3, 0, 0, &res));
  assert(log.n == 2 && log.v[0].op == AIR_X64_SEG_LOAD && log.v[0].aux == (4 | 16) && log.v[0].imm == 1);
  assert(log.v[1].op == AIR_SEXT && log.v[1].aux == 4);

  /* 5. Unsigned vs signed comparison uses lhs_type signedness. */
  AirCirNode n_lt = {
    .op = AIR_CIR_OP_LT,
    .value_type = air_cir_type_int(32, false),
  };
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_lt, air_cir_type_int(64, true), 1, 2, 0, &res));
  assert(log.n == 1 && log.v[0].op == AIR_ICMP && log.v[0].aux == AIR_CC_ULT && log.v[0].type == AIR_U64);

  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &holyc, &n_lt, air_cir_type_int(64, false), 1, 2, 0, &res));
  assert(log.n == 1 && log.v[0].op == AIR_ICMP && log.v[0].aux == AIR_CC_SLT && log.v[0].type == AIR_I64);

  /* 6. Floating-point arithmetic and comparison (F32/F64 only). */
  AirCirType f64 = air_cir_type_float(64);
  AirCirNode n_fadd = {
    .op = AIR_CIR_OP_ADD, .value_type = f64, .storage_type = f64,
  };
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_fadd, air_cir_type_void(), 3, 4, 0, &res));
  assert(log.n == 1 && log.v[0].op == AIR_FADD && log.v[0].type == AIR_F64 &&
         log.v[0].a == 3 && log.v[0].b == 4 && res == 0);

  AirCirType f32 = air_cir_type_float(32);
  AirCirNode n_fneg = {
    .op = AIR_CIR_OP_NEG, .value_type = f32, .storage_type = f32,
  };
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_fneg, air_cir_type_void(), 5, 0, 0, &res));
  assert(log.n == 1 && log.v[0].op == AIR_FNEG && log.v[0].type == AIR_F32 && log.v[0].b == 0);

  AirCirNode n_flt = {
    .op = AIR_CIR_OP_LT, .value_type = air_cir_type_int(32, false),
  };
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_flt, f64, 1, 2, 0, &res));
  assert(log.n == 1 && log.v[0].op == AIR_FCMP && log.v[0].type == AIR_U64 &&
         log.v[0].aux == AIR_CC_SLT);

  /* x87 80-bit floating point stays on the legacy path. */
  AirCirType x87 = air_cir_type_float(80);
  AirCirNode n_x87 = {
    .op = AIR_CIR_OP_ADD, .value_type = x87, .storage_type = x87,
  };
  memset(&log, 0, sizeof(log));
  assert(!air_cir_lower_node(&log, test_emit, &c23, &n_x87, air_cir_type_void(), 1, 2, 0, &res));
  assert(log.n == 0);

  /* 7. Aggregate byte copy: AIR_MEMORY copy mode(dst, src, size), result = dst. */
  AirCirType agg16 = {.kind = AIR_CIR_TY_AGG, .size = 16, .align = 8};
  AirCirNode n_cpy = {
    .op = AIR_CIR_OP_COPY, .value_type = agg16, .storage_type = agg16,
  };
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_cpy, air_cir_type_void(), 12, 13, 0, &res));
  assert(log.n == 1 && air_memory_is(log.v[0].op, log.v[0].aux, AIR_MEM_COPY_SNAPSHOT) && log.v[0].a == 12 &&
         log.v[0].b == 13 && log.v[0].imm == 16 && res == 12);

  /* Wider than the small-copy contract falls back to the legacy memmove. */
  AirCirType agg256 = {.kind = AIR_CIR_TY_AGG, .size = 256, .align = 8};
  AirCirNode n_big = {
    .op = AIR_CIR_OP_COPY, .value_type = agg256, .storage_type = agg256,
  };
  memset(&log, 0, sizeof(log));
  assert(!air_cir_lower_node(&log, test_emit, &c23, &n_big, air_cir_type_void(), 1, 2, 0, &res));
  assert(log.n == 0);

  /* 8. Casts: F64->F32 FCONVERT, U64->F64 U2F, F64->I32 F2I + SEXT,
   * bool truth, x87 80-bit falls back. */
  AirCirNode n_cvt = {
    .op = AIR_CIR_OP_CAST, .value_type = air_cir_type_float(32),
  };
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_cvt, air_cir_type_float(64), 1, 0, 0, &res));
  assert(log.n == 1 && log.v[0].op == AIR_FCONVERT && log.v[0].type == AIR_F32 && log.v[0].a == 1);

  AirCirNode n_i2f = {
    .op = AIR_CIR_OP_CAST, .value_type = air_cir_type_float(64),
  };
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_i2f, air_cir_type_int(64, true), 2, 0, 0, &res));
  assert(log.n == 1 && log.v[0].op == AIR_U2F && log.v[0].type == AIR_F64 && log.v[0].a == 2);

  AirCirNode n_f2i = {
    .op = AIR_CIR_OP_CAST, .value_type = air_cir_type_int(32, false),
  };
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_f2i, air_cir_type_float(64), 3, 0, 0, &res));
  assert(log.n == 2 && log.v[0].op == AIR_F2I && log.v[0].type == AIR_I64 &&
         log.v[1].op == AIR_SEXT && log.v[1].aux == 4);

  AirCirNode n_bool = {
    .op = AIR_CIR_OP_CAST, .value_type = air_cir_type_bool(),
  };
  memset(&log, 0, sizeof(log));
  assert(air_cir_lower_node(&log, test_emit, &c23, &n_bool, air_cir_type_float(64), 4, 0, 0, &res));
  assert(log.n == 2 && log.v[0].op == AIR_IMM && log.v[0].type == AIR_F64 &&
         log.v[1].op == AIR_FCMP && log.v[1].aux == AIR_CC_NE);

  AirCirNode n_x87cast = {
    .op = AIR_CIR_OP_CAST, .value_type = air_cir_type_float(80),
  };
  memset(&log, 0, sizeof(log));
  assert(!air_cir_lower_node(&log, test_emit, &c23, &n_x87cast, air_cir_type_float(64), 1, 0, 0, &res));
  assert(log.n == 0);
}

typedef struct {
  unsigned calls, value;
  AirCirSwitchDesc desc;
  AirCirSwitchCase cases[4];
} SwitchLog;

static bool record_switch(void *ctx, unsigned value, const AirCirSwitchDesc *desc,
                          const AirCirSwitchCase *cases) {
  SwitchLog *log = (SwitchLog *)ctx;
  log->calls++;
  log->value = value;
  log->desc = *desc;
  for (uint32_t k = 0; k < desc->count && k < 4u; ++k)
    log->cases[k] = cases[k];
  return true;
}

static void test_switch_staging_and_terminator(void) {
  AirCirArena a;
  air_cir_init(&a, AIR_CIR_DIALECT_C23);
  uint32_t b1 = air_cir_block_add(&a, 1);
  uint32_t b2 = air_cir_block_add(&a, 2);
  uint32_t b3 = air_cir_block_add(&a, 3);
  AirCirSwitchCase cases[2] = {
    {.key = 0, .span = 1, .target_block = b2},
    {.key = 7, .span = 3, .target_block = b3},
  };
  uint32_t sw = air_cir_switch_add(&a, b3, cases, 2);
  assert(sw == 1 && a.nswitches == 1 && a.nswitch_cases == 2);

  AirCirNode *n = air_cir_new(&a, AIR_CIR_OP_SWITCH, air_cir_type_void());
  n->block = b1;
  n->aux_index = sw;
  air_cir_emit(&a, n);
  air_cir_block_seal(&a, b1, n->idx, b2, b3, 2);
  assert(air_cir_validate(&a, NULL));

  /* The terminator hook receives the staged descriptor verbatim. */
  SwitchLog log = {0};
  AirCirLowerPolicy pol = air_cir_policy_c23_x64();
  assert(!air_cir_lower_terminator(&a, &log, &pol, n, 42));
  pol.emit_switch = record_switch;
  assert(air_cir_lower_terminator(&a, &log, &pol, n, 42));
  assert(log.calls == 1 && log.value == 42);
  assert(log.desc.case_start == 0 && log.desc.count == 2 && log.desc.fallback_block == b3);
  assert(log.cases[0].key == 0 && log.cases[0].target_block == b2);
  assert(log.cases[1].key == 7 && log.cases[1].span == 3 && log.cases[1].target_block == b3);

  /* Validation rejects out-of-range case and fallback targets. */
  a.switch_cases[1].target_block = 99;
  assert(!air_cir_validate(&a, NULL));
  a.switch_cases[1].target_block = b3;
  a.switches[0].fallback_block = 99;
  assert(!air_cir_validate(&a, NULL));
  a.switches[0].fallback_block = b3;
  assert(air_cir_validate(&a, NULL));
  air_cir_free(&a);
}

typedef struct {
  unsigned calls, callee, args[4];
  AirCirCallDesc desc;
} CallLog;

static bool record_call(void *ctx, const AirCirCallDesc *desc,
                        const unsigned *arg_values, const uint8_t *arg_abi,
                        const AirCirType *arg_types, AirCirType result_type,
                        unsigned callee, unsigned *result_out) {
  (void)arg_abi;
  (void)arg_types;
  (void)result_type;
  CallLog *log = (CallLog *)ctx;
  log->calls++;
  log->callee = callee;
  log->desc = *desc;
  for (uint32_t k = 0; k < desc->nargs && k < 4u; ++k)
    log->args[k] = arg_values[k];
  *result_out = 77;
  return true;
}

static void test_call_side_table_and_hook(void) {
  AirCirArena a;
  air_cir_init(&a, AIR_CIR_DIALECT_C23);
  uint32_t args[2] = {5, 6};
  AirCirType types[2] = {air_cir_type_int(64, false), air_cir_type_int(64, true)};
  uint32_t ci = air_cir_call_add(&a, (AirCirCallDesc){
      .callee_sym = "callee", .nargs = 2, .nfixed = 2}, args, types);
  assert(ci == 1 && a.ncalls == 1 && a.ncall_args == 2);
  AirCirNode *n = air_cir_new(&a, AIR_CIR_OP_CALL, air_cir_type_int(64, false));
  n->aux_index = ci;
  air_cir_emit(&a, n);
  assert(air_cir_validate(&a, NULL));

  CallLog log = {0};
  AirCirLowerPolicy pol = air_cir_policy_c23_x64();
  unsigned lowered[2] = {11, 12};
  unsigned res = 0;
  assert(!air_cir_lower_call(&a, &log, &pol, n, 0, lowered, &res));
  pol.emit_call = record_call;
  assert(air_cir_lower_call(&a, &log, &pol, n, 0, lowered, &res));
  assert(log.calls == 1 && log.callee == 0 && res == 77);
  assert(log.desc.nargs == 2 && log.desc.callee_sym &&
         !strcmp(log.desc.callee_sym, "callee"));
  assert(log.args[0] == 11 && log.args[1] == 12);

  /* A call node with an out-of-range side-table index is rejected. */
  n->aux_index = 99;
  assert(!air_cir_validate(&a, NULL));
  n->aux_index = ci;
  assert(air_cir_validate(&a, NULL));
  air_cir_free(&a);
}

static void test_variadic_arg_placement(void) {
  AirCirArena a;
  air_cir_init(&a, AIR_CIR_DIALECT_C23);
  AirCirType types[4] = {
    air_cir_type_ptr(), air_cir_type_float(64),
    air_cir_type_int(64, false), air_cir_type_float(64),
  };
  uint32_t args[4] = {1, 2, 3, 4};
  uint32_t ci = air_cir_call_add(&a, (AirCirCallDesc){
      .callee_sym = "printf", .nargs = 4, .nfixed = 1,
      .flags = AIR_CIR_CALL_VARIADIC}, args, types);
  assert(ci == 1);
  const AirCirCallDesc *d = &a.calls[0];
  assert(d->vararg_gpr == 1 && d->vararg_fpr == 2 && d->vararg_stack == 0);
  assert(a.call_arg_abi[0] == AIR_CIR_ARG_ABI_GPR); /* fixed pointer */
  assert(a.call_arg_abi[1] == AIR_CIR_ARG_ABI_FPR); /* double */
  assert(a.call_arg_abi[2] == AIR_CIR_ARG_ABI_GPR); /* long */
  assert(a.call_arg_abi[3] == AIR_CIR_ARG_ABI_FPR); /* double */

  /* RV64 LP64D passes variadic FP arguments in integer registers. */
  air_cir_set_target(&a, AIR_CIR_TARGET_RV64);
  uint32_t ci2 = air_cir_call_add(&a, (AirCirCallDesc){
      .callee_sym = "printf", .nargs = 4, .nfixed = 1,
      .flags = AIR_CIR_CALL_VARIADIC}, args, types);
  assert(ci2 == 2);
  const AirCirCallDesc *d2 = &a.calls[1];
  assert(d2->vararg_gpr == 3 && d2->vararg_fpr == 0 && d2->vararg_stack == 0);
  for (unsigned k = 4; k < 8; ++k)
    assert(a.call_arg_abi[k] == AIR_CIR_ARG_ABI_GPR);

  /* Nine variadic doubles exhaust the eight x86-64 SSE registers. */
  AirCirType dtypes[9];
  uint32_t dargs[9];
  for (unsigned k = 0; k < 9; ++k) {
    dtypes[k] = air_cir_type_float(64);
    dargs[k] = k + 1u;
  }
  air_cir_set_target(&a, AIR_CIR_TARGET_X86_64);
  uint32_t ci3 = air_cir_call_add(&a, (AirCirCallDesc){
      .callee_sym = "printf", .nargs = 9, .nfixed = 0,
      .flags = AIR_CIR_CALL_VARIADIC}, dargs, dtypes);
  assert(ci3 == 3);
  assert(a.calls[2].vararg_fpr == 8 && a.calls[2].vararg_stack == 1);
  air_cir_free(&a);
}

static void test_hazard_certificate(void) {
  AirCirArena a;
  air_cir_init(&a, AIR_CIR_DIALECT_C23);
  uint32_t b1 = air_cir_block_add(&a, 1);
  AirCirType i64 = air_cir_type_int(64, false);
  uint32_t h1 = air_cir_home_add(&a, (AirCirStorageHome){
      .kind = AIR_CIR_HOME_LOCAL_FRAME, .is_private = 1,
      .storage_type = i64, .frame_offset = -8});
  uint32_t h2 = air_cir_home_add(&a, (AirCirStorageHome){
      .kind = AIR_CIR_HOME_LOCAL_FRAME, .is_private = 1,
      .storage_type = i64, .frame_offset = -16});
  AirCirNode *l1 = air_cir_new(&a, AIR_CIR_OP_LOCAL, air_cir_type_ptr());
  l1->block = b1; l1->home_id = h1; air_cir_emit(&a, l1);
  AirCirNode *l2 = air_cir_new(&a, AIR_CIR_OP_LOCAL, air_cir_type_ptr());
  l2->block = b1; l2->home_id = h2; air_cir_emit(&a, l2);
  AirCirNode *k = air_cir_new(&a, AIR_CIR_OP_CONST, i64);
  k->block = b1; air_cir_emit(&a, k);
  AirCirNode *st1 = air_cir_new(&a, AIR_CIR_OP_STORE, air_cir_type_void());
  st1->block = b1; st1->a = l1->idx; st1->b = k->idx;
  st1->storage_type = i64; st1->home_id = h1; air_cir_emit(&a, st1);
  AirCirNode *st2 = air_cir_new(&a, AIR_CIR_OP_STORE, air_cir_type_void());
  st2->block = b1; st2->a = l2->idx; st2->b = k->idx;
  st2->storage_type = i64; st2->home_id = h2; air_cir_emit(&a, st2);
  AirCirNode *ld = air_cir_new(&a, AIR_CIR_OP_LOAD, i64);
  ld->block = b1; ld->a = l1->idx; ld->storage_type = i64; ld->home_id = h1;
  air_cir_emit(&a, ld);

  assert(air_cir_analyze_hazards(&a));
  /* CIR node ids: l1=1, l2=2, k=3, st1=4, st2=5, ld=6. */
  int32_t map[7] = {-1, 10, 11, 15, 12, 13, 14};
  /* AIR side: values at the mapped ids, so fingerprints are recorded. */
  AirValue air_v[16] = {0};
  air_v[12] = (AirValue){.op = AIR_STORE, .type = AIR_I64, .a = 10, .b = 15, .aux = 8};
  air_v[13] = (AirValue){.op = AIR_STORE, .type = AIR_I64, .a = 11, .b = 15, .aux = 8};
  air_v[14] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = 10, .aux = 8};
  AirFunction air = {.v = air_v, .nv = 15};
  AirCirHazardCertificate cert;
  assert(air_cir_build_hazard_certificate(&a, b1, map, &air, &cert));
  assert(cert.count == 6);
  /* Distinct private homes: proven reorderable. Same home: not. */
  assert(air_cir_certificate_proves_independent(&cert, 13, 14));
  assert(!air_cir_certificate_proves_independent(&cert, 12, 14));
  /* Unmapped or equal ids are never a proof. */
  assert(!air_cir_certificate_proves_independent(&cert, 99, 14));
  assert(!air_cir_certificate_proves_independent(&cert, 14, 14));
  /* Fingerprints pin the AIR value identity for consumers to revalidate. */
  uint32_t slot13 = UINT32_MAX, slot14 = UINT32_MAX;
  for (uint32_t i = 0; i < cert.count; ++i) {
    if (cert.air_ids[i] == 13) slot13 = i;
    if (cert.air_ids[i] == 14) slot14 = i;
  }
  assert(slot13 != UINT32_MAX && slot14 != UINT32_MAX);
  assert(cert.air_fps[slot13] == air_value_fingerprint(&air_v[13]));
  assert(cert.air_fps[slot14] == air_value_fingerprint(&air_v[14]));
  air_v[14].a = 11; /* changed value no longer matches the recorded proof */
  assert(cert.air_fps[slot14] != air_value_fingerprint(&air_v[14]));
  air_cir_hazard_certificate_dispose(&cert);
  assert(cert.count == 0 && cert.reach == NULL);
  air_cir_free(&a);
}


static void test_hazard_certificate_layout(void) {
  /* Normal straight-line SSA dependency chains in separate blocks. Check
   * every direct and transitive word against the chain's mathematical
   * layout, including each 64-slot boundary and the supported capacity. */
  static const uint32_t counts[] = {0, 1, 64, 65, 129, AIR_CERT_MAX_NODES,
                                    AIR_CERT_MAX_NODES + 1};
  uint32_t blocks[sizeof(counts) / sizeof(counts[0])];
  AirCirArena a;
  air_cir_init(&a, AIR_CIR_DIALECT_C23);
  AirCirType i64 = air_cir_type_int(64, false);
  for (uint32_t t = 0; t < sizeof(counts) / sizeof(counts[0]); ++t) {
    blocks[t] = air_cir_block_add(&a, t + 1);
    assert(blocks[t] != 0);
    uint32_t prev = 0;
    for (uint32_t i = 0; i < counts[t]; ++i) {
      AirCirNode *n = air_cir_new(&a, i ? AIR_CIR_OP_NEG : AIR_CIR_OP_CONST, i64);
      assert(n);
      n->block = blocks[t];
      n->a = prev;
      prev = n->idx;
      air_cir_emit(&a, n);
    }
  }
  assert(air_cir_analyze_hazards(&a));
  AirCirHazardCertificate cert = {0};
  assert(!air_cir_build_hazard_certificate(&a, 0, NULL, NULL, &cert));
  for (uint32_t t = 0; t < sizeof(counts) / sizeof(counts[0]); ++t) {
    uint32_t count = counts[t];
    bool ok = air_cir_build_hazard_certificate(&a, blocks[t], NULL, NULL, &cert);
    if (!count || count > AIR_CERT_MAX_NODES) {
      assert(!ok && !cert.count && !cert.preds && !cert.reach &&
             !cert.air_ids && !cert.air_fps);
      continue;
    }
    assert(ok && cert.count == count);
    uint32_t words = air_cert_words(count);
    for (uint32_t i = 0; i < count; ++i) {
      assert(cert.air_ids[i] == UINT32_MAX && cert.air_fps[i] == 0);
      for (uint32_t w = 0; w < words; ++w) {
        size_t cell = (size_t)i * words + w;
        uint32_t lo = w * 64;
        uint64_t direct = i && (i - 1) / 64 == w
                            ? UINT64_C(1) << ((i - 1) % 64) : 0;
        uint64_t reach = i <= lo ? 0 : i - lo >= 64 ? UINT64_MAX
                                    : (UINT64_C(1) << (i - lo)) - 1;
        assert(cert.preds[cell] == direct);
        assert(cert.reach[cell] == reach);
      }
    }
    air_cir_hazard_certificate_dispose(&cert);
    assert(!cert.count && !cert.preds && !cert.reach);
  }
  air_cir_free(&a);
}

static void test_prefetch_effects_and_validation(void) {
  AirCirArena a;
  air_cir_init(&a, AIR_CIR_DIALECT_C23);
  AirCirNode *ptr=air_cir_new(&a,AIR_CIR_OP_PARAM,air_cir_type_ptr());
  air_cir_emit(&a,ptr);
  AirCirNode *constant=air_cir_new(&a,AIR_CIR_OP_CONST,air_cir_type_int(64,true));
  constant->imm=7; air_cir_emit(&a,constant);
  AirCirNode *hint=air_cir_new(&a,AIR_CIR_OP_PREFETCH,air_cir_type_void());
  hint->storage_type=air_cir_type_void(); hint->a=ptr->idx; hint->imm=7;
  air_cir_emit(&a,hint);
  AirCirEffects fx=air_cir_compute_effects(&a,hint);
  assert(fx.mem==AIR_CIR_MEM_NONE && fx.ctrl==AIR_CIR_CTRL_NONE &&
         fx.hazard_flags==AIR_CIR_HAZ_NONE && !fx.reg.gpr_clobber && !fx.reg.fpr_clobber);
  AirCirVerifyError err={0};
  assert(air_cir_validate(&a,&err));
  assert(air_cir_analyze_hazards(&a));
  assert(!air_cir_may_reorder(&a,ptr->idx,hint->idx));
  assert(air_cir_may_reorder(&a,constant->idx,hint->idx));
  hint->imm=8; assert(!air_cir_validate(&a,&err)); hint->imm=7;
  hint->value_type=air_cir_type_int(64,true); assert(!air_cir_validate(&a,&err));
  hint->value_type=air_cir_type_void();
  hint->a=0; assert(!air_cir_validate(&a,&err));
  hint->a=constant->idx; assert(!air_cir_validate(&a,&err)); hint->a=ptr->idx;
  hint->b=constant->idx; assert(!air_cir_validate(&a,&err)); hint->b=0;
  assert(air_cir_validate(&a,&err));
  AirCirNode *add=air_cir_new(&a,AIR_CIR_OP_ADD,air_cir_type_int(64,true));
  add->a=hint->idx; add->b=constant->idx; air_cir_emit(&a,add);
  assert(!air_cir_validate(&a,&err));
  air_cir_free(&a);
}

static void test_frame_ptradd_current_identity(void) {
  AirCirNode n={.op=AIR_CIR_OP_PTRADD,.value_type=air_cir_type_ptr()};
  AirValue v[2]={{.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-48},
                 {.op=AIR_IMM,.type=AIR_I64,.imm=16}};
  AirFunction f={.v=v,.nv=2,.frame_size=64};
  uint64_t out=0;
  assert(air_cir_frame_ptradd_offset(&n,&f,0,1,&out)&&out==(uint64_t)-32);
  v[1].imm=(uint64_t)-16;
  assert(air_cir_frame_ptradd_offset(&n,&f,0,1,&out)&&out==(uint64_t)-64);
  v[1].imm=0;
  assert(air_cir_frame_ptradd_offset(&n,&f,0,1,&out)&&out==(uint64_t)-48);
#define REJECT() do{out=123;assert(!air_cir_frame_ptradd_offset(&n,&f,0,1,&out)&&out==123);}while(0)
  v[1].imm=48; REJECT(); /* frame-base / one-past */
  v[1].imm=49; REJECT(); /* positive */
  v[1].imm=(uint64_t)-17; REJECT(); /* below allocated extent */
  v[1].imm=UINT64_C(1)<<63; REJECT();
  v[1].imm=16; f.frame_size=32; REJECT(); /* original identity invalidated */
  f.frame_size=64; v[0].imm=(uint64_t)-32;
  assert(air_cir_frame_ptradd_offset(&n,&f,0,1,&out)&&out==(uint64_t)-16);
  v[0].op=AIR_VGET; REJECT(); /* never retain a previous offset on a mutable slot */
  v[0].op=AIR_LOAD; REJECT();
  v[0].op=AIR_ADD; REJECT();
  v[0].op=AIR_FRAME_ADDR; v[0].type=AIR_I64; REJECT();
  v[0].type=AIR_U64; v[1].op=AIR_VGET; REJECT();
  v[1].op=AIR_IMM;v[1].symbol_kind=AIR_SYMBOL_WASM_TABLE;REJECT();
  v[1].symbol_kind=AIR_SYMBOL_NONE;v[1].type=AIR_I32;REJECT();
  v[1].type=AIR_I64;n.value_type.addr_space=AIR_CIR_AS_FS;REJECT();
  n.value_type.addr_space=AIR_CIR_AS_FLAT;n.value_type.flags=AIR_CIR_TF_ATOMIC;REJECT();
  n.value_type.flags=0;n.op=AIR_CIR_OP_ADD;REJECT();
  n.op=AIR_CIR_OP_PTRADD;f.nv=1;REJECT();
  f.nv=2;assert(air_cir_frame_ptradd_offset(&n,&f,0,1,&out)&&out==(uint64_t)-16);
#undef REJECT
}

int main(void) {
  test_frame_ptradd_current_identity();
  test_apter_slabs_and_order();
  test_opcodes_and_effects();
  test_prefetch_effects_and_validation();
  test_memory_and_ordering_hazards();
  test_volatile_atomic_and_reg_hazards();
  test_validator_rejections();
  test_shared_lowering();
  test_switch_staging_and_terminator();
  test_call_side_table_and_hook();
  test_variadic_arg_placement();
  test_hazard_certificate();
  test_hazard_certificate_layout();
  return 0;
}
