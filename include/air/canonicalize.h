/* Unified target-independent IR canonicalization primitives:
 *  - Single width-aware constant evaluator (scalar & vector lane-wise)
 *  - Single Known-Bits & Sign-Bits lattice (`AirKnownBits`)
 *  - Single commutativity, compare-swap, and 3-state constant lattice meet
 *  - Single boolean-condition unwrapper
 *
 * Shared across block_ir.h, local_combine.h, block_sccp.h, block_vplan_early.h,
 * block_aa.h, block_gvn.h, block_cross_ssa.h, block_dominated_facts.h,
 * block_loop_forward.h, and src/sched.c. */
#pragma once

#include "ir.h"
#include "simd.h"
#include <limits.h>
#include <string.h>

/* ---------------------------------------------------------------------------
 * Width Masks, Commutativity & Predicate Helpers
 * ------------------------------------------------------------------------- */
static inline uint64_t air_width_mask(unsigned bits) {
  if (!bits || bits >= 64u) return UINT64_MAX;
  return (UINT64_C(1) << bits) - 1u;
}

static inline AirCc air_swap_icmp(AirCc cc) {
  static const AirCc swapped[] = {
    [AIR_CC_EQ]  = AIR_CC_EQ,  [AIR_CC_NE]  = AIR_CC_NE,
    [AIR_CC_SLT] = AIR_CC_SGT, [AIR_CC_SLE] = AIR_CC_SGE,
    [AIR_CC_SGT] = AIR_CC_SLT, [AIR_CC_SGE] = AIR_CC_SLE,
    [AIR_CC_ULT] = AIR_CC_UGT, [AIR_CC_ULE] = AIR_CC_UGE,
    [AIR_CC_UGT] = AIR_CC_ULT, [AIR_CC_UGE] = AIR_CC_ULE,
  };
  return (unsigned)cc <= (unsigned)AIR_CC_UGE ? swapped[cc] : cc;
}

static inline int air_op_commutes(AirOp op, int aux) {
  switch (op) {
  case AIR_ADD:
  case AIR_MUL:
  case AIR_UMULHI:
  case AIR_AND:
  case AIR_OR:
  case AIR_XOR:
  case AIR_FADD:
  case AIR_FMUL:
    return 1;
  case AIR_ICMP:
  case AIR_FCMP:
    return aux == AIR_CC_EQ || aux == AIR_CC_NE;
  case AIR_V128_LANE_RR:
  case AIR_SVEC_LANE:
    return air_lane_op_commutes((unsigned)aux);
  default:
    return 0;
  }
}

/* ---------------------------------------------------------------------------
 * Single Width-Aware Constant Evaluator (Scalar & Vector Lane-Wise)
 * ------------------------------------------------------------------------- */
static inline int air_eval_un(AirOp op, int aux, uint64_t val, uint64_t *out) {
  switch (op) {
  case AIR_COPY: *out = val; return 1;
  case AIR_ZERO: *out = !val; return 1;
  case AIR_NEG:  *out = 0ULL - val; return 1;
  case AIR_BNOT: *out = ~val; return 1;
  case AIR_WORD_BUILTIN: {
    if(!air_word_builtin_mode_valid(aux))return 0;
    AirWordBuiltinKind kind=air_word_builtin_kind(aux);
    if(kind==AIR_WORD_OP_ROR){*out=air_word_builtin_ror(val,aux);return 1;}
    /* Keep the established fold admission: only baseline CTZ and ROR. */
    if(kind!=AIR_WORD_OP_CTZ||air_word_builtin_requires_bmi(aux))return 0;
    unsigned w=air_word_builtin_bytes(aux);
    if(w==4)val &= UINT32_MAX;
    unsigned n=0;
    if(!val)n=air_word_builtin_desc(kind)->zero==AIR_WORD_ZERO_WIDTH?w*8u:0;
    else for(;!(val&1u);val>>=1)++n;
    *out=n;return 1;
  }
  case AIR_SEXT:
    if (aux == 1) {
      uint64_t b = val & 0xffULL;
      *out = b >= 0x80ULL ? (b | 0xffffffffffffff00ULL) : b;
      return 1;
    }
    if (aux == 2) {
      uint64_t h = val & 0xffffULL;
      *out = h >= 0x8000ULL ? (h | 0xffffffffffff0000ULL) : h;
      return 1;
    }
    if (aux == 4) {
      uint64_t w = val & 0xffffffffULL;
      *out = w >= 0x80000000ULL ? (w | 0xffffffff00000000ULL) : w;
      return 1;
    }
    return 0;
  case AIR_ZEXT:
    if (aux == 1) { *out = val & 0xffULL; return 1; }
    if (aux == 2) { *out = val & 0xffffULL; return 1; }
    if (aux == 4) { *out = val & 0xffffffffULL; return 1; }
    return 0;
  default:
    return 0;
  }
}

