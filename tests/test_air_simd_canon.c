/* Unit tests for the unified std::simd capability model (include/air/simd.h),
 * unified canonicalization & KnownBits layer (include/air/canonicalize.h),
 * scalar + register-SSA vector canonicalization/CSE, and wide SSA vec_bytes
 * preservation. */
#include "air/block_ir.h"
#include "air/block_ssa.h"
#include "air/block_svec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fail(const char *msg, int line) {
  fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, line, msg);
  return 1;
}
#define CHECK(cond) do { if (!(cond)) return fail(#cond, __LINE__); } while (0)

static void release_alloc(AirAllocation *a) {
  free(a->last); free(a->reg); free(a->spill);
  memset(a, 0, sizeof *a);
}

static int test_simd_types_and_ops(void) {
  AirSimdType s = air_simd_scalar(AIR_I32);
  CHECK(!air_simd_is_vec(s));
  CHECK(!air_simd_is_scalable(s));
  CHECK(!air_simd_is_fp(s));
  CHECK(air_simd_elem_bytes(s) == 4u);
  CHECK(air_simd_lanes(s) == 1u);

  AirSimdType v16 = air_simd_fixed(AIR_F32, 16u);
  CHECK(air_simd_is_vec(v16));
  CHECK(!air_simd_is_scalable(v16));
  CHECK(air_simd_is_fp(v16));
  CHECK(air_simd_elem_bytes(v16) == 4u);
  CHECK(air_simd_lanes(v16) == 4u);

  AirSimdType v32 = air_simd_fixed(AIR_I64, 32u);
  CHECK(air_simd_lanes(v32) == 4u);

  AirSimdType v64 = air_simd_fixed(AIR_F64, 64u);
  CHECK(air_simd_lanes(v64) == 8u);

  AirSimdType sv = air_simd_scalable(AIR_I16);
  CHECK(air_simd_is_vec(sv));
  CHECK(air_simd_is_scalable(sv));
  CHECK(air_simd_elem_bytes(sv) == 2u);
  CHECK(air_simd_lanes(sv) == 0u);

  CHECK(air_simd_elem_from_width(1u, 0, 1) == AIR_I8);
  CHECK(air_simd_elem_from_width(2u, 0, 0) == AIR_U16);
  CHECK(air_simd_elem_from_width(4u, 1, 0) == AIR_F32);
  CHECK(air_simd_elem_from_width(8u, 1, 0) == AIR_F64);

  /* Scalar <-> lane bridge round-trip */
  const AirOp ops[] = {
      AIR_AND, AIR_OR, AIR_XOR, AIR_ADD, AIR_SUB, AIR_MUL,
      AIR_SHL, AIR_SHR, AIR_SAR, AIR_FADD, AIR_FSUB, AIR_FMUL, AIR_FDIV};
  for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++) {
    int lane = air_scalar_op_to_lane(ops[i]);
    CHECK(lane >= 0);
    CHECK(air_lane_op_to_scalar((unsigned)lane) == ops[i]);
  }
  CHECK(air_scalar_op_to_lane(AIR_SDIV) == -1);
  CHECK(air_lane_op_to_scalar(AIR_LANE_ANDN) == AIR_NOP);
  CHECK(air_lane_op_commutes(AIR_LANE_ADD));
  CHECK(air_lane_op_commutes(AIR_LANE_MUL));
  CHECK(air_lane_op_commutes(AIR_LANE_FADD));
  CHECK(!air_lane_op_commutes(AIR_LANE_SUB));
  CHECK(!air_lane_op_commutes(AIR_LANE_ANDN));
  CHECK(!air_lane_op_commutes(AIR_LANE_FMIN));
  CHECK(!air_lane_op_commutes(AIR_LANE_FMAX));
  CHECK(air_simd_lane_rr_valid(AIR_LANE_SHUFFLE, 32, 0xff04, 32));
  CHECK(air_simd_lane_rr_valid(AIR_LANE_SHUFFLE, 16, 0xa004, 16));
  CHECK(!air_simd_lane_rr_valid(AIR_LANE_PERMUTE2F128, 16, 0x0104, 16));
  CHECK(air_simd_lane_rr_valid(AIR_LANE_I32_TO_F32, 16, 4, 16));
  CHECK(air_simd_lane_rr_valid(AIR_LANE_I32_TO_F32, 32, 4, 32));
  CHECK(air_simd_lane_rr_valid(AIR_LANE_ROTL, 16, (13u << 8) | 4u, 16));
  CHECK(air_simd_lane_rr_valid(AIR_LANE_ROTL, 32, (31u << 8) | 8u, 32));
  CHECK(!air_simd_lane_rr_valid(AIR_LANE_ROTL, 16, 4u, 16));
  CHECK(!air_simd_lane_rr_valid(AIR_LANE_FCMP, 32, 0x2004, 32));
  CHECK(air_lane_op_is_fp(AIR_LANE_FMIN));
  CHECK(air_lane_op_is_fp(AIR_LANE_FSQRT));
  CHECK(air_lane_op_is_unary(AIR_LANE_FSQRT));
  CHECK(!air_lane_op_is_unary(AIR_LANE_FADD));
  CHECK(air_op_commutes(AIR_V128_LANE_RR, AIR_LANE_ADD));
  CHECK(!air_op_commutes(AIR_V128_LANE_RR, AIR_LANE_SUB));
  CHECK(air_op_commutes(AIR_SVEC_LANE, AIR_LANE_XOR));
  return 0;
}

