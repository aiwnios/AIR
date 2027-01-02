/* Big-endian Linux-on-Z (s390x, z10+) machine-code instruction encoder.
 * Pure instruction encoding only: ABI lowering, register allocation, stack
 * layout, and relocation fixups live in s390x_layout.h. */
#pragma once
#include "../block_ir.h"

#include "s390x_fields.h"

static inline int s390x_is_i32(AirType t) {
  return t == AIR_I32 || t == AIR_U32;
}

static inline void s390x_mov(AirS390xCode *s, unsigned dst, unsigned src) {
  if (dst != src) s390x_rre(s, 0xb904u, dst, src); /* lgr */
}

static inline void s390x_mov32(AirS390xCode *s, unsigned dst, unsigned src) {
  if (dst != src) s390x_rr(s, 0x18u, dst, src); /* lr */
}

static inline void s390x_extend_for_64(AirS390xCode *s, unsigned dst, unsigned src, AirType t) {
  if (t == AIR_I32) s390x_rre(s, 0xb914u, dst, src);      /* lgfr */
  else if (t == AIR_U32) s390x_rre(s, 0xb916u, dst, src); /* llgfr */
  else s390x_mov(s, dst, src);
}

static inline void s390x_fmov(AirS390xCode *s, unsigned dst, unsigned src) {
  if (dst != src) s390x_rr(s, 0x28u, dst, src); /* ldr */
}

static inline void s390x_imm32(AirS390xCode *s, unsigned dst, uint32_t val) {
  int32_t sv = (int32_t)val;
  if (sv >= -32768 && sv <= 32767)
    s390x_ri(s, 0xa7u, dst, 0x8u, (int16_t)sv); /* lhi */
  else
    s390x_ril(s, 0xc0u, dst, 0x9u, val); /* iilf */
}

/* RIE-d format: [0xec:8][r1:4][r3:4][i2:16][0x00:8][op2:8] (ahik=0xd8, aghik=0xd9). */
static inline void s390x_rie_d(AirS390xCode *s, uint8_t op2, unsigned r1, unsigned r3, int16_t imm16) {
  uint64_t w = ((uint64_t)0xecu << 40) | ((uint64_t)(r1 & 15u) << 36) |
               ((uint64_t)(r3 & 15u) << 32) | ((uint64_t)(uint16_t)imm16 << 16) |
               (uint64_t)op2;
  s390x_emit48(s, w);
}

static inline void s390x_imm(AirS390xCode *s, unsigned dst, uint64_t val) {
  int64_t sv = (int64_t)val;
  if (sv >= -32768 && sv <= 32767) {
    s390x_ri(s, 0xa7u, dst, 0x9u, (int16_t)sv); /* lghi */
  } else if (sv >= INT32_MIN && sv <= INT32_MAX) {
    s390x_ril(s, 0xc0u, dst, 0x1u, (uint32_t)(int32_t)sv); /* lgfi */
  } else if ((val >> 32) == 0) {
    s390x_ril(s, 0xc0u, dst, 0xfu, (uint32_t)val); /* llilf */
  } else {
    s390x_ril(s, 0xc0u, dst, 0x8u, (uint32_t)(val >> 32)); /* iihf */
    s390x_ril(s, 0xc0u, dst, 0x9u, (uint32_t)val); /* iilf */
  }
}

static inline void s390x_addr(AirS390xCode *s, unsigned dst, unsigned base, int64_t disp, unsigned tmp) {
  if (!disp) {
    s390x_mov(s, dst, base);
    return;
  }
  if (s390x_disp20_ok(disp)) {
    s390x_rxy(s, 0xe3u, 0x71u, dst, 0, base, (int32_t)disp); /* lay */
    return;
  }
  if (dst == base) {
    s390x_imm(s, tmp, (uint64_t)disp);
    s390x_rre(s, 0xb908u, dst, tmp); /* agr */
  } else {
    s390x_imm(s, dst, (uint64_t)disp);
    s390x_rre(s, 0xb908u, dst, base); /* agr */
  }
}

static inline void s390x_mem_reg(AirS390xCode *s, int load, unsigned reg, unsigned base,
                                 unsigned idx, int64_t disp, unsigned width, int fp, int sgn,
                                 unsigned tmp) {
  if (fp) {
    if (base == 0 || !s390x_disp20_ok(disp)) {
      s390x_imm(s, tmp, (uint64_t)disp);
      if (base) s390x_rre(s, 0xb908u, tmp, base);
      base = tmp;
      disp = 0;
    }
    if (disp >= 0 && disp < 4096) {
      uint8_t rx_op = width == 4 ? (load ? 0x78u : 0x70u) : (load ? 0x68u : 0x60u);
      s390x_rx(s, rx_op, reg, idx, base, (uint16_t)disp); /* le/ste/ld/std (4B RX) */
      return;
    }
    uint8_t op2 = width == 4 ? (load ? 0x64u : 0x66u) : (load ? 0x65u : 0x67u);
    s390x_rxy(s, 0xedu, op2, reg, idx, base, (int32_t)disp); /* ley/stey/ldy/stdy */
    return;
  }
  if (base == 0 || !s390x_disp20_ok(disp)) {
    /* Never clobber reg or idx if one of them aliases tmp. */
    unsigned addr_reg = tmp;
    if (addr_reg == reg || addr_reg == idx) {
      s390x_imm(s, tmp, (uint64_t)disp);
      if (base) s390x_rre(s, 0xb908u, tmp, base);
      if (idx) s390x_rre(s, 0xb908u, tmp, idx);
      idx = 0;
    } else {
      s390x_imm(s, addr_reg, (uint64_t)disp);
      if (base) s390x_rre(s, 0xb908u, addr_reg, base);
    }
    base = addr_reg;
    disp = 0;
  }
  uint8_t op2;
  if (load) {
    if (width == 1) op2 = sgn ? 0x77u : 0x90u;      /* lgb / llgc */
    else if (width == 2) op2 = sgn ? 0x15u : 0x91u; /* lgh / llgh */
    else if (width == 4) op2 = sgn ? 0x14u : 0x16u; /* lgf / llgf */
    else op2 = 0x04u;                               /* lg */
  } else {
    if (width == 1) op2 = 0x72u;      /* stcy */
    else if (width == 2) op2 = 0x70u; /* sthy */
    else if (width == 4) op2 = 0x50u; /* sty */
    else op2 = 0x24u;                 /* stg */
  }
  s390x_rxy(s, 0xe3u, op2, reg, idx, base, (int32_t)disp);
}