/* Evaluate integer binary op at `bits` (8, 16, 32, or 64).
 * When `strict_shift` is nonzero, shift counts >= bits return 0 (do not fold). */
static inline int air_eval_bin_width(AirOp op, unsigned bits, uint64_t lhs,
                                     uint64_t rhs, int strict_shift,
                                     uint64_t *out) {
  if (bits != 8u && bits != 16u && bits != 32u && bits != 64u) return 0;
  uint64_t mask = air_width_mask(bits);
  uint64_t a = lhs & mask, b = rhs & mask;
  if (op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) {
    if (strict_shift && b >= bits) return 0;
    unsigned s = (unsigned)(b % bits);
    if (op == AIR_SHL) { *out = (a << s) & mask; return 1; }
    if (op == AIR_SHR) { *out = a >> s; return 1; }
    if (s == 0u) { *out = a; return 1; }
    uint64_t q = a >> s;
    uint64_t sign = UINT64_C(1) << (bits - 1u);
    if (a & sign) q |= (mask << (bits - s)) & mask;
    *out = q;
    return 1;
  }
  switch (op) {
  case AIR_ADD: *out = (a + b) & mask; return 1;
  case AIR_SUB: *out = (a - b) & mask; return 1;
  case AIR_MUL: *out = (a * b) & mask; return 1;
  case AIR_AND: *out = a & b; return 1;
  case AIR_OR:  *out = a | b; return 1;
  case AIR_XOR: *out = a ^ b; return 1;
  default: return 0;
  }
}

static inline uint64_t air_eval_icmp_width(AirCc cc, unsigned bits,
                                           uint64_t a, uint64_t b) {
  uint64_t mask = air_width_mask(bits);
  uint64_t sign = UINT64_C(1) << (bits - 1u);
  uint64_t ua = a & mask, ub = b & mask;
  uint64_t sa = ua ^ sign, sb = ub ^ sign;
  switch (cc) {
  case AIR_CC_EQ:  return ua == ub;
  case AIR_CC_NE:  return ua != ub;
  case AIR_CC_SLT: return sa < sb;
  case AIR_CC_SLE: return sa <= sb;
  case AIR_CC_SGT: return sa > sb;
  case AIR_CC_SGE: return sa >= sb;
  case AIR_CC_ULT: return ua < ub;
  case AIR_CC_ULE: return ua <= ub;
  case AIR_CC_UGT: return ua > ub;
  case AIR_CC_UGE: return ua >= ub;
  default: return 0;
  }
}

/* ---------------------------------------------------------------------------
 * Single Known-Bits & Sign-Bits Lattice (`AirKnownBits`)
 * ------------------------------------------------------------------------- */
typedef struct {
  uint64_t zero;      /* bits proven 0 */
  uint64_t one;       /* bits proven 1 */
  uint8_t  sign_bits; /* guaranteed leading redundant sign-bit copies (>= 1) */
} AirKnownBits;

static inline uint8_t air_kb_clz64(uint64_t x) {
  if (!x) return 64u;
  return (uint8_t)__builtin_clzll(x);
}

static inline AirKnownBits air_kb_unknown(void) {
  return (AirKnownBits){0u, 0u, 1u};
}

static inline AirKnownBits air_kb_bool(void) {
  return (AirKnownBits){~UINT64_C(1), 0u, 63u};
}