static int test_target_simd_caps(void) {
  AirFunction f = {0};

  /* x64 SSE2 baseline */
  AirTargetSimdCaps c = air_target_simd_caps(AIR_TARGET_X64_SYSV, &f);
  CHECK(c.max_vec_bytes == 16u);
  CHECK(c.reg_ssa == 1u);
  CHECK(c.mem_v128 == 1u);
  CHECK(c.has_sse41 == 0u);
  CHECK(c.has_mul32 == 0u);
  CHECK(c.fma_native == 0u);

  /* x64 SSE4.1 */
  f.target_features = AIR_FEATURE_SSE4_1;
  c = air_target_simd_caps(AIR_TARGET_X64_SYSV, &f);
  CHECK(c.max_vec_bytes == 16u);
  CHECK(c.has_sse41 == 1u);
  CHECK(c.has_mul32 == 1u);

  /* x64 AVX2 + FMA3 */
  f.target_features = AIR_FEATURE_AVX2 | AIR_FEATURE_FMA3;
  c = air_target_simd_caps(AIR_TARGET_X64_SYSV, &f);
  CHECK(c.max_vec_bytes == 32u);
  CHECK(c.fma_native == 1u);
  CHECK(c.widen_load_bytes == 32u);
  CHECK(c.scan_add_bytes == 32u);

  /* x64 AVX-512F */
  f.target_features = AIR_FEATURE_AVX2 | AIR_FEATURE_AVX512F;
  c = air_target_simd_caps(AIR_TARGET_X64_SYSV, &f);
  CHECK(c.max_vec_bytes == 64u);
  CHECK(c.v512_min_elem_bytes == 4u);

  /* x64 no-SSE disables SIMD completely */
  f.x64_no_sse = 1;
  c = air_target_simd_caps(AIR_TARGET_X64_SYSV, &f);
  CHECK(c.max_vec_bytes == 0u);
  CHECK(c.reg_ssa == 0u);
  f.x64_no_sse = 0;

  /* AArch64 NEON */
  f.target_features = 0u;
  c = air_target_simd_caps(AIR_TARGET_AARCH64, &f);
  CHECK(c.max_vec_bytes == 16u);
  CHECK(c.reg_ssa == 1u);
  CHECK(c.fma_native == 1u);
  CHECK(c.scalar_fma == 1u);
  CHECK(c.has_neon_mask == 1u);

  /* RV64 scalar */
  c = air_target_simd_caps(AIR_TARGET_RV64, &f);
  CHECK(c.max_vec_bytes == 0u);
  CHECK(c.scalar_fma == 1u);

  /* Wasm32 scalar -> SIMD128 -> Relaxed SIMD */
  c = air_target_simd_caps(AIR_TARGET_WASM32, &f);
  CHECK(c.max_vec_bytes == 0u);
  f.target_features = AIR_FEATURE_SIMD128;
  c = air_target_simd_caps(AIR_TARGET_WASM32, &f);
  CHECK(c.max_vec_bytes == 16u);
  CHECK(c.mem_v128 == 1u);
  CHECK(c.reg_ssa == 0u);
  CHECK(c.relaxed_fma == 0u);
  CHECK(c.mem_mul_widths == (2u | 4u));
  f.target_features = AIR_FEATURE_SIMD128 | AIR_FEATURE_RELAXED_SIMD;
  c = air_target_simd_caps(AIR_TARGET_WASM32, &f);
  CHECK(c.relaxed_fma == 1u);

  /* CPU-feature variant parity */
  AirTargetSimdCaps cc = air_target_simd_caps_from_cpu(
      AIR_TARGET_X64_SYSV, AIR_CPU_AVX2 | AIR_CPU_FMA3);
  CHECK(cc.max_vec_bytes == 32u);
  CHECK(cc.fma_native == 1u);
  CHECK(cc.has_sse41 == 1u);
  return 0;
}

