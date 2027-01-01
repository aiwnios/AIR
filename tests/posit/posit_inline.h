/* Posit arithmetic as ordinary AIR integer operations.
 *
 * This is a target-independent recipe builder: the caller supplies an
 * emitter that appends AirValues to its own AirFunction. All words are
 * unsigned 64-bit carriers; the payload width selects posit32 or posit64.
 * The C kernel in src/posit.c remains the reference implementation and
 * this recipe must agree with it bit for bit, including NaR, zero and the
 * single final rounding step. No memory, call or trap is emitted.
 *
 * Only AIR integer ops are used, plus the x64 bit-scan opcode (posit
 * support is native x86-64 only). Every shift count is masked to 63 in
 * the same places AIR's shift semantics mask it; values that a later
 * AIR_SELECT discards may be arbitrary but are always well defined. */
#ifndef AIR_POSIT_INLINE_H
#define AIR_POSIT_INLINE_H

#include "air/ir.h"

typedef enum {
  AIR_POSIT_INLINE_ADD,
  AIR_POSIT_INLINE_SUB,
  AIR_POSIT_INLINE_MUL
} AirPositInlineOp;

typedef unsigned (*AirPositInlineEmit)(void *ctx, AirValue value);


typedef struct {
  void *ctx;
  AirPositInlineEmit emit;
} AirPositInlineBuilder;

static inline unsigned air_posit_inline_put(AirPositInlineBuilder *b, AirOp op,
                                            unsigned x, unsigned y, int aux,
                                            uint64_t imm) {
  return b->emit(b->ctx, (AirValue){.op=op, .type=AIR_U64, .a=x, .b=y,
                                    .aux=aux, .imm=imm});
}

static inline unsigned air_posit_inline_imm(AirPositInlineBuilder *b, uint64_t x) {
  return air_posit_inline_put(b, AIR_IMM, 0, 0, 0, x);
}
static inline unsigned air_posit_inline_bin(AirPositInlineBuilder *b, AirOp op,
                                           unsigned x, unsigned y) {
  return air_posit_inline_put(b, op, x, y, 0, 0);
}
static inline unsigned air_posit_inline_add(AirPositInlineBuilder *b, unsigned x, unsigned y) {
  return air_posit_inline_bin(b, AIR_ADD, x, y);
}
static inline unsigned air_posit_inline_sub(AirPositInlineBuilder *b, unsigned x, unsigned y) {
  return air_posit_inline_bin(b, AIR_SUB, x, y);
}
static inline unsigned air_posit_inline_and(AirPositInlineBuilder *b, unsigned x, unsigned y) {
  return air_posit_inline_bin(b, AIR_AND, x, y);
}
static inline unsigned air_posit_inline_or(AirPositInlineBuilder *b, unsigned x, unsigned y) {
  return air_posit_inline_bin(b, AIR_OR, x, y);
}
static inline unsigned air_posit_inline_xor(AirPositInlineBuilder *b, unsigned x, unsigned y) {
  return air_posit_inline_bin(b, AIR_XOR, x, y);
}
static inline unsigned air_posit_inline_shl(AirPositInlineBuilder *b, unsigned x, unsigned n) {
  return air_posit_inline_bin(b, AIR_SHL, x, n);
}
static inline unsigned air_posit_inline_shr(AirPositInlineBuilder *b, unsigned x, unsigned n) {
  return air_posit_inline_bin(b, AIR_SHR, x, n);
}
static inline unsigned air_posit_inline_sar(AirPositInlineBuilder *b, unsigned x, unsigned n) {
  return air_posit_inline_bin(b, AIR_SAR, x, n);
}
static inline unsigned air_posit_inline_not(AirPositInlineBuilder *b, unsigned x) {
  return air_posit_inline_xor(b, x, air_posit_inline_imm(b, UINT64_MAX));
}
static inline unsigned air_posit_inline_cmp(AirPositInlineBuilder *b, AirCc cc,
                                           unsigned x, unsigned y) {
  return air_posit_inline_put(b, AIR_ICMP, x, y, (int)cc, 0);
}
static inline unsigned air_posit_inline_sel(AirPositInlineBuilder *b, unsigned cond,
                                           unsigned yes, unsigned no) {
  return b->emit(b->ctx, (AirValue){.op=AIR_SELECT, .type=AIR_U64,
                                    .a=cond, .b=yes, .c=no});
}
static inline unsigned air_posit_inline_bsr(AirPositInlineBuilder *b, unsigned x) {
  return air_posit_inline_put(b, AIR_WORD_BUILTIN, x, 0, air_word_builtin_mode(AIR_WORD_OP_BSR,8,0), 0);
}