static inline AirKnownBits air_kb_const(uint64_t imm) {
  uint64_t sign_xor = (imm & (UINT64_C(1) << 63)) ? ~imm : imm;
  uint8_t sb = air_kb_clz64(sign_xor);
  if (!sb) sb = 1u;
  return (AirKnownBits){~imm, imm, sb};
}

static inline AirKnownBits air_kb_meet(AirKnownBits a, AirKnownBits b) {
  uint8_t sb = a.sign_bits < b.sign_bits ? a.sign_bits : b.sign_bits;
  if (!sb) sb = 1u;
  return (AirKnownBits){a.zero & b.zero, a.one & b.one, sb};
}

static inline AirKnownBits air_kb_zext(AirKnownBits a, unsigned bytes) {
  if (!bytes || bytes >= 8u) return a;
  unsigned bits = bytes * 8u;
  uint64_t mask = air_width_mask(bits);
  uint64_t z = (a.zero & mask) | ~mask;
  uint64_t o = a.one & mask;
  uint8_t sb = (uint8_t)(64u - bits);
  if ((z >> (bits - 1u)) & 1u) sb = (uint8_t)(sb + 1u);
  if (a.sign_bits > sb && ((a.zero & ~mask) == ~mask)) sb = a.sign_bits;
  return (AirKnownBits){z, o, sb ? sb : 1u};
}

static inline AirKnownBits air_kb_sext(AirKnownBits a, unsigned bytes) {
  if (!bytes || bytes >= 8u) return a;
  unsigned bits = bytes * 8u;
  uint64_t mask = air_width_mask(bits);
  uint64_t z = a.zero & mask;
  uint64_t o = a.one & mask;
  if ((a.zero >> (bits - 1u)) & 1u) z |= ~mask;
  else if ((a.one >> (bits - 1u)) & 1u) o |= ~mask;
  uint8_t sb = (uint8_t)(65u - bits);
  if (a.sign_bits > sb) sb = a.sign_bits;
  return (AirKnownBits){z, o, sb};
}

static inline AirKnownBits air_kb_load(int aux) {
  if (aux & 32) return air_kb_unknown(); /* FP load */
  unsigned w = (unsigned)aux & 15u;
  if (w != 1u && w != 2u && w != 4u) return air_kb_unknown();
  return (aux & 16) ? air_kb_sext(air_kb_unknown(), w)
                    : air_kb_zext(air_kb_unknown(), w);
}

static inline AirKnownBits air_kb_and(AirKnownBits a, AirKnownBits b) {
  uint64_t z = a.zero | b.zero;
  uint64_t o = a.one & b.one;
  uint8_t sb = a.sign_bits < b.sign_bits ? a.sign_bits : b.sign_bits;
  uint8_t lz = air_kb_clz64(~z);
  if (lz > sb) sb = lz;
  if (!sb) sb = 1u;
  return (AirKnownBits){z, o, sb};
}

static inline AirKnownBits air_kb_or(AirKnownBits a, AirKnownBits b) {
  uint64_t z = a.zero & b.zero;
  uint64_t o = a.one | b.one;
  uint8_t sb = a.sign_bits < b.sign_bits ? a.sign_bits : b.sign_bits;
  uint8_t lz = air_kb_clz64(~z);
  uint8_t lo = air_kb_clz64(~o);
  if (lz > sb) sb = lz;
  if (lo > sb) sb = lo;
  if (!sb) sb = 1u;
  return (AirKnownBits){z, o, sb};
}

static inline AirKnownBits air_kb_xor(AirKnownBits a, AirKnownBits b) {
  uint64_t z = (a.zero & b.zero) | (a.one & b.one);
  uint64_t o = (a.zero & b.one) | (a.one & b.zero);
  uint8_t sb = a.sign_bits < b.sign_bits ? a.sign_bits : b.sign_bits;
  uint8_t lz = air_kb_clz64(~z);
  uint8_t lo = air_kb_clz64(~o);
  if (lz > sb) sb = lz;
  if (lo > sb) sb = lo;
  if (!sb) sb = 1u;
  return (AirKnownBits){z, o, sb};
}

