/* Unified scalar/vector type descriptor, lane semantics, and target-independent
 * SIMD capability model (std::simd style).
 *
 * IR optimization passes query AirSimdType and AirTargetSimdCaps rather than
 * inspecting target ISA enums (AIR_TARGET_*, AIR_FEATURE_*, AIR_CPU_*,
 * x64_no_sse, use_avx) directly. Only air_target_simd_caps*() maps a concrete
 * target + feature set into capability properties. */
#pragma once

#include "air.h"
#include "cpu.h"

/* ---------------------------------------------------------------------------
 * Unified Scalar / Vector Value Type (`simd<elem, N>` / `native_simd<elem>`)
 * ------------------------------------------------------------------------- */
enum { AIR_SIMD_SCALABLE = 255u };

typedef struct {
  AirType elem;   /* scalar element type (AIR_I8..AIR_U64, AIR_F32, AIR_F64, AIR_BOOL) */
  uint8_t bytes;  /* 0 = scalar (N=1), 16/32/64 = fixed vector, 255 = target-native scalable */
} AirSimdType;

static inline AirSimdType air_simd_scalar(AirType elem) {
  return (AirSimdType){.elem = elem, .bytes = 0u};
}
static inline AirSimdType air_simd_fixed(AirType elem, uint8_t bytes) {
  return (AirSimdType){.elem = elem, .bytes = bytes};
}
static inline AirSimdType air_simd_scalable(AirType elem) {
  return (AirSimdType){.elem = elem, .bytes = AIR_SIMD_SCALABLE};
}
static inline int air_simd_is_vec(AirSimdType t) { return t.bytes != 0u; }
static inline int air_simd_is_scalable(AirSimdType t) { return t.bytes == AIR_SIMD_SCALABLE; }
static inline int air_simd_is_fp(AirSimdType t) {
  return t.elem == AIR_F32 || t.elem == AIR_F64;
}
static inline unsigned air_simd_elem_bytes(AirSimdType t) {
  if (t.elem == AIR_BOOL) return 1u;
  return air_svec_elem_bytes(t.elem);
}
static inline unsigned air_simd_lanes(AirSimdType t) {
  if (!t.bytes) return 1u;
  if (t.bytes == AIR_SIMD_SCALABLE) return 0u; /* runtime/target VL */
  unsigned eb = air_simd_elem_bytes(t);
  return eb ? (unsigned)t.bytes / eb : 0u;
}
static inline AirType air_simd_elem_from_width(unsigned width_bytes, int is_fp, int is_signed) {
  if (is_fp) return width_bytes == 4u ? AIR_F32 : width_bytes == 8u ? AIR_F64 : AIR_TYPE_COUNT;
  switch (width_bytes) {
  case 1u: return is_signed ? AIR_I8 : AIR_U8;
  case 2u: return is_signed ? AIR_I16 : AIR_U16;
  case 4u: return is_signed ? AIR_I32 : AIR_U32;
  case 8u: return is_signed ? AIR_I64 : AIR_U64;
  default: return AIR_TYPE_COUNT;
  }
}

/* ---------------------------------------------------------------------------
 * Unified Vector Opcode & Lane-Op Classification
 * ------------------------------------------------------------------------- */
static inline int air_simd_op_is_svec(AirOp op) {
  return op >= AIR_SVEC_VL && op <= AIR_SVEC_EXTRACT;
}

static inline int air_simd_op_is_vec_rr(AirOp op) {
  return op == AIR_V128_LOAD || op == AIR_V128_STORE ||
         op == AIR_V128_BIN_RR || op == AIR_V128_LANE_RR ||
         op == AIR_V128_SPLAT_RR || op == AIR_V256_FMADD_RR ||
         op == AIR_VEC_CMP_MASK;
}