/* Native 32-bit word load into low 32 bits (4-byte RX L or 6-byte RXY LY). */
static inline void s390x_mem32_load(AirS390xCode *s, unsigned reg, unsigned base,
                                    unsigned idx, int64_t disp, unsigned tmp) {
  if (base == 0 || !s390x_disp20_ok(disp)) {
    unsigned addr_reg = tmp;
    if (addr_reg == reg || addr_reg == idx) {
      s390x_imm(s, tmp, (uint64_t)disp);
      if (base) s390x_rre(s, 0xb908u, tmp, base);
      if (idx) s390x_rre(s, 0xb908u, tmp, idx);
      idx = 0;
    } else {
      s390x_imm(s, addr_reg, (uint64_t)disp);
      if (base) s390x_rre(s, 0xb908u, addr_reg, base);
    }
    base = addr_reg;
    disp = 0;
  }
  if (disp >= 0 && disp < 4096)
    s390x_rx(s, 0x58u, reg, idx, base, (uint16_t)disp); /* l (4B RX) */
  else
    s390x_rxy(s, 0xe3u, 0x58u, reg, idx, base, (int32_t)disp); /* ly (6B RXY) */
}

static inline void s390x_mem(AirS390xCode *s, int load, unsigned reg, unsigned base, int64_t disp,
                             unsigned width, int fp, int sgn, unsigned tmp) {
  s390x_mem_reg(s, load, reg, base, 0, disp, width, fp, sgn, tmp);
}

static inline void s390x_ext(AirS390xCode *s, unsigned dst, unsigned src, unsigned width, int sgn) {
  if (width == 4) {
    s390x_rre(s, sgn ? 0xb914u : 0xb916u, dst, src); /* lgfr / llgfr */
    return;
  }
  unsigned shift = width == 1 ? 56u : 48u;
  s390x_rsy(s, 0xebu, 0x0du, dst, src, 0, (int32_t)shift);                 /* sllg */
  s390x_rsy(s, 0xebu, sgn ? 0x0au : 0x0cu, dst, dst, 0, (int32_t)shift);   /* srag / srlg */
}

static inline void s390x_trap(AirS390xCode *s) {
  s390x_emit16(s, 0x0001u); /* illegal 2-byte instruction -> SIGILL */
}

static inline unsigned s390x_cc_mask(AirCc cc, int is_fp) {
  switch (cc) {
  case AIR_CC_EQ: return 8u;
  case AIR_CC_NE: return is_fp ? 7u : 6u;
  case AIR_CC_SLT: case AIR_CC_ULT: return 4u;
  case AIR_CC_SLE: case AIR_CC_ULE: return 12u;
  case AIR_CC_SGT: case AIR_CC_UGT: return 2u;
  case AIR_CC_SGE: case AIR_CC_UGE: return 10u;
  default: return 0u;
  }
}

static inline int s390x_cc_unsigned(AirCc cc) {
  return cc >= AIR_CC_ULT;
}

static inline AirCc s390x_swap_cc(AirCc cc) {
  static const AirCc swapped[] = {
    [AIR_CC_EQ] = AIR_CC_EQ,   [AIR_CC_NE] = AIR_CC_NE,
    [AIR_CC_SLT] = AIR_CC_SGT, [AIR_CC_SLE] = AIR_CC_SGE,
    [AIR_CC_SGT] = AIR_CC_SLT, [AIR_CC_SGE] = AIR_CC_SLE,
    [AIR_CC_ULT] = AIR_CC_UGT, [AIR_CC_ULE] = AIR_CC_UGE,
    [AIR_CC_UGT] = AIR_CC_ULT, [AIR_CC_UGE] = AIR_CC_ULE,
  };
  return swapped[cc];
}

static inline void s390x_cmp_regs(AirS390xCode *s, unsigned a, unsigned b, AirCc cc) {
  s390x_rre(s, s390x_cc_unsigned(cc) ? 0xb921u : 0xb920u, a, b); /* clgr / cgr */
}

static inline int s390x_cmp_imm_ok(uint64_t imm, AirCc cc) {
  if (s390x_cc_unsigned(cc)) return imm <= UINT32_MAX;
  int64_t si = (int64_t)imm;
  return si >= INT32_MIN && si <= INT32_MAX;
}

static inline void s390x_cmp_imm(AirS390xCode *s, unsigned a, uint64_t imm, AirCc cc) {
  if (s390x_cc_unsigned(cc))
    s390x_ril(s, 0xc2u, a, 0xeu, (uint32_t)imm); /* clgfi */
  else
    s390x_ril(s, 0xc2u, a, 0xcu, (uint32_t)(int32_t)(int64_t)imm); /* cgfi */
}

static inline void s390x_cmp32_regs(AirS390xCode *s, unsigned a, unsigned b, AirCc cc) {
  s390x_rr(s, s390x_cc_unsigned(cc) ? 0x15u : 0x19u, a, b); /* clr / cr (2B RR) */
}

static inline void s390x_cmp32_imm(AirS390xCode *s, unsigned a, uint32_t imm, AirCc cc) {
  if (s390x_cc_unsigned(cc)) {
    s390x_ril(s, 0xc2u, a, 0xfu, imm); /* clfi */
  } else {
    int32_t sv = (int32_t)imm;
    if (sv >= -32768 && sv <= 32767)
      s390x_ri(s, 0xa7u, a, 0xeu, (int16_t)sv); /* chi (4B RI) */
    else
      s390x_ril(s, 0xc2u, a, 0xdu, imm); /* cfi (6B RIL) */
  }
}

static inline void s390x_setcc_tf(AirS390xCode *s, unsigned dst, unsigned mask,
                                  uint32_t tf) {
  if (tf & AIR_FEATURE_S390_LOC2) {
    /* z13+ branchless setcc: lghi dst, 0; locghi dst, 1, mask */
    s390x_ri(s, 0xa7u, dst, 0x9u, 0);
    s390x_emit48(s, ((uint64_t)0xecu << 40) | ((uint64_t)(dst & 15u) << 36) |
                        ((uint64_t)(mask & 15u) << 32) | ((uint64_t)1u << 16) |
                        0x46u);
    return;
  }
  /* z10 fallback: lghi dst, 1; brc mask, +8 (4 halfwords); lghi dst, 0 */
  s390x_ri(s, 0xa7u, dst, 0x9u, 1);
  s390x_brc(s, mask, 4);
  s390x_ri(s, 0xa7u, dst, 0x9u, 0);
}

static inline void s390x_setcc32_tf(AirS390xCode *s, unsigned dst, unsigned mask,
                                    uint32_t tf) {
  if (tf & AIR_FEATURE_S390_LOC2) {
    /* z13+ branchless 32-bit setcc: lhi dst, 0; lochi dst, 1, mask */
    s390x_ri(s, 0xa7u, dst, 0x8u, 0);
    s390x_emit48(s, ((uint64_t)0xecu << 40) | ((uint64_t)(dst & 15u) << 36) |
                        ((uint64_t)(mask & 15u) << 32) | ((uint64_t)1u << 16) |
                        0x42u);
    return;
  }
  s390x_ri(s, 0xa7u, dst, 0x8u, 1);
  s390x_brc(s, mask, 4);
  s390x_ri(s, 0xa7u, dst, 0x8u, 0);
}