/* Decode one nonzero-magnitude posit word into a normalized 64-bit
 * significand and a binary scale, exactly as posit.c does. */
static inline void air_posit_inline_decode(AirPositInlineBuilder *b, unsigned raw,
                                           unsigned bits, unsigned *sig, unsigned *scale) {
  unsigned top = air_posit_inline_shl(b, raw, air_posit_inline_imm(b, 64 - bits));
  unsigned first = air_posit_inline_shr(b, top, air_posit_inline_imm(b, 63));
  unsigned picked = air_posit_inline_sel(b, first, air_posit_inline_not(b, top), top);
  /* BSR is undefined for zero; the decoded result is discarded there. */
  unsigned safe = air_posit_inline_or(b, picked,
      air_posit_inline_cmp(b, AIR_CC_EQ, picked, air_posit_inline_imm(b, 0)));
  unsigned run = air_posit_inline_sub(b, air_posit_inline_imm(b, 63),
                                      air_posit_inline_bsr(b, safe));
  unsigned regime = air_posit_inline_sel(b, first,
      air_posit_inline_sub(b, run, air_posit_inline_imm(b, 1)),
      air_posit_inline_sub(b, air_posit_inline_imm(b, 0), run));
  unsigned next = air_posit_inline_add(b, run, air_posit_inline_imm(b, 1));
  unsigned tail = air_posit_inline_sel(b,
      air_posit_inline_cmp(b, AIR_CC_ULT, next, air_posit_inline_imm(b, bits)),
      air_posit_inline_shl(b, top, air_posit_inline_and(b, next, air_posit_inline_imm(b, 63))),
      air_posit_inline_imm(b, 0));
  *sig = air_posit_inline_or(b, air_posit_inline_imm(b, UINT64_C(1) << 63),
      air_posit_inline_shr(b, air_posit_inline_shl(b, tail, air_posit_inline_imm(b, 2)),
                           air_posit_inline_imm(b, 1)));
  *scale = air_posit_inline_add(b, air_posit_inline_shl(b, regime, air_posit_inline_imm(b, 2)),
                                air_posit_inline_shr(b, tail, air_posit_inline_imm(b, 62)));
}

/* Round a normalized wide significand {hi,lo} at one binary scale to the
 * nearest posit, with the standard's (bits+1)-wide threshold and ties to
 * even. Mirrors round_positive in posit.c. */