static int test_eval_and_known_bits(void) {
  uint64_t r = 0;
  /* Width-aware binary evaluator */
  CHECK(air_eval_bin_width(AIR_ADD, 8u, 0xffu, 2u, 1, &r) && r == 1u);
  CHECK(air_eval_bin_width(AIR_SUB, 16u, 1u, 2u, 1, &r) && r == 0xffffu);
  CHECK(air_eval_bin_width(AIR_SAR, 8u, 0x80u, 1u, 1, &r) && r == 0xc0u);
  CHECK(air_eval_bin_width(AIR_SHR, 8u, 0x80u, 1u, 1, &r) && r == 0x40u);
  CHECK(!air_eval_bin_width(AIR_SHL, 32u, 1u, 32u, 1, &r));
  CHECK(air_eval_bin_width(AIR_SHL, 32u, 1u, 32u, 0, &r) && r == 1u);
  CHECK(air_eval_icmp_width(AIR_CC_SLT, 8u, 0xffu, 0x01u) == 1u);
  CHECK(air_eval_icmp_width(AIR_CC_ULT, 8u, 0xffu, 0x01u) == 0u);

  /* KnownBits SHR width boundary (regression check for old sh >= bytes*8 bug) */
  AirKnownBits unk = air_kb_unknown();
  AirKnownBits shr8 = air_kb_shr_imm(unk, 8u);
  CHECK(!air_kb_is_zext(shr8, 1u));
  CHECK(!air_kb_is_sext(shr8, 1u));
  CHECK(air_kb_is_nonnegative(shr8));

  AirKnownBits shr56 = air_kb_shr_imm(unk, 56u);
  CHECK(air_kb_is_zext(shr56, 1u));
  CHECK(!air_kb_is_sext(shr56, 1u)); /* top bit of byte (bit 7) may be 1 */

  AirKnownBits shr57 = air_kb_shr_imm(unk, 57u);
  CHECK(air_kb_is_zext(shr57, 1u));
  CHECK(air_kb_is_sext(shr57, 1u)); /* bits 7..63 all 0 => valid i8 sext too */

  AirKnownBits sar56 = air_kb_sar_imm(unk, 56u);
  CHECK(!air_kb_is_zext(sar56, 1u));
  CHECK(air_kb_is_sext(sar56, 1u));

  AirKnownBits sar32 = air_kb_sar_imm(unk, 32u);
  CHECK(air_kb_is_sext(sar32, 4u));
  CHECK(!air_kb_is_sext(sar32, 2u));

  /* Bitwise & constant KnownBits */
  AirKnownBits b = air_kb_bool();
  CHECK(air_kb_is_zero_one(b));
  CHECK(air_kb_is_zext(b, 1u));
  CHECK(air_kb_is_sext(b, 1u));
  CHECK(air_kb_is_nonnegative(b));

  AirKnownBits masked = air_kb_and(unk, air_kb_const(0x7fu));
  CHECK(air_kb_is_zext(masked, 1u));
  CHECK(air_kb_is_sext(masked, 1u));
  CHECK(air_kb_bit_zero(masked, 7u));

  AirKnownBits masked_u8 = air_kb_and(unk, air_kb_const(0xffu));
  CHECK(air_kb_is_zext(masked_u8, 1u));
  CHECK(!air_kb_is_sext(masked_u8, 1u));

  AirKnownBits ld_s8 = air_kb_load(1 | 16);
  CHECK(air_kb_is_sext(ld_s8, 1u));
  CHECK(!air_kb_is_zext(ld_s8, 1u));

  AirKnownBits ld_u16 = air_kb_load(2);
  CHECK(air_kb_is_zext(ld_u16, 2u));
  CHECK(air_kb_is_sext(ld_u16, 4u));

  /* Lattice meet */
  AirKnownBits m = air_kb_meet(air_kb_const(0x10u), air_kb_const(0x14u));
  CHECK(air_kb_is_zext(m, 1u));
  CHECK(air_kb_is_sext(m, 1u));
  CHECK(((m.one >> 4) & 1u) == 1u);
  CHECK(air_kb_bit_zero(m, 0u));
  return 0;
}