static inline void s390x_setcc(AirS390xCode *s, unsigned dst, unsigned mask) {
  s390x_setcc_tf(s, dst, mask, 0u);
}

/* z196+ Load on Condition: LOCGR (64-bit) and LOCR (32-bit). */
static inline void s390x_locgr(AirS390xCode *s, unsigned dst, unsigned src, unsigned mask) {
  s390x_rrf_m(s, 0xb9e2u, dst, src, mask);
}

static inline void s390x_locr(AirS390xCode *s, unsigned dst, unsigned src, unsigned mask) {
  s390x_rrf_m(s, 0xb9f2u, dst, src, mask);
}

/* RRF-a 4-operand encoder: [op:16][r3:4][m4:4][r1:4][r2:4]. */
static inline void s390x_rrf_a(AirS390xCode *s, uint16_t op, unsigned r1,
                               unsigned r2, unsigned r3, unsigned m4) {
  s390x_emit32(s, ((uint32_t)op << 16) | ((r3 & 15u) << 12) |
                      ((m4 & 15u) << 8) | ((r1 & 15u) << 4) | (r2 & 15u));
}

/* z15+ MI3 3-operand branchless SELECT: R1 = CC(M4) ? R2 : R3. */
static inline void s390x_selgr(AirS390xCode *s, unsigned dst, unsigned r_true,
                               unsigned r_false, unsigned mask) {
  s390x_rrf_a(s, 0xb9e3u, dst, r_true, r_false, mask);
}
static inline void s390x_selr(AirS390xCode *s, unsigned dst, unsigned r_true,
                              unsigned r_false, unsigned mask) {
  s390x_rrf_a(s, 0xb9f0u, dst, r_true, r_false, mask);
}

/* z15+ MI3 3-operand bitwise-NOT ops (R1 = op(R2, R3)). */
static inline void s390x_ncgrk(AirS390xCode *s, unsigned r1, unsigned r2, unsigned r3) {
  s390x_rrf_m(s, 0xb9e5u, r1, r2, r3); /* r2 & ~r3 */
}
static inline void s390x_ocgrk(AirS390xCode *s, unsigned r1, unsigned r2, unsigned r3) {
  s390x_rrf_m(s, 0xb965u, r1, r2, r3); /* r2 | ~r3 */
}
static inline void s390x_nngrk(AirS390xCode *s, unsigned r1, unsigned r2, unsigned r3) {
  s390x_rrf_m(s, 0xb964u, r1, r2, r3); /* ~(r2 & r3) */
}
static inline void s390x_nogrk(AirS390xCode *s, unsigned r1, unsigned r2, unsigned r3) {
  s390x_rrf_m(s, 0xb966u, r1, r2, r3); /* ~(r2 | r3) */
}
static inline void s390x_nxgrk(AirS390xCode *s, unsigned r1, unsigned r2, unsigned r3) {
  s390x_rrf_m(s, 0xb9e6u, r1, r2, r3); /* ~(r2 ^ r3) */
}
static inline void s390x_ncrk(AirS390xCode *s, unsigned r1, unsigned r2, unsigned r3) {
  s390x_rrf_m(s, 0xb9f5u, r1, r2, r3);
}
static inline void s390x_ocrk(AirS390xCode *s, unsigned r1, unsigned r2, unsigned r3) {
  s390x_rrf_m(s, 0xb975u, r1, r2, r3);
}
static inline void s390x_nork(AirS390xCode *s, unsigned r1, unsigned r2, unsigned r3) {
  s390x_rrf_m(s, 0xb976u, r1, r2, r3);
}

/* z10+ RISBG (0xEC55) / zEC12+ RISBGN (0xEC59, no CC clobber): Rotate Then
 * Insert Selected Bits (RIE-f). i4 bit 7 (0x80) zeroes unselected bits. */
static inline void s390x_risbg(AirS390xCode *s, unsigned r1, unsigned r2,
                               uint8_t i3, uint8_t i4, uint8_t i5, int no_cc) {
  uint64_t w = ((uint64_t)0xecu << 40) | ((uint64_t)(r1 & 15u) << 36) |
               ((uint64_t)(r2 & 15u) << 32) | ((uint64_t)i3 << 24) |
               ((uint64_t)i4 << 16) | ((uint64_t)i5 << 8) |
               (no_cc ? 0x59u : 0x55u);
  s390x_emit48(s, w);
}

/* z17 (arch15) MI4 instructions (STFLE bit 84):
 * CLZG (0xB968), CTZG (0xB969), BDEPG (0xB96D), BEXTG (0xB96C),
 * LXAB/H/F/G/Q (0xE3 60/62/64/66/68: r1 = b2 + (sext32(x2 + dx2) << scale)). */
static inline void s390x_clzg(AirS390xCode *s, unsigned r1, unsigned r2) {
  s390x_rre(s, 0xb968u, r1, r2);
}
static inline void s390x_ctzg(AirS390xCode *s, unsigned r1, unsigned r2) {
  s390x_rre(s, 0xb969u, r1, r2);
}
static inline void s390x_bdepg(AirS390xCode *s, unsigned r1, unsigned r2, unsigned r3) {
  s390x_rrf_m(s, 0xb96du, r1, r2, r3);
}
static inline void s390x_bextg(AirS390xCode *s, unsigned r1, unsigned r2, unsigned r3) {
  s390x_rrf_m(s, 0xb96cu, r1, r2, r3);
}
static inline void s390x_lxa(AirS390xCode *s, unsigned scale_log2, unsigned r1,
                             unsigned x2, unsigned b2, int32_t disp20) {
  static const uint8_t op2s[5] = {0x60u, 0x62u, 0x64u, 0x66u, 0x68u};
  s390x_rxy(s, 0xe3u, op2s[scale_log2], r1, x2, b2, disp20);
}
static inline void s390x_lrvgr(AirS390xCode *s, unsigned r1, unsigned r2) {
  s390x_rre(s, 0xb90fu, r1, r2); /* 64-bit byte-swap */
}
static inline void s390x_lrvr(AirS390xCode *s, unsigned r1, unsigned r2) {
  s390x_rre(s, 0xb91fu, r1, r2); /* 32-bit byte-swap */
}
static inline void s390x_flogr(AirS390xCode *s, unsigned r1_even, unsigned r2) {
  s390x_rre(s, 0xb983u, r1_even, r2);
}

/* z13+ Vector Facility (VX) 6-byte instruction encoders (v16..v31 caller-saved). */
static inline unsigned s390x_vrxb(unsigned v1, unsigned v2, unsigned v3, unsigned v4) {
  return (((v1 >> 4) & 1u) << 3) | (((v2 >> 4) & 1u) << 2) |
         (((v3 >> 4) & 1u) << 1) | ((v4 >> 4) & 1u);
}

