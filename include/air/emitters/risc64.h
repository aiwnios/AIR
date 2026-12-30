/* Scalar instruction encoders for little-endian AArch64 and RV64GC. */
#pragma once
#include "../block_ir.h"
#include "../risc64_bits.h"
#include "../rv64_asm_upper.h"

typedef struct {
  uint8_t *bytes;
  unsigned len, cap;
  int failed;
  int rv;
  unsigned rejected_line;
  unsigned pair_fence;
  int pair_allow;
} AirRiscCode;

static inline void risc_append(AirRiscCode *s, const void *data, unsigned len) {
  if (s->failed || len > AIR_MAX_BYTES - s->len) {
    s->failed = 1;
    return;
  }
  if (s->cap < s->len + len) {
    unsigned cap = s->cap ? s->cap : 4096;
    while (cap < s->len + len) cap *= 2;
    uint8_t *bytes = realloc(s->bytes, cap);
    if (!bytes) { s->failed = 1; return; }
    s->bytes = bytes;
    s->cap = cap;
  }
  memcpy(s->bytes + s->len, data, len);
  s->len += len;
}

static inline void risc_word(AirRiscCode *s, uint32_t word) {
  uint8_t bytes[] = {word, word >> 8, word >> 16, word >> 24};
  risc_append(s, bytes, sizeof bytes);
}