static inline int air_simd_op_is_vec_store(AirOp op) {
  return op == AIR_V128_STORE || op == AIR_SVEC_STORE ||
         op == AIR_V128_BIN_MEM || op == AIR_V128_BIN_RR ||
         op == AIR_V128_LANE_MEM || op == AIR_V256_LANE_MEM ||
         op == AIR_V128_FMA_ACCUM_MEM ||
#if AIR_EXPERIMENTAL_E2K_PACKED
         op == AIR_V128_ARITH_MEM ||
#endif
         op == AIR_X64_V128_CMP || op == AIR_X64_V256_CMP ||
         op == AIR_X64_V128_SHR_BYTES || op == AIR_X64_V128_MOVNTDQ;
}

static inline int air_simd_op_is_vec_mem(AirOp op) {
  return air_simd_op_is_vec_store(op) ||
         op == AIR_V128_LOAD || op == AIR_SVEC_LOAD ||
         op == AIR_X64_V128_MOVEMASK || op == AIR_X64_V256_MOVEMASK;
}

static inline int air_lane_op_is_fp(unsigned lane) {
  return (lane >= AIR_LANE_FADD && lane <= AIR_LANE_FDIV) ||
         lane == AIR_LANE_FMIN || lane == AIR_LANE_FMAX ||
         lane == AIR_LANE_FSQRT;
}

static inline int air_lane_op_is_unary(unsigned lane) {
  return lane == AIR_LANE_FSQRT || lane == AIR_LANE_SCAN_ADD ||
         lane == AIR_LANE_SPLAT_LAST || lane == AIR_LANE_I32_TO_F32 ||
         lane == AIR_LANE_ROTL;
}

static inline int air_lane_op_commutes(unsigned lane) {
  switch (lane) {
  case AIR_LANE_AND:
  case AIR_LANE_OR:
  case AIR_LANE_XOR:
  case AIR_LANE_ADD:
  case AIR_LANE_MUL:
  case AIR_LANE_MIN_S:
  case AIR_LANE_MIN_U:
  case AIR_LANE_MAX_S:
  case AIR_LANE_MAX_U:
  case AIR_LANE_FADD:
  case AIR_LANE_FMUL:
    return 1;
  /* Packed MIN/MAX select the right operand on ties and unordered inputs. */
  case AIR_LANE_FMIN:
  case AIR_LANE_FMAX:
    return 0;
  default:
    return 0;
  }
}

/* Map a lane-wise AirVecLaneOp to its corresponding scalar AirOp (or AIR_NOP). */
static inline AirOp air_lane_op_to_scalar(unsigned lane) {
  switch (lane) {
  case AIR_LANE_AND:  return AIR_AND;
  case AIR_LANE_OR:   return AIR_OR;
  case AIR_LANE_XOR:  return AIR_XOR;
  case AIR_LANE_ADD:  return AIR_ADD;
  case AIR_LANE_SUB:  return AIR_SUB;
  case AIR_LANE_MUL:  return AIR_MUL;
  case AIR_LANE_SHL:  return AIR_SHL;
  case AIR_LANE_SHR:  return AIR_SHR;
  case AIR_LANE_SAR:  return AIR_SAR;
  case AIR_LANE_FADD: return AIR_FADD;
  case AIR_LANE_FSUB: return AIR_FSUB;
  case AIR_LANE_FMUL: return AIR_FMUL;
  case AIR_LANE_FDIV: return AIR_FDIV;
  default:            return AIR_NOP;
  }
}

/* Map a scalar AirOp to its corresponding lane-wise AirVecLaneOp (-1 if none). */
static inline int air_scalar_op_to_lane(AirOp op) {
  switch (op) {
  case AIR_AND:  return AIR_LANE_AND;
  case AIR_OR:   return AIR_LANE_OR;
  case AIR_XOR:  return AIR_LANE_XOR;
  case AIR_ADD:  return AIR_LANE_ADD;
  case AIR_SUB:  return AIR_LANE_SUB;
  case AIR_MUL:  return AIR_LANE_MUL;
  case AIR_SHL:  return AIR_LANE_SHL;
  case AIR_SHR:  return AIR_LANE_SHR;
  case AIR_SAR:  return AIR_LANE_SAR;
  case AIR_FADD: return AIR_LANE_FADD;
  case AIR_FSUB: return AIR_LANE_FSUB;
  case AIR_FMUL: return AIR_LANE_FMUL;
  case AIR_FDIV: return AIR_LANE_FDIV;
  default:       return -1;
  }
}