static inline void s390x_vrr_a(AirS390xCode *s, uint8_t op2, unsigned v1, unsigned v2,
                               unsigned m3) {
  unsigned rxb = s390x_vrxb(v1, v2, 0, 0);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(v2 & 15u) << 32) | ((uint64_t)(m3 & 15u) << 12) |
               ((uint64_t)rxb << 8) | op2;
  s390x_emit48(s, w);
}

static inline void s390x_vrx(AirS390xCode *s, uint8_t op2, unsigned v1, unsigned b2,
                             unsigned d2, unsigned m3) {
  unsigned rxb = s390x_vrxb(v1, 0, 0, 0);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(b2 & 15u) << 28) | ((uint64_t)(d2 & 0xfffu) << 16) |
               ((uint64_t)(m3 & 15u) << 12) | ((uint64_t)rxb << 8) | op2;
  s390x_emit48(s, w);
}

static inline void s390x_vrr_c(AirS390xCode *s, uint8_t op2, unsigned v1, unsigned v2,
                               unsigned v3, unsigned m4) {
  unsigned rxb = s390x_vrxb(v1, v2, v3, 0);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(v2 & 15u) << 32) | ((uint64_t)(v3 & 15u) << 28) |
               ((uint64_t)(m4 & 15u) << 12) | ((uint64_t)rxb << 8) | op2;
  s390x_emit48(s, w);
}

static inline void s390x_vrr_e(AirS390xCode *s, uint8_t op2, unsigned v1, unsigned v2,
                               unsigned v3, unsigned v4, unsigned m6) {
  unsigned rxb = s390x_vrxb(v1, v2, v3, v4);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(v2 & 15u) << 32) | ((uint64_t)(v3 & 15u) << 28) |
               ((uint64_t)(m6 & 15u) << 24) | ((uint64_t)(v4 & 15u) << 12) |
               ((uint64_t)rxb << 8) | op2;
  s390x_emit48(s, w);
}

static inline void s390x_vrs_a(AirS390xCode *s, uint8_t op2, unsigned v1, unsigned v3,
                               unsigned b2, unsigned d2, unsigned m4) {
  unsigned rxb = s390x_vrxb(v1, v3, 0, 0);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(v3 & 15u) << 32) | ((uint64_t)(b2 & 15u) << 28) |
               ((uint64_t)(d2 & 0xfffu) << 16) | ((uint64_t)(m4 & 15u) << 12) |
               ((uint64_t)rxb << 8) | op2;
  s390x_emit48(s, w);
}

static inline void s390x_bitcast_i2f(AirS390xCode *s, unsigned fdst, unsigned gsrc, int single, unsigned tmp) {
  if (single) {
    s390x_rsy(s, 0xebu, 0x0du, tmp, gsrc, 0, 32); /* sllg tmp, gsrc, 32 */
    s390x_rre(s, 0xb3c1u, fdst, tmp);             /* ldgr fdst, tmp */
  } else {
    s390x_rre(s, 0xb3c1u, fdst, gsrc);            /* ldgr fdst, gsrc */
  }
}

static inline void s390x_bitcast_f2i(AirS390xCode *s, unsigned gdst, unsigned fsrc, int single) {
  s390x_rre(s, 0xb3cdu, gdst, fsrc);              /* lgdr gdst, fsrc */
  if (single)
    s390x_rsy(s, 0xebu, 0x0cu, gdst, gdst, 0, 32); /* srlg gdst, gdst, 32 */
}

static inline void s390x_fp_arith(AirS390xCode *s, AirOp op, unsigned fdst, unsigned fa, unsigned fb,
                                  int single, unsigned ftmp) {
  if (op == AIR_FNEG) {
    s390x_rre(s, single ? 0xb303u : 0xb313u, fdst, fa); /* lcebr / lcdbr */
    return;
  }
  if (op == AIR_FABS) {
    s390x_rre(s, single ? 0xb300u : 0xb310u, fdst, fa); /* lpebr / lpdbr */
    return;
  }
  if (op == AIR_FSQRT) {
    s390x_rre(s, single ? 0xb314u : 0xb315u, fdst, fa); /* sqebr / sqdbr */
    return;
  }
  if (fdst != fa) {
    if (fdst == fb) {
      if (op == AIR_FADD || op == AIR_FMUL) {
        fb = fa;
      } else {
        s390x_fmov(s, ftmp, fb);
        s390x_fmov(s, fdst, fa);
        fb = ftmp;
      }
    } else {
      s390x_fmov(s, fdst, fa);
    }
  }
  uint16_t opc = 0;
  switch (op) {
  case AIR_FADD: opc = single ? 0xb30au : 0xb31au; break; /* aebr / adbr */
  case AIR_FSUB: opc = single ? 0xb30bu : 0xb31bu; break; /* sebr / sdbr */
  case AIR_FMUL: opc = single ? 0xb317u : 0xb31cu; break; /* meebr / mdbr */
  case AIR_FDIV: opc = single ? 0xb30du : 0xb31du; break; /* debr / ddbr */
  default: s->failed = 1; return;
  }
  s390x_rre(s, opc, fdst, fb);
}

/* IBM z16/z17 Telum NNPA (Neural Network Processing Assist, facility 165):
 * r0 = function code, r1 = 4KB-aligned parameter block; retries on CC=3. */
static inline void s390x_nnpa(AirS390xCode *s) {
  s390x_rre(s, 0xb93bu, 0, 0);               /* nnpa (0xB93B0000) */
  s390x_ri(s, 0xa7u, 1u, 0x4u, (int16_t)-2); /* brc 1, .-4 (retry while CC=3) */
}

/* Problem-state 4KB Move Page (MVPG, 0xB254): r0=0, r1=dst4k, r2=src4k. */
static inline void s390x_mvpg(AirS390xCode *s, unsigned r1, unsigned r2) {
  s390x_rre(s, 0xb254u, r1, r2);
}

/* Store Clock Fast (STCKF, 0xB27C): non-serializing 244ps hardware TOD clock. */
static inline void s390x_stckf(AirS390xCode *s, unsigned b2, unsigned d2) {
  uint32_t w = (0xb27cu << 16) | ((b2 & 15u) << 12) | (d2 & 0xfffu);
  s390x_emit32(s, w);
}

/* Next Instruction Access Intent (NIAI, IE 0xB2FA): cache intent hint for
 * operand 1 (i1) and operand 2 (i2) of the immediately following instruction. */
static inline void s390x_niai(AirS390xCode *s, unsigned i1, unsigned i2) {
  uint32_t w = (0xb2fau << 16) | ((i1 & 15u) << 4) | (i2 & 15u);
  s390x_emit32(s, w);
}

