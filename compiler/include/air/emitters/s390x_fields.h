/* Shared, allocation-optional SystemZ instruction format and byte primitives.
 * Does not include AIR IR, allocation, or scheduling declarations. */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint8_t *bytes;
  unsigned len, cap;
  int failed;
  unsigned rejected_line;
  int fixed;  /* caller-owned byte buffer: encoders may not realloc it */
} AirS390xCode;

static inline unsigned s390x_align16(unsigned bytes) { return (bytes + 15) & ~15u; }

static inline int s390x_reserve(AirS390xCode *s, unsigned extra) {
  if (s->failed) return 0;
  if (s->len + extra <= s->cap) return 1;
  if (s->fixed) { s->failed = 1; return 0; }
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

/* The HolyC assembler also needs a numeric word before its existing
 * big-endian byte write. One field packer serves both byte sinks. */
static inline uint32_t s390x_pack_rre(uint16_t op, unsigned r1, unsigned r2) {
  return ((uint32_t)op << 16) | ((r1 & 15u) << 4) | (r2 & 15u);
}

static inline void s390x_rre(AirS390xCode *s, uint16_t op, unsigned r1, unsigned r2) {
  s390x_emit32(s, s390x_pack_rre(op, r1, r2));
}

/* RRF variants with one live high nibble (R3 or M3). Bits 20–23
 * are zero. The caller validates operand roles and register classes. */
static inline uint32_t s390x_pack_rrf_3(uint16_t op, unsigned r1, unsigned r2, unsigned r3_m3) {
  return ((uint32_t)op << 16) | ((r3_m3 & 15u) << 12) | ((r1 & 15u) << 4) | (r2 & 15u);
}

static inline void s390x_rrf_m(AirS390xCode *s, uint16_t op, unsigned r1, unsigned r2, unsigned m3) {
  s390x_emit32(s, s390x_pack_rrf_3(op, r1, r2, m3));
}

static inline void s390x_ri(AirS390xCode *s, uint8_t op1, unsigned r1, uint8_t op2, int16_t imm) {
  s390x_emit32(s, ((uint32_t)op1 << 24) | ((r1 & 15u) << 20) | ((uint32_t)(op2 & 15u) << 16) |
                      (uint16_t)imm);
}

static inline void s390x_ril(AirS390xCode *s, uint8_t op1, unsigned r1, uint8_t op2, uint32_t imm) {
  uint64_t hi = ((uint64_t)op1 << 40) | ((uint64_t)(r1 & 15u) << 36) | ((uint64_t)(op2 & 15u) << 32);
  s390x_emit48(s, hi | (uint64_t)imm);
}

/* RX's short displacement is an unsigned 12-bit field. As with RXY,
 * the caller chooses addressing registers and validates source operands. */
static inline uint32_t s390x_pack_rx(uint8_t op, unsigned r1, unsigned x2, unsigned b2, uint16_t d) {
  return ((uint32_t)op << 24) | ((r1 & 15u) << 20) | ((x2 & 15u) << 16) |
         ((b2 & 15u) << 12) | ((uint32_t)d & 0x0fffu);
}

static inline void s390x_rx(AirS390xCode *s, uint8_t op, unsigned r1, unsigned x2,
                            unsigned b2, uint16_t disp12) {
  s390x_emit32(s, s390x_pack_rx(op, r1, x2, b2, disp12));
}

/* The low 20 displacement bits are split 12/8 on the wire. The caller
 * owns range checking and the meaning of the index/base fields (including 0).
 * RSY uses the same layout with a register operand in the x2 field. */
static inline uint64_t s390x_pack_rxy(uint8_t op1, uint8_t op2, unsigned r1, unsigned x2,
                                      unsigned b2, uint32_t d) {
  return ((uint64_t)op1 << 40) | ((uint64_t)(r1 & 15u) << 36) |
         ((uint64_t)(x2 & 15u) << 32) | ((uint64_t)(b2 & 15u) << 28) |
         ((uint64_t)(d & 0xfffu) << 16) | ((uint64_t)((d >> 12) & 0xffu) << 8) |
         (uint64_t)op2;
}

static inline void s390x_rxy(AirS390xCode *s, uint8_t op1, uint8_t op2, unsigned r1, unsigned x2,
                             unsigned b2, int32_t disp20) {
  s390x_emit48(s, s390x_pack_rxy(op1, op2, r1, x2, b2, (uint32_t)disp20));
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

static inline void s390x_brc(AirS390xCode *s, unsigned mask, int16_t halfwords) {
  s390x_ri(s, 0xa7u, mask, 0x4u, halfwords);
}

static inline void s390x_brcl(AirS390xCode *s, unsigned mask, int32_t halfwords) {
  s390x_ril(s, 0xc0u, mask, 0x4u, (uint32_t)halfwords);
}

static inline void s390x_larl(AirS390xCode *s, unsigned dst, int32_t halfwords) {
  s390x_ril(s, 0xc0u, dst, 0x0u, (uint32_t)halfwords);
}