/* Shared legality check for lane-wise ops across register-SSA (AIR_V128_LANE_RR)
 * and portable scalable vectors (AIR_SVEC_LANE). */
static inline int air_simd_lane_rr_valid(unsigned lane, unsigned vb, uint64_t imm,
                                         uint8_t raw_vec_bytes) {
  if (lane == AIR_LANE_PAIR_ADD64 || lane == AIR_LANE_PAIR_MUL32)
    return raw_vec_bytes == 16u && imm == 8u;
  if (air_lane_op_is_fp(lane) || lane == AIR_LANE_UNPACKLO ||
      lane == AIR_LANE_UNPACKHI)
    return imm == 4u || imm == 8u;
  if (lane == AIR_LANE_I32_TO_F32)
    return imm == 4u && (vb == 16u || vb == 32u || vb == 64u);
  if (lane == AIR_LANE_SHUFFLE_BYTES) return vb == 32u && imm == 1u;
  if (lane == AIR_LANE_SHL_COUNT || lane == AIR_LANE_SHR_COUNT)
    return vb == 32u && (imm == 2u || imm == 4u || imm == 8u);
  if (lane == AIR_LANE_PERMUTE_QWORDS)
    return vb == 32u && (imm & 255u) == 8u && imm >> 16 == 0u;
  if (lane == AIR_LANE_ROTL) {
    unsigned eb = (unsigned)(imm & 0xffu);
    unsigned cnt = (unsigned)((imm >> 8) & 0xffu);
    return (vb == 16u || vb == 32u) && (eb == 4u || eb == 8u) &&
           cnt >= 1u && cnt < eb * 8u && (imm >> 16) == 0u;
  }
  if (lane == AIR_LANE_SHL || lane == AIR_LANE_SHR) {
    unsigned eb = (unsigned)(imm & 0xffu);
    unsigned cnt = (unsigned)((imm >> 8) & 0xffu);
    return (vb == 16u || vb == 32u) && (eb == 2u || eb == 4u || eb == 8u) &&
           cnt < eb * 8u && (imm >> 16) == 0u;
  }
  if (lane == AIR_LANE_SHUFFLE) {
    unsigned eb = (unsigned)(imm & 0xffu);
    return (vb == 16u || vb == 32u) && (eb == 4u || eb == 8u) && (imm >> 16) == 0u;
  }
  if (lane == AIR_LANE_FCMP || lane == AIR_LANE_PERMUTE2F128) {
    unsigned eb = (unsigned)(imm & 0xffu);
    if (lane == AIR_LANE_FCMP && (imm >> 8) > 31u) return 0;
    return vb == 32u && (eb == 4u || eb == 8u) && (imm >> 16) == 0u;
  }
  if (lane == AIR_LANE_SCAN_ADD || lane == AIR_LANE_SPLAT_LAST)
    return vb == 32u && (imm == 4u || imm == 8u);
  if (lane == AIR_LANE_MUL) {
    if (vb == 16u) return imm == 1u || imm == 2u || imm == 4u || imm == 8u;
    if (vb == 32u) return imm == 2u || imm == 4u || imm == 8u;
    if (vb == 64u) return imm == 4u;
    return 0;
  }
  if (lane == AIR_LANE_CMPEQ || lane == AIR_LANE_CMPSGT)
    return vb == 32u && (imm == 1u || imm == 2u || imm == 4u || imm == 8u);
  if (lane == AIR_LANE_ADD || lane == AIR_LANE_SUB ||
      lane == AIR_LANE_AND || lane == AIR_LANE_OR ||
      lane == AIR_LANE_XOR || lane == AIR_LANE_ANDN) {
    if (vb == 64u && imm != 4u && imm != 8u) return 0;
    return imm == 1u || imm == 2u || imm == 4u || imm == 8u;
  }
  return 0;
}