/* Translate (TR, SS-a 0xDC), Translate and Test (TRT, SS-a 0xDD), and
 * Translate and Test Extended (TRTE, RRF-c 0xB9BF): 256-byte LUT string ops. */
static inline void s390x_tr(AirS390xCode *s, unsigned len, unsigned b1,
                            unsigned d1, unsigned b2, unsigned d2) {
  uint64_t w = ((uint64_t)0xdcu << 40) | ((uint64_t)((len - 1u) & 0xffu) << 32) |
               ((uint64_t)(b1 & 15u) << 28) | ((uint64_t)(d1 & 0xfffu) << 16) |
               ((uint64_t)(b2 & 15u) << 12) | (uint64_t)(d2 & 0xfffu);
  s390x_emit48(s, w);
}
static inline void s390x_trt(AirS390xCode *s, unsigned len, unsigned b1,
                             unsigned d1, unsigned b2, unsigned d2) {
  uint64_t w = ((uint64_t)0xddu << 40) | ((uint64_t)((len - 1u) & 0xffu) << 32) |
               ((uint64_t)(b1 & 15u) << 28) | ((uint64_t)(d1 & 0xfffu) << 16) |
               ((uint64_t)(b2 & 15u) << 12) | (uint64_t)(d2 & 0xfffu);
  s390x_emit48(s, w);
}
static inline void s390x_trte(AirS390xCode *s, unsigned r1, unsigned r2,
                              unsigned m3) {
  uint32_t w = (0xb9bfu << 16) | ((m3 & 15u) << 12) |
               ((r1 & 15u) << 4) | (r2 & 15u);
  s390x_emit32(s, w);
}

/* Execute Relative Long (EXRL, RIL-b 0xC6..0) & Population Count (POPCNT, RRF-c 0xB9E1).
 * POPCNT m3=0: per-byte popcount (z196+); m3=8: 64-bit total popcount (z15+ MI3). */
static inline void s390x_exrl(AirS390xCode *s, unsigned r1, int32_t ri2) {
  s390x_ril(s, 0xc6u, r1 & 15u, 0x0u, (uint32_t)ri2);
}
static inline void s390x_popcnt(AirS390xCode *s, unsigned r1, unsigned r2,
                                unsigned m3) {
  uint32_t w = (0xb9e1u << 16) | ((m3 & 15u) << 12) |
               ((r1 & 15u) << 4) | (r2 & 15u);
  s390x_emit32(s, w);
}

/* Prefetch Data (PFD, RXY-b 0xE336) & Prefetch Data Relative Long (PFDRL, RIL-c 0xC6..2):
 * m1=1 prefetch for read (fetch), m1=2 prefetch for write (store). */
static inline void s390x_pfd(AirS390xCode *s, unsigned m1, unsigned idx,
                             unsigned base, int32_t disp) {
  s390x_rxy(s, 0xe3u, 0x36u, m1 & 15u, idx, base, disp);
}
static inline void s390x_pfdrl(AirS390xCode *s, unsigned m1, int32_t ri2) {
  s390x_ril(s, 0xc6u, m1 & 15u, 0x2u, (uint32_t)ri2);
}

/* Multi-register & quadword load/store (LMG/STMG, LPQ/STPQ, VLM/VSTM):
 * LMG/STMG transfer 2..16 consecutive 64-bit GPRs; LPQ/STPQ perform 128-bit
 * atomic quadword pair load/store on even-odd (r1, r1+1); VLM/VSTM transfer
 * 1..16 consecutive 128-bit vector registers (up to 256B in one instruction). */
static inline void s390x_lmg(AirS390xCode *s, unsigned r1, unsigned r3,
                             unsigned base, int32_t disp) {
  s390x_rsy(s, 0xebu, 0x04u, r1, r3, base, disp);
}
static inline void s390x_stmg(AirS390xCode *s, unsigned r1, unsigned r3,
                              unsigned base, int32_t disp) {
  s390x_rsy(s, 0xebu, 0x24u, r1, r3, base, disp);
}
static inline void s390x_lpq(AirS390xCode *s, unsigned r1, unsigned idx,
                             unsigned base, int32_t disp) {
  s390x_rxy(s, 0xe3u, 0x8fu, r1 & 14u, idx, base, disp);
}
static inline void s390x_stpq(AirS390xCode *s, unsigned r1, unsigned idx,
                              unsigned base, int32_t disp) {
  s390x_rxy(s, 0xe3u, 0x8eu, r1 & 14u, idx, base, disp);
}
static inline void s390x_vlm(AirS390xCode *s, unsigned v1, unsigned v3,
                             unsigned base, unsigned disp12) {
  s390x_vrs_a(s, 0x36u, v1, v3, base, disp12, 0u);
}
static inline void s390x_vstm(AirS390xCode *s, unsigned v1, unsigned v3,
                              unsigned base, unsigned disp12) {
  s390x_vrs_a(s, 0x3eu, v1, v3, base, disp12, 0u);
}

/* Load Pair Disjoint 64-bit (LPDG, SSF 0xC8..5): hardware interlocked snapshot
 * of two disjoint 8-byte memory locations into even-odd pair (r3, r3+1). */
static inline void s390x_lpdg(AirS390xCode *s, unsigned r3, unsigned b1,
                              unsigned d1, unsigned b2, unsigned d2) {
  uint64_t w = ((uint64_t)0xc8u << 40) | ((uint64_t)(r3 & 14u) << 36) |
               ((uint64_t)0x5u << 32) | ((uint64_t)(b1 & 15u) << 28) |
               ((uint64_t)(d1 & 0xfffu) << 16) | ((uint64_t)(b2 & 15u) << 12) |
               (uint64_t)(d2 & 0xfffu);
  s390x_emit48(s, w);
}

/* Branch Prediction Preload (BPP, SMI 0xC7): preload indirect target D3(B3)
 * for upcoming branch at PC + 2*ri2 (m1=5 for 2B call, m1=0 for 4B switch). */
static inline void s390x_bpp(AirS390xCode *s, unsigned m1, unsigned b3,
                             unsigned d3, int16_t ri2) {
  uint64_t w = ((uint64_t)0xc7u << 40) | ((uint64_t)(m1 & 15u) << 36) |
               ((uint64_t)(b3 & 15u) << 28) | ((uint64_t)(d3 & 0xfffu) << 16) |
               (uint64_t)(uint16_t)ri2;
  s390x_emit48(s, w);
}

/* RRD format (e.g. MADBR 0xB31E / MAEBR 0xB30E: r1 = r3 * r2 + r1). */
static inline void s390x_rrd(AirS390xCode *s, uint16_t op, unsigned r1,
                             unsigned r3, unsigned r2) {
  uint32_t w = ((uint32_t)op << 16) | ((r1 & 15u) << 12) |
               ((r3 & 15u) << 4) | (r2 & 15u);
  s390x_emit32(s, w);
}

