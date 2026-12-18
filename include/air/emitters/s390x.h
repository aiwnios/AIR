/* Big-endian Linux-on-Z (s390x, z10+) machine-code instruction encoder.
 * Pure instruction encoding only: ABI lowering, register allocation, stack
 * layout, and relocation fixups live in s390x_layout.h. */
#pragma once
#include "../block_ir.h"

typedef struct {
  uint8_t *bytes;
  unsigned len, cap;
  int failed;
  unsigned rejected_line;
} AirS390xCode;

static inline unsigned s390x_align16(unsigned bytes) { return (bytes + 15) & ~15u; }

static inline int s390x_reserve(AirS390xCode *s, unsigned extra) {
  if (s->failed) return 0;
  if (s->len + extra <= s->cap) return 1;
  unsigned cap = s->cap ? s->cap : 256;
  while (cap < s->len + extra) {
    if (cap > (1u << 28)) { s->failed = 1; return 0; }
    cap *= 2;
  }
  uint8_t *p = (uint8_t *)realloc(s->bytes, cap);
  if (!p) { s->failed = 1; return 0; }
  s->bytes = p;
  s->cap = cap;
  return 1;
}

/* z/Architecture instructions are big-endian streams of 1, 2, or 3 halfwords.
 * Emit bytes explicitly MSB-first so host endianness never leaks into output. */
static inline void s390x_emit16(AirS390xCode *s, uint16_t w) {
  if (!s390x_reserve(s, 2)) return;
  s->bytes[s->len++] = (uint8_t)(w >> 8);
  s->bytes[s->len++] = (uint8_t)w;
}

static inline void s390x_emit32(AirS390xCode *s, uint32_t w) {
  if (!s390x_reserve(s, 4)) return;
  s->bytes[s->len++] = (uint8_t)(w >> 24);
  s->bytes[s->len++] = (uint8_t)(w >> 16);
  s->bytes[s->len++] = (uint8_t)(w >> 8);
  s->bytes[s->len++] = (uint8_t)w;
}

static inline void s390x_emit48(AirS390xCode *s, uint64_t w) {
  if (!s390x_reserve(s, 6)) return;
  s->bytes[s->len++] = (uint8_t)(w >> 40);
  s->bytes[s->len++] = (uint8_t)(w >> 32);
  s->bytes[s->len++] = (uint8_t)(w >> 24);
  s->bytes[s->len++] = (uint8_t)(w >> 16);
  s->bytes[s->len++] = (uint8_t)(w >> 8);
  s->bytes[s->len++] = (uint8_t)w;
}

static inline void s390x_append(AirS390xCode *s, const uint8_t *bytes, unsigned len) {
  if (!len) return;
  if (!s390x_reserve(s, len)) return;
  memcpy(s->bytes + s->len, bytes, len);
  s->len += len;
}

static inline void s390x_rr(AirS390xCode *s, uint8_t op, unsigned r1, unsigned r2) {
  s390x_emit16(s, (uint16_t)(((unsigned)op << 8) | ((r1 & 15u) << 4) | (r2 & 15u)));
}

static inline void s390x_rre(AirS390xCode *s, uint16_t op, unsigned r1, unsigned r2) {
  s390x_emit32(s, ((uint32_t)op << 16) | ((r1 & 15u) << 4) | (r2 & 15u));
}

static inline void s390x_rrf_m(AirS390xCode *s, uint16_t op, unsigned r1, unsigned r2, unsigned m3) {
  s390x_emit32(s, ((uint32_t)op << 16) | ((m3 & 15u) << 12) | ((r1 & 15u) << 4) | (r2 & 15u));
}

static inline void s390x_ri(AirS390xCode *s, uint8_t op1, unsigned r1, uint8_t op2, int16_t imm) {
  s390x_emit32(s, ((uint32_t)op1 << 24) | ((r1 & 15u) << 20) | ((uint32_t)(op2 & 15u) << 16) |
                      (uint16_t)imm);
}

static inline void s390x_ril(AirS390xCode *s, uint8_t op1, unsigned r1, uint8_t op2, uint32_t imm) {
  uint64_t hi = ((uint64_t)op1 << 40) | ((uint64_t)(r1 & 15u) << 36) | ((uint64_t)(op2 & 15u) << 32);
  s390x_emit48(s, hi | (uint64_t)imm);
}

static inline void s390x_rxy(AirS390xCode *s, uint8_t op1, uint8_t op2, unsigned r1, unsigned x2,
                             unsigned b2, int32_t disp20) {
  uint32_t d = (uint32_t)disp20;
  uint64_t w = ((uint64_t)op1 << 40) | ((uint64_t)(r1 & 15u) << 36) |
               ((uint64_t)(x2 & 15u) << 32) | ((uint64_t)(b2 & 15u) << 28) |
               ((uint64_t)(d & 0xfffu) << 16) | ((uint64_t)((d >> 12) & 0xffu) << 8) |
               (uint64_t)op2;
  s390x_emit48(s, w);
}