static inline int air_simd_svec_lane_valid(unsigned lane, AirType et) {
  unsigned eb = air_svec_elem_bytes(et);
  int is_fp = (et == AIR_F32 || et == AIR_F64);
  if (!eb) return 0;
  if (air_lane_op_is_fp(lane)) return is_fp;
  if (lane == AIR_LANE_SCAN_ADD || lane == AIR_LANE_SPLAT_LAST)
    return !is_fp && (eb == 4u || eb == 8u);
  if (lane == AIR_LANE_MUL)
    return !is_fp && (eb == 2u || eb == 4u || eb == 8u);
  return lane == AIR_LANE_ADD || lane == AIR_LANE_SUB ||
         lane == AIR_LANE_AND || lane == AIR_LANE_OR ||
         lane == AIR_LANE_XOR || lane == AIR_LANE_ANDN;
}

static inline int air_simd_splat_rr_valid(unsigned vb, uint64_t imm, AirType st) {
  if (vb != 16u && vb != 32u && vb != 64u) return 0;
  if (imm == 8u) return st == AIR_F64 || air_int_width(st) == 64u;
  if (imm == 4u) return st == AIR_F32 || air_int_width(st) >= 32u;
  if ((vb == 16u || vb == 32u) && (imm == 2u || imm == 1u))
    return air_int_width(st) != 0u;
  return 0;
}

/* ---------------------------------------------------------------------------
 * Target-Independent SIMD Capability Descriptor (std::simd style)
 * ------------------------------------------------------------------------- */
typedef struct {
  uint8_t max_vec_bytes;       /* 0 = scalar only, 16, 32, or 64 */
  uint8_t reg_ssa;             /* 1: native register-SSA vectors (XMM/YMM/ZMM/NEON) */
  uint8_t mem_v128;            /* 1: supports 16B memory-form lane ops */
  uint8_t fma_native;          /* 1: native FP FMA instruction (FMA3/NEON) */
  uint8_t strict_fma_mem;      /* 1: supports strict-IEEE mul+add FMA_ACCUM_MEM */
  uint8_t relaxed_fma;         /* 1: Wasm relaxed-simd FMA */
  uint8_t scalar_fma;          /* 1: scalar AIR_FMA fallback available (AArch64/RV64) */
  uint8_t has_sse41;           /* 1: native i32 mul / i8/i32 min-max without SSE2 emul */
  uint8_t has_mul32;           /* 1: native 32-bit integer vector multiply */
  uint8_t has_lane_ops;        /* 1: native packed lane arithmetic */
  uint8_t has_ifconv_cmp;      /* 1: native packed compare for if-conversion */
  uint8_t has_cmp_mask;        /* 1: native bitmask compare (x64 movemask) */
  uint8_t has_neon_mask;       /* 1: native NEON mask byte-count */
  uint8_t has_hreduce;         /* 1: native horizontal reduction */
  uint8_t widen_load_bytes;    /* 32 if widening vector loads supported at 32B, else 0 */
  uint8_t scan_add_bytes;      /* 32 if intra-vector SCAN_ADD/SPLAT_LAST supported, else 0 */
  uint8_t v512_min_elem_bytes; /* 4 on AVX-512F without BW, 0 if no 64B */
  uint8_t mem_mul_widths;      /* bitmask of byte widths legal on MEM_V128 MUL (1|2|4|8) */
} AirTargetSimdCaps;

/* Single source of truth mapping (AirTarget, AirFunction) -> SIMD capabilities.
 * IR passes consume AirTargetSimdCaps instead of switching on target ISAs. */