/* RXF format (e.g. MADB 0xED1E / MAEB 0xED0E: r1 = r3 * mem[b2+x2+d2] + r1). */
static inline void s390x_rxf(AirS390xCode *s, uint8_t op1, uint8_t op2,
                             unsigned r1, unsigned r3, unsigned x2,
                             unsigned b2, unsigned d2) {
  uint64_t w = ((uint64_t)op1 << 40) | ((uint64_t)(r3 & 15u) << 36) |
               ((uint64_t)(x2 & 15u) << 32) | ((uint64_t)(b2 & 15u) << 28) |
               ((uint64_t)(d2 & 0xfffu) << 16) | ((uint64_t)(r1 & 15u) << 12) |
               op2;
  s390x_emit48(s, w);
}

/* Vector string-search & z15/z17 helpers (VX / VXE2 / VEF3):
 * VLBB, LCBB, VFEE/VFENE, VLGV, VLVG, VREP, VSTRS, VEVAL. */
static inline void s390x_vrr_b(AirS390xCode *s, uint8_t op2, unsigned v1, unsigned v2,
                               unsigned v3, unsigned m4, unsigned m5) {
  unsigned rxb = s390x_vrxb(v1, v2, v3, 0);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(v2 & 15u) << 32) | ((uint64_t)(v3 & 15u) << 28) |
               ((uint64_t)(m5 & 15u) << 20) | ((uint64_t)(m4 & 15u) << 12) |
               ((uint64_t)rxb << 8) | op2;
  s390x_emit48(s, w);
}
static inline void s390x_lcbb(AirS390xCode *s, unsigned r1, unsigned b2, unsigned d2,
                              unsigned m3) {
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(r1 & 15u) << 36) |
               ((uint64_t)(b2 & 15u) << 28) | ((uint64_t)(d2 & 0xfffu) << 16) |
               ((uint64_t)(m3 & 15u) << 12) | 0x27u;
  s390x_emit48(s, w);
}
static inline void s390x_vlgv(AirS390xCode *s, unsigned r1, unsigned v3, unsigned b2,
                              unsigned d2, unsigned m4) {
  unsigned rxb = s390x_vrxb(0, v3, 0, 0);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(r1 & 15u) << 36) |
               ((uint64_t)(v3 & 15u) << 32) | ((uint64_t)(b2 & 15u) << 28) |
               ((uint64_t)(d2 & 0xfffu) << 16) | ((uint64_t)(m4 & 15u) << 12) |
               ((uint64_t)rxb << 8) | 0x21u;
  s390x_emit48(s, w);
}
static inline void s390x_vlvg(AirS390xCode *s, unsigned v1, unsigned r3, unsigned b2,
                              unsigned d2, unsigned m4) {
  unsigned rxb = s390x_vrxb(v1, 0, 0, 0);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(r3 & 15u) << 32) | ((uint64_t)(b2 & 15u) << 28) |
               ((uint64_t)(d2 & 0xfffu) << 16) | ((uint64_t)(m4 & 15u) << 12) |
               ((uint64_t)rxb << 8) | 0x22u;
  s390x_emit48(s, w);
}
static inline void s390x_vrep(AirS390xCode *s, unsigned v1, unsigned v3,
                              uint16_t i2, unsigned m4) {
  unsigned rxb = s390x_vrxb(v1, v3, 0, 0);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(v3 & 15u) << 32) | ((uint64_t)i2 << 16) |
               ((uint64_t)(m4 & 15u) << 12) | ((uint64_t)rxb << 8) | 0x4du;
  s390x_emit48(s, w);
}
/* Vector Replicate Immediate (VREPI, 0xE745, VRI-a): m3=0 byte, 1 hw, 2 w, 3 dw. */
static inline void s390x_vrepi(AirS390xCode *s, unsigned v1, int16_t i2, unsigned m3) {
  unsigned rxb = s390x_vrxb(v1, 0, 0, 0);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(uint16_t)i2 << 16) | ((uint64_t)(m3 & 15u) << 12) |
               ((uint64_t)rxb << 8) | 0x45u;
  s390x_emit48(s, w);
}
/* Vector Select (VSEL, 0xE78D, VRR-e): v1 = (v2 & v4) | (v3 & ~v4). */
static inline void s390x_vsel(AirS390xCode *s, unsigned v1, unsigned v2,
                              unsigned v3, unsigned v4) {
  unsigned rxb = s390x_vrxb(v1, v2, v3, v4);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(v2 & 15u) << 32) | ((uint64_t)(v3 & 15u) << 28) |
               ((uint64_t)(v4 & 15u) << 12) | ((uint64_t)rxb << 8) | 0x8du;
  s390x_emit48(s, w);
}
/* z15 VXE2 Vector String Search (VSTRS, 0xE78B, VRR-d). */
static inline void s390x_vstrs(AirS390xCode *s, unsigned v1, unsigned v2,
                               unsigned v3, unsigned v4, unsigned m5, unsigned m6) {
  unsigned rxb = s390x_vrxb(v1, v2, v3, v4);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(v2 & 15u) << 32) | ((uint64_t)(v3 & 15u) << 28) |
               ((uint64_t)(m5 & 15u) << 24) | ((uint64_t)(m6 & 15u) << 20) |
               ((uint64_t)(v4 & 15u) << 12) | ((uint64_t)rxb << 8) | 0x8bu;
  s390x_emit48(s, w);
}
/* z17 arch15 VEF3 Vector Evaluate (VEVAL, 0xE788, VRI-k): 3-input boolean LUT. */
static inline void s390x_veval(AirS390xCode *s, unsigned v1, unsigned v2,
                               unsigned v3, unsigned v4, uint8_t i5) {
  unsigned rxb = s390x_vrxb(v1, v2, v3, v4);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(v2 & 15u) << 32) | ((uint64_t)(v3 & 15u) << 28) |
               ((uint64_t)i5 << 16) | ((uint64_t)(v4 & 15u) << 12) |
               ((uint64_t)rxb << 8) | 0x88u;
  s390x_emit48(s, w);
}
/* z17 arch15 VEF3 Vector Blend (VBLEND, 0xE789, VRR-d). */
static inline void s390x_vblend(AirS390xCode *s, unsigned v1, unsigned v2,
                                unsigned v3, unsigned v4, unsigned m5) {
  unsigned rxb = s390x_vrxb(v1, v2, v3, v4);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(v2 & 15u) << 32) | ((uint64_t)(v3 & 15u) << 28) |
               ((uint64_t)(m5 & 15u) << 24) | ((uint64_t)(v4 & 15u) << 12) |
               ((uint64_t)rxb << 8) | 0x89u;
  s390x_emit48(s, w);
}
/* z13+ VX Vector Galois Field Multiply Sum (VGFM, 0xE7B4) & Accumulate (VGFMA, 0xE7BC). */
static inline void s390x_vgfm(AirS390xCode *s, unsigned v1, unsigned v2,
                              unsigned v3, unsigned es) {
  s390x_vrr_c(s, 0xb4u, v1, v2, v3, es);
}
static inline void s390x_vgfma(AirS390xCode *s, unsigned v1, unsigned v2,
                               unsigned v3, unsigned v4, unsigned es) {
  unsigned rxb = s390x_vrxb(v1, v2, v3, v4);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(v2 & 15u) << 32) | ((uint64_t)(v3 & 15u) << 28) |
               ((uint64_t)(es & 15u) << 24) | ((uint64_t)(v4 & 15u) << 12) |
               ((uint64_t)rxb << 8) | 0xbcu;
  s390x_emit48(s, w);
}
/* Compare Until Substring Equal (CUSE, 0xB257) & Compression Call (CMPSC, 0xB263). */
static inline void s390x_cuse(AirS390xCode *s, unsigned r1, unsigned r2) {
  s390x_rre(s, 0xb257u, r1, r2);
}
static inline void s390x_cmpsc(AirS390xCode *s, unsigned r1, unsigned r2) {
  s390x_rre(s, 0xb263u, r1, r2);
}
/* Access register load/store (SAR 0xB24E / EAR 0xB24F, RRE): zero-memory 32-bit
 * register bank (%a6..%a15) for non-VX leaf spill slots. */