static int test_scalar_and_vector_canonicalize(void) {
  /* 1. Scalar IMM-to-RHS commutativity, ICMP swap+flip, and KnownBits ZEXT/SEXT */
  AirValue v[16] = {
      {.op = AIR_ARG, .type = AIR_I64, .aux = 0},                       /* 0: x */
      {.op = AIR_IMM, .type = AIR_I64, .imm = 56},                      /* 1: 56 */
      {.op = AIR_SHR, .type = AIR_I64, .a = 0, .b = 1},                 /* 2: x >>u 56 */
      {.op = AIR_ZEXT, .type = AIR_I64, .a = 2, .aux = 1},              /* 3: redundant zext8 */
      {.op = AIR_IMM, .type = AIR_I64, .imm = 8},                       /* 4: 8 */
      {.op = AIR_SHR, .type = AIR_I64, .a = 0, .b = 4},                 /* 5: x >>u 8 */
      {.op = AIR_ZEXT, .type = AIR_I64, .a = 5, .aux = 1},              /* 6: MUST STAY zext8 */
      {.op = AIR_IMM, .type = AIR_I64, .imm = 10},                      /* 7: 10 */
      {.op = AIR_ICMP, .type = AIR_I64, .a = 7, .b = 3, .aux = AIR_CC_SLT}, /* 8: 10 < v3 -> v3 > 10 */
      {.op = AIR_ADD, .type = AIR_I64, .a = 6, .b = 8},                 /* 9: result */
  };
  AirBlock blk = {.start = 0, .end = 10, .result = 9, .exit = AIR_RET};
  AirFunction f = {.v = v, .nv = 10, .vcap = 16, .block = &blk, .nb = 1, .bcap = 1, .argc = 1};
  AirAllocation a = {0};
  CHECK(air_valid(&f));
  CHECK(air_optimize(&f, &a));
  /* v3 was redundant ZEXT of (x >>u 56); its use in v8 should point to v2, and v8 swapped */
  CHECK(f.v[8].op == AIR_ICMP);
  CHECK(f.v[8].a == 2u && f.v[8].b == 7u && f.v[8].aux == AIR_CC_SGT);
  /* v6 MUST NOT be elided because (x >>u 8) is 56 bits wide, not 8 bits wide */
  CHECK(f.v[6].op == AIR_ZEXT && f.v[6].aux == 1);
  release_alloc(&a);

  /* 2. Register-SSA vector canonicalization + CSE on AIR_V128_LANE_RR (32B YMM) */
  AirValue vv[16] = {
      {.op = AIR_ARG, .type = AIR_U64, .aux = 0},                                      /* 0: ptr */
      {.op = AIR_V128_LOAD, .type = AIR_SVEC, .vec_bytes = 32, .a = 0},                /* 1: vec x */
      {.op = AIR_IMM, .type = AIR_I64, .imm = 0},                                      /* 2: 0 */
      {.op = AIR_V128_SPLAT_RR, .type = AIR_SVEC, .vec_bytes = 32, .a = 2, .imm = 4},  /* 3: splat(0) */
      {.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 32, .a = 3, .b = 1,
       .aux = AIR_LANE_ADD, .imm = 4},                                                 /* 4: splat(0) + x -> x */
      {.op = AIR_IMM, .type = AIR_I64, .imm = 1},                                      /* 5: 1 */
      {.op = AIR_V128_SPLAT_RR, .type = AIR_SVEC, .vec_bytes = 32, .a = 5, .imm = 4},  /* 6: splat(1) */
      {.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 32, .a = 4, .b = 6,
       .aux = AIR_LANE_MUL, .imm = 4},                                                 /* 7: x * splat(1) -> x */
      {.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 32, .a = 7, .b = 1,
       .aux = AIR_LANE_AND, .imm = 4},                                                 /* 8: x & x -> x */
      {.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 32, .a = 8, .b = 6,
       .aux = AIR_LANE_ADD, .imm = 4},                                                 /* 9: x + splat(1) */
      {.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 32, .a = 6, .b = 8,
       .aux = AIR_LANE_ADD, .imm = 4},                                                 /* 10: splat(1) + x (CSE -> 9!) */
      {.op = AIR_V128_LANE_RR, .type = AIR_SVEC, .vec_bytes = 32, .a = 9, .b = 10,
       .aux = AIR_LANE_XOR, .imm = 4},                                                 /* 11: v9 ^ v9 */
      {.op = AIR_V128_STORE, .type = AIR_SVEC, .vec_bytes = 32, .a = 0, .b = 11},      /* 12: store */
  };
  AirBlock vblk = {.start = 0, .end = 13, .result = 0, .exit = AIR_RET};
  AirFunction vf = {.v = vv, .nv = 13, .vcap = 16, .block = &vblk, .nb = 1, .bcap = 1, .argc = 1};
  AirAllocation va = {0};
  CHECK(air_valid(&vf));
  CHECK(air_optimize(&vf, &va));
  /* v4, v7, v8 all simplified to v1; v10 CSE'd to v9, so v11 has a == b == 9! */
  CHECK(vf.v[9].a == 1u && vf.v[9].b == 6u);
  CHECK(vf.v[11].a == 9u && vf.v[11].b == 9u);
  /* v12 is AIR_V128_STORE and must have no result-reg obligation */
  CHECK(!air_value_has_result(&vf.v[12]));
  release_alloc(&va);

  /* 3. Target-independent scalable vector (AIR_SVEC_LANE) canonicalization + CSE */
  AirValue sv[12] = {
      {.op = AIR_ARG, .type = AIR_U64, .aux = 0},                                      /* 0: ptr */
      {.op = AIR_SVEC_LOAD, .type = AIR_SVEC, .a = 0, .imm = AIR_I32},                 /* 1: load */
      {.op = AIR_IMM, .type = AIR_I64, .imm = 0},                                      /* 2: 0 */
      {.op = AIR_SVEC_SPLAT, .type = AIR_SVEC, .a = 2, .imm = AIR_I32},                /* 3: splat(0) */
      {.op = AIR_SVEC_LANE, .type = AIR_SVEC, .a = 1, .b = 3,
       .aux = AIR_LANE_MUL, .imm = AIR_I32},                                           /* 4: x * splat(0) -> splat(0) */
      {.op = AIR_SVEC_LANE, .type = AIR_SVEC, .a = 4, .b = 1,
       .aux = AIR_LANE_ADD, .imm = AIR_I32},                                           /* 5: splat(0) + x -> x */
      {.op = AIR_SVEC_STORE, .type = AIR_SVEC, .a = 0, .b = 5, .imm = AIR_I32},        /* 6: store */
  };
  AirBlock sblk = {.start = 0, .end = 7, .result = 0, .exit = AIR_RET};
  AirFunction sf = {.v = sv, .nv = 7, .vcap = 12, .block = &sblk, .nb = 1, .bcap = 1, .argc = 1};
  AirAllocation sa = {0};
  CHECK(air_valid(&sf));
  CHECK(air_optimize(&sf, &sa));
  /* v4 -> v3 (splat(0)), then v5 -> v1 (x), so v6 stores v1 directly! */
  CHECK(sf.v[6].b == 1u);
  CHECK(!air_value_has_result(&sf.v[6]));
  release_alloc(&sa);
  return 0;
}