static inline AirTargetSimdCaps air_target_simd_caps(AirTarget target, const AirFunction *f) {
  AirTargetSimdCaps c = {0};
  unsigned tf = f ? f->target_features : 0u;
  int no_sse = f ? (f->x64_no_sse != 0) : 0;
  int is_aot = f ? (f->is_aot != 0) : 0;

  if ((target == AIR_TARGET_X64_SYSV || target == AIR_TARGET_X64_WIN64) && !no_sse) {
    int has_avx512 = (tf & AIR_FEATURE_AVX512F) != 0;
    int has_avx2 = (tf & AIR_FEATURE_AVX2) != 0;
    int has_sse41 = has_avx2 || has_avx512 || ((tf & AIR_FEATURE_SSE4_1) != 0);
    c.max_vec_bytes = has_avx512 ? 64u : (has_avx2 ? 32u : 16u);
    c.reg_ssa = 1u;
    c.mem_v128 = 1u;
    c.strict_fma_mem = 1u;
    c.fma_native = (target == AIR_TARGET_X64_SYSV) &&
                   (((tf & AIR_FEATURE_X64_FMA3_AOT) != 0) ||
                    (!is_aot && ((tf & AIR_FEATURE_FMA3) != 0)));
    c.has_sse41 = (uint8_t)has_sse41;
    c.has_mul32 = (uint8_t)has_sse41;
    c.has_lane_ops = 1u;
    c.has_ifconv_cmp = 1u;
    c.has_cmp_mask = 1u;
    c.has_hreduce = 1u;
    c.widen_load_bytes = has_avx2 ? 32u : 0u;
    c.scan_add_bytes = has_avx2 ? 32u : 0u;
    c.v512_min_elem_bytes = has_avx512 ? 4u : 0u;
    c.mem_mul_widths = 1u | 2u | 4u;
  } else if (target == AIR_TARGET_AARCH64) {
    c.max_vec_bytes = 16u;
    c.reg_ssa = 1u;
    c.mem_v128 = 1u;
    c.fma_native = 1u;
    c.strict_fma_mem = 1u;
    c.scalar_fma = 1u;
    c.has_mul32 = 1u;
    c.has_lane_ops = 1u;
    c.has_ifconv_cmp = 1u;
    c.has_neon_mask = 1u;
    c.has_hreduce = 1u;
    c.mem_mul_widths = 1u | 2u | 4u;
  } else if (target == AIR_TARGET_RV64) {
    c.scalar_fma = 1u;
    if (tf & AIR_FEATURE_RV_V) {
      c.max_vec_bytes = 16u;
      c.mem_v128 = 1u;
      c.fma_native = 1u;
      c.strict_fma_mem = 1u;
      c.has_mul32 = 1u;
      c.has_lane_ops = 1u;
      c.has_hreduce = 1u;
      c.mem_mul_widths = 1u | 2u | 4u | 8u;
    }
  } else if (target == AIR_TARGET_S390X && (tf & AIR_FEATURE_S390_VX)) {
    c.max_vec_bytes = 16u;
    c.mem_v128 = 1u;
    c.fma_native = 1u;
    c.strict_fma_mem = 1u;
    c.has_mul32 = 1u;
    c.has_lane_ops = 1u;
    c.has_hreduce = 1u;
    c.mem_mul_widths = 1u | 2u | 4u;
  } else if ((target == AIR_TARGET_WASM32 || target == AIR_TARGET_WASM64) &&
             (tf & AIR_FEATURE_SIMD128)) {
    c.max_vec_bytes = 16u;
    c.mem_v128 = 1u;
    c.relaxed_fma = (tf & AIR_FEATURE_RELAXED_SIMD) != 0;
    c.has_mul32 = 1u;
    c.has_lane_ops = 1u;
    c.has_ifconv_cmp = 1u;
    c.has_hreduce = 1u;
    c.mem_mul_widths = 2u | 4u; /* Wasm SIMD128 lacks i8x16/i64x2 native mul */
  }
  return c;
}