static inline AirKnownBits air_kb_bnot(AirKnownBits a) {
  return (AirKnownBits){a.one, a.zero, a.sign_bits ? a.sign_bits : 1u};
}

static inline AirKnownBits air_kb_shl_imm(AirKnownBits a, unsigned sh) {
  sh &= 63u;
  if (!sh) return a;
  uint64_t low = (UINT64_C(1) << sh) - 1u;
  uint64_t z = (a.zero << sh) | low;
  uint64_t o = a.one << sh;
  uint8_t sb = a.sign_bits > sh ? (uint8_t)(a.sign_bits - sh) : 1u;
  uint8_t lz = air_kb_clz64(~z);
  if (lz > sb) sb = lz;
  return (AirKnownBits){z, o, sb};
}

static inline AirKnownBits air_kb_shr_imm(AirKnownBits a, unsigned sh) {
  sh &= 63u;
  if (!sh) return a;
  uint64_t hi = ~((UINT64_C(1) << (64u - sh)) - 1u);
  uint64_t z = (a.zero >> sh) | hi;
  uint64_t o = a.one >> sh;
  uint8_t sb = air_kb_clz64(~z);
  if (!sb) sb = 1u;
  return (AirKnownBits){z, o, sb};
}

static inline AirKnownBits air_kb_sar_imm(AirKnownBits a, unsigned sh) {
  sh &= 63u;
  if (!sh) return a;
  uint64_t hi = ~((UINT64_C(1) << (64u - sh)) - 1u);
  uint64_t z = a.zero >> sh;
  uint64_t o = a.one >> sh;
  if (a.zero >> 63) z |= hi;
  else if (a.one >> 63) o |= hi;
  unsigned sb = (unsigned)a.sign_bits + sh;
  if (sb > 64u) sb = 64u;
  return (AirKnownBits){z, o, (uint8_t)sb};
}

/* Projections replacing all scattered boolean / nonneg / zext / sext predicates */
static inline int air_kb_is_zero_one(AirKnownBits kb) {
  return (kb.zero | UINT64_C(1)) == UINT64_MAX;
}
static inline int air_kb_is_nonnegative(AirKnownBits kb) {
  return (kb.zero >> 63) != 0u;
}
static inline int air_kb_bit_zero(AirKnownBits kb, unsigned bit) {
  return bit < 64u && ((kb.zero >> bit) & 1u) != 0u;
}
static inline int air_kb_is_zext(AirKnownBits kb, unsigned bytes) {
  if (!bytes) return 0;
  if (bytes >= 8u) return 1;
  uint64_t upper = ~air_width_mask(bytes * 8u);
  return (kb.zero & upper) == upper;
}
static inline int air_kb_is_sext(AirKnownBits kb, unsigned bytes) {
  if (!bytes) return 0;
  if (bytes >= 8u) return 1;
  return kb.sign_bits >= (uint8_t)(65u - bytes * 8u);
}
/* Compact 6-bit summary of narrow zext/sext proofs (exact under bitwise &).
 * Bits 0..2: zext(1,2,4); bits 3..5: sext(1,2,4). */
static inline uint8_t air_kb_ext_mask(AirKnownBits kb) {
  uint8_t m = 0u;
  if (air_kb_is_zext(kb, 1u)) m |= 1u;
  if (air_kb_is_zext(kb, 2u)) m |= 2u;
  if (air_kb_is_zext(kb, 4u)) m |= 4u;
  if (air_kb_is_sext(kb, 1u)) m |= 8u;
  if (air_kb_is_sext(kb, 2u)) m |= 16u;
  if (air_kb_is_sext(kb, 4u)) m |= 32u;
  return m;
}
static inline int air_kb_ext_mask_has(uint8_t mask, int is_sext, unsigned bytes) {
  unsigned bit = bytes == 1u ? 0u : bytes == 2u ? 1u : bytes == 4u ? 2u : 6u;
  if (bit >= 3u) return 0;
  return ((mask >> (bit + (is_sext ? 3u : 0u))) & 1u) != 0u;
}