static int test_wide_ssa_vec_bytes_and_compact(void) {
  /* Build a 2-block function with >512 vars so air_ssa_compact_vars exercises
   * its heap fallback AND air_global_ssa_wide_caps folds a 32B AIR_SVEC slot
   * without dropping vec_bytes. */
  enum { NVARS = 600 };
  AirVar *vars = (AirVar *)calloc(NVARS, sizeof *vars);
  AirValue *v = (AirValue *)calloc(32, sizeof *v);
  AirBlock *blk = (AirBlock *)calloc(2, sizeof *blk);
  CHECK(vars && v && blk);
  for (unsigned i = 0; i < NVARS; i++) vars[i] = (AirVar){.type = AIR_I64};
  vars[0] = (AirVar){.type = AIR_SVEC, .vec_bytes = 32}; /* stable 32B slot */
  vars[1] = (AirVar){.type = AIR_SVEC, .vec_bytes = 32}; /* copied 32B slot */
  vars[550] = (AirVar){.type = AIR_SVEC, .vec_bytes = 16}; /* high-index 16B slot */

  unsigned nv = 0;
  /* Block 0: vset(1, vget(0)); jmp -> Block 1 */
  blk[0].start = nv;
  v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_SVEC, .vec_bytes = 32, .imm = 0}; /* 0 */
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_SVEC, .vec_bytes = 32, .a = 0, .imm = 1}; /* 1 */
  blk[0].end = nv;
  blk[0].exit = AIR_JMP;
  blk[0].target = 1;

  /* Block 1: store vget(1) and vget(550) */
  blk[1].start = nv;
  unsigned ptr1 = nv;
  v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .aux = 0}; /* 2 */
  unsigned vg1 = nv;
  v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_SVEC, .vec_bytes = 32, .imm = 1}; /* 3 */
  v[nv++] = (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC, .vec_bytes = 32, .a = ptr1, .b = vg1}; /* 4 */
  unsigned vg550 = nv;
  v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_SVEC, .vec_bytes = 16, .imm = 550}; /* 5 */
  v[nv++] = (AirValue){.op = AIR_V128_STORE, .type = AIR_SVEC, .vec_bytes = 16, .a = ptr1, .b = vg550}; /* 6 */
  unsigned retv = nv;
  v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0}; /* 7 */
  blk[1].end = nv;
  blk[1].exit = AIR_RET;
  blk[1].result = retv;

  AirFunction f = {
      .v = v, .nv = nv, .vcap = 32,
      .block = blk, .nb = 2, .bcap = 2,
      .vars = vars, .nvars = NVARS, .varcap = NVARS,
      .argc = 1,
      .x64_opt_flags = AIR_X64_OPT_NO_CFG_CLEANUP,
  };
  AirAllocation a = {0};
  CHECK(air_valid(&f));
  CHECK(air_reserve_values(&f, &a));
  for (unsigned k = 0; k < f.nb; k++) air_liveness_block(&f, &a, &f.block[k]);

  AirSsaStats st = air_global_ssa_wide_caps(&f, &a, 64u, 1u << 18);
  CHECK(st.folds >= 1u);
  CHECK(air_valid(&f));
  /* Folded v[3] must still carry vec_bytes == 32 and point to compacted slot 0 */
  CHECK(f.v[3].op == AIR_VGET && f.v[3].vec_bytes == 32u);
  /* High-index 16B slot (was 550) must survive compaction with vec_bytes == 16 */
  CHECK(f.nvars == 2u);
  CHECK(f.v[5].op == AIR_VGET && f.v[5].vec_bytes == 16u);
  CHECK(f.vars[f.v[5].imm].vec_bytes == 16u);

  release_alloc(&a);
  free(vars);
  free(v);
  free(blk);
  return 0;
}

int main(void) {
  if (test_simd_types_and_ops()) return 1;
  if (test_target_simd_caps()) return 1;
  if (test_eval_and_known_bits()) return 1;
  if (test_scalar_and_vector_canonicalize()) return 1;
  if (test_wide_ssa_vec_bytes_and_compact()) return 1;
  printf("air_simd_canon_test: OK\n");
  return 0;
}