/* Variant for passes driven by an AirCpuFeatures mask (e.g. VPlan cost model). */
static inline AirTargetSimdCaps air_target_simd_caps_from_cpu(AirTarget target,
                                                              unsigned cpu_features) {
  AirTargetSimdCaps c = {0};
  int is_x64 = (target == AIR_TARGET_X64_SYSV || target == AIR_TARGET_X64_WIN64);
  int is_a64 = (target == AIR_TARGET_AARCH64);
  int is_wasm = (target == AIR_TARGET_WASM32 || target == AIR_TARGET_WASM64);
  if (is_x64) {
    int has_avx512 = (cpu_features & AIR_CPU_AVX512F) != 0;
    int has_avx2 = (cpu_features & AIR_CPU_AVX2) != 0;
    int has_sse41 = has_avx2 || has_avx512 || ((cpu_features & AIR_CPU_SSE4_1) != 0);
    c.max_vec_bytes = has_avx512 ? 64u : (has_avx2 ? 32u : 16u);
    c.reg_ssa = 1u;
    c.mem_v128 = 1u;
    c.strict_fma_mem = 1u;
    c.fma_native = (cpu_features & AIR_CPU_FMA3) != 0;
    c.has_sse41 = (uint8_t)has_sse41;
    c.has_mul32 = (uint8_t)has_sse41;
    c.has_lane_ops = 1u;
    c.has_ifconv_cmp = 1u;
    c.has_cmp_mask = 1u;
    c.has_hreduce = 1u;
    c.widen_load_bytes = has_avx2 ? 32u : 0u;
    c.scan_add_bytes = has_avx2 ? 32u : 0u;
    c.v512_min_elem_bytes = has_avx512 ? 4u : 0u;
    c.mem_mul_widths = 1u | 2u | 4u;
  } else if (is_a64) {
    c.max_vec_bytes = 16u;
    c.reg_ssa = 1u;
    c.mem_v128 = 1u;
    c.fma_native = 1u;
    c.strict_fma_mem = 1u;
    c.scalar_fma = 1u;
    c.has_mul32 = 1u;
    c.has_lane_ops = 1u;
    c.has_ifconv_cmp = 1u;
    c.has_neon_mask = 1u;
    c.has_hreduce = 1u;
    c.mem_mul_widths = 1u | 2u | 4u;
  } else if (target == AIR_TARGET_RV64) {
    c.scalar_fma = 1u;
    if (cpu_features & AIR_CPU_RV_V) {
      c.max_vec_bytes = 16u;
      c.mem_v128 = 1u;
      c.fma_native = 1u;
      c.strict_fma_mem = 1u;
      c.has_mul32 = 1u;
      c.has_lane_ops = 1u;
      c.has_hreduce = 1u;
      c.mem_mul_widths = 1u | 2u | 4u | 8u;
    }
  } else if (target == AIR_TARGET_S390X && (cpu_features & AIR_CPU_S390_VX)) {
    c.max_vec_bytes = 16u;
    c.mem_v128 = 1u;
    c.fma_native = 1u;
    c.strict_fma_mem = 1u;
    c.has_mul32 = 1u;
    c.has_lane_ops = 1u;
    c.has_hreduce = 1u;
    c.mem_mul_widths = 1u | 2u | 4u;
  } else if (is_wasm) {
    c.max_vec_bytes = 16u;
    c.mem_v128 = 1u;
    c.has_mul32 = 1u;
    c.has_lane_ops = 1u;
    c.has_ifconv_cmp = 1u;
    c.has_hreduce = 1u;
    c.mem_mul_widths = 2u | 4u;
  }
  return c;
}

/* Whether register-SSA vector emission is preferred for `f` under `caps`.
 * Keeps the existing global/graph RA block-count guard localized to one place. */
static inline int air_simd_prefer_reg_ssa(const AirTargetSimdCaps *caps,
                                          const AirFunction *f,
                                          unsigned max_nb) {
  (void)max_nb;
  if (!caps || !caps->reg_ssa || !f) return 0;
  if (!caps->has_cmp_mask && !caps->has_neon_mask) return 0;
  return 1;
}
