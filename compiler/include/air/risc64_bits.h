/* Typed bit packing shared by AIR codegen, Assemblair and native guest
 * adapters. Callers own opcode/operand selection and range policy. */
#ifndef AIR_RISC64_BITS_H
#define AIR_RISC64_BITS_H
#include <stdint.h>

static inline uint32_t rv_r(uint32_t op, unsigned d, unsigned a, unsigned b) {
  return op | d << 7 | a << 15 | b << 20;
}

static inline uint32_t rv_i(uint32_t op, unsigned d, unsigned a, int64_t imm) {
  return rv_r(op, d, a, 0) | ((uint32_t)imm & 4095) << 20;
}

static inline uint32_t rv_s(uint32_t op, unsigned base, unsigned src, int64_t delta) {
  uint32_t low12=(uint32_t)delta & 4095u;
  return rv_r(op,low12&31u,base,src) | (low12>>5)<<25;
}

static inline uint32_t rv_u(uint32_t op, unsigned d, uint32_t field) {
  return op | d<<7 | (field&0xfffffu)<<12;
}

static inline uint32_t arm_r(uint32_t op, unsigned d, unsigned a, unsigned b) {
  return op | d | a << 5 | b << 16;
}

/* Load/store (register offset). Selection owns the access width, legal
 * extensions, the meaning of register 31 and the byte scale. */
static inline uint32_t arm_reg_offset(uint32_t op, unsigned t, unsigned n, unsigned m,
                                      unsigned option, unsigned scaled) {
  return arm_r(op,t,n,m) | (option & 7u) << 13 | (scaled & 1u) << 12;
}

/* ADD/SUB (immediate) and unsigned-offset loads/stores share this shape.
 * The selected opcode determines whether register 31 is SP or ZR. */
static inline uint32_t arm_i12(uint32_t op, unsigned d, unsigned a, unsigned field) {
  return arm_r(op,d,a,0) | (field & 0xfffu) << 10;
}

/* MOVZ/MOVK wide immediates: callers select the opcode/register width
 * and validate the legal halfword slot for that width. */
static inline uint32_t arm_wide16(uint32_t op, unsigned d, unsigned imm, unsigned halfword) {
  return op | d | ((uint32_t)imm & 0xffffu) << 5 | (halfword & 3u) << 21;
}

/* Signed byte displacement for AArch64 load/store immediate forms. The
 * opcode already carries the addressing mode. Callers own range policy. */
static inline uint32_t arm_i9(uint32_t op, unsigned data, unsigned base, int64_t delta) {
  return arm_r(op,data,base,0) | ((uint32_t)delta & 0x1ffu) << 12;
}

static inline uint32_t rv_b_imm(int64_t delta) {
  uint32_t bytes=(uint32_t)delta;
  return ((bytes >> 12) & 1) << 31 | ((bytes >> 5) & 63) << 25 |
         ((bytes >> 1) & 15) << 8 | ((bytes >> 11) & 1) << 7;
}

static inline uint32_t rv_branch_cmp(unsigned funct3, unsigned rs1, unsigned rs2, int delta) {
  return 0x63u | (funct3 << 12) | (rs1 << 15) | (rs2 << 20) | rv_b_imm(delta);
}

static inline uint32_t rv_branch(unsigned reg, int nonzero, int delta) {
  return rv_branch_cmp((unsigned)nonzero, reg, 0, delta);
}

static inline uint32_t rv_j(uint32_t op, unsigned rd, int64_t delta) {
  uint32_t imm = (uint32_t)delta;
  return op | rd << 7 | (imm & 0x100000) << 11 | (imm & 0x7fe) << 20 |
         (imm & 0x800) << 9 | (imm & 0xff000);
}

static inline uint32_t rv_jal(unsigned rd, int64_t delta) { return rv_j(0x6f,rd,delta); }

static inline uint32_t rv_jal_x0(int64_t delta) { return rv_jal(0,delta); }

/* B/BL take a signed 26-bit field measured in instruction words.
 * Each caller owns byte scaling, alignment/range checks or legacy wrapping. */
#define AIR_ARM_BRANCH26_FIELD_MASK UINT32_C(0x03ffffff)
static inline uint32_t arm_branch26(uint32_t op, int64_t words) {
  return op | ((uint32_t)words & AIR_ARM_BRANCH26_FIELD_MASK);
}

/* Conditional/compare branches put the signed word offset in bits 23:5.
 * Low bits hold the condition or tested register from the caller. */
#define AIR_ARM_BRANCH19_FIELD_MASK UINT32_C(0x00ffffe0)
static inline uint32_t arm_branch19(uint32_t op, unsigned low, int64_t words) {
  return op | (low & 31u) | (((uint32_t)words << 5) & AIR_ARM_BRANCH19_FIELD_MASK);
}

static inline uint32_t arm_scaled_disp(int64_t delta, unsigned width) {
  return (uint32_t)(delta / 4) & ((UINT32_C(1)<<width)-1);
}

/* AArch64 integer shifted-register ALU fields. The selected opcode
 * determines W/X width and whether ROR is valid; register 31 is ZR. */
static inline uint32_t arm_shifted_reg(uint32_t op,unsigned d,unsigned n,unsigned m,
                                       unsigned shift,unsigned amount) {
  return arm_r(op,d,n,m) | (shift & 3u) << 22 | (amount & 63u) << 10;
}

static inline unsigned risc_ctz64(uint64_t x) {
  unsigned n = 0;
  while (n < 64 && !(x & 1u)) { x >>= 1; n++; }
  return n;
}

/* Canonical AArch64 (N<<22)|(immr<<16)|(imms<<10) for a 32/64-bit
 * logical mask. Rejects zero, the width's all-ones value, and high bits
 * outside that width. N is always zero in an accepted W instruction. */
static inline int arm_encode_bitmask_width(uint64_t val, unsigned width, uint32_t *out) {
  if (width != 32 && width != 64) return 0;
  uint64_t word_mask = width == 64 ? UINT64_MAX : UINT32_MAX;
  if (!val || val >= word_mask) return 0;
  unsigned size = width;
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

static inline int arm_encode_bitmask(uint64_t val, uint32_t *out) {
  return arm_encode_bitmask_width(val,64,out);
}

#endif