static inline void s390x_rsy(AirS390xCode *s, uint8_t op1, uint8_t op2, unsigned r1, unsigned r3,
                             unsigned b2, int32_t disp20) {
  s390x_rxy(s, op1, op2, r1, r3, b2, disp20);
}

/* SI format: [op:8][i2:8][b1:4][d1:12] (e.g. MVI = 0x92). */
static inline void s390x_si(AirS390xCode *s, uint8_t op, uint8_t imm8, unsigned b1, uint16_t d1) {
  uint32_t w = ((uint32_t)op << 24) | ((uint32_t)imm8 << 16) |
               ((uint32_t)(b1 & 15u) << 12) | ((uint32_t)(d1 & 0xfffu));
  s390x_emit32(s, w);
}

/* SS-a format: [op:8][len-1:8][b1:4][d1:12][b2:4][d2:12] for 1..256 bytes.
 * Used for MVC (0xd2), CLC (0xd5), XC (0xd7). b1/b2 must be non-zero base regs. */
static inline void s390x_ss_a(AirS390xCode *s, uint8_t op, unsigned len,
                              unsigned b1, uint16_t d1, unsigned b2, uint16_t d2) {
  if (!len || len > 256u || !b1 || !b2) { s->failed = 1; return; }
  uint64_t w = ((uint64_t)op << 40) | ((uint64_t)((len - 1u) & 0xffu) << 32) |
               ((uint64_t)(b1 & 15u) << 28) | ((uint64_t)(d1 & 0xfffu) << 16) |
               ((uint64_t)(b2 & 15u) << 12) | ((uint64_t)(d2 & 0xfffu));
  s390x_emit48(s, w);
}

static inline void s390x_mvi(AirS390xCode *s, unsigned b1, uint16_t d1, uint8_t imm8) {
  if (!b1) { s->failed = 1; return; }
  s390x_si(s, 0x92u, imm8, b1, d1);
}

static inline void s390x_mvc(AirS390xCode *s, unsigned len,
                             unsigned b1, uint16_t d1, unsigned b2, uint16_t d2) {
  s390x_ss_a(s, 0xd2u, len, b1, d1, b2, d2);
}

static inline void s390x_clc(AirS390xCode *s, unsigned len,
                             unsigned b1, uint16_t d1, unsigned b2, uint16_t d2) {
  s390x_ss_a(s, 0xd5u, len, b1, d1, b2, d2);
}

static inline void s390x_xc(AirS390xCode *s, unsigned len,
                            unsigned b1, uint16_t d1, unsigned b2, uint16_t d2) {
  s390x_ss_a(s, 0xd7u, len, b1, d1, b2, d2);
}

static inline void s390x_brctg(AirS390xCode *s, unsigned r1, int16_t halfwords) {
  s390x_ri(s, 0xa7u, r1, 0x7u, halfwords);
}

static inline int s390x_disp20_ok(int64_t disp) {
  return disp >= -524288 && disp <= 524287;
}

static inline int s390x_patch_relative(uint8_t *site, int64_t diff_bytes) {
  if ((diff_bytes & 1) != 0) return 0;
  int64_t half = diff_bytes >> 1;
  if (half < INT32_MIN || half > INT32_MAX) return 0;
  uint32_t u = (uint32_t)(int32_t)half;
  site[2] = (uint8_t)(u >> 24);
  site[3] = (uint8_t)(u >> 16);
  site[4] = (uint8_t)(u >> 8);
  site[5] = (uint8_t)u;
  return 1;
}

static inline void s390x_nop(AirS390xCode *s) {
  s390x_rr(s, 0x07u, 0, 0); /* bcr 0, 0 */
}

static inline void s390x_mov(AirS390xCode *s, unsigned dst, unsigned src) {
  if (dst != src) s390x_rre(s, 0xb904u, dst, src); /* lgr */
}

static inline void s390x_fmov(AirS390xCode *s, unsigned dst, unsigned src) {
  if (dst != src) s390x_rr(s, 0x28u, dst, src); /* ldr */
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

static inline void s390x_brc(AirS390xCode *s, unsigned mask, int16_t halfwords) {
  s390x_ri(s, 0xa7u, mask, 0x4u, halfwords);
}

static inline void s390x_brcl(AirS390xCode *s, unsigned mask, int32_t halfwords) {
  s390x_ril(s, 0xc0u, mask, 0x4u, (uint32_t)halfwords);
}

static inline void s390x_larl(AirS390xCode *s, unsigned dst, int32_t halfwords) {
  s390x_ril(s, 0xc0u, dst, 0x0u, (uint32_t)halfwords);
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

static inline void s390x_setcc(AirS390xCode *s, unsigned dst, unsigned mask) {
  /* lghi dst, 1; brc mask, +8 (4 halfwords); lghi dst, 0 */
  s390x_ri(s, 0xa7u, dst, 0x9u, 1);
  s390x_brc(s, mask, 4);
  s390x_ri(s, 0xa7u, dst, 0x9u, 0);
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
