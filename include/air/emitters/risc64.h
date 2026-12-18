/* Scalar instruction encoders for little-endian AArch64 and RV64GC. */
#pragma once
#include "../block_ir.h"

typedef struct {
  uint8_t *bytes;
  unsigned len, cap;
  int failed;
  int rv;
  unsigned rejected_line;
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

static inline uint32_t rv_r(uint32_t op, unsigned d, unsigned a, unsigned b) {
  return op | d << 7 | a << 15 | b << 20;
}

static inline uint32_t rv_i(uint32_t op, unsigned d, unsigned a, int64_t imm) {
  return rv_r(op, d, a, 0) | ((uint32_t)imm & 4095) << 20;
}

static inline uint32_t arm_r(uint32_t op, unsigned d, unsigned a, unsigned b) {
  return op | d | a << 5 | b << 16;
}

static inline unsigned risc_zero(const AirRiscCode *s) { return s->rv ? 0 : 31; }

static inline void risc_mov(AirRiscCode *s, unsigned d, unsigned a) {
  if (d != a)
    risc_word(s, s->rv ? rv_i(0x13, d, a, 0) : arm_r(0xaa000000, d, 31, a));
}

static inline unsigned risc_ctz64(uint64_t x) {
  unsigned n = 0;
  while (n < 64 && !(x & 1u)) { x >>= 1; n++; }
  return n;
}

static inline void risc_imm(AirRiscCode *s, unsigned d, uint64_t val) {
  if (!s->rv) {
    risc_word(s, 0xd2800000 | ((uint32_t)val & 65535) << 5 | d);
    for (unsigned shift = 16; shift < 64; shift += 16) {
      unsigned part = (val >> shift) & 65535;
      if (part) risc_word(s, 0xf2800000 | (shift / 16) << 21 | part << 5 | d);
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
    risc_word(s, 0x37u | (d << 7) | hi);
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

static inline void risc_bin(AirRiscCode *s, AirOp op, unsigned d, unsigned a, unsigned b) {
  static const uint32_t arm[] = {
    [AIR_ADD]=0x8b000000, [AIR_SUB]=0xcb000000, [AIR_MUL]=0x9b007c00, [AIR_UMULHI]=0x9bc07c00,
    [AIR_SDIV]=0x9ac00c00, [AIR_UDIV]=0x9ac00800,
    [AIR_AND]=0x8a000000, [AIR_OR]=0xaa000000, [AIR_XOR]=0xca000000,
    [AIR_SHL]=0x9ac02000, [AIR_SHR]=0x9ac02400, [AIR_SAR]=0x9ac02800
  };
  static const uint32_t rv[] = {
    [AIR_ADD]=0x33, [AIR_SUB]=0x40000033, [AIR_MUL]=0x02000033, [AIR_UMULHI]=0x02003033,
    [AIR_SDIV]=0x02004033, [AIR_UDIV]=0x02005033,
    [AIR_SMOD]=0x02006033, [AIR_UMOD]=0x02007033,
    [AIR_AND]=0x7033, [AIR_OR]=0x6033, [AIR_XOR]=0x4033,
    [AIR_SHL]=0x1033, [AIR_SHR]=0x5033, [AIR_SAR]=0x40005033
  };
  if (!s->rv && (op == AIR_SMOD || op == AIR_UMOD)) {
    /* d is distinct from the two inputs for remainder. */
    risc_bin(s, op == AIR_SMOD ? AIR_SDIV : AIR_UDIV, d, a, b);
    risc_word(s, arm_r(0x9b008000, d, d, b) | a << 10);
  } else {
    unsigned n = s->rv ? sizeof rv/sizeof rv[0] : sizeof arm/sizeof arm[0];
    if ((unsigned)op >= n) { s->failed=1; return; }
    uint32_t encoding = s->rv ? rv[op] : arm[op];
    /* AIR_ADD's RV opcode is 0x33, so zero always indicates a missing entry. */
    if (!encoding) { s->failed=1; return; }
    risc_word(s, s->rv ? rv_r(encoding, d, a, b) : arm_r(encoding, d, a, b));
  }
}

static inline void risc_addr(AirRiscCode *s, unsigned d, unsigned base, int64_t delta,
                             unsigned scratch) {
  if (s->rv && delta >= -2048 && delta < 2048) {
    risc_word(s, rv_i(0x13, d, base, delta));
  } else if (!s->rv && delta > -4096 && delta < 4096) {
    uint32_t op = delta < 0 ? 0xd1000000 : 0x91000000;
    risc_word(s, op | (uint32_t)(delta < 0 ? -delta : delta) << 10 | base << 5 | d);
  } else {
    risc_imm(s, scratch, (uint64_t)delta);
    /* Extended-register ADD permits SP as either base or destination. */
    risc_word(s, s->rv ? rv_r(0x33, d, base, scratch)
                       : arm_r(0x8b206000, d, base, scratch));
  }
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
      uint32_t imm = (uint32_t)off & 4095;
      risc_word(s, rv_r((fp ? 0x27 : 0x23) | w << 12, imm & 31, base, reg) |
                   (imm >> 5) << 25);
    }
  } else {
    uint32_t op = (uint32_t)w << 30 | (fp ? 0x3d000000 : 0x39000000);
    if (load) op |= sign && w < 3 ? 0x00800000 : 0x00400000;
    if (off >= 0 && off % width == 0 && off / width < 4096) {
      risc_word(s, op | (uint32_t)(off / width) << 10 | base << 5 | reg);
    } else if (off >= -256 && off < 256) {
      risc_word(s, (op ^ 0x01000000) | ((uint32_t)off & 511) << 12 | base << 5 | reg);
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


/* Encode a 64-bit AArch64 logical bitmask immediate as (N<<22)|(immr<<16)|(imms<<10).
 * Returns 1 if encodable, 0 otherwise (including 0 and UINT64_MAX). */
static inline int arm_encode_bitmask(uint64_t val, uint32_t *out) {
  if (!val || val == UINT64_MAX) return 0;
  unsigned size = 64;
  while (size > 2) {
    unsigned half = size / 2;
    uint64_t mask = (1ULL << half) - 1;
    if ((val & mask) != ((val >> half) & mask)) break;
    size = half;
    val &= mask;
  }
  uint64_t mask = size == 64 ? UINT64_MAX : ((1ULL << size) - 1);
  unsigned lrot;
  if (!(val & 1u)) {
    lrot = risc_ctz64(val);
  } else {
    unsigned tz0 = risc_ctz64((~val) & mask);
    uint64_t shifted = (val >> tz0) | ((val << (size - tz0)) & mask);
    lrot = (tz0 + risc_ctz64(shifted)) % size;
  }
  uint64_t norm = lrot ? ((val >> lrot) | ((val << (size - lrot)) & mask)) : val;
  if (!norm || (norm & (norm + 1u))) return 0;
  unsigned ones = risc_ctz64(~norm);
  unsigned immr = (size - lrot) % size;
  unsigned nbit = size == 64 ? 1u : 0u;
  unsigned imms = ((~(size * 2u - 1u)) & 0x3fu) | (ones - 1u);
  *out = (nbit << 22) | (immr << 16) | (imms << 10);
  return 1;
}

static inline int arm_imm12_ok(uint64_t imm) {
  return imm < 4096 || ((imm & 0xfff) == 0 && (imm >> 12) < 4096);
}

static inline int arm_cmp_imm_flags(AirRiscCode *s, unsigned a, uint64_t imm) {
  uint32_t insn;
  if (a == 31) return 0;
  if (imm < 4096) {
    insn = 0xf100001f | ((uint32_t)imm << 10) | (a << 5);
  } else if ((imm & 0xfff) == 0 && (imm >> 12) < 4096) {
    insn = 0xf140001f | ((uint32_t)(imm >> 12) << 10) | (a << 5);
  } else {
    return 0;
  }
  risc_word(s, insn);
  return 1;
}

static inline int arm_cmp_imm(AirRiscCode *s, unsigned d, unsigned a, uint64_t imm, AirCc cc) {
  static const unsigned cond[] = {0, 1, 11, 13, 12, 10, 3, 9, 8, 2};
  if (!arm_cmp_imm_flags(s, a, imm)) return 0;
  risc_word(s, 0x9a9f07e0 | (cond[cc] ^ 1) << 12 | d);
  return 1;
}

static inline void risc_icmp(AirRiscCode *s, unsigned d, unsigned a, unsigned b, AirCc cc) {
  if (s->rv) {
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
    risc_word(s, arm_r(0xeb000000, 31, a, b));
    risc_word(s, 0x9a9f07e0 | (cond[cc] ^ 1) << 12 | d);
  }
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

static inline void risc_shift(AirRiscCode *s, AirOp op, unsigned d, unsigned a, unsigned count) {
  if (s->rv) {
    uint32_t opcode = op == AIR_SHL ? 0x1013 : op == AIR_SHR ? 0x5013 : 0x40005013;
    risc_word(s, rv_i(opcode, d, a, count));
  } else if (op == AIR_SHL) {
    risc_word(s, 0xd3400000 | (64 - count) << 16 | (63 - count) << 10 | a << 5 | d);
  } else {
    risc_word(s, (op == AIR_SHR ? 0xd340fc00 : 0x9340fc00) | count << 16 | a << 5 | d);
  }
}

static inline uint32_t rv_branch_cmp(unsigned funct3, unsigned rs1, unsigned rs2, int delta) {
  uint32_t bytes = (uint32_t)delta;
  uint32_t imm = ((bytes >> 12) & 1) << 31 | ((bytes >> 5) & 63) << 25 |
                 ((bytes >> 1) & 15) << 8 | ((bytes >> 11) & 1) << 7;
  return 0x63 | (funct3 << 12) | (rs1 << 15) | (rs2 << 20) | imm;
}

static inline uint32_t rv_branch(unsigned reg, int nonzero, int delta) {
  return rv_branch_cmp((unsigned)nonzero, reg, 0, delta);
}

static inline uint32_t rv_jal_x0(int64_t delta) {
  uint32_t imm = (uint32_t)delta;
  return 0x6f | (imm & 0x100000) << 11 | (imm & 0x7fe) << 20 |
         (imm & 0x800) << 9 | (imm & 0xff000);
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
  uint32_t bytes = (uint32_t)delta;
  uint32_t imm = ((bytes >> 12) & 1) << 31 | ((bytes >> 5) & 63) << 25 |
                 ((bytes >> 1) & 15) << 8 | ((bytes >> 11) & 1) << 7;
  risc_write_word(p, (w & 0x01fff07fu) | imm);
  return 1;
}

/* Skip n words if (a <cc> b) is FALSE. */
static inline void risc_skip_cmp(AirRiscCode *s, unsigned a, unsigned b, AirCc cc, unsigned n) {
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
    risc_word(s, arm_r(0xeb000000, 31, a, b)); /* cmp a, b */
    risc_word(s, 0x54000000 | ((bytes / 4) << 5) | (cond[cc] ^ 1)); /* b.<inv_cc> +bytes */
  }
}

static inline int arm_skip_cmp_imm(AirRiscCode *s, unsigned a, uint64_t imm, AirCc cc, unsigned n) {
  static const unsigned cond[] = {0, 1, 11, 13, 12, 10, 3, 9, 8, 2};
  uint32_t insn;
  if (a == 31) return 0;
  if (imm < 4096) {
    insn = 0xf100001f | ((uint32_t)imm << 10) | (a << 5);
  } else if ((imm & 0xfff) == 0 && (imm >> 12) < 4096) {
    insn = 0xf140001f | ((uint32_t)(imm >> 12) << 10) | (a << 5);
  } else {
    return 0;
  }
  risc_word(s, insn);
  risc_word(s, 0x54000000 | ((n + 1) << 5) | (cond[cc] ^ 1));
  return 1;
}

/* Skip a fixed instruction sequence of n words on zero/nonzero. */
static inline void risc_skip(AirRiscCode *s, unsigned reg, int nonzero, unsigned n) {
  unsigned bytes = (n + 1) * 4;
  if (s->rv) {
    risc_word(s, rv_branch(reg, nonzero, (int)bytes));
  } else {
    risc_word(s, 0xb4000000 | (unsigned)nonzero << 24 | (bytes / 4) << 5 | reg);
  }
}

static inline void risc_indirect(AirRiscCode *s, unsigned reg, int call) {
  risc_word(s, s->rv ? rv_i(0x67, call ? 1 : 0, reg, 0)
                     : arm_r(call ? 0xd63f0000 : 0xd61f0000, 0, reg, 0));
}

static inline void risc_relative(AirRiscCode *s, unsigned reg, int jump) {
  if (s->rv) {
    risc_word(s, 0x17 | reg << 7);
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
    if (delta < INT32_MIN || delta > INT32_MAX - 2048) return 0;
    unsigned lo = (unsigned)delta & 4095;
    uint32_t hi = (uint32_t)delta + 2048;
    risc_write_word(p, first | (hi & 0xfffff000));
    risc_write_word(p + 4, risc_read_word(p + 4) | lo << 20);
  } else if (first == 0x14000000 || first == 0x94000000) {
    if (delta % 4 || delta < -(1 << 27) || delta >= (1 << 27)) return 0;
    risc_write_word(p, first | ((uint32_t)(delta / 4) & 0x3ffffff));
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