/* Bounded recursive Known-Bits query over AirFunction IR. */
static inline AirKnownBits air_kb_value(const AirFunction *f, unsigned id,
                                        const AirKnownBits *var_kb,
                                        unsigned var_kb_n, unsigned depth) {
  if (!f || id >= f->nv) return air_kb_unknown();
  const AirValue *v = &f->v[id];
  if (v->op == AIR_IMM) return air_kb_const(v->imm);
  if (v->op == AIR_ICMP || v->op == AIR_FCMP || v->op == AIR_ZERO ||
      v->type == AIR_BOOL)
    return air_kb_bool();
  if (v->op == AIR_LOAD) return air_kb_load(v->aux);
  if (v->op == AIR_VGET && var_kb && v->imm < var_kb_n)
    return var_kb[v->imm];
  if (!depth) {
    if (v->op == AIR_ZEXT && (v->aux == 1 || v->aux == 2 || v->aux == 4))
      return air_kb_zext(air_kb_unknown(), (unsigned)v->aux);
    if (v->op == AIR_SEXT && (v->aux == 1 || v->aux == 2 || v->aux == 4))
      return air_kb_sext(air_kb_unknown(), (unsigned)v->aux);
    return air_kb_unknown();
  }
  switch (v->op) {
  case AIR_COPY:
    return air_kb_value(f, v->a, var_kb, var_kb_n, depth - 1u);
  case AIR_ZEXT:
    if (v->aux == 1 || v->aux == 2 || v->aux == 4)
      return air_kb_zext(air_kb_value(f, v->a, var_kb, var_kb_n, depth - 1u),
                         (unsigned)v->aux);
    return air_kb_unknown();
  case AIR_SEXT:
    if (v->aux == 1 || v->aux == 2 || v->aux == 4)
      return air_kb_sext(air_kb_value(f, v->a, var_kb, var_kb_n, depth - 1u),
                         (unsigned)v->aux);
    return air_kb_unknown();
  case AIR_BNOT:
    return air_kb_bnot(air_kb_value(f, v->a, var_kb, var_kb_n, depth - 1u));
  case AIR_AND:
    return air_kb_and(air_kb_value(f, v->a, var_kb, var_kb_n, depth - 1u),
                      air_kb_value(f, v->b, var_kb, var_kb_n, depth - 1u));
  case AIR_OR:
    return air_kb_or(air_kb_value(f, v->a, var_kb, var_kb_n, depth - 1u),
                     air_kb_value(f, v->b, var_kb, var_kb_n, depth - 1u));
  case AIR_XOR:
    return air_kb_xor(air_kb_value(f, v->a, var_kb, var_kb_n, depth - 1u),
                      air_kb_value(f, v->b, var_kb, var_kb_n, depth - 1u));
  case AIR_SHL:
    if (f->v[v->b].op == AIR_IMM)
      return air_kb_shl_imm(air_kb_value(f, v->a, var_kb, var_kb_n, depth - 1u),
                            (unsigned)f->v[v->b].imm);
    return air_kb_unknown();
  case AIR_SHR:
    if (f->v[v->b].op == AIR_IMM)
      return air_kb_shr_imm(air_kb_value(f, v->a, var_kb, var_kb_n, depth - 1u),
                            (unsigned)f->v[v->b].imm);
    return air_kb_unknown();
  case AIR_SAR:
    if (f->v[v->b].op == AIR_IMM)
      return air_kb_sar_imm(air_kb_value(f, v->a, var_kb, var_kb_n, depth - 1u),
                            (unsigned)f->v[v->b].imm);
    return air_kb_unknown();
  case AIR_SELECT:
    return air_kb_meet(air_kb_value(f, v->b, var_kb, var_kb_n, depth - 1u),
                       air_kb_value(f, v->c, var_kb, var_kb_n, depth - 1u));
  default:
    return air_kb_unknown();
  }
}

/* ---------------------------------------------------------------------------
 * Unified 3-State Constant Lattice & Boolean-Condition Unwrapper
 * ------------------------------------------------------------------------- */
enum { AIR_CLAT_UNSEEN = 0, AIR_CLAT_CONST = 1, AIR_CLAT_OVER = 2 };