static inline unsigned air_posit_inline_round(AirPositInlineBuilder *b, unsigned hi,
                                              unsigned lo, unsigned base, unsigned bits) {
  unsigned zero_w = air_posit_inline_cmp(b, AIR_CC_EQ,
      air_posit_inline_or(b, hi, lo), air_posit_inline_imm(b, 0));

  unsigned hi_zero = air_posit_inline_cmp(b, AIR_CC_EQ, hi, air_posit_inline_imm(b, 0));
  unsigned hi_n = air_posit_inline_sel(b, hi_zero, lo, hi);
  unsigned lo_n = air_posit_inline_sel(b, hi_zero, air_posit_inline_imm(b, 0), lo);
  unsigned base_n = air_posit_inline_sub(b, base,
      air_posit_inline_sel(b, hi_zero, air_posit_inline_imm(b, 64), air_posit_inline_imm(b, 0)));
  unsigned lz = air_posit_inline_sub(b, air_posit_inline_imm(b, 63),
      air_posit_inline_bsr(b, air_posit_inline_or(b, hi_n,
          air_posit_inline_cmp(b, AIR_CC_EQ, hi_n, air_posit_inline_imm(b, 0)))));
  unsigned nonzero_lz = air_posit_inline_cmp(b, AIR_CC_NE, lz, air_posit_inline_imm(b, 0));
  unsigned shifted_hi = air_posit_inline_or(b, air_posit_inline_shl(b, hi_n, lz),
      air_posit_inline_shr(b, lo_n, air_posit_inline_and(b,
          air_posit_inline_sub(b, air_posit_inline_imm(b, 0), lz),
          air_posit_inline_imm(b, 63))));
  hi = air_posit_inline_sel(b, nonzero_lz, shifted_hi, hi_n);
  lo = air_posit_inline_sel(b, nonzero_lz, air_posit_inline_shl(b, lo_n, lz), lo_n);
  base = air_posit_inline_add(b, base_n,
      air_posit_inline_sub(b, air_posit_inline_imm(b, 127), lz));

  unsigned max_scale = air_posit_inline_imm(b, 4 * (bits - 1));
  unsigned sat_hi = air_posit_inline_cmp(b, AIR_CC_SGE, base, max_scale);
  unsigned sat_lo = air_posit_inline_cmp(b, AIR_CC_SLE, base,
      air_posit_inline_sub(b, air_posit_inline_imm(b, 0), max_scale));

  unsigned regime = air_posit_inline_sar(b, base, air_posit_inline_imm(b, 2));
  unsigned exponent = air_posit_inline_and(b, base, air_posit_inline_imm(b, 3));
  unsigned neg = air_posit_inline_cmp(b, AIR_CC_SLT, regime, air_posit_inline_imm(b, 0));
  unsigned ones = air_posit_inline_add(b, regime, air_posit_inline_imm(b, 1));
  unsigned down_pos = air_posit_inline_shl(b, air_posit_inline_sub(b,
      air_posit_inline_shl(b, air_posit_inline_imm(b, 1), ones),
      air_posit_inline_imm(b, 1)),
      air_posit_inline_sub(b, air_posit_inline_imm(b, bits), ones));
  unsigned room_pos = air_posit_inline_sub(b,
      air_posit_inline_sub(b, air_posit_inline_imm(b, bits), ones),
      air_posit_inline_imm(b, 1));
  unsigned room_neg = air_posit_inline_sub(b,
      air_posit_inline_add(b, air_posit_inline_imm(b, bits), regime),
      air_posit_inline_imm(b, 1));
  unsigned down_neg = air_posit_inline_shl(b, air_posit_inline_imm(b, 1), room_neg);
  unsigned down0 = air_posit_inline_sel(b, neg, down_neg, down_pos);
  unsigned room = air_posit_inline_sel(b, neg, room_neg, room_pos);

  unsigned room2 = air_posit_inline_sub(b, room, air_posit_inline_imm(b, 2));
  unsigned down_c = air_posit_inline_or(b, down0,
      air_posit_inline_shl(b, exponent, room2));
  unsigned cut = air_posit_inline_sub(b, air_posit_inline_imm(b, 63), room2);
  unsigned fraction = air_posit_inline_and(b, hi, air_posit_inline_imm(b, UINT64_MAX >> 1));
  down_c = air_posit_inline_or(b, down_c,
      air_posit_inline_shr(b, fraction, cut));
  unsigned guard = air_posit_inline_shl(b, air_posit_inline_imm(b, 1),
      air_posit_inline_sub(b, cut, air_posit_inline_imm(b, 1)));
  unsigned low = air_posit_inline_or(b,
      air_posit_inline_and(b, fraction,
          air_posit_inline_sub(b, guard, air_posit_inline_imm(b, 1))), lo);
  unsigned upward = air_posit_inline_and(b,
      air_posit_inline_cmp(b, AIR_CC_NE,
          air_posit_inline_and(b, fraction, guard), air_posit_inline_imm(b, 0)),
      air_posit_inline_or(b,
          air_posit_inline_cmp(b, AIR_CC_NE, low, air_posit_inline_imm(b, 0)),
          air_posit_inline_and(b, down_c, air_posit_inline_imm(b, 1))));
  unsigned normal_c = air_posit_inline_add(b, down_c, upward);

  unsigned down_t = air_posit_inline_or(b, down0,
      air_posit_inline_sel(b,
          air_posit_inline_cmp(b, AIR_CC_NE, room, air_posit_inline_imm(b, 0)),
          air_posit_inline_shr(b, exponent, air_posit_inline_imm(b, 1)),
          air_posit_inline_imm(b, 0)));
  unsigned tsig, tscale;
  air_posit_inline_decode(b, air_posit_inline_or(b,
      air_posit_inline_shl(b, down_t, air_posit_inline_imm(b, 1)),
      air_posit_inline_imm(b, 1)), bits + 1, &tsig, &tscale);
  unsigned scale_gt = air_posit_inline_cmp(b, AIR_CC_SGT, base, tscale);
  unsigned scale_eq = air_posit_inline_cmp(b, AIR_CC_EQ, base, tscale);
  unsigned sig_gt = air_posit_inline_cmp(b, AIR_CC_UGT, hi, tsig);
  unsigned sig_eq = air_posit_inline_cmp(b, AIR_CC_EQ, hi, tsig);
  unsigned tail_nz = air_posit_inline_cmp(b, AIR_CC_NE,
      air_posit_inline_or(b, lo, air_posit_inline_and(b, down_t, air_posit_inline_imm(b, 1))),
      air_posit_inline_imm(b, 0));
  unsigned up_t = air_posit_inline_or(b, scale_gt,
      air_posit_inline_and(b, scale_eq,
          air_posit_inline_or(b, sig_gt, air_posit_inline_and(b, sig_eq, tail_nz))));
  unsigned normal_t = air_posit_inline_add(b, down_t, up_t);
  unsigned normal = air_posit_inline_sel(b,
      air_posit_inline_cmp(b, AIR_CC_UGE, room, air_posit_inline_imm(b, 2)),
      normal_c, normal_t);
  unsigned saturated = air_posit_inline_sel(b, sat_hi,
      air_posit_inline_imm(b, ((UINT64_C(1) << bits) - 1)),
      air_posit_inline_sel(b, sat_lo, air_posit_inline_imm(b, 1), normal));
  return air_posit_inline_sel(b, zero_w, air_posit_inline_imm(b, 0), saturated);
}