static inline void s390x_sar(AirS390xCode *s, unsigned a1, unsigned r2) {
  s390x_rre(s, 0xb24eu, a1, r2);
}
static inline void s390x_ear(AirS390xCode *s, unsigned r1, unsigned a2) {
  s390x_rre(s, 0xb24fu, r1, a2);
}
/* Move String (MVST 0xB255), Move Long (MVCL 0x0E), z15 Move Right to Left (MVCRL 0xE50A). */
static inline void s390x_mvst(AirS390xCode *s, unsigned r1, unsigned r2) {
  s390x_rre(s, 0xb255u, r1, r2);
}
static inline void s390x_mvcl(AirS390xCode *s, unsigned r1, unsigned r2) {
  s390x_rr(s, 0x0eu, r1 & 14u, r2 & 14u);
}
static inline void s390x_mvcrl(AirS390xCode *s, unsigned b1, unsigned d1,
                               unsigned b2, unsigned d2) {
  uint64_t w = ((uint64_t)0xe50au << 32) | ((uint64_t)(b1 & 15u) << 28) |
               ((uint64_t)(d1 & 0xfffu) << 16) | ((uint64_t)(b2 & 15u) << 12) |
               (uint64_t)(d2 & 0xfffu);
  s390x_emit48(s, w);
}
/* Guarded Storage Facility (z14+): LGG (0xE3..4C), LGSC (0xE3..4D), STGSC (0xE3..49). */
static inline void s390x_lgg(AirS390xCode *s, unsigned r1, unsigned idx,
                             unsigned base, int32_t disp) {
  s390x_rxy(s, 0xe3u, 0x4cu, r1, idx, base, disp);
}
static inline void s390x_lgsc(AirS390xCode *s, unsigned r1, unsigned idx,
                              unsigned base, int32_t disp) {
  s390x_rxy(s, 0xe3u, 0x4du, r1, idx, base, disp);
}
static inline void s390x_stgsc(AirS390xCode *s, unsigned r1, unsigned idx,
                               unsigned base, int32_t disp) {
  s390x_rxy(s, 0xe3u, 0x49u, r1, idx, base, disp);
}
/* Fast 1-cycle serialization (BCR 14,0; Primer v5 p. 62) & Compare-and-Trap (CGIT 0xEC..70). */
static inline void s390x_bcr14(AirS390xCode *s) {
  s390x_rr(s, 0x07u, 14u, 0u);
}
static inline void s390x_cgit(AirS390xCode *s, unsigned r1, int16_t imm, unsigned m3) {
  uint64_t w = ((uint64_t)0xecu << 40) | ((uint64_t)(r1 & 15u) << 36) |
               ((uint64_t)(uint16_t)imm << 16) | ((uint64_t)(m3 & 15u) << 12) | 0x70u;
  s390x_emit48(s, w);
}
/* z196+ Interlocked-Access Facility (Primer v5 p. 46, 63, FAQ #3): 1-insn atomic RMW. */
static inline void s390x_laag(AirS390xCode *s, unsigned r1, unsigned r3, unsigned b2, int32_t d2) {
  s390x_rsy(s, 0xebu, 0xe8u, r1, r3, b2, d2);
}
static inline void s390x_lang(AirS390xCode *s, unsigned r1, unsigned r3, unsigned b2, int32_t d2) {
  s390x_rsy(s, 0xebu, 0xe4u, r1, r3, b2, d2);
}
static inline void s390x_laog(AirS390xCode *s, unsigned r1, unsigned r3, unsigned b2, int32_t d2) {
  s390x_rsy(s, 0xebu, 0xe6u, r1, r3, b2, d2);
}
static inline void s390x_laxg(AirS390xCode *s, unsigned r1, unsigned r3, unsigned b2, int32_t d2) {
  s390x_rsy(s, 0xebu, 0xe7u, r1, r3, b2, d2);
}
static inline void s390x_laa(AirS390xCode *s, unsigned r1, unsigned r3, unsigned b2, int32_t d2) {
  s390x_rsy(s, 0xebu, 0xf8u, r1, r3, b2, d2);
}
static inline void s390x_lan(AirS390xCode *s, unsigned r1, unsigned r3, unsigned b2, int32_t d2) {
  s390x_rsy(s, 0xebu, 0xf4u, r1, r3, b2, d2);
}
static inline void s390x_lao(AirS390xCode *s, unsigned r1, unsigned r3, unsigned b2, int32_t d2) {
  s390x_rsy(s, 0xebu, 0xf6u, r1, r3, b2, d2);
}
static inline void s390x_lax(AirS390xCode *s, unsigned r1, unsigned r3, unsigned b2, int32_t d2) {
  s390x_rsy(s, 0xebu, 0xf7u, r1, r3, b2, d2);
}
/* Vector Zero (VGBM v, 0; Primer v5 p. 62 zero-rename fast path). */
static inline void s390x_vzero(AirS390xCode *s, unsigned v1) {
  unsigned rxb = s390x_vrxb(v1, 0, 0, 0);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)rxb << 8) | 0x44u;
  s390x_emit48(s, w);
}
/* z196+/z15+ High-Word Facility (independently renamed upper 32 bits of GRs). */
static inline void s390x_lfh(AirS390xCode *s, unsigned r1, unsigned x2,
                             unsigned b2, int32_t d2) {
  s390x_rxy(s, 0xe3u, 0xcau, r1, x2, b2, d2);
}
static inline void s390x_stfh(AirS390xCode *s, unsigned r1, unsigned x2,
                              unsigned b2, int32_t d2) {
  s390x_rxy(s, 0xe3u, 0xcbu, r1, x2, b2, d2);
}
static inline void s390x_selfhr(AirS390xCode *s, unsigned r1, unsigned r2,
                                unsigned r3, unsigned m4) {
  uint32_t w = ((uint32_t)0xb9c0u << 16) | ((r3 & 15u) << 12) |
               ((m4 & 15u) << 8) | ((r1 & 15u) << 4) | (r2 & 15u);
  s390x_emit32(s, w);
}
static inline void s390x_ahhhr(AirS390xCode *s, unsigned r1, unsigned r2, unsigned r3) {
  s390x_rrf_m(s, 0xb9c8u, r1, r2, r3);
}
static inline void s390x_shhhr(AirS390xCode *s, unsigned r1, unsigned r2, unsigned r3) {
  s390x_rrf_m(s, 0xb9c9u, r1, r2, r3);
}