typedef struct {
  uint8_t kind;
  AirType type;
  uint64_t imm;
} AirConstLat;

static inline AirConstLat air_clat_meet(AirConstLat x, AirConstLat y) {
  if (x.kind == AIR_CLAT_UNSEEN) return y;
  if (y.kind == AIR_CLAT_UNSEEN) return x;
  if (x.kind == AIR_CLAT_CONST && y.kind == AIR_CLAT_CONST &&
      x.imm == y.imm && x.type == y.type)
    return x;
  return (AirConstLat){.kind = AIR_CLAT_OVER};
}

/* A value's truth survives identity and integer-widening copies. A narrow
 * result can be zero even when high bits of the source are nonzero. */
static inline int air_copy_preserves_truth(AirType src, AirType dst) {
  unsigned w=air_int_width(src);
  return src==dst || (w && air_int_width(dst)>=w);
}

/* Unwrap COPY / ZERO / ICMP(EQ|NE, x, 0) wrappers around a branch condition
 * within [lo, hi), returning the underlying value ID and flipping *invert_out
 * for each logical negation peeled. Shared by dominated_facts & loop_forward. */
static inline unsigned air_unwrap_bool_cond(const AirFunction *f, unsigned id,
                                            unsigned lo, unsigned hi,
                                            int *invert_out) {
  int inv = 0;
  for (unsigned step = 0; step < 16u && id >= lo && id < hi; step++) {
    const AirValue *v = &f->v[id];
    if (v->op == AIR_COPY) {
      if (v->aux || v->a >= id || !air_copy_preserves_truth(f->v[v->a].type,v->type)) break;
      id = v->a;
    } else if (v->op == AIR_ZERO) {
      inv ^= 1;
      id = v->a;
    } else if (v->op == AIR_ICMP && (v->aux == AIR_CC_EQ || v->aux == AIR_CC_NE)) {
      if (v->b >= lo && v->b < hi && f->v[v->b].op == AIR_IMM && f->v[v->b].imm == 0) {
        if (v->aux == AIR_CC_EQ) inv ^= 1;
        id = v->a;
      } else if (v->a >= lo && v->a < hi && f->v[v->a].op == AIR_IMM && f->v[v->a].imm == 0) {
        if (v->aux == AIR_CC_EQ) inv ^= 1;
        id = v->b;
      } else {
        break;
      }
    } else {
      break;
    }
  }
  if (invert_out) *invert_out = inv;
  return id;
}

/* ---------------------------------------------------------------------------
 * Unified Vector Splat-Constant Extraction & Algebraic Simplification
 * ------------------------------------------------------------------------- */
/* If `id` is a register-SSA splat of an integer immediate (V128_SPLAT_RR or
 * SVEC_SPLAT of AIR_IMM), returns 1 and writes the lane-masked immediate and
 * lane bit width. */
static inline int air_vec_splat_imm(const AirFunction *f, unsigned id,
                                    uint64_t *imm_out, unsigned *lane_bits_out) {
  if (!f || id >= f->nv) return 0;
  const AirValue *v = &f->v[id];
  if (v->op == AIR_V128_SPLAT_RR && v->a < f->nv && f->v[v->a].op == AIR_IMM &&
      air_int_width(f->v[v->a].type) != 0u) {
    unsigned lb = (unsigned)v->imm * 8u;
    if (lb != 8u && lb != 16u && lb != 32u && lb != 64u) return 0;
    *imm_out = f->v[v->a].imm & air_width_mask(lb);
    *lane_bits_out = lb;
    return 1;
  }
  if (v->op == AIR_SVEC_SPLAT && v->a < f->nv && f->v[v->a].op == AIR_IMM &&
      v->imm < AIR_TYPE_COUNT && air_int_width((AirType)v->imm) != 0u) {
    unsigned lb = air_svec_elem_bytes((AirType)v->imm) * 8u;
    if (!lb) return 0;
    *imm_out = f->v[v->a].imm & air_width_mask(lb);
    *lane_bits_out = lb;
    return 1;
  }
  return 0;
}