static inline uint32_t risc_read_word(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline void risc_write_word(uint8_t *p, uint32_t word) {
  for (unsigned i = 0; i < 4; i++) p[i] = word >> (i * 8);
}

static inline unsigned risc_zero(const AirRiscCode *s) { return s->rv ? 0 : 31; }

static inline void risc_mov(AirRiscCode *s, unsigned d, unsigned a) {
  if (d != a)
    risc_word(s, s->rv ? rv_i(0x13, d, a, 0) : arm_r(0xaa000000, d, 31, a));
}

/* 32-bit canonical move/truncate:
 * - AArch64: `mov wD, wA` (`orr wD, wzr, wA`) always zero-extends to 64 bits.
 * - RV64:    `sext.w d, a` (`addiw d, a, 0`) always sign-extends to 64 bits
 *            per the RV64 LP64D psABI 32-bit invariant. */
static inline void risc_mov_w(AirRiscCode *s, unsigned d, unsigned a) {
  risc_word(s, s->rv ? rv_i(0x1b, d, a, 0) : arm_r(0x2a000000u, d, 31, a));
}

static inline void risc_zext_w(AirRiscCode *s, unsigned d, unsigned a,
                               uint32_t target_features) {
  if (!s->rv) {
    risc_mov_w(s, d, a);
  } else if (target_features & AIR_FEATURE_RV_ZBA) {
    risc_word(s, rv_r(0x0800003bu, d, a, 0)); /* add.uw d, a, x0 (zext.w) */
  } else {
    risc_word(s, rv_i(0x1013, d, a, 32));
    risc_word(s, rv_i(0x5013, d, d, 32));
  }
}

static inline void risc_sext_w(AirRiscCode *s, unsigned d, unsigned a) {
  if (s->rv)
    risc_word(s, rv_i(0x1b, d, a, 0)); /* addiw d, a, 0 */
  else
    risc_word(s, 0x93407c00u | (a << 5) | d); /* sxtw xD, wA */
}

static inline void risc_imm(AirRiscCode *s, unsigned d, uint64_t val) {
  if (!s->rv) {
    risc_word(s, arm_wide16(0xd2800000, d, (unsigned)val, 0));
    for (unsigned shift = 16; shift < 64; shift += 16) {
      unsigned part = (val >> shift) & 65535;
      if (part) risc_word(s, arm_wide16(0xf2800000, d, part, shift / 16));
    }
    return;
  }
  if (val < 2048 || val >= UINT64_MAX - 2047) {
    risc_word(s, rv_i(0x13, d, 0, val & 4095));
    return;
  }
  int64_t sval = (int64_t)val;
  if (sval >= -2147483648LL && sval <= 2147481599LL) {
    uint32_t hi = ((uint32_t)val + 0x800u) & 0xfffff000u;
    int32_t lo = (int32_t)((uint32_t)val - hi);
    risc_word(s, rv_u(0x37,d,hi>>12));
    if (lo) risc_word(s, rv_i(0x13, d, d, lo));
    return;
  }
  /* Trailing-zero factoring collapses shifted FP constants (e.g. 0.5, 0.25,
   * 2^-32) from 5-6 insns to ADDI/LUI + SLLI. Because val >> tz is odd,
   * recursive risc_imm(sbase) cannot re-enter this path. */
  if (val) {
    unsigned tz = risc_ctz64(val);
    if (tz >= 12) {
      uint64_t ubase = val >> tz;
      if (val >> 63) ubase |= ~UINT64_C(0) << (64u - tz);
      int64_t sbase = (int64_t)ubase;
      if (sbase >= -2147483648LL && sbase <= 2147481599LL) {
        risc_imm(s, d, ubase);
        risc_word(s, rv_i(0x1013, d, d, tz));
        return;
      }
    }
  }
  unsigned lo = val & 4095;
  risc_imm(s, d, (val >> 12) + (lo >= 2048));
  risc_word(s, rv_i(0x1013, d, d, 12));
  if (lo) risc_word(s, rv_i(0x13, d, d, lo));
}

static inline void risc_shift_width(AirRiscCode *s, AirOp op, unsigned d, unsigned a,
                                    unsigned count, int is32);

static inline void risc_bin_width(AirRiscCode *s, AirOp op, unsigned d, unsigned a,
                                  unsigned b, int is32) {
  static const uint32_t arm64[] = {
    [AIR_ADD]=0x8b000000, [AIR_SUB]=0xcb000000, [AIR_MUL]=0x9b007c00, [AIR_UMULHI]=0x9bc07c00,
    [AIR_SDIV]=0x9ac00c00, [AIR_UDIV]=0x9ac00800,
    [AIR_AND]=0x8a000000, [AIR_OR]=0xaa000000, [AIR_XOR]=0xca000000,
    [AIR_SHL]=0x9ac02000, [AIR_SHR]=0x9ac02400, [AIR_SAR]=0x9ac02800
  };
  static const uint32_t arm32[] = {
    [AIR_ADD]=0x0b000000, [AIR_SUB]=0x4b000000, [AIR_MUL]=0x1b007c00,
    [AIR_SDIV]=0x1ac00c00, [AIR_UDIV]=0x1ac00800,
    [AIR_AND]=0x0a000000, [AIR_OR]=0x2a000000, [AIR_XOR]=0x4a000000,
    [AIR_SHL]=0x1ac02000, [AIR_SHR]=0x1ac02400, [AIR_SAR]=0x1ac02800
  };
  static const uint32_t rv64[] = {
    [AIR_ADD]=0x33, [AIR_SUB]=0x40000033, [AIR_MUL]=0x02000033, [AIR_UMULHI]=0x02003033,
    [AIR_SDIV]=0x02004033, [AIR_UDIV]=0x02005033,
    [AIR_SMOD]=0x02006033, [AIR_UMOD]=0x02007033,
    [AIR_AND]=0x7033, [AIR_OR]=0x6033, [AIR_XOR]=0x4033,
    [AIR_SHL]=0x1033, [AIR_SHR]=0x5033, [AIR_SAR]=0x40005033
  };
  /* RV64 OP-32 (*w) instructions sign-extend bits 31..0 to XLEN; bitwise ops
   * preserve the sign-extension invariant on already sign-extended inputs. */
  static const uint32_t rv32[] = {
    [AIR_ADD]=0x3b, [AIR_SUB]=0x4000003b, [AIR_MUL]=0x0200003b,
    [AIR_SDIV]=0x0200403b, [AIR_UDIV]=0x0200503b,
    [AIR_SMOD]=0x0200603b, [AIR_UMOD]=0x0200703b,
    [AIR_AND]=0x7033, [AIR_OR]=0x6033, [AIR_XOR]=0x4033,
    [AIR_SHL]=0x103b, [AIR_SHR]=0x503b, [AIR_SAR]=0x4000503b
  };
  if (!s->rv && is32 && op == AIR_UMULHI) {
    risc_word(s, arm_r(0x9ba07c00u, d, a, b)); /* umull xD, wA, wB */
    risc_shift_width(s, AIR_SHR, d, d, 32, 0);
    return;
  }
  if (!s->rv && (op == AIR_SMOD || op == AIR_UMOD)) {
    /* d is distinct from the two inputs for remainder. */
    risc_bin_width(s, op == AIR_SMOD ? AIR_SDIV : AIR_UDIV, d, a, b, is32);
    risc_word(s, arm_r(is32 ? 0x1b008000u : 0x9b008000u, d, d, b) | a << 10);
  } else {
    const uint32_t *tab = s->rv ? (is32 ? rv32 : rv64) : (is32 ? arm32 : arm64);
    unsigned n = s->rv ? (is32 ? sizeof rv32/sizeof rv32[0] : sizeof rv64/sizeof rv64[0])
                       : (is32 ? sizeof arm32/sizeof arm32[0] : sizeof arm64/sizeof arm64[0]);
    if ((unsigned)op >= n) { s->failed=1; return; }
    uint32_t encoding = tab[op];
    /* AIR_ADD's RV opcode is 0x33/0x3b, so zero always indicates a missing entry. */
    if (!encoding) { s->failed=1; return; }
    risc_word(s, s->rv ? rv_r(encoding, d, a, b) : arm_r(encoding, d, a, b));
  }
}

static inline void risc_bin(AirRiscCode *s, AirOp op, unsigned d, unsigned a, unsigned b) {
  risc_bin_width(s, op, d, a, b, 0);
}

static inline void risc_addr(AirRiscCode *s, unsigned d, unsigned base, int64_t delta,
                             unsigned scratch) {
  if (s->rv && delta >= -2048 && delta < 2048) {
    risc_word(s, rv_i(0x13, d, base, delta));
  } else if (!s->rv && delta > -4096 && delta < 4096) {
    uint32_t op = delta < 0 ? 0xd1000000 : 0x91000000;
    risc_word(s, arm_i12(op,d,base,(unsigned)(delta < 0 ? -delta : delta)));
  } else {
    risc_imm(s, scratch, (uint64_t)delta);
    /* Extended-register ADD permits SP as either base or destination. */
    risc_word(s, s->rv ? rv_r(0x33, d, base, scratch)
                       : arm_r(0x8b206000, d, base, scratch));
  }
}

static inline uint32_t arm_ldp_stp_word(int load, unsigned rt1, unsigned rt2,
                                        unsigned base, int64_t off, int fp, unsigned width) {
  uint32_t opc = width == 4
      ? (load ? 0x29400000u : 0x29000000u)
      : fp ? (load ? 0x6d400000u : 0x6d000000u)
           : (load ? 0xa9400000u : 0xa9000000u);
  uint32_t imm7 = (uint32_t)((off / (int64_t)width) & 0x7f);
  return opc | (imm7 << 15) | ((rt2 & 31u) << 10) | ((base & 31u) << 5) | (rt1 & 31u);
}

static inline int arm_try_pair_mem(AirRiscCode *s, int load, unsigned reg,
                                   unsigned base, int64_t off, int fp, unsigned width) {
  if (s->rv || !s->pair_allow || s->failed || s->len < s->pair_fence + 4)
    return 0;
  if (width != 8 && (width != 4 || fp))
    return 0;
  int64_t step = (int64_t)width;
  int64_t min_off = -64 * step, max_off = 63 * step;
  if ((off & (step - 1)) != 0 || off < min_off || off > max_off)
    return 0;
  uint32_t prev = risc_read_word(s->bytes + s->len - 4);
  uint32_t want = width == 4
      ? (load ? 0xb9400000u : 0xb9000000u)
      : fp ? (load ? 0xfd400000u : 0xfd000000u)
           : (load ? 0xf9400000u : 0xf9000000u);
  if ((prev & 0xffc00000u) != want) return 0;
  if (((prev >> 5) & 31u) != (base & 31u)) return 0;
  unsigned prev_rt = prev & 31u;
  int64_t prev_off = (int64_t)(((prev >> 10) & 0xfffu) * (uint64_t)step);
  if (off == prev_off + step && prev_off <= max_off) {
    if (load && (prev_rt == (reg & 31u) || (!fp && prev_rt == (base & 31u))))
      return 0;
    risc_write_word(s->bytes + s->len - 4,
                    arm_ldp_stp_word(load, prev_rt, reg, base, prev_off, fp, width));
    s->pair_fence = s->len;
    return 1;
  }
  if (off + step == prev_off && off >= min_off && off <= max_off) {
    if (load && (prev_rt == (reg & 31u) || (!fp && prev_rt == (base & 31u))))
      return 0;
    risc_write_word(s->bytes + s->len - 4,
                    arm_ldp_stp_word(load, reg, prev_rt, base, off, fp, width));
    s->pair_fence = s->len;
    return 1;
  }
  return 0;
}

static inline int arm_try_pair_qmem(AirRiscCode *s, int load, unsigned qt,
                                    unsigned base, int64_t off) {
  if (s->rv || !s->pair_allow || s->failed || s->len < s->pair_fence + 4)
    return 0;
  if ((off & 15) != 0 || off < -1024 || off > 1008)
    return 0;
  uint32_t prev = risc_read_word(s->bytes + s->len - 4);
  uint32_t want = load ? 0x3dc00000u : 0x3d800000u;
  if ((prev & 0xffc00000u) != want) return 0;
  if (((prev >> 5) & 31u) != (base & 31u)) return 0;
  unsigned prev_qt = prev & 31u;
  int64_t prev_off = (int64_t)(((prev >> 10) & 0xfffu) * 16u);
  uint32_t opc = load ? 0xad400000u : 0xad000000u;
  if (off == prev_off + 16 && prev_off <= 1008) {
    if (load && prev_qt == (qt & 31u)) return 0;
    uint32_t imm7 = (uint32_t)((prev_off / 16) & 0x7fu);
    risc_write_word(s->bytes + s->len - 4,
                    opc | (imm7 << 15) | ((qt & 31u) << 10) | ((base & 31u) << 5) | prev_qt);
    s->pair_fence = s->len;
    return 1;
  }
  if (off + 16 == prev_off && off >= -1024 && off <= 1008) {
    if (load && prev_qt == (qt & 31u)) return 0;
    uint32_t imm7 = (uint32_t)((off / 16) & 0x7fu);
    risc_write_word(s->bytes + s->len - 4,
                    opc | (imm7 << 15) | (prev_qt << 10) | ((base & 31u) << 5) | (qt & 31u));
    s->pair_fence = s->len;
    return 1;
  }
  return 0;
}

static inline void risc_mem(AirRiscCode *s, int load, unsigned reg, unsigned base,
                            int64_t off, unsigned width, int fp, int sign, unsigned scratch) {
  unsigned w = width == 8 ? 3 : width == 4 ? 2 : width == 2 ? 1 : 0;
  if (s->rv) {
    if (off < -2048 || off >= 2048) {
      risc_addr(s, scratch, base, off, scratch);
      base = scratch;
      off = 0;
    }
    if (load) {
      unsigned funct = fp ? 3 : w + (!sign && w < 3 ? 4 : 0);
      risc_word(s, rv_i((fp ? 7 : 3) | funct << 12, reg, base, off));
    } else {
      risc_word(s, rv_s((fp ? 0x27 : 0x23) | w << 12, base, reg, off));
    }
  } else {
    if ((width == 8 || (width == 4 && !fp)) && !sign &&
        arm_try_pair_mem(s, load, reg, base, off, fp, width))
      return;
    uint32_t op = (uint32_t)w << 30 | (fp ? 0x3d000000 : 0x39000000);
    if (load) op |= (sign == 2 && w < 2) ? 0x00c00000 : (sign && w < 3) ? 0x00800000 : 0x00400000;
    if (off >= 0 && off % width == 0 && off / width < 4096) {
      risc_word(s, arm_i12(op,reg,base,(unsigned)(off / width)));
    } else if (off >= -256 && off < 256) {
      risc_word(s, arm_i9(op ^ 0x01000000,reg,base,off));
    } else {
      risc_addr(s, scratch, base, off, scratch);
      risc_word(s, op | scratch << 5 | reg);
    }
  }
}

static inline void risc_ext(AirRiscCode *s, unsigned d, unsigned a, unsigned width, int sign) {
  unsigned n = width * 8;
  if (s->rv) {
    risc_word(s, rv_i(0x1013, d, a, 64 - n));
    risc_word(s, rv_i(sign ? 0x40005013 : 0x5013, d, d, 64 - n));
  } else {
    risc_word(s, (sign ? 0x93400000 : 0xd3400000) | (n - 1) << 10 | a << 5 | d);
  }
}


static inline int arm_imm12_ok(uint64_t imm) {
  return imm < 4096 || ((imm & 0xfff) == 0 && (imm >> 12) < 4096);
}

static inline int arm_cmp_imm_flags_w(AirRiscCode *s, unsigned a, uint64_t imm, int is32) {
  uint32_t insn;
  if (a == 31) return 0;
  if (is32) imm &= UINT32_MAX;
  uint32_t base = is32 ? 0x7100001fu : 0xf100001fu;
  if (imm < 4096) {
    insn = base | ((uint32_t)imm << 10) | (a << 5);
  } else if ((imm & 0xfff) == 0 && (imm >> 12) < 4096) {
    insn = (base | 0x00400000u) | ((uint32_t)(imm >> 12) << 10) | (a << 5);
  } else {
    return 0;
  }
  risc_word(s, insn);
  return 1;
}

static inline int arm_cmp_imm_flags(AirRiscCode *s, unsigned a, uint64_t imm) {
  return arm_cmp_imm_flags_w(s, a, imm, 0);
}

static inline int arm_cmp_imm_w(AirRiscCode *s, unsigned d, unsigned a, uint64_t imm,
                                AirCc cc, int is32) {
  static const unsigned cond[] = {0, 1, 11, 13, 12, 10, 3, 9, 8, 2};
  if (!arm_cmp_imm_flags_w(s, a, imm, is32)) return 0;
  risc_word(s, (is32 ? 0x1a9f07e0u : 0x9a9f07e0u) | (cond[cc] ^ 1) << 12 | d);
  return 1;
}

static inline int arm_cmp_imm(AirRiscCode *s, unsigned d, unsigned a, uint64_t imm, AirCc cc) {
  return arm_cmp_imm_w(s, d, a, imm, cc, 0);
}

static inline void risc_icmp_width(AirRiscCode *s, unsigned d, unsigned a, unsigned b,
                                   AirCc cc, int is32) {
  if (s->rv) {
    /* RV64 sign-extended 32-bit values preserve both signed and unsigned order
     * under full 64-bit comparisons (BEQ/BNE/SLT/SLTU). */
    if (cc <= AIR_CC_NE) {
      if (b) {
        risc_bin(s, AIR_XOR, d, a, b);
        a = d;
      }
      risc_word(s, cc == AIR_CC_EQ ? rv_i(0x3013, d, a, 1) : rv_r(0x3033, d, 0, a));
    } else {
      if (cc == AIR_CC_SGT || cc == AIR_CC_SLE || cc == AIR_CC_UGT || cc == AIR_CC_ULE) {
        unsigned swap = a; a = b; b = swap;
      }
      risc_word(s, rv_r(cc >= AIR_CC_ULT ? 0x3033 : 0x2033, d, a, b));
      if (cc == AIR_CC_SLE || cc == AIR_CC_SGE || cc == AIR_CC_ULE || cc == AIR_CC_UGE)
        risc_word(s, rv_i(0x4013, d, d, 1));
    }
  } else {
    static const unsigned cond[] = {0, 1, 11, 13, 12, 10, 3, 9, 8, 2};
    risc_word(s, arm_r(is32 ? 0x6b000000u : 0xeb000000u, 31, a, b));
    risc_word(s, (is32 ? 0x1a9f07e0u : 0x9a9f07e0u) | (cond[cc] ^ 1) << 12 | d);
  }
}

static inline void risc_icmp(AirRiscCode *s, unsigned d, unsigned a, unsigned b, AirCc cc) {
  risc_icmp_width(s, d, a, b, cc, 0);
}

static inline void risc_fp_width(AirRiscCode *s, AirOp op, unsigned d, unsigned a, unsigned b, int single) {
  static const uint32_t arm[] = {
    [AIR_FADD]=0x1e602800, [AIR_FSUB]=0x1e603800,
    [AIR_FMUL]=0x1e600800, [AIR_FDIV]=0x1e601800,
    [AIR_FNEG]=0x1e614000, [AIR_FABS]=0x1e60c000, [AIR_FSQRT]=0x1e61c000,
    [AIR_I2F]=0x9e620000, [AIR_U2F]=0x9e630000,
    [AIR_F2I]=0x9e780000, [AIR_F2U]=0x9e790000,
    [AIR_BITCAST_I2F]=0x9e670000, [AIR_BITCAST_F2I]=0x9e660000
  };
  static const uint32_t rv[] = {
    [AIR_FADD]=0x02007053, [AIR_FSUB]=0x0a007053,
    [AIR_FMUL]=0x12007053, [AIR_FDIV]=0x1a007053,
    [AIR_FNEG]=0x22001053, [AIR_FABS]=0x22002053, [AIR_FSQRT]=0x5a007053,
    [AIR_I2F]=0xd2207053, [AIR_U2F]=0xd2307053,
    [AIR_F2I]=0xc2201053, [AIR_F2U]=0xc2301053,
    [AIR_BITCAST_I2F]=0xf2000053, [AIR_BITCAST_F2I]=0xe2000053
  };
  if (s->rv && (op == AIR_FNEG || op == AIR_FABS)) b = a;
  if ((unsigned)op >= sizeof arm/sizeof arm[0] ||
      (unsigned)op >= sizeof rv/sizeof rv[0] || !arm[op] || !rv[op]) {
    s->failed=1; return;
  }
  uint32_t arm_op=arm[op], rv_op=rv[op];
  if (single) {
    arm_op &= ~UINT32_C(0x00400000);
    rv_op &= ~UINT32_C(0x02000000);
    if (op==AIR_BITCAST_I2F || op==AIR_BITCAST_F2I)
      arm_op &= ~UINT32_C(0x80000000);
  }
  risc_word(s, s->rv ? rv_r(rv_op, d, a, b) : arm_r(arm_op, d, a, b));
  if (s->rv && single && op==AIR_BITCAST_F2I)
    risc_ext(s,d,d,4,0); /* fmv.x.w sign-extends; AIR returns the low 32 bits. */
}

static inline void risc_fp(AirRiscCode *s, AirOp op, unsigned d, unsigned a, unsigned b) {
  risc_fp_width(s,op,d,a,b,0);
}

/* FP-to-integer conversion to a 32-bit integer register (wN on AArch64 via
 * fcvtzs/fcvtzu wD, sign-extended 32-bit GPR on RV64 via fcvt.{w,wu}.{s,d}). */
static inline void risc_fp_f2i_width(AirRiscCode *s, AirOp op, unsigned d, unsigned a,
                                     int single, int int32) {
  if (!int32) { risc_fp_width(s, op, d, a, 0, single); return; }
  if (s->rv) {
    uint32_t rv_op = (op == AIR_F2I) ? (single ? 0xc0001053u : 0xc2001053u)
                                     : (single ? 0xc0101053u : 0xc2101053u);
    risc_word(s, rv_r(rv_op, d, a, 0));
  } else {
    uint32_t arm_op = (op == AIR_F2I) ? (single ? 0x1e380000u : 0x1e780000u)
                                      : (single ? 0x1e390000u : 0x1e790000u);
    risc_word(s, arm_r(arm_op, d, a, 0));
  }
}

/* Integer-to-FP conversion from a 32-bit integer register (wN on AArch64,
 * sign-extended 32-bit GPR on RV64 via fcvt.{d,s}.{w,wu}). */
static inline void risc_fp_i2f_width(AirRiscCode *s, AirOp op, unsigned d, unsigned a,
                                     int single, int int32) {
  if (!int32) { risc_fp_width(s, op, d, a, 0, single); return; }
  if (s->rv) {
    uint32_t rv_op = (op == AIR_I2F) ? (single ? 0xd0007053u : 0xd2007053u)
                                     : (single ? 0xd0107053u : 0xd2107053u);
    risc_word(s, rv_r(rv_op, d, a, 0));
  } else {
    uint32_t arm_op = (op == AIR_I2F) ? (single ? 0x1e220000u : 0x1e620000u)
                                      : (single ? 0x1e230000u : 0x1e630000u);
    risc_word(s, arm_r(arm_op, d, a, 0));
  }
}

static inline void risc_fconvert(AirRiscCode *s,unsigned dst,unsigned src,int to_single) {
  risc_word(s,s->rv ? rv_r(to_single ? 0x40107053 : 0x42000053,dst,src,0)
                    : arm_r(to_single ? 0x1e624000 : 0x1e22c000,dst,src,0));
}

static inline void risc_fmov(AirRiscCode *s, unsigned dst, unsigned src) {
  if (dst != src)
    risc_word(s, s->rv ? rv_r(0x22000053, dst, src, src)
                       : arm_r(0x1e604000, dst, src, 0));
}

static inline void risc_fcmp(AirRiscCode *s, unsigned d, unsigned a, unsigned b, AirCc cc, int single) {
  if (s->rv) {
    if (cc == AIR_CC_SGT || cc == AIR_CC_SGE) {
      unsigned swap = a; a = b; b = swap;
    }
    unsigned funct = cc <= AIR_CC_NE ? 2 : cc == AIR_CC_SLT || cc == AIR_CC_SGT ? 1 : 0;
    risc_word(s, rv_r((single ? 0xa0000053 : 0xa2000053) | funct << 12, d, a, b));
    if (cc == AIR_CC_NE) risc_word(s, rv_i(0x4013, d, d, 1));
  } else {
    static const unsigned cond[] = {0, 1, 4, 9, 12, 10};
    risc_word(s, arm_r(single ? 0x1e202000 : 0x1e602000, 0, a, b));
    risc_word(s, 0x9a9f07e0 | (cond[cc] ^ 1) << 12 | d);
  }
}

static inline void risc_shift_width(AirRiscCode *s, AirOp op, unsigned d, unsigned a,
                                    unsigned count, int is32) {
  if (is32) {
    count &= 31u;
    if (s->rv) {
      uint32_t opcode = op == AIR_SHL ? 0x101bu : op == AIR_SHR ? 0x501bu : 0x4000501bu;
      risc_word(s, rv_i(opcode, d, a, count));
    } else if (count == 0) {
      risc_mov_w(s, d, a);
    } else if (op == AIR_SHL) {
      risc_word(s, 0x53000000u | ((32u - count) << 16) | ((31u - count) << 10) | (a << 5) | d);
    } else {
      risc_word(s, (op == AIR_SHR ? 0x53007c00u : 0x13007c00u) | (count << 16) | (a << 5) | d);
    }
    return;
  }
  if (s->rv) {
    uint32_t opcode = op == AIR_SHL ? 0x1013 : op == AIR_SHR ? 0x5013 : 0x40005013;
    risc_word(s, rv_i(opcode, d, a, count));
  } else if (op == AIR_SHL) {
    risc_word(s, 0xd3400000 | (64 - count) << 16 | (63 - count) << 10 | a << 5 | d);
  } else {
    risc_word(s, (op == AIR_SHR ? 0xd340fc00 : 0x9340fc00) | count << 16 | a << 5 | d);
  }
}

static inline void risc_shift(AirRiscCode *s, AirOp op, unsigned d, unsigned a, unsigned count) {
  risc_shift_width(s, op, d, a, count, 0);
}

static inline uint32_t rv_branch_cc_taken(unsigned a, unsigned b, AirCc cc, int delta) {
  unsigned funct3;
  switch (cc) {
  case AIR_CC_EQ:  funct3 = 0; break;
  case AIR_CC_NE:  funct3 = 1; break;
  case AIR_CC_SLT: funct3 = 4; break;
  case AIR_CC_SGE: funct3 = 5; break;
  case AIR_CC_SGT: { unsigned t = a; a = b; b = t; funct3 = 4; break; }
  case AIR_CC_SLE: { unsigned t = a; a = b; b = t; funct3 = 5; break; }
  case AIR_CC_ULT: funct3 = 6; break;
  case AIR_CC_UGE: funct3 = 7; break;
  case AIR_CC_UGT: { unsigned t = a; a = b; b = t; funct3 = 6; break; }
  case AIR_CC_ULE: { unsigned t = a; a = b; b = t; funct3 = 7; break; }
  default: funct3 = 1; break;
  }
  return rv_branch_cmp(funct3, a, b, delta);
}

static inline int rv_patch_branch(uint8_t *p, int64_t delta) {
  if ((delta & 1) || delta < -4096 || delta > 4094) return 0;
  uint32_t w = risc_read_word(p);
  risc_write_word(p, (w & 0x01fff07fu) | rv_b_imm(delta));
  return 1;
}

/* Skip n words if (a <cc> b) is FALSE. */
static inline void risc_skip_cmp_width(AirRiscCode *s, unsigned a, unsigned b, AirCc cc,
                                       unsigned n, int is32) {
  unsigned bytes = (n + 1) * 4;
  if (s->rv) {
    unsigned funct3;
    switch (cc) {
    case AIR_CC_EQ:  funct3 = 1; break; /* skip if NE */
    case AIR_CC_NE:  funct3 = 0; break; /* skip if EQ */
    case AIR_CC_SLT: funct3 = 5; break; /* skip if SGE */
    case AIR_CC_SGE: funct3 = 4; break; /* skip if SLT */
    case AIR_CC_SGT: { unsigned t = a; a = b; b = t; funct3 = 5; break; } /* skip if b>=a */
    case AIR_CC_SLE: { unsigned t = a; a = b; b = t; funct3 = 4; break; } /* skip if b<a */
    case AIR_CC_ULT: funct3 = 7; break; /* skip if UGE */
    case AIR_CC_UGE: funct3 = 6; break; /* skip if ULT */
    case AIR_CC_UGT: { unsigned t = a; a = b; b = t; funct3 = 7; break; } /* skip if b>=u a */
    case AIR_CC_ULE: { unsigned t = a; a = b; b = t; funct3 = 6; break; } /* skip if b<u a */
    default: funct3 = 0; break;
    }
    risc_word(s, rv_branch_cmp(funct3, a, b, (int)bytes));
  } else {
    static const unsigned cond[] = {0, 1, 11, 13, 12, 10, 3, 9, 8, 2};
    risc_word(s, arm_r(is32 ? 0x6b000000u : 0xeb000000u, 31, a, b)); /* cmp a, b */
    risc_word(s, 0x54000000 | ((bytes / 4) << 5) | (cond[cc] ^ 1)); /* b.<inv_cc> +bytes */
  }
}

static inline void risc_skip_cmp(AirRiscCode *s, unsigned a, unsigned b, AirCc cc, unsigned n) {
  risc_skip_cmp_width(s, a, b, cc, n, 0);
}

static inline int arm_skip_cmp_imm_width(AirRiscCode *s, unsigned a, uint64_t imm,
                                         AirCc cc, unsigned n, int is32) {
  static const unsigned cond[] = {0, 1, 11, 13, 12, 10, 3, 9, 8, 2};
  if (!arm_cmp_imm_flags_w(s, a, imm, is32)) return 0;
  risc_word(s, 0x54000000 | ((n + 1) << 5) | (cond[cc] ^ 1));
  return 1;
}

static inline int arm_skip_cmp_imm(AirRiscCode *s, unsigned a, uint64_t imm, AirCc cc, unsigned n) {
  return arm_skip_cmp_imm_width(s, a, imm, cc, n, 0);
}

/* Skip a fixed instruction sequence of n words on zero/nonzero. */
static inline void risc_skip_width(AirRiscCode *s, unsigned reg, int nonzero,
                                   unsigned n, int is32) {
  unsigned bytes = (n + 1) * 4;
  if (s->rv) {
    risc_word(s, rv_branch(reg, nonzero, (int)bytes));
  } else {
    risc_word(s, (is32 ? 0x34000000u : 0xb4000000u) |
                 (unsigned)nonzero << 24 | (bytes / 4) << 5 | reg);
  }
}

static inline void risc_skip(AirRiscCode *s, unsigned reg, int nonzero, unsigned n) {
  risc_skip_width(s, reg, nonzero, n, 0);
}

/* TBZ/TBNZ skip one AArch64 word without reading or writing NZCV.
 * The fixed +8 destination is the fallthrough after a long B slot. */
static inline void arm_skip_bit(AirRiscCode *s, unsigned reg, unsigned bit, int nonzero) {
  if (s->rv || reg >= 32 || bit >= 64) { s->failed = 1; return; }
  risc_word(s, (nonzero ? 0x37000000u : 0x36000000u) |
      ((bit & 32u) << 26) | ((bit & 31u) << 19) | (2u << 5) | reg);
}

static inline void arm_tbz_taken(AirRiscCode *s, unsigned reg, unsigned bit, int nonzero) {
  if (s->rv || reg >= 32 || bit >= 64) { s->failed = 1; return; }
  risc_word(s, (nonzero ? 0x37000000u : 0x36000000u) |
      ((bit & 32u) << 26) | ((bit & 31u) << 19) | reg);
}

static inline void arm_cbz_taken(AirRiscCode *s, unsigned reg, int nonzero, int is32) {
  if (s->rv || reg >= 32) { s->failed = 1; return; }
  risc_word(s, (is32 ? 0x34000000u : 0xb4000000u) | ((unsigned)nonzero << 24) | reg);
}

static inline void arm_cmp_branch_taken(AirRiscCode *s, unsigned a, unsigned b,
                                        AirCc cc, int is32) {
  static const unsigned cond[] = {0, 1, 11, 13, 12, 10, 3, 9, 8, 2};
  risc_word(s, arm_r(is32 ? 0x6b000000u : 0xeb000000u, 31, a, b));
  risc_word(s, 0x54000000u | cond[cc]);
}

static inline int arm_cmp_imm_branch_taken(AirRiscCode *s, unsigned a, uint64_t imm,
                                           AirCc cc, int is32) {
  static const unsigned cond[] = {0, 1, 11, 13, 12, 10, 3, 9, 8, 2};
  if (!arm_cmp_imm_flags_w(s, a, imm, is32)) return 0;
  risc_word(s, 0x54000000u | cond[cc]);
  return 1;
}

static inline int arm_patch_branch19(uint8_t *p, int64_t delta) {
  if ((delta & 3) || delta < -(1 << 20) || delta >= (1 << 20)) return 0;
  uint32_t w = risc_read_word(p);
  risc_write_word(p, (w & ~AIR_ARM_BRANCH19_FIELD_MASK) |
                     ((((uint32_t)(delta / 4)) << 5) & AIR_ARM_BRANCH19_FIELD_MASK));
  return 1;
}

static inline int arm_patch_tbz(uint8_t *p, int64_t delta) {
  if ((delta & 3) || delta < -32768 || delta > 32764) return 0;
  uint32_t w = risc_read_word(p);
  risc_write_word(p, (w & ~UINT32_C(0x0007ffe0)) |
                     ((((uint32_t)(delta / 4)) & 0x3fffu) << 5));
  return 1;
}

static inline void arm_stp_pre(AirRiscCode *s, unsigned rt1, unsigned rt2,
                               unsigned base, int64_t off) {
  if (s->rv || rt1 >= 32 || rt2 >= 32 || base >= 32 || (off & 7) ||
      off < -512 || off > 504) { s->failed = 1; return; }
  uint32_t imm7 = (uint32_t)((off / 8) & 0x7fu);
  risc_word(s, 0xa9800000u | (imm7 << 15) | (rt2 << 10) | (base << 5) | rt1);
}

static inline void arm_ldp_post(AirRiscCode *s, unsigned rt1, unsigned rt2,
                                unsigned base, int64_t off) {
  if (s->rv || rt1 >= 32 || rt2 >= 32 || base >= 32 || (off & 7) ||
      off < -512 || off > 504) { s->failed = 1; return; }
  uint32_t imm7 = (uint32_t)((off / 8) & 0x7fu);
  risc_word(s, 0xa8c00000u | (imm7 << 15) | (rt2 << 10) | (base << 5) | rt1);
}

static inline void risc_indirect(AirRiscCode *s, unsigned reg, int call) {
  risc_word(s, s->rv ? rv_i(0x67, call ? 1 : 0, reg, 0)
                     : arm_r(call ? 0xd63f0000 : 0xd61f0000, 0, reg, 0));
}

static inline void risc_relative(AirRiscCode *s, unsigned reg, int jump) {
  if (s->rv) {
    AirRv64Upper upper;
    if (!air_rv64_upper_emit(AIR_RV64_UPPER_AUIPC,reg,0,&upper)) { s->failed=1; return; }
    risc_word(s, upper.word);
    risc_word(s, rv_i(jump ? 0x67 : 0x13, jump ? 0 : reg, reg, 0));
  } else {
    risc_word(s, jump ? 0x14000000 : 0x10000000 | reg);
  }
}

static inline int risc_patch_relative(uint8_t *p, int rv, int64_t delta) {
  uint32_t first = risc_read_word(p);
  if (rv) {
    uint32_t next = risc_read_word(p + 4);
    /* Keep the reserved second word so all recorded offsets stay valid. */
    if ((next & 0xfff) == 0x67 && delta % 2 == 0 &&
        delta >= -(1 << 20) && delta < (1 << 20)) {
      risc_write_word(p, rv_jal_x0(delta));
      risc_write_word(p + 4, 0x13);
      return 1;
    }
    AirRv64PcrelI12 imm;
    if (!air_rv64_pcrel_split_i12(delta,&imm)) return 0;
    risc_write_word(p, first | imm.hi20 << 12);
    risc_write_word(p + 4, next | ((uint32_t)imm.lo12&4095u) << 20);
  } else if (first == 0x14000000 || first == 0x94000000) {
    if (delta % 4 || delta < -(1 << 27) || delta >= (1 << 27)) return 0;
    risc_write_word(p, arm_branch26(first,delta/4));
  } else {
    if (delta < -(1 << 20) || delta >= (1 << 20)) return 0;
    uint32_t imm = (uint32_t)delta & 0x1fffff;
    risc_write_word(p, first | (imm & 3) << 29 | (imm >> 2) << 5);
  }
  return 1;
}

static inline void risc_nop(AirRiscCode *s) {
  risc_word(s, s->rv ? 0x00000013u : 0xd503201fu);
}

static inline void arm_subs32_imm12(AirRiscCode *s, unsigned rd, unsigned rn, uint32_t imm12) {
  if (s->rv || rd >= 32 || rn >= 32 || imm12 >= 4096) { s->failed = 1; return; }
  risc_word(s, 0x71000000u | (imm12 << 10) | (rn << 5) | rd);
}

static inline void arm_b_cond(AirRiscCode *s, unsigned cond, int32_t bytes) {
  if (s->rv || (bytes & 3) || cond >= 16) { s->failed = 1; return; }
  int32_t words = bytes / 4;
  if (words < -(1 << 18) || words >= (1 << 18)) { s->failed = 1; return; }
  risc_word(s, 0x54000000u | (((uint32_t)words & 0x7ffffu) << 5) | cond);
}

static inline void arm_stp_ldp(AirRiscCode *s, int load, unsigned rt1, unsigned rt2,
                               unsigned base, int64_t off) {
  if (s->rv || rt1 >= 32 || rt2 >= 32 || base >= 32 || (off & 7) ||
      off < -512 || off > 504) { s->failed = 1; return; }
  uint32_t op = load ? 0xa9400000u : 0xa9000000u;
  uint32_t imm7 = (uint32_t)((off / 8) & 0x7fu);
  risc_word(s, op | (imm7 << 15) | (rt2 << 10) | (base << 5) | rt1);
}

static inline void arm_qreg_mem(AirRiscCode *s, int load, unsigned vt, unsigned base,
                                int64_t off) {
  if (s->rv || vt >= 32 || base >= 32 || off < 0 || (off & 15) || (off / 16) >= 4096) {
    s->failed = 1;
    return;
  }
  uint32_t op = load ? 0x3dc00000u : 0x3d800000u;
  risc_word(s, op | ((uint32_t)(off / 16) << 10) | (base << 5) | vt);
}