/* Exact posit add/sub/mul on raw carrier words. The two sign/magnitude
 * operands are aligned to the larger scale, combined exactly and rounded
 * once; NaR and zero are selected afterwards so the general path is
 * always well defined. */
static inline unsigned air_posit_inline_op(AirPositInlineBuilder *b, unsigned width,
                                           AirPositInlineOp op, unsigned x, unsigned y) {
  unsigned bits = width - 1;
  uint64_t sign_bit = UINT64_C(1) << bits;
  uint64_t mask = sign_bit | (sign_bit - 1);
  unsigned sign = air_posit_inline_imm(b, sign_bit);
  unsigned word_mask = air_posit_inline_imm(b, mask);
  unsigned zero = air_posit_inline_imm(b, 0);

  unsigned nar_a = air_posit_inline_cmp(b, AIR_CC_EQ, x, sign);
  unsigned nar_b = air_posit_inline_cmp(b, AIR_CC_EQ, y, sign);
  unsigned zero_a = air_posit_inline_cmp(b, AIR_CC_EQ, x, zero);
  unsigned zero_b = air_posit_inline_cmp(b, AIR_CC_EQ, y, zero);
  unsigned b2 = y;
  if (op == AIR_POSIT_INLINE_SUB)
    b2 = air_posit_inline_and(b, air_posit_inline_sub(b, zero, y), word_mask);

  unsigned sa = air_posit_inline_shr(b, x, air_posit_inline_imm(b, bits));
  unsigned sb = air_posit_inline_shr(b, b2, air_posit_inline_imm(b, bits));
  unsigned am = air_posit_inline_sel(b, sa,
      air_posit_inline_and(b, air_posit_inline_sub(b, zero, x), word_mask),
      air_posit_inline_and(b, x, word_mask));
  unsigned bm = air_posit_inline_sel(b, sb,
      air_posit_inline_and(b, air_posit_inline_sub(b, zero, b2), word_mask),
      air_posit_inline_and(b, b2, word_mask));

  unsigned result_sign = sa;
  if (op != AIR_POSIT_INLINE_MUL) {
    unsigned swap = air_posit_inline_cmp(b, AIR_CC_ULT, am, bm);
    unsigned am2 = air_posit_inline_sel(b, swap, bm, am);
    unsigned bm2 = air_posit_inline_sel(b, swap, am, bm);
    am = am2;
    bm = bm2;
    result_sign = air_posit_inline_sel(b, swap, sb, sa);
  } else {
    result_sign = air_posit_inline_xor(b, sa, sb);
  }

  unsigned xsig, xscale, ysig, yscale;
  air_posit_inline_decode(b, am, bits, &xsig, &xscale);
  air_posit_inline_decode(b, bm, bits, &ysig, &yscale);

  unsigned mag;
  if (op == AIR_POSIT_INLINE_MUL) {
    if (width == 32) {
      /* Posit32 significands are X << 32, so X*Y is the whole product. */
      unsigned hi = air_posit_inline_bin(b, AIR_MUL,
          air_posit_inline_shr(b, xsig, air_posit_inline_imm(b, 32)),
          air_posit_inline_shr(b, ysig, air_posit_inline_imm(b, 32)));
      mag = air_posit_inline_round(b, hi, zero,
          air_posit_inline_sub(b,
              air_posit_inline_add(b, xscale, yscale),
              air_posit_inline_imm(b, 126)), bits);
    } else {
      unsigned hi = air_posit_inline_bin(b, AIR_UMULHI, xsig, ysig);
      unsigned lo = air_posit_inline_bin(b, AIR_MUL, xsig, ysig);
      mag = air_posit_inline_round(b, hi, lo,
          air_posit_inline_sub(b,
              air_posit_inline_add(b, xscale, yscale),
              air_posit_inline_imm(b, 126)), bits);
    }
  } else {
    unsigned gap = air_posit_inline_sub(b, xscale, yscale);
    unsigned gap_wide = air_posit_inline_cmp(b, AIR_CC_UGE, gap,
                                            air_posit_inline_imm(b, 64));
    unsigned w_hi = air_posit_inline_shr(b, xsig, air_posit_inline_imm(b, 1));
    unsigned w_lo = air_posit_inline_shl(b, xsig, air_posit_inline_imm(b, 63));
    unsigned gap1 = air_posit_inline_and(b,
        air_posit_inline_add(b, gap, air_posit_inline_imm(b, 1)),
        air_posit_inline_imm(b, 63));
    unsigned v_hi = air_posit_inline_sel(b,
        air_posit_inline_cmp(b, AIR_CC_EQ, gap, air_posit_inline_imm(b, 63)),
        air_posit_inline_imm(b, 0),
        air_posit_inline_shr(b, ysig, gap1));
    unsigned v_lo = air_posit_inline_shl(b, ysig, air_posit_inline_and(b,
        air_posit_inline_sub(b, air_posit_inline_imm(b, 63), gap),
        air_posit_inline_imm(b, 63)));
    unsigned sum_lo = air_posit_inline_add(b, w_lo, v_lo);
    unsigned sum_hi = air_posit_inline_add(b,
        air_posit_inline_add(b, w_hi, v_hi),
        air_posit_inline_cmp(b, AIR_CC_ULT, sum_lo, w_lo));
    unsigned diff_lo = air_posit_inline_sub(b, w_lo, v_lo);
    unsigned diff_hi = air_posit_inline_sub(b,
        air_posit_inline_sub(b, w_hi, v_hi),
        air_posit_inline_cmp(b, AIR_CC_ULT, w_lo, v_lo));
    unsigned same = air_posit_inline_cmp(b, AIR_CC_EQ, sa, sb);
    unsigned rounded = air_posit_inline_round(b,
        air_posit_inline_sel(b, same, sum_hi, diff_hi),
        air_posit_inline_sel(b, same, sum_lo, diff_lo),
        air_posit_inline_sub(b, xscale, air_posit_inline_imm(b, 126)), bits);
    mag = air_posit_inline_sel(b, gap_wide, am, rounded);
  }

  unsigned signed_mag = air_posit_inline_sel(b, result_sign,
      air_posit_inline_and(b, air_posit_inline_sub(b, zero, mag), word_mask), mag);
  unsigned zero_result = op == AIR_POSIT_INLINE_MUL
      ? zero : air_posit_inline_and(b, air_posit_inline_or(b, x, b2), word_mask);
  unsigned result = air_posit_inline_sel(b,
      air_posit_inline_or(b, zero_a, zero_b), zero_result, signed_mag);
  return air_posit_inline_sel(b, air_posit_inline_or(b, nar_a, nar_b), sign, result);
}

#endif