/* Storage-to-storage logical AND/OR (SS-a: NC 0xD4, OC 0xD6; length encoded as len-1). */
static inline void s390x_nc(AirS390xCode *s, unsigned len,
                            unsigned b1, unsigned d1, unsigned b2, unsigned d2) {
  uint64_t w = ((uint64_t)0xd4u << 40) | ((uint64_t)((len - 1u) & 0xffu) << 32) |
               ((uint64_t)(b1 & 15u) << 28) | ((uint64_t)(d1 & 0xfffu) << 16) |
               ((uint64_t)(b2 & 15u) << 12) | (uint64_t)(d2 & 0xfffu);
  s390x_emit48(s, w);
}
static inline void s390x_oc(AirS390xCode *s, unsigned len,
                            unsigned b1, unsigned d1, unsigned b2, unsigned d2) {
  uint64_t w = ((uint64_t)0xd6u << 40) | ((uint64_t)((len - 1u) & 0xffu) << 32) |
               ((uint64_t)(b1 & 15u) << 28) | ((uint64_t)(d1 & 0xfffu) << 16) |
               ((uint64_t)(b2 & 15u) << 12) | (uint64_t)(d2 & 0xfffu);
  s390x_emit48(s, w);
}

/* Branch on Index High / Low-or-Equal 64-bit (RSY-a: BXHG 0xEB..44, BXLEG 0xEB..45).
 * Matches signed comparison of the UPDATED index register r1 against even/odd pair r3. */
static inline void s390x_bxhg(AirS390xCode *s, unsigned r1, unsigned r3,
                              unsigned b2, int32_t d2) {
  s390x_rsy(s, 0xebu, 0x44u, r1, r3, b2, d2);
}
static inline void s390x_bxleg(AirS390xCode *s, unsigned r1, unsigned r3,
                               unsigned b2, int32_t d2) {
  s390x_rsy(s, 0xebu, 0x45u, r1, r3, b2, d2);
}

/* Vector Load / Store with Length (VRS-b: VLL 0xE7..37, VSTL 0xE7..3F).
 * Safe prefix contract: r3 holds highest byte index (bytes - 1) for bytes > 0;
 * callers MUST guard bytes == 0 before executing VLL/VSTL. */
static inline void s390x_vll(AirS390xCode *s, unsigned v1, unsigned r3,
                             unsigned b2, unsigned d2) {
  unsigned rxb = s390x_vrxb(v1, 0, 0, 0);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(r3 & 15u) << 32) | ((uint64_t)(b2 & 15u) << 28) |
               ((uint64_t)(d2 & 0xfffu) << 16) | ((uint64_t)rxb << 8) | 0x37u;
  s390x_emit48(s, w);
}
static inline void s390x_vstl(AirS390xCode *s, unsigned v1, unsigned r3,
                              unsigned b2, unsigned d2) {
  unsigned rxb = s390x_vrxb(v1, 0, 0, 0);
  uint64_t w = ((uint64_t)0xe7u << 40) | ((uint64_t)(v1 & 15u) << 36) |
               ((uint64_t)(r3 & 15u) << 32) | ((uint64_t)(b2 & 15u) << 28) |
               ((uint64_t)(d2 & 0xfffu) << 16) | ((uint64_t)rxb << 8) | 0x3fu;
  s390x_emit48(s, w);
}

/* Safe VLL/VSTL prefix helper: skips zero active bytes and passes (bytes - 1). */
static inline void s390x_vll_safe_prefix(AirS390xCode *s, unsigned v1,
                                         unsigned r_bytes, unsigned r_tmp,
                                         unsigned b_addr) {
  s390x_ri(s, 0xa7u, r_tmp, 0x9u, 0);         /* lghi r_tmp, 0 */
  s390x_rre(s, 0xb921u, r_bytes, r_tmp);      /* clgr r_bytes, 0 */
  unsigned br_skip = s->len;
  s390x_brc(s, 8u, 0);                        /* je skip (if bytes == 0) */
  s390x_mov(s, r_tmp, r_bytes);
  s390x_ri(s, 0xa7u, r_tmp, 0xbu, -1);        /* aghi r_tmp, -1 (bytes - 1) */
  s390x_vll(s, v1, r_tmp, b_addr, 0u);
  int16_t skip_hw = (int16_t)(((int)s->len - (int)br_skip) / 2);
  s->bytes[br_skip + 2u] = (uint8_t)((uint16_t)skip_hw >> 8);
  s->bytes[br_skip + 3u] = (uint8_t)((uint16_t)skip_hw & 0xffu);
}

static inline void s390x_vstl_safe_prefix(AirS390xCode *s, unsigned v1,
                                          unsigned r_bytes, unsigned r_tmp,
                                          unsigned b_addr) {
  s390x_ri(s, 0xa7u, r_tmp, 0x9u, 0);         /* lghi r_tmp, 0 */
  s390x_rre(s, 0xb921u, r_bytes, r_tmp);      /* clgr r_bytes, 0 */
  unsigned br_skip = s->len;
  s390x_brc(s, 8u, 0);                        /* je skip (if bytes == 0) */
  s390x_mov(s, r_tmp, r_bytes);
  s390x_ri(s, 0xa7u, r_tmp, 0xbu, -1);        /* aghi r_tmp, -1 (bytes - 1) */
  s390x_vstl(s, v1, r_tmp, b_addr, 0u);
  int16_t skip_hw = (int16_t)(((int)s->len - (int)br_skip) / 2);
  s->bytes[br_skip + 2u] = (uint8_t)((uint16_t)skip_hw >> 8);
  s->bytes[br_skip + 3u] = (uint8_t)((uint16_t)skip_hw & 0xffu);
}

