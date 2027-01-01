/* x86-64 machine-code byte encoder.
 * Register, REX, ModRM, MOV-immediate, segment-load, atomic RMW/bitstring,
 * SSE2/AVX bitcast, and small memory-builtin encodings adapted from
 * vendor/mir/mir-gen-x86_64.c (aiwn_rex, aiwn_mem_modrm, aiwn_gpr_movi64,
 * aiwn_out_seg_load, aiwn_out_atomic_bit, aiwn_out_atomic_rmw,
 * aiwn_out_memcpy_small, aiwn_out_memset_small, aiwn_out_memcmp_small)
 * at Aiwnios 1ae442151fabef32d3ca43604ecb6470d6da9e23.
 * Upstream MIR dc2c763f1c8bc746102ce87933d866335f9e6c06.
 * See LICENSE.mir in this directory.
 *
 * Pure instruction encoding only: ABI lowering, register allocation, stack
 * layout, and relocation fixups live in x64_layout.h. */
#pragma once
#include "../small_fill.h"
#include "../block_ir.h"
#include "../atomic_rmw.h"

/* One physical GPR/private frame-home equality, current only at end.
 * Unknown byte emission does not advance this witness. The typed encoder
 * may extend it across explicitly non-memory register effects, never by
 * decoding generated code. Existing adjacent-only cache shares this record. */
typedef struct {
  unsigned end;
  int32_t disp;
  uint8_t reg,private_home,extended;
} X64RbpCache;

typedef struct {
  uint8_t *bytes;
  unsigned len;
  unsigned cap;
  int failed;
  unsigned rejected_line;
  int unsupported;
  unsigned value_pos; /* value index being emitted; segments resolve by it */
  uint8_t use_vex_sse; /* emit VEX.128 for scalar/128b FP so AVX2/AVX-512 never hits AVX-SSE penalty */
  X64RbpCache *private_home_cache; /* scoped to opt-in final native emitter */
} X64Stream;

/* Precisely known register-only operation. dst=16 means no GPR write;
 * otherwise a write to either width destroys that physical identity.
 * RSP/RBP writes terminate frame provenance even for another cached GPR. */
static inline void x64_private_home_advance(X64Stream *s,unsigned before,unsigned dst){
  X64RbpCache *c=s->private_home_cache;
  if(c&&c->private_home&&c->end==before&&!s->failed&&s->len>before&&
     dst!=c->reg&&dst!=4u&&dst!=5u){c->end=s->len;c->extended=1;}
}

/*@ predicate x64_stream_storage(X64Stream *s) =
      \valid(s) && s->cap <= AIR_MAX_BYTES &&
      \valid(s->bytes + (0 .. s->cap - 1)) &&
      \separated(s, s->bytes + (0 .. s->cap - 1));

    predicate x64_put_fits(X64Stream *s, integer width) =
      !s->failed && 0 <= width <= 8 && (integer)s->len + width <= s->cap;
*/
/*@ requires x64_stream_storage(s);
    behavior emits:
      assumes x64_put_fits(s, width);
      assigns s->len, s->bytes[s->len .. s->len + width - 1];
      ensures !s->failed;
      ensures s->len == \old(s->len) + width;
    behavior rejects:
      assumes !x64_put_fits(s, width);
      assigns s->failed;
      ensures s->failed == 1;
    complete behaviors;
    disjoint behaviors;
*/
static void x64_put(X64Stream *s, uint64_t bits, unsigned width) {
  unsigned start = s->len;
  if (s->failed || start > s->cap || width > 8 || width > s->cap - start) {
    s->failed = 1;
    return;
  }
  /*@ loop invariant 0 <= i <= width;
      loop assigns i, bits, s->bytes[start .. start+width-1];
      loop variant width - i;
  */
  for (unsigned i = 0; i < width; i++) {
    s->bytes[start + i] = (uint8_t)bits;
    bits >>= 8;
  }
  s->len = start + width;
}

static inline int x64_ensure(X64Stream *s, unsigned need) {
  if (s->failed) return 0;
  if (s->cap >= s->len && s->cap - s->len >= need) return 1;
  unsigned nc = s->cap ? s->cap * 2 : 4096;
  while (nc < s->len + need) {
    if (nc >= AIR_MAX_BYTES) { s->failed = 1; return 0; }
    nc = nc <= AIR_MAX_BYTES / 2 ? nc * 2 : AIR_MAX_BYTES;
  }
  if (nc > AIR_MAX_BYTES) { s->failed = 1; return 0; }
  uint8_t *p = (uint8_t *)realloc(s->bytes, nc);
  if (!p) { s->failed = 1; return 0; }
  s->bytes = p;
  s->cap = nc;
  return 1;
}

/*@ requires r < 16 && x < 16 && b < 16;
    assigns \nothing;
    ensures 0x40 <= \result <= 0x4f;
*/
static inline unsigned x64_rex_w(int w, unsigned r, unsigned x, unsigned b) {
  return 0x40u + (w ? 8u : 0u) + (r / 8u) * 4u + (x / 8u) * 2u + (b / 8u);
}
static inline unsigned x64_rex(unsigned r, unsigned b) {
  return x64_rex_w(1, r, 0, b);
}
static inline void x64_put_rex_opt(X64Stream *s, int w, unsigned r, unsigned x, unsigned b) {
  unsigned rex = x64_rex_w(w, r, x, b);
  if (rex != 0x40u) x64_put(s, rex, 1);
}
/*@ assigns \nothing;
    ensures 0xc0 <= \result <= 0xff;
*/
static inline unsigned x64_modrm(unsigned reg, unsigned rm) {
  return 0xc0u + (reg % 8u) * 8u + (rm % 8u);
}

/* Emit ModRM (+ optional SIB + disp) for [base + disp]. */
static inline void x64_mem_disp(X64Stream *s, unsigned reg, unsigned base, int32_t disp) {
  unsigned r7 = reg & 7u, b7 = base & 7u;
  if (disp == 0 && b7 != 5u) {
    x64_put(s, (r7 << 3) | b7, 1);
    if (b7 == 4u) x64_put(s, 0x24, 1);
  } else if (disp >= -128 && disp <= 127) {
    x64_put(s, 0x40u | (r7 << 3) | b7, 1);
    if (b7 == 4u) x64_put(s, 0x24, 1);
    x64_put(s, (uint8_t)disp, 1);
  } else {
    x64_put(s, 0x80u | (r7 << 3) | b7, 1);
    if (b7 == 4u) x64_put(s, 0x24, 1);
    x64_put(s, (uint32_t)disp, 4);
  }
}

/* Emit ModRM + SIB and optional disp8/disp32 for [base + idx*(1 << scale) + disp]. */
static inline void x64_mem_scaled_disp(X64Stream *s, unsigned reg, unsigned base,
                                       unsigned idx, unsigned scale, int32_t disp) {
  unsigned b7 = base & 7u;
  unsigned mod = !disp && b7 != 5 ? 0u : (disp >= -128 && disp <= 127 ? 1u : 2u);
  x64_put(s, (mod << 6) | ((reg & 7) << 3) | 4u, 1);
  x64_put(s, (scale << 6) | ((idx & 7) << 3) | b7, 1);
  if (mod) x64_put(s, (uint32_t)disp, mod == 1 ? 1 : 4);
}
static inline void x64_mem_scaled(X64Stream *s, unsigned reg, unsigned base,
                                  unsigned idx, unsigned scale) {
  x64_mem_scaled_disp(s, reg, base, idx, scale, 0);
}

static inline void x64_mem_idx(X64Stream *s, unsigned reg, unsigned base, unsigned idx) {
  x64_mem_scaled(s, reg, base, idx, 0);
}

/* ---- GPR register-register & immediate operations ---- */
static inline void x64_rr_width(X64Stream *s, unsigned opcode, unsigned dst,
                                 unsigned src, int wide) {
  if (dst >= 16 || src >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, wide, dst, 0, src);
  x64_put(s, opcode, opcode > 255 ? 2 : 1);
  x64_put(s, x64_modrm(dst, src), 1);
}
static inline void x64_rr(X64Stream *s, unsigned opcode, unsigned dst, unsigned src) {
  x64_rr_width(s, opcode, dst, src, 1);
}
static inline void x64_mov(X64Stream *s, unsigned dst, unsigned src) {
  if (dst != src) x64_rr(s, 0x8b, dst, src);
}
static inline void x64_zero_extend32(X64Stream *s, unsigned reg) {
  if (reg >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, 0, reg, 0, reg);
  x64_put(s, 0x8b, 1);
  x64_put(s, x64_modrm(reg, reg), 1);
}
static inline void x64_zero(X64Stream *s, unsigned dst) {
  if (dst >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, 0, dst, 0, dst);
  x64_put(s, 0x31, 1);
  x64_put(s, x64_modrm(dst, dst), 1);
}
static inline void x64_imm(X64Stream *s, unsigned dst, uint64_t value) {
  if (dst >= 16) { s->failed = 1; return; }
  if (value == 0) {
    x64_zero(s, dst);
  } else if (value <= UINT32_MAX) {
    if (dst >= 8) x64_put(s, 0x41, 1);
    x64_put(s, 0xb8u | (dst & 7u), 1);
    x64_put(s, value, 4);
  } else if ((int64_t)value >= INT32_MIN && (int64_t)value <= INT32_MAX) {
    x64_put(s, x64_rex(0, dst), 1);
    x64_put(s, 0xc7, 1);
    x64_put(s, 0xc0u | (dst & 7u), 1);
    x64_put(s, (uint32_t)(int32_t)(int64_t)value, 4);
  } else {
    x64_put(s, x64_rex(0, dst), 1);
    x64_put(s, 0xb8u | (dst & 7u), 1);
    x64_put(s, value, 8);
  }
}
static inline void x64_alu_imm_width(X64Stream *s, unsigned ext, unsigned dst, int32_t imm, int wide) {
  if (dst >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, wide, 0, 0, dst);
  if (imm >= -128 && imm <= 127) {
    x64_put(s, 0x83, 1);
    x64_put(s, 0xc0u | ((ext & 7u) << 3) | (dst & 7u), 1);
    x64_put(s, (uint8_t)imm, 1);
  } else {
    x64_put(s, 0x81, 1);
    x64_put(s, 0xc0u | ((ext & 7u) << 3) | (dst & 7u), 1);
    x64_put(s, (uint32_t)imm, 4);
  }
}
static inline void x64_alu_imm32(X64Stream *s, unsigned ext, unsigned dst, int32_t imm) {
  x64_alu_imm_width(s, ext, dst, imm, 1);
}
static inline void x64_cmp_rr_width(X64Stream *s, unsigned lhs, unsigned rhs, int wide) {
  unsigned before=s->len;
  /* cmp lhs, rhs (0x39: r/m - r -> rm=lhs, reg=rhs) */
  if (lhs >= 16 || rhs >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, wide, rhs, 0, lhs);
  x64_put(s, 0x39, 1);
  x64_put(s, x64_modrm(rhs, lhs), 1);
  x64_private_home_advance(s,before,16u);
}
static inline void x64_cmp_rr(X64Stream *s, unsigned lhs, unsigned rhs) {
  x64_cmp_rr_width(s, lhs, rhs, 1);
}
static inline void x64_test_rr_width(X64Stream *s, unsigned a, unsigned b, int wide) {
  unsigned before=s->len;
  if (a >= 16 || b >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, wide, b, 0, a);
  x64_put(s, 0x85, 1);
  x64_put(s, x64_modrm(b, a), 1);
  x64_private_home_advance(s,before,16u);
}
static inline void x64_test_rr(X64Stream *s, unsigned a, unsigned b) {
  x64_test_rr_width(s, a, b, 1);
}
static inline void x64_neg_width(X64Stream *s, unsigned dst, int wide) {
  if (dst >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, wide, 0, 0, dst);
  x64_put(s, 0xf7, 1);
  x64_put(s, 0xd8u | (dst & 7u), 1);
}
static inline void x64_neg(X64Stream *s, unsigned dst) {
  x64_neg_width(s, dst, 1);
}
static inline void x64_imul_imm(X64Stream *s, unsigned dst, unsigned src, int32_t imm,
                                 int wide) {
  if (dst >= 16 || src >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, wide, dst, 0, src);
  if (imm >= -128 && imm <= 127) {
    x64_put(s, 0x6b, 1);
    x64_put(s, x64_modrm(dst, src), 1);
    x64_put(s, (uint8_t)imm, 1);
  } else {
    x64_put(s, 0x69, 1);
    x64_put(s, x64_modrm(dst, src), 1);
    x64_put(s, (uint32_t)imm, 4);
  }
}
static inline void x64_not_width(X64Stream *s, unsigned dst, int wide) {
  if (dst >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, wide, 0, 0, dst);
  x64_put(s, 0xf7, 1);
  x64_put(s, 0xd0u | (dst & 7u), 1);
}
static inline void x64_not(X64Stream *s, unsigned dst) {
  x64_not_width(s, dst, 1);
}
static inline void x64_shift_cl_width(X64Stream *s, unsigned ext, unsigned dst, int wide) {
  if (dst >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, wide, 0, 0, dst);
  x64_put(s, 0xd3, 1);
  x64_put(s, 0xc0u | ((ext & 7u) << 3) | (dst & 7u), 1);
}
static inline void x64_shift_cl(X64Stream *s, unsigned ext, unsigned dst) {
  x64_shift_cl_width(s, ext, dst, 1);
}
static inline void x64_ror_imm(X64Stream *s,unsigned dst,unsigned bits,unsigned count) {
  if(dst>=16||(bits!=32&&bits!=64)||!count||count>=bits){s->failed=1;return;}
  if(bits==64)x64_put(s,x64_rex(0,dst),1);
  else if(dst>=8)x64_put(s,0x41,1);
  x64_put(s,0xc1,1);
  x64_put(s,0xc8u|(dst&7u),1);
  x64_put(s,count,1);
}
static inline void x64_shift_imm_width(X64Stream *s, unsigned ext, unsigned dst, uint8_t sh, int wide) {
  if (dst >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, wide, 0, 0, dst);
  x64_put(s, 0xc1, 1);
  x64_put(s, 0xc0u | ((ext & 7u) << 3) | (dst & 7u), 1);
  x64_put(s, sh & 63u, 1);
}
static inline void x64_shift_imm(X64Stream *s, unsigned ext, unsigned dst, uint8_t sh) {
  x64_shift_imm_width(s, ext, dst, sh, 1);
}
static inline void x64_cdq(X64Stream *s) { x64_put(s, 0x99, 1); }
static inline void x64_cqo(X64Stream *s) { x64_put(s, 0x9948, 2); }
static inline void x64_idiv_width(X64Stream *s, unsigned src, int wide) {
  if (src >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, wide, 0, 0, src);
  x64_put(s, 0xf7, 1);
  x64_put(s, 0xf8u | (src & 7u), 1);
}
static inline void x64_idiv(X64Stream *s, unsigned src) {
  x64_idiv_width(s, src, 1);
}
static inline void x64_div_width(X64Stream *s, unsigned src, int wide) {
  if (src >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, wide, 0, 0, src);
  x64_put(s, 0xf7, 1);
  x64_put(s, 0xf0u | (src & 7u), 1);
}
static inline void x64_div(X64Stream *s, unsigned src) {
  x64_div_width(s, src, 1);
}
static inline void x64_mul_wide(X64Stream *s, unsigned src) {
  if (src >= 16) { s->failed = 1; return; }
  x64_put(s, x64_rex(0, src), 1);
  x64_put(s, 0xf7, 1);
  x64_put(s, 0xe0u | (src & 7u), 1);
}
/* MOVZX to r32 already clears the entire upper half of the 64-bit
 * destination. A byte register numbered 4..7 still needs a REX prefix to
 * select SPL/BPL/SIL/DIL instead of AH/CH/DH/BH. */
static inline void x64_movzx_rr(X64Stream *s, unsigned dst, unsigned src, int width) {
  unsigned rex = x64_rex_w(0, dst, 0, src);
  if (rex != 0x40u || (width == 1 && src >= 4u)) x64_put(s, rex, 1);
  x64_put(s, width == 1 ? 0xb60f : 0xb70f, 2);
  x64_put(s, x64_modrm(dst, src), 1);
}
static inline void x64_setcc_byte(X64Stream *s, unsigned cc, unsigned dst) {
  if (dst >= 16) { s->failed = 1; return; }
  if (dst >= 4) x64_put(s, 0x40u | (dst >= 8 ? 1u : 0u), 1);
  x64_put(s, 0x0f, 1);
  x64_put(s, 0x90u | (cc & 15u), 1);
  x64_put(s, 0xc0u | (dst & 7u), 1);
}
static inline void x64_setcc(X64Stream *s, unsigned cc, unsigned dst) {
  x64_setcc_byte(s, cc, dst);
  if (!s->failed) x64_movzx_rr(s, dst, dst, 1);
}
static inline void x64_cmovcc_width(X64Stream *s, unsigned cc, unsigned dst, unsigned src, int wide) {
  if (dst >= 16 || src >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, wide, dst, 0, src);
  x64_put(s, 0x0f, 1);
  x64_put(s, 0x40u | (cc & 15u), 1);
  x64_put(s, x64_modrm(dst, src), 1);
}
static inline void x64_cmovcc(X64Stream *s, unsigned cc, unsigned dst, unsigned src) {
  x64_cmovcc_width(s, cc, dst, src, 1);
}
static inline void x64_ctz(X64Stream *s, unsigned dst, unsigned src,
                           unsigned width, unsigned zero_count) {
  /* BSF is baseline x86-64. Do not use REP (TZCNT) because on a BMI1
     processor it changes which flags describe the input. */
  x64_put_rex_opt(s, width == 8, dst, 0, src);
  x64_put(s, 0xbc0f, 2);
  x64_put(s, x64_modrm(dst, src), 1);
  x64_imm(s, zero_count, width * 8); /* a nonzero MOV, not a flags write */
  x64_cmovcc(s, 4 /* Z */, dst, zero_count);
}
static inline void x64_tzcnt(X64Stream *s,unsigned dst,unsigned src,unsigned bytes){
  if(bytes==2)x64_put(s,0x66,1);
  x64_put(s,0xf3,1);
  x64_put_rex_opt(s,bytes==8,dst,0,src);
  x64_put(s,0xbc0f,2);
  x64_put(s,x64_modrm(dst,src),1);
  if(bytes==2){ /* 16-bit writes do not clear the high bits of the GPR. */
    x64_movzx_rr(s,dst,dst,2);
  }
}
static inline void x64_bmi(X64Stream *s,unsigned dst,unsigned data,unsigned ctl,unsigned mode){
  unsigned op=air_x64_bmi_operation(mode),bytes=air_x64_bmi_width(mode);
  /* VEX.LZ.0F38, register operands only. PDEP/PEXT place data in
     inverted vvvv and the mask in ModRM.r/m, unlike BEXTR/BZHI. */
  unsigned select=op==AIR_BMI_PDEP||op==AIR_BMI_PEXT;
  unsigned v=select?data:ctl,rm=select?ctl:data;
  unsigned pp=op==AIR_BMI_PDEP?3u:op==AIR_BMI_PEXT?2u:0u; /* F2 or F3 */
  x64_put(s,0xc4,1);
  x64_put(s,(dst<8?0x80u:0u)|0x40u|(rm<8?0x20u:0u)|2u,1);
  x64_put(s,(bytes==8?0x80u:0u)|((~v&15u)<<3)|pp,1);
  x64_put(s,op==AIR_BMI_BEXTR?0xf7u:0xf5u,1);
  x64_put(s,x64_modrm(dst,rm),1);
}
static inline void x64_bsr(X64Stream *s, unsigned dst, unsigned src,int wide) {
  x64_put_rex_opt(s, wide, dst, 0, src);
  x64_put(s, 0xbd0f, 2);
  x64_put(s, x64_modrm(dst, src), 1);
}
static inline void x64_crc32(X64Stream *s,unsigned dst,unsigned src,unsigned bytes){
  /* CRC32C: the 16-bit source selects 66, the 64-bit source selects REX.W.
     Byte source GPRs 4..7 are SPL/BPL/SIL/DIL, never AH/CH/DH/BH. */
  if(bytes==2)x64_put(s,0x66,1);
  x64_put(s,0xf2,1);
  unsigned rex=x64_rex_w(bytes==8,dst,0,src);
  if(rex!=0x40||(bytes==1&&src>=4))x64_put(s,rex,1);
  x64_put(s,bytes==1?0xf0380f:0xf1380f,3);
  x64_put(s,x64_modrm(dst,src),1);
}
static inline void x64_sext(X64Stream *s, unsigned dst, unsigned src, int width) {
  if (dst >= 16 || src >= 16) { s->failed = 1; return; }
  if (width == 1) {
    x64_put(s, x64_rex(dst, src), 1);
    x64_put(s, 0xbe0f, 2);
    x64_put(s, x64_modrm(dst, src), 1);
  } else if (width == 2) {
    x64_put(s, x64_rex(dst, src), 1);
    x64_put(s, 0xbf0f, 2);
    x64_put(s, x64_modrm(dst, src), 1);
  } else {
    x64_put(s, x64_rex(dst, src), 1);
    x64_put(s, 0x63, 1);
    x64_put(s, x64_modrm(dst, src), 1);
  }
}
static inline void x64_zext(X64Stream *s, unsigned dst, unsigned src, int width) {
  if (dst >= 16 || src >= 16) { s->failed = 1; return; }
  if (width == 1 || width == 2) {
    x64_movzx_rr(s, dst, src, width);
  } else {
    /* mov r32, r32 zero-extends to 64 bits */
    x64_put_rex_opt(s, 0, dst, 0, src);
    x64_put(s, 0x8b, 1);
    x64_put(s, x64_modrm(dst, src), 1);
  }
}

/* ---- Memory, LEA, Push/Pop, Branches, Calls ---- */
static inline void x64_lea_disp_width(X64Stream *s, unsigned dst, unsigned base, int32_t disp, int wide) {
  unsigned before=s->len;
  if (dst >= 16 || base >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, wide, dst, 0, base);
  x64_put(s, 0x8d, 1);
  x64_mem_disp(s, dst, base, disp);
  x64_private_home_advance(s,before,dst);
}
static inline void x64_lea_disp(X64Stream *s, unsigned dst, unsigned base, int32_t disp) {
  x64_lea_disp_width(s, dst, base, disp, 1);
}
/* LEA dst, [base + index]. The caller excludes index rsp (SIB no-index). */
static inline void x64_lea_sum_width(X64Stream *s, unsigned dst, unsigned base, unsigned index, int wide) {
  unsigned before=s->len;
  if (dst >= 16 || base >= 16 || index >= 16 || index == 4u) {
    s->failed = 1;
    return;
  }
  x64_put_rex_opt(s, wide, dst, index, base);
  x64_put(s, 0x8d, 1);
  x64_mem_idx(s, dst, base, index);
  x64_private_home_advance(s,before,dst);
}
static inline void x64_lea_sum(X64Stream *s, unsigned dst, unsigned base, unsigned index) {
  x64_lea_sum_width(s, dst, base, index, 1);
}
static inline void x64_lea_scaled_disp_width(X64Stream *s, unsigned dst, unsigned base,
                                             unsigned idx, unsigned scale, int32_t disp, int wide) {
  unsigned before=s->len;
  if (dst >= 16 || base >= 16 || idx >= 16 || idx == 4u || scale > 3u) {
    s->failed = 1;
    return;
  }
  x64_put_rex_opt(s, wide, dst, idx, base);
  x64_put(s, 0x8d, 1);
  x64_mem_scaled_disp(s, dst, base, idx, scale, disp);
  x64_private_home_advance(s,before,dst);
}
static inline void x64_lea_scaled_disp(X64Stream *s, unsigned dst, unsigned base,
                                       unsigned idx, unsigned scale, int32_t disp) {
  x64_lea_scaled_disp_width(s, dst, base, idx, scale, disp, 1);
}
/* LEA dst, [idx*(1<<scale) + disp32] (SIB no-base form: mod=00, SIB.base=5). */
static inline void x64_lea_index_disp_width(X64Stream *s, unsigned dst, unsigned idx,
                                            unsigned scale, int32_t disp, int wide) {
  unsigned before=s->len;
  if (dst >= 16 || idx >= 16 || idx == 4u || scale > 3u) {
    s->failed = 1;
    return;
  }
  x64_put_rex_opt(s, wide, dst, idx, 0);
  x64_put(s, 0x8d, 1);
  x64_put(s, ((dst & 7u) << 3) | 4u, 1);
  x64_put(s, (scale << 6) | ((idx & 7u) << 3) | 5u, 1);
  x64_put(s, (uint32_t)disp, 4);
  x64_private_home_advance(s,before,dst);
}
static inline void x64_lea_index_disp(X64Stream *s, unsigned dst, unsigned idx,
                                      unsigned scale, int32_t disp) {
  x64_lea_index_disp_width(s, dst, idx, scale, disp, 1);
}
static inline void x64_mem_alu_scaled_disp(X64Stream *s, unsigned opcode, int wide,
                                           unsigned reg, unsigned base, int idx,
                                           unsigned scale, int32_t disp) {
  if (reg >= 16 || base >= 16 || idx < -1 || idx >= 16 || idx == 4 || scale > 3u) {
    s->failed = 1;
    return;
  }
  x64_put_rex_opt(s, wide, reg, idx < 0 ? 0u : (unsigned)idx, base);
  x64_put(s, (uint8_t)opcode, 1);
  if (idx < 0) x64_mem_disp(s, reg, base, disp);
  else x64_mem_scaled_disp(s, reg, base, (unsigned)idx, scale, disp);
}
static inline void x64_lea_mul_359(X64Stream *s, unsigned dst, unsigned lhs,
                                   unsigned scale, int wide) {
  if (dst >= 16 || lhs >= 16 || (lhs & 7u) == 4u || scale < 1u || scale > 3u) {
    s->failed = 1;
    return;
  }
  x64_put_rex_opt(s, wide, dst, lhs, lhs);
  x64_put(s, 0x8d, 1);
  x64_mem_scaled(s, dst, lhs, lhs, scale);
}
static inline unsigned x64_lea_rip(X64Stream *s, unsigned dst) {
  if (dst >= 16) { s->failed = 1; return 0; }
  x64_put(s, x64_rex(dst, 0), 1);
  x64_put(s, 0x8d, 1);
  x64_put(s, 0x05u | ((dst & 7u) << 3), 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}
/* FLD m80real (DB /5) / FSTP m80real (DB /7). */
static inline void x64_x87_mem(X64Stream *s, unsigned base, int32_t disp, int pop_to_mem) {
  if(base>=16){s->failed=1;return;}
  x64_put_rex_opt(s,0,0,0,base);
  x64_put(s,0xdb,1);
  x64_mem_disp(s,pop_to_mem?7:5,base,disp);
}
static inline void x64_load_mem(X64Stream *s, unsigned dst, unsigned base,
                                int32_t disp, int width, int is_signed) {
  if (dst >= 16 || base >= 16) { s->failed = 1; return; }
  if (width == 1 || width == 2) {
    x64_put_rex_opt(s, is_signed, dst, 0, base);
    x64_put(s, width == 1 ? (is_signed ? 0xbe0f : 0xb60f)
                          : (is_signed ? 0xbf0f : 0xb70f), 2);
    x64_mem_disp(s, dst, base, disp);
  } else if (width == 4) {
    if (is_signed) {
      x64_put(s, x64_rex(dst, base), 1);
      x64_put(s, 0x63, 1);
      x64_mem_disp(s, dst, base, disp);
    } else {
      x64_put_rex_opt(s, 0, dst, 0, base);
      x64_put(s, 0x8b, 1);
      x64_mem_disp(s, dst, base, disp);
    }
  } else {
    x64_put(s, x64_rex(dst, base), 1);
    x64_put(s, 0x8b, 1);
    x64_mem_disp(s, dst, base, disp);
  }
}
static inline void x64_load_scaled_disp(X64Stream *s, unsigned dst, unsigned base,
                                   unsigned idx, unsigned scale, int width, int sign, int32_t disp) {
  if (dst >= 16 || base >= 16 || idx >= 16 || idx == 4 || scale > 3) {
    s->failed = 1; return;
  }
  x64_put_rex_opt(s, (width != 1 && width != 2 && width != 4) || sign, dst, idx, base);
  unsigned op = width == 1 ? (sign ? 0xbe0f : 0xb60f)
              : width == 2 ? (sign ? 0xbf0f : 0xb70f)
              : width == 4 && sign ? 0x63 : 0x8b;
  x64_put(s, op, op > 255 ? 2 : 1);
  x64_mem_scaled_disp(s, dst, base, idx, scale, disp);
}
/* Only when the result's sole observable bits are the low byte. Prefer
 * MOVZX if a byte destination needs an otherwise unnecessary REX prefix:
 * the partial register write then saves no bytes and may add a dependency. */
static inline void x64_load_byte_low(X64Stream *s, unsigned dst, unsigned base, int32_t disp) {
  if (dst >= 16 || base >= 16) { s->failed = 1; return; }
  if (dst >= 4 && dst < 8 && base < 8) { x64_load_mem(s,dst,base,disp,1,0); return; }
  unsigned rex=x64_rex_w(0,dst,0,base);
  if (rex!=0x40u || dst>=4) x64_put(s,rex,1);
  x64_put(s,0x8a,1); x64_mem_disp(s,dst,base,disp);
}
static inline void x64_load_byte_low_scaled(X64Stream *s, unsigned dst, unsigned base,
                                            unsigned idx, unsigned scale, int32_t disp) {
  if (dst>=16 || base>=16 || idx>=16 || idx==4 || scale>3) { s->failed=1; return; }
  if (dst>=4 && dst<8 && base<8 && idx<8) { x64_load_scaled_disp(s,dst,base,idx,scale,1,0,disp); return; }
  unsigned rex=x64_rex_w(0,dst,idx,base);
  if (rex!=0x40u || dst>=4) x64_put(s,rex,1);
  x64_put(s,0x8a,1); x64_mem_scaled_disp(s,dst,base,idx,scale,disp);
}
static inline void x64_store_scaled_disp(X64Stream *s, unsigned base, unsigned idx,
                                    unsigned scale, unsigned src, int width, int32_t disp) {
  if (src >= 16 || base >= 16 || idx >= 16 || idx == 4 || scale > 3) {
    s->failed = 1; return;
  }
  if (width == 2) x64_put(s, 0x66, 1);
  if (width == 1 && (src & 7) >= 4)
    x64_put(s, x64_rex_w(0, src, idx, base), 1); /* SIL/DIL/BPL/SPL */
  else
    x64_put_rex_opt(s, width == 8, src, idx, base);
  x64_put(s, width == 1 ? 0x88 : 0x89, 1);
  x64_mem_scaled_disp(s, src, base, idx, scale, disp);
}
static inline void x64_load_i8_idx(X64Stream *s, unsigned dst, unsigned base, unsigned idx) {
  if (dst >= 16 || base >= 16 || idx >= 16) { s->failed = 1; return; }
  x64_put(s, x64_rex_w(1, dst, idx, base), 1);
  x64_put(s, 0xbe0f, 2);
  x64_mem_idx(s, dst, base, idx);
}
/* 80/81 /7 ib/iw. Never widen the read or truncate a comparison literal. */
static inline void x64_cmp_narrow_mem_imm(X64Stream *s, unsigned base, int32_t disp,
                                          int width, uint64_t imm) {
  if (base >= 16 || (width != 1 && width != 2) ||
      imm > (width == 1 ? UINT8_MAX : UINT16_MAX)) {
    s->failed = 1; return;
  }
  if (width == 2) x64_put(s, 0x66, 1);
  x64_put_rex_opt(s, 0, 0, 0, base);
  x64_put(s, width == 1 ? 0x80 : 0x81, 1);
  x64_mem_disp(s, 7, base, disp);
  x64_put(s, imm, (unsigned)width);
}
/* CMP m8/16/32/64, imm. Uses sign-extended imm8 (0x83 /7) when exact.
 * Never widens the memory access beyond `width` bytes. */
static inline void x64_cmp_mem_imm(X64Stream *s, unsigned base, int idx,
                                   unsigned scale, int32_t disp, int width, uint64_t imm) {
  if (base >= 16 || idx < -1 || idx >= 16 || idx == 4 || scale > 3u ||
      (width != 1 && width != 2 && width != 4 && width != 8)) {
    s->failed = 1; return;
  }
  if (width == 2) x64_put(s, 0x66, 1);
  x64_put_rex_opt(s, width == 8, 0, idx < 0 ? 0u : (unsigned)idx, base);
  int imm8 = 0;
  if (width == 2) {
    int16_t sv = (int16_t)(uint16_t)imm;
    imm8 = (sv >= INT8_MIN && sv <= INT8_MAX);
  } else if (width == 4) {
    int32_t sv = (int32_t)(uint32_t)imm;
    imm8 = (sv >= INT8_MIN && sv <= INT8_MAX);
  } else if (width == 8) {
    int64_t sv = (int64_t)imm;
    if (sv < INT32_MIN || sv > INT32_MAX) { s->failed = 1; return; }
    imm8 = (sv >= INT8_MIN && sv <= INT8_MAX);
  }
  unsigned op = width == 1 ? 0x80u : (imm8 ? 0x83u : 0x81u);
  x64_put(s, op, 1);
  if (idx < 0) x64_mem_disp(s, 7, base, disp);
  else x64_mem_scaled_disp(s, 7, base, (unsigned)idx, scale, disp);
  x64_put(s, imm, (width == 1 || imm8) ? 1u : (width == 2 ? 2u : 4u));
}
/* CMP m{8,16,32,64}, r (mem_lhs=1) or CMP r, m{8,16,32,64} (mem_lhs=0). */
static inline void x64_cmp_mem_reg(X64Stream *s, int width, int mem_lhs,
                                   unsigned reg, unsigned base, int idx,
                                   unsigned scale, int32_t disp) {
  if (reg >= 16 || base >= 16 || idx < -1 || idx >= 16 || idx == 4 || scale > 3u ||
      (width != 1 && width != 2 && width != 4 && width != 8)) {
    s->failed = 1; return;
  }
  unsigned uidx = idx < 0 ? 0u : (unsigned)idx;
  if (width == 1) {
    if (reg >= 4 || base >= 8 || idx >= 8)
      x64_put(s, x64_rex_w(0, reg, uidx, base), 1);
    x64_put(s, mem_lhs ? 0x38u : 0x3au, 1);
  } else {
    if (width == 2) x64_put(s, 0x66, 1);
    x64_put_rex_opt(s, width == 8, reg, uidx, base);
    x64_put(s, mem_lhs ? 0x39u : 0x3bu, 1);
  }
  if (idx < 0) x64_mem_disp(s, reg, base, disp);
  else x64_mem_scaled_disp(s, reg, base, uidx, scale, disp);
}
/* TEST m{8,16,32,64}, imm. Caller must keep width <= original load width. */
static inline void x64_test_mem_imm(X64Stream *s, unsigned base, int idx,
                                    unsigned scale, int32_t disp, int width, uint64_t imm) {
  if (base >= 16 || idx < -1 || idx >= 16 || idx == 4 || scale > 3u ||
      (width != 1 && width != 2 && width != 4 && width != 8)) {
    s->failed = 1; return;
  }
  if (width == 8 && ((int64_t)imm < INT32_MIN || (int64_t)imm > INT32_MAX)) {
    s->failed = 1; return;
  }
  if (width == 2) x64_put(s, 0x66, 1);
  x64_put_rex_opt(s, width == 8, 0, idx < 0 ? 0u : (unsigned)idx, base);
  x64_put(s, width == 1 ? 0xf6u : 0xf7u, 1);
  if (idx < 0) x64_mem_disp(s, 0, base, disp);
  else x64_mem_scaled_disp(s, 0, base, (unsigned)idx, scale, disp);
  x64_put(s, imm, width < 4 ? (unsigned)width : 4u);
}
/* MOV r/m, imm. An index of -1 selects base+disp, including the special
 * rsp/r12 and rbp/r13 cases handled by x64_mem_disp. For a qword the caller
 * must prove that sign extending imm32 reproduces all 64 stored bits. */
static inline void x64_store_mem_imm(X64Stream *s, unsigned base, int idx,
                                     unsigned scale, int32_t disp, int width, uint64_t imm) {
  if (base >= 16 || idx < -1 || idx >= 16 || idx == 4 || scale > 3 ||
      (width != 1 && width != 2 && width != 4 && width != 8)) {
    s->failed = 1; return;
  }
  if (width == 2) x64_put(s, 0x66, 1);
  x64_put_rex_opt(s, width == 8, 0, idx < 0 ? 0u : (unsigned)idx, base);
  x64_put(s, width == 1 ? 0xc6 : 0xc7, 1);
  if (idx < 0) x64_mem_disp(s, 0, base, disp);
  else x64_mem_scaled_disp(s, 0, base, (unsigned)idx, scale, disp);
  x64_put(s, imm, width < 4 ? (unsigned)width : 4u);
}
static inline void x64_store_mem(X64Stream *s, unsigned base, int32_t disp,
                                 unsigned src, int width) {
  if (src >= 16 || base >= 16) { s->failed = 1; return; }
  if (width == 1) {
    if (src >= 4 || base >= 8)
      x64_put(s, x64_rex_w(0, src, 0, base), 1);
    x64_put(s, 0x88, 1);
    x64_mem_disp(s, src, base, disp);
  } else if (width == 2) {
    x64_put(s, 0x66, 1);
    x64_put_rex_opt(s, 0, src, 0, base);
    x64_put(s, 0x89, 1);
    x64_mem_disp(s, src, base, disp);
  } else if (width == 4) {
    x64_put_rex_opt(s, 0, src, 0, base);
    x64_put(s, 0x89, 1);
    x64_mem_disp(s, src, base, disp);
  } else {
    x64_put(s, x64_rex(src, base), 1);
    x64_put(s, 0x89, 1);
    x64_mem_disp(s, src, base, disp);
  }
}
static inline void x64_push(X64Stream *s, unsigned reg) {
  if (reg >= 16) { s->failed = 1; return; }
  if (reg >= 8) x64_put(s, 0x41, 1);
  x64_put(s, 0x50u | (reg & 7u), 1);
}
static inline void x64_pop(X64Stream *s, unsigned reg) {
  if (reg >= 16) { s->failed = 1; return; }
  if (reg >= 8) x64_put(s, 0x41, 1);
  x64_put(s, 0x58u | (reg & 7u), 1);
}
static inline void x64_call_reg(X64Stream *s, unsigned reg) {
  if (reg >= 16) { s->failed = 1; return; }
  if (reg >= 8) x64_put(s, 0x41, 1);
  x64_put(s, 0xff, 1);
  x64_put(s, 0xd0u | (reg & 7u), 1);
}
static inline unsigned x64_call_rel32(X64Stream *s) {
  x64_put(s, 0xe8, 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}
/* JMP r/m64 (FF /4); the long-mode target operand already defaults to
 * 64 bits. Use the same SIB/displacement encoder as indexed loads. */
static inline void x64_jmp_scaled(X64Stream *s, unsigned base, unsigned index,
                                  unsigned scale) {
  if (base >= 16 || index >= 16 || index == 4 || scale > 3) {
    s->failed = 1; return;
  }
  x64_put_rex_opt(s, 0, 4, index, base);
  x64_put(s, 0xff, 1);
  x64_mem_scaled(s, 4, base, index, scale);
}
static inline void x64_jmp_reg(X64Stream *s, unsigned reg) {
  if (reg >= 16) { s->failed = 1; return; }
  if (reg >= 8) x64_put(s, 0x41, 1);
  x64_put(s, 0xff, 1);
  x64_put(s, 0xe0u | (reg & 7u), 1);
}
static inline unsigned x64_jmp_rel32(X64Stream *s) {
  x64_put(s, 0xe9, 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}
static inline unsigned x64_jcc_rel32(X64Stream *s, unsigned cc) {
  x64_put(s, 0x0f, 1);
  x64_put(s, 0x80u | (cc & 15u), 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}
static inline void x64_ud2(X64Stream *s) { x64_put(s, 0x0b0f, 2); }
static inline void x64_ret(X64Stream *s) { x64_put(s, 0xc3, 1); }
static inline void x64_ret_imm16(X64Stream *s, uint16_t bytes) {
  x64_put(s, 0xc2, 1);
  x64_put(s, bytes, 2);
}
static inline void x64_nop(X64Stream *s) { x64_put(s, 0x90, 1); }
static inline void x64_pause(X64Stream *s) { x64_put(s, 0x90f3, 2); }
static inline void x64_mfence(X64Stream *s) { x64_put(s, 0xf0ae0f, 3); }
static inline void x64_endbr64(X64Stream *s) { x64_put(s, 0xfa1e0ff3, 4); }

static inline void x64_jmp_mem(X64Stream *s, unsigned base, int32_t disp) {
  if (base >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, 0, 0, 0, base);
  x64_put(s, 0xff, 1);
  x64_mem_disp(s, 4, base, disp);
}

static inline void x64_call_mem(X64Stream *s, unsigned base, int32_t disp) {
  if (base >= 16) { s->failed = 1; return; }
  x64_put_rex_opt(s, 0, 0, 0, base);
  x64_put(s, 0xff, 1);
  x64_mem_disp(s, 2, base, disp);
}

static inline void x64_alu_mem_imm32(X64Stream *s, unsigned ext, unsigned base,
                                     int32_t disp, int32_t imm, int width) {
  if (base >= 16 || ext >= 8 || (width != 4 && width != 8)) {
    s->failed = 1;
    return;
  }
  x64_put_rex_opt(s, width == 8, 0, 0, base);
  if (imm >= -128 && imm <= 127) {
    x64_put(s, 0x83, 1);
    x64_mem_disp(s, ext, base, disp);
    x64_put(s, (uint8_t)imm, 1);
  } else {
    x64_put(s, 0x81, 1);
    x64_mem_disp(s, ext, base, disp);
    x64_put(s, (uint32_t)imm, 4);
  }
}

/* Single-instruction memory RMW: INC/DEC [base + idx*scale + disp] (width 4 or 8). */
static inline void x64_inc_dec_mem(X64Stream *s, int is_dec, unsigned base, int idx,
                                   unsigned scale, int32_t disp, int width) {
  if (base >= 16 || idx < -1 || idx >= 16 || idx == 4 || scale > 3u ||
      (width != 4 && width != 8)) {
    s->failed = 1;
    return;
  }
  x64_put_rex_opt(s, width == 8, 0, idx < 0 ? 0u : (unsigned)idx, base);
  x64_put(s, 0xff, 1);
  unsigned ext = is_dec ? 1u : 0u;
  if (idx < 0) x64_mem_disp(s, ext, base, disp);
  else x64_mem_scaled_disp(s, ext, base, (unsigned)idx, scale, disp);
}

/* Single-instruction memory RMW: ADD/SUB [base + idx*scale + disp], imm32 (width 4 or 8). */
static inline void x64_alu_mem_imm32_ex(X64Stream *s, unsigned ext, unsigned base, int idx,
                                        unsigned scale, int32_t disp, int32_t imm, int width) {
  if (base >= 16 || idx < -1 || idx >= 16 || idx == 4 || scale > 3u ||
      ext >= 8 || (width != 4 && width != 8)) {
    s->failed = 1;
    return;
  }
  x64_put_rex_opt(s, width == 8, 0, idx < 0 ? 0u : (unsigned)idx, base);
  if (imm >= -128 && imm <= 127) {
    x64_put(s, 0x83, 1);
    if (idx < 0) x64_mem_disp(s, ext, base, disp);
    else x64_mem_scaled_disp(s, ext, base, (unsigned)idx, scale, disp);
    x64_put(s, (uint8_t)imm, 1);
  } else {
    x64_put(s, 0x81, 1);
    if (idx < 0) x64_mem_disp(s, ext, base, disp);
    else x64_mem_scaled_disp(s, ext, base, (unsigned)idx, scale, disp);
    x64_put(s, (uint32_t)imm, 4);
  }
}

/* ---- SSE2 / VEX.128 F64 & F32 operations ----
 * When s->use_vex_sse is set (any AVX/AVX2/AVX-512 function), scalar and 128-bit
 * operations emit VEX.128 encodings so mixing 512-bit EVEX / 256-bit VEX with
 * scalar FP never triggers Intel's ~70-cycle legacy AVX-SSE transition stall. */
static inline void x64_vex128_sib_w(X64Stream *s, unsigned reg, unsigned nds,
                                    unsigned rm, unsigned idx, unsigned pp,
                                    unsigned map, unsigned w) {
  unsigned r = (reg >> 3) & 1u, x = (idx >> 3) & 1u, b = (rm >> 3) & 1u;
  x64_put(s, 0xc4, 1);
  x64_put(s, (uint8_t)(((r ^ 1u) << 7) | ((x ^ 1u) << 6) | ((b ^ 1u) << 5) |
                       (map & 0x1fu)), 1);
  x64_put(s, (uint8_t)(((w & 1u) << 7) | ((~nds & 0xfu) << 3) | (pp & 3u)), 1);
}

static inline void x64_movups_ldst(X64Stream *s, unsigned xmm, unsigned base,
                                   int32_t disp, int store) {
  if (xmm >= 16 || base >= 16) { s->failed = 1; return; }
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, xmm, 0, base, 0, 0, 1, 0);
    x64_put(s, store ? 0x11 : 0x10, 1);
  } else {
    x64_put_rex_opt(s, 0, xmm, 0, base);
    x64_put(s, store ? 0x110f : 0x100f, 2);
  }
  x64_mem_disp(s, xmm, base, disp);
}
static inline void x64_movapd(X64Stream *s, unsigned dst, unsigned src) {
  if (dst >= 16 || src >= 16) { s->failed = 1; return; }
  if (dst == src) return;
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, dst, 0, src, 0, 1, 1, 0);
    x64_put(s, 0x28, 1);
  } else {
    x64_put(s, 0x66, 1);
    x64_put_rex_opt(s, 0, dst, 0, src);
    x64_put(s, 0x280f, 2);
  }
  x64_put(s, x64_modrm(dst, src), 1);
}
static inline void x64_scalar_load(X64Stream *s, unsigned dst, unsigned base, int32_t disp, int single) {
  if (dst >= 16 || base >= 16) { s->failed = 1; return; }
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, dst, 0, base, 0, single ? 2u : 3u, 1, 0);
    x64_put(s, 0x10, 1);
  } else {
    x64_put(s, single ? 0xf3 : 0xf2, 1);
    x64_put_rex_opt(s, 0, dst, 0, base);
    x64_put(s, 0x100f, 2);
  }
  x64_mem_disp(s, dst, base, disp);
}
static inline void x64_scalar_store(X64Stream *s, unsigned base, int32_t disp, unsigned src, int single) {
  if (src >= 16 || base >= 16) { s->failed = 1; return; }
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, src, 0, base, 0, single ? 2u : 3u, 1, 0);
    x64_put(s, 0x11, 1);
  } else {
    x64_put(s, single ? 0xf3 : 0xf2, 1);
    x64_put_rex_opt(s, 0, src, 0, base);
    x64_put(s, 0x110f, 2);
  }
  x64_mem_disp(s, src, base, disp);
}
static inline void x64_scalar_load_scaled_disp(X64Stream *s, unsigned dst, unsigned base,
                                               unsigned idx, unsigned scale, int32_t disp, int single) {
  if (dst >= 16 || base >= 16 || idx >= 16 || idx == 4 || scale > 3) { s->failed = 1; return; }
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, dst, 0, base, idx, single ? 2u : 3u, 1, 0);
    x64_put(s, 0x10, 1);
  } else {
    x64_put(s, single ? 0xf3 : 0xf2, 1);
    x64_put_rex_opt(s, 0, dst, idx, base);
    x64_put(s, 0x100f, 2);
  }
  x64_mem_scaled_disp(s, dst, base, idx, scale, disp);
}
static inline void x64_scalar_store_scaled_disp(X64Stream *s, unsigned base, unsigned idx,
                                                unsigned scale, int32_t disp, unsigned src, int single) {
  if (src >= 16 || base >= 16 || idx >= 16 || idx == 4 || scale > 3) { s->failed = 1; return; }
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, src, 0, base, idx, single ? 2u : 3u, 1, 0);
    x64_put(s, 0x11, 1);
  } else {
    x64_put(s, single ? 0xf3 : 0xf2, 1);
    x64_put_rex_opt(s, 0, src, idx, base);
    x64_put(s, 0x110f, 2);
  }
  x64_mem_scaled_disp(s, src, base, idx, scale, disp);
}
enum { X64_SCALAR_RIP = 16 };
static inline void x64_scalar_op_mem(X64Stream *s, unsigned op, unsigned dst, unsigned lhs,
                                     unsigned base, int index, unsigned scale,
                                     int32_t disp, int single) {
  int rip = base == X64_SCALAR_RIP && index < 0;
  if (rip) base = 5;
  unsigned idx = index < 0 ? 0u : (unsigned)index;
  if (dst >= 16 || lhs >= 16 || base >= 16 || idx >= 16 || idx == 4 || scale > 3) {
    s->failed = 1; return;
  }
  /* UCOMIS has no destination or VEX.vvvv source. The encoded register
   * is the first input, including for the existing swapped LT/LE lowering. */
  int cmp = op == 0x2e;
  if (s->use_vex_sse) {
    unsigned pp = cmp ? (single ? 0u : 1u) : (single ? 2u : 3u);
    x64_vex128_sib_w(s, dst, cmp ? 0 : lhs, base, idx, pp, 1, 0);
  } else {
    if (cmp) {
      if (!single) x64_put(s, 0x66, 1);
    } else {
      x64_movapd(s, dst, lhs);
      x64_put(s, single ? 0xf3 : 0xf2, 1);
    }
    x64_put_rex_opt(s, 0, dst, idx, base);
    x64_put(s, 0x0f, 1);
  }
  x64_put(s, op, 1);
  if (rip) {
    x64_put(s, ((dst & 7u) << 3) | 5u, 1);
    x64_put(s, 0, 4);
  } else if (index < 0) x64_mem_disp(s, dst, base, disp);
  else x64_mem_scaled_disp(s, dst, base, idx, scale, disp);
}
static inline void x64_scalar_binary(X64Stream *s, unsigned op, unsigned dst,
                                     unsigned lhs, unsigned src, int single) {
  if (dst >= 16 || src >= 16 || lhs >= 16) { s->failed = 1; return; }
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, dst, lhs, src, 0, single ? 2u : 3u, 1, 0);
    x64_put(s, op, 1);
  } else {
    /* Legacy SSE requires a destructive destination. The caller must
     * save a distinct RHS that aliases dst before the move. */
    x64_movapd(s, dst, lhs);
    x64_put(s, single ? 0xf3 : 0xf2, 1);
    x64_put_rex_opt(s, 0, dst, 0, src);
    x64_put(s, 0x0f, 1);
    x64_put(s, op, 1);
  }
  x64_put(s, x64_modrm(dst, src), 1);
}
static inline void x64_scalar_op(X64Stream *s, unsigned op, unsigned dst, unsigned src, int single) {
  x64_scalar_binary(s, op, dst, dst, src, single);
}
static inline void x64_movsd_load(X64Stream *s, unsigned dst, unsigned base, int32_t disp) {
  x64_scalar_load(s, dst, base, disp, 0);
}
static inline void x64_movsd_store(X64Stream *s, unsigned base, int32_t disp, unsigned src) {
  x64_scalar_store(s, base, disp, src, 0);
}
static inline void x64_sd_op(X64Stream *s, unsigned op, unsigned dst, unsigned src) {
  x64_scalar_op(s, op, dst, src, 0);
}
static inline void x64_ucomis(X64Stream *s, unsigned a, unsigned b, int single) {
  if (a >= 16 || b >= 16) { s->failed = 1; return; }
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, a, 0, b, 0, single ? 0u : 1u, 1, 0);
    x64_put(s, 0x2e, 1);
  } else {
    if (!single) x64_put(s, 0x66, 1);
    x64_put_rex_opt(s, 0, a, 0, b);
    x64_put(s, 0x2e0f, 2);
  }
  x64_put(s, x64_modrm(a, b), 1);
}
static inline void x64_ps_op(X64Stream *s, unsigned op, unsigned dst, unsigned src) {
  if (dst >= 16 || src >= 16) { s->failed = 1; return; }
  if (s->use_vex_sse) {
    unsigned nds = (op == 0x51 || op == 0x5b || op == 0x2e || op == 0x2f || op == 0x28 || op == 0x5a) ? 0u : dst;
    x64_vex128_sib_w(s, dst, nds, src, 0, 0, 1, 0);
    x64_put(s, op, 1);
  } else {
    x64_put_rex_opt(s, 0, dst, 0, src);
    x64_put(s, 0x0f, 1);
    x64_put(s, op, 1);
  }
  x64_put(s, x64_modrm(dst, src), 1);
}
static inline void x64_pd_op(X64Stream *s, unsigned op, unsigned dst, unsigned src) {
  if (dst >= 16 || src >= 16) { s->failed = 1; return; }
  if (s->use_vex_sse) {
    unsigned nds = (op == 0x51 || op == 0x2e || op == 0x2f || op == 0x28 || op == 0x5a || op == 0x6f) ? 0u : dst;
    x64_vex128_sib_w(s, dst, nds, src, 0, 1, 1, 0);
    x64_put(s, op, 1);
  } else {
    x64_put(s, 0x66, 1);
    x64_put_rex_opt(s, 0, dst, 0, src);
    x64_put(s, 0x0f, 1);
    x64_put(s, op, 1);
  }
  x64_put(s, x64_modrm(dst, src), 1);
}
static inline void x64_ucomisd(X64Stream *s, unsigned a, unsigned b) {
  x64_pd_op(s, 0x2e, a, b);
}
static inline void x64_cvtsi2scalar_width(X64Stream *s, unsigned dst_xmm,
                                          unsigned src_gpr, int single, int wide) {
  if (dst_xmm >= 16 || src_gpr >= 16) { s->failed = 1; return; }
  /* Break false dependency on the prior value of dst_xmm; cvtsi2s[sd] merges
   * into the upper lanes in both legacy SSE and VEX encodings. */
  x64_ps_op(s, 0x57, dst_xmm, dst_xmm);
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, dst_xmm, dst_xmm, src_gpr, 0, single ? 2u : 3u, 1, wide ? 1 : 0);
    x64_put(s, 0x2a, 1);
  } else {
    x64_put(s, single ? 0xf3 : 0xf2, 1);
    x64_put_rex_opt(s, wide, dst_xmm, 0, src_gpr);
    x64_put(s, 0x2a0f, 2);
  }
  x64_put(s, x64_modrm(dst_xmm, src_gpr), 1);
}
static inline void x64_cvtsi2scalar(X64Stream *s, unsigned dst_xmm, unsigned src_gpr, int single) {
  x64_cvtsi2scalar_width(s, dst_xmm, src_gpr, single, 1);
}
static inline void x64_cvtsi2sd(X64Stream *s, unsigned dst_xmm, unsigned src_gpr) {
  x64_cvtsi2scalar(s, dst_xmm, src_gpr, 0);
}
static inline void x64_cvttsd2si(X64Stream *s, unsigned dst_gpr, unsigned src_xmm) {
  if (dst_gpr >= 16 || src_xmm >= 16) { s->failed = 1; return; }
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, dst_gpr, 0, src_xmm, 0, 3, 1, 1);
    x64_put(s, 0x2c, 1);
  } else {
    x64_put(s, 0xf2, 1);
    x64_put(s, x64_rex(dst_gpr, src_xmm), 1);
    x64_put(s, 0x2c0f, 2);
  }
  x64_put(s, x64_modrm(dst_gpr, src_xmm), 1);
}
static inline void x64_movq_i2f(X64Stream *s, unsigned dst_xmm, unsigned src_gpr, int use_avx) {
  if (dst_xmm >= 16 || src_gpr >= 16) { s->failed = 1; return; }
  if (use_avx || s->use_vex_sse) {
    x64_put(s, 0xc4, 1);
    x64_put(s, 0x01u | ((dst_xmm < 8 ? 1u : 0u) << 7) | (1u << 6) | ((src_gpr < 8 ? 1u : 0u) << 5), 1);
    x64_put(s, 0xf9, 1);
    x64_put(s, 0x6e, 1);
  } else {
    x64_put(s, 0x66, 1);
    x64_put(s, x64_rex(dst_xmm, src_gpr), 1);
    x64_put(s, 0x6e0f, 2);
  }
  x64_put(s, x64_modrm(dst_xmm, src_gpr), 1);
}
static inline void x64_movq_f2i(X64Stream *s, unsigned dst_gpr, unsigned src_xmm, int use_avx) {
  if (dst_gpr >= 16 || src_xmm >= 16) { s->failed = 1; return; }
  if (use_avx || s->use_vex_sse) {
    x64_put(s, 0xc4, 1);
    x64_put(s, 0x01u | ((src_xmm < 8 ? 1u : 0u) << 7) | (1u << 6) | ((dst_gpr < 8 ? 1u : 0u) << 5), 1);
    x64_put(s, 0xf9, 1);
    x64_put(s, 0x7e, 1);
  } else {
    x64_put(s, 0x66, 1);
    x64_put(s, x64_rex(src_xmm, dst_gpr), 1);
    x64_put(s, 0x7e0f, 2);
  }
  x64_put(s, x64_modrm(src_xmm, dst_gpr), 1);
}

/* ---- Segment load, Atomic bitop, Atomic RMW, Small Mem builtins ---- */
static inline void x64_seg_load(X64Stream *s, unsigned dst, uint32_t off, int use_fs_prefix) {
  if (dst >= 16) { s->failed = 1; return; }
  x64_put(s, use_fs_prefix ? 0x64 : 0x65, 1);
  x64_put(s, x64_rex(dst, 0), 1);
  x64_put(s, 0x8b, 1);
  x64_put(s, ((dst & 7u) << 3) | 4u, 1);
  x64_put(s, 0x25, 1);
  x64_put(s, off, 4);
}

/* Initial-Exec TLS offset load: movq sym@GOTTPOFF(%rip), %dst.
 * Returns the 4-byte relocation site offset for R_X86_64_GOTTPOFF. */
static inline unsigned x64_mov_gottpoff(X64Stream *s, unsigned dst) {
  if (dst >= 16) { s->failed = 1; return 0; }
  x64_put_rex_opt(s, 1, dst, 0, 0);
  x64_put(s, 0x8b, 1);
  x64_put(s, ((dst & 7u) << 3) | 5u, 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}

/* 1-instruction Local-Exec TLS load: mov %fs:sym@TPOFF, %dst (widths 1/2/4/8).
 * Returns the 4-byte relocation site offset for R_X86_64_TPOFF32. */
static inline unsigned x64_fs_tpoff_load(X64Stream *s, unsigned dst, int width, int is_signed) {
  if (dst >= 16 || (width != 1 && width != 2 && width != 4 && width != 8)) {
    s->failed = 1;
    return 0;
  }
  x64_put(s, 0x64, 1);
  if (width == 8) {
    x64_put_rex_opt(s, 1, dst, 0, 0);
    x64_put(s, 0x8b, 1);
  } else if (width == 4) {
    x64_put_rex_opt(s, is_signed != 0, dst, 0, 0);
    x64_put(s, is_signed ? 0x63 : 0x8b, 1);
  } else if (width == 2) {
    x64_put_rex_opt(s, is_signed != 0, dst, 0, 0);
    x64_put(s, 0x0f, 1);
    x64_put(s, is_signed ? 0xbf : 0xb7, 1);
  } else {
    x64_put_rex_opt(s, is_signed != 0, dst, 0, 0);
    x64_put(s, 0x0f, 1);
    x64_put(s, is_signed ? 0xbe : 0xb6, 1);
  }
  x64_put(s, ((dst & 7u) << 3) | 4u, 1);
  x64_put(s, 0x25, 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}

/* 1-instruction Local-Exec TLS store: mov %src, %fs:sym@TPOFF (widths 1/2/4/8).
 * Returns the 4-byte relocation site offset for R_X86_64_TPOFF32. */
static inline unsigned x64_fs_tpoff_store(X64Stream *s, unsigned src, int width) {
  if (src >= 16 || (width != 1 && width != 2 && width != 4 && width != 8)) {
    s->failed = 1;
    return 0;
  }
  x64_put(s, 0x64, 1);
  if (width == 2) x64_put(s, 0x66, 1);
  if (width == 1 && src >= 4 && src < 8) x64_put(s, 0x40, 1);
  else x64_put_rex_opt(s, width == 8, src, 0, 0);
  x64_put(s, width == 1 ? 0x88 : 0x89, 1);
  x64_put(s, ((src & 7u) << 3) | 4u, 1);
  x64_put(s, 0x25, 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}

static inline void x64_atomic_bit(X64Stream *s, unsigned dst, unsigned addr,
                                  unsigned bit, int op, int locked) {
  if (dst >= 16 || addr >= 16 || bit >= 16) { s->failed = 1; return; }
  unsigned op2 = op == 0 ? 0xa3u : op == 1 ? 0xabu : op == 2 ? 0xb3u : 0xbbu;
  if (locked && op != 0) x64_put(s, 0xf0, 1);
  x64_put(s, x64_rex(bit, addr), 1);
  x64_put(s, 0x0f, 1);
  x64_put(s, op2, 1);
  x64_mem_disp(s, bit, addr, 0);
  x64_setcc(s, 0x2, dst); /* setc + movzx */
}

/* With a memory operand this XCHG is implicitly locked. */
static inline void x64_atomic_exchange(X64Stream *s,unsigned addr,unsigned src,int width) {
  if(addr>=16||src>=16||addr==src){s->failed=1;return;}
  if(width==2)x64_put(s,0x66,1);
  /* A REX byte selects SPL/BPL/SIL/DIL rather than AH/CH/DH/BH. */
  if(width==1 && src>=4 && src<8 && addr<8)x64_put(s,0x40,1);
  else x64_put_rex_opt(s,width==8,src,0,addr);
  x64_put(s,width==1?0x86:0x87,1);
  x64_mem_disp(s,src,addr,0);
}

/* Atomic RMW of width 1/2/4/8. For the logical-op cmpxchg loop the
 * caller supplies scratch1 and scratch2 distinct from addr and rax. */
/* Locked memory-destination ALU operation; no register result or clobber. */
static inline void x64_atomic_rmw_discard(X64Stream *s, unsigned addr,
                                          unsigned val, AirRmwOp op, int width) {
  static const uint8_t bytes[] = {
    [AIR_RMW_ADD] = 0x00, [AIR_RMW_SUB] = 0x28, [AIR_RMW_AND] = 0x20,
    [AIR_RMW_OR] = 0x08, [AIR_RMW_XOR] = 0x30,
  };
  if (addr >= 16 || val >= 16 || !air_rmw_op_valid(op) ||
      (width != 0 && width != 1 && width != 2 && width != 4 && width != 8)) {
    s->failed = 1;
    return;
  }
  x64_put(s, 0xf0, 1);
  if (width == 2) x64_put(s, 0x66, 1);
  if (width == 1 && val >= 4 && val < 8 && addr < 8)
    x64_put(s, 0x40, 1); /* SPL/BPL/SIL/DIL rather than AH/CH/DH/BH. */
  else
    x64_put_rex_opt(s, width == 0 || width == 8, val, 0, addr);
  x64_put(s, bytes[op] + (width != 1), 1);
  x64_mem_disp(s, val, addr, 0);
}

static inline void x64_atomic_rmw(X64Stream *s, unsigned dst, unsigned addr,
                                  unsigned val, unsigned scratch1, unsigned scratch2,
                                  AirRmwOp op, int width) {
  if (dst >= 16 || addr >= 16 || val >= 16 || scratch1 >= 16 || scratch2 >= 16) {
    s->failed = 1;
    return;
  }
  if (width == 0) width = 8;
  int w = width == 8;
  if (op <= AIR_RMW_SUB) {
    x64_mov(s, scratch1, val);
    if (op == AIR_RMW_SUB) {
      if (width == 2) x64_put(s, 0x66, 1);
      if (width == 1 && scratch1 >= 4 && scratch1 < 8) x64_put(s, 0x40, 1);
      else x64_put_rex_opt(s, w, 0, 0, scratch1);
      x64_put(s, width == 1 ? 0xf6 : 0xf7, 1);
      x64_put(s, 0xd8u | (scratch1 & 7u), 1);
    }
    x64_put(s, 0xf0, 1);
    if (width == 2) x64_put(s, 0x66, 1);
    if (width == 1 && scratch1 >= 4 && scratch1 < 8 && addr < 8) x64_put(s, 0x40, 1);
    else x64_put_rex_opt(s, w, scratch1, 0, addr);
    x64_put(s, 0x0f, 1);
    x64_put(s, width == 1 ? 0xc0 : 0xc1, 1);
    x64_mem_disp(s, scratch1, addr, 0);
    x64_mov(s, dst, scratch1);
  } else {
    unsigned logic = (op == AIR_RMW_AND ? 0x20u : op == AIR_RMW_OR ? 0x08u : 0x30u)
                   + (width != 1);
    if (addr == 0 || scratch1 == 0 || scratch2 == 0 || scratch1 == addr ||
        scratch2 == addr || scratch1 == scratch2) {
      s->failed = 1;
      return;
    }
    x64_mov(s, scratch2, val);
    if (addr == 0) {
      /* move addr out of rax? caller guarantees addr != 0 when op >= 2 */
      s->failed = 1;
      return;
    }
    x64_push(s, 0); /* save rax */
    if (width == 2) x64_put(s, 0x66, 1);
    x64_put_rex_opt(s, w, 0, 0, addr);
    x64_put(s, width == 1 ? 0x8a : 0x8b, 1);
    x64_mem_disp(s, 0, addr, 0);
    unsigned loop_start = s->len;
    x64_mov(s, scratch1, 0);
    if (width == 2) x64_put(s, 0x66, 1);
    if (width == 1 && (scratch1 >= 4 || scratch2 >= 4) && scratch1 < 8 && scratch2 < 8)
      x64_put(s, 0x40, 1);
    else
      x64_put_rex_opt(s, w, scratch2, 0, scratch1);
    x64_put(s, logic, 1);
    x64_put(s, x64_modrm(scratch2, scratch1), 1);
    x64_put(s, 0xf0, 1);
    if (width == 2) x64_put(s, 0x66, 1);
    if (width == 1 && scratch1 >= 4 && scratch1 < 8 && addr < 8) x64_put(s, 0x40, 1);
    else x64_put_rex_opt(s, w, scratch1, 0, addr);
    x64_put(s, 0x0f, 1);
    x64_put(s, width == 1 ? 0xb0 : 0xb1, 1);
    x64_mem_disp(s, scratch1, addr, 0);
    x64_put(s, 0x75, 1); /* jne loop_start */
    int rel = (int)loop_start - (int)(s->len + 1);
    x64_put(s, (uint8_t)rel, 1);
    x64_mov(s, scratch1, 0);
    x64_pop(s, 0);
    x64_mov(s, dst, scratch1);
  }
}

static inline void x64_movdqu_ldst(X64Stream *s, unsigned xmm, unsigned base,
                                   int32_t disp, int store) {
  if (xmm >= 16 || base >= 16) { s->failed = 1; return; }
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, xmm, 0, base, 0, 2, 1, 0);
    x64_put(s, store ? 0x7f : 0x6f, 1);
  } else {
    x64_put(s, 0xf3, 1);
    x64_put_rex_opt(s, 0, xmm, 0, base);
    x64_put(s, store ? 0x7f0f : 0x6f0f, 2);
  }
  x64_mem_disp(s, xmm, base, disp);
}
static inline void x64_movaps_ldst(X64Stream *s, unsigned xmm, unsigned base,
                                   int32_t disp, int store) {
  if (xmm >= 16 || base >= 16) { s->failed = 1; return; }
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, xmm, 0, base, 0, 0, 1, 0);
    x64_put(s, store ? 0x29 : 0x28, 1);
  } else {
    x64_put_rex_opt(s, 0, xmm, 0, base);
    x64_put(s, store ? 0x290f : 0x280f, 2);
  }
  x64_mem_disp(s, xmm, base, disp);
}
static inline void x64_movdqu_ldst_scaled_disp(X64Stream *s, unsigned xmm, unsigned base,
                                               unsigned idx, unsigned scale, int32_t disp,
                                               int store) {
  if (xmm >= 16 || base >= 16 || idx >= 16 || idx == 4u || scale > 3u) {
    s->failed = 1; return;
  }
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, xmm, 0, base, idx, 2, 1, 0);
    x64_put(s, store ? 0x7f : 0x6f, 1);
  } else {
    x64_put(s, 0xf3, 1);
    x64_put_rex_opt(s, 0, xmm, idx, base);
    x64_put(s, store ? 0x7f0f : 0x6f0f, 2);
  }
  x64_mem_scaled_disp(s, xmm, base, idx, scale, disp);
}

/* 4-byte (movd) or 8-byte (movq) unaligned load/store between XMM and memory. */
static inline void x64_movdq_small_ldst(X64Stream *s, unsigned xmm, unsigned base,
                                        int32_t disp, unsigned bytes, int store) {
  if (xmm >= 16 || base >= 16 || (bytes != 4 && bytes != 8)) { s->failed = 1; return; }
  if (s->use_vex_sse) {
    if (bytes == 4) {
      x64_vex128_sib_w(s, xmm, 0, base, 0, 1, 1, 0);
      x64_put(s, store ? 0x7e : 0x6e, 1);
    } else {
      x64_vex128_sib_w(s, xmm, 0, base, 0, store ? 1 : 2, 1, 0);
      x64_put(s, store ? 0xd6 : 0x7e, 1);
    }
  } else if (bytes == 4) {
    x64_put(s, 0x66, 1);
    x64_put_rex_opt(s, 0, xmm, 0, base);
    x64_put(s, store ? 0x7e0f : 0x6e0f, 2);
  } else {
    x64_put(s, store ? 0x66 : 0xf3, 1);
    x64_put_rex_opt(s, 0, xmm, 0, base);
    x64_put(s, store ? 0xd60f : 0x7e0f, 2);
  }
  x64_mem_disp(s, xmm, base, disp);
}

/* Packed immediate shift: op=0x71 (word), 0x72 (dword), 0x73 (qword);
 * grp=2 (psrl), 4 (psra), 6 (psll). */
static inline void x64_pshift_imm(X64Stream *s, unsigned op, unsigned grp,
                                  unsigned xmm, unsigned imm) {
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, 0, xmm, xmm, 0, 1, 1, 0);
    x64_put(s, (uint8_t)op, 1);
  } else {
    x64_put(s, 0x66, 1);
    x64_put_rex_opt(s, 0, 0, 0, xmm);
    x64_put(s, 0x0f, 1);
    x64_put(s, (uint8_t)op, 1);
  }
  x64_put(s, (uint8_t)(0xc0u | ((grp & 7u) << 3) | (xmm & 7u)), 1);
  x64_put(s, (uint8_t)imm, 1);
}

/* Three-byte VEX.256 prefix with explicit W bit. dst is ModRM.reg, src1
 * the vvvv operand (pass 0 when unused) and rm the ModRM.rm register or
 * memory base. pp: 0 none, 1 66, 2 F3, 3 F2; map: 1=0F, 2=0F38, 3=0F3A. */
static inline void x64_vex256_map_w(X64Stream *s, unsigned dst, unsigned src1,
                                    unsigned rm, unsigned pp, unsigned map,
                                    unsigned w) {
  unsigned r = (dst >> 3) & 1u, b = (rm >> 3) & 1u;
  x64_put(s, 0xc4, 1);
  x64_put(s, (uint8_t)(((r ^ 1u) << 7) | (1u << 6) | ((b ^ 1u) << 5) |
                      (map & 0x1fu)), 1);
  x64_put(s, (uint8_t)(((w & 1u) << 7) | ((~src1 & 0xfu) << 3) | (1u << 2) |
                      (pp & 3u)), 1);
}

static inline void x64_vex256_map(X64Stream *s, unsigned dst, unsigned src1,
                                  unsigned rm, unsigned pp, unsigned map) {
  x64_vex256_map_w(s, dst, src1, rm, pp, map, 0);
}

static inline void x64_vex256(X64Stream *s, unsigned dst, unsigned src1,
                              unsigned rm, unsigned pp) {
  x64_vex256_map(s, dst, src1, rm, pp, 1);
}

/* Full 256-bit YMM register move (unlike legacy movapd, preserves bits 128..255). */
static inline void x64_vmovapd(X64Stream *s, unsigned dst, unsigned src) {
  if (dst == src) return;
  x64_vex256(s, dst, 0, src, 1);
  x64_put(s, 0x28, 1);
  x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (src & 7u)), 1);
}

/* Three-operand VEX.256 0F38 register operation (e.g. vpcmpeqq, vpmulld, vpbroadcast*). */
static inline void x64_ymm_op38(X64Stream *s, unsigned dst, unsigned src1,
                                unsigned src2, unsigned pp, unsigned opcode) {
  x64_vex256_map(s, dst, src1, src2, pp, 2);
  x64_put(s, (uint8_t)opcode, 1);
  x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (src2 & 7u)), 1);
}

/* Three-operand VEX.256 0F register operation with imm8 (e.g. vcmppd/vcmpps). */
static inline void x64_ymm_op_imm(X64Stream *s, unsigned dst, unsigned src1,
                                  unsigned src2, unsigned pp, unsigned opcode,
                                  unsigned imm8) {
  x64_vex256(s, dst, src1, src2, pp);
  x64_put(s, (uint8_t)opcode, 1);
  x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (src2 & 7u)), 1);
  x64_put(s, (uint8_t)imm8, 1);
}

/* Three-byte SSE opcode in the 0F 38 map: dst = dst OP src. */
static inline void x64_pd_op38(X64Stream *s, unsigned opcode, unsigned dst,
                               unsigned src) {
  x64_put(s, 0x66, 1);
  x64_put_rex_opt(s, 0, dst, 0, src);
  x64_put(s, 0x0f, 1);
  x64_put(s, 0x38, 1);
  x64_put(s, (uint8_t)opcode, 1);
  x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (src & 7u)), 1);
}

static inline void x64_vex256_sib_w(X64Stream *s, unsigned dst, unsigned src1,
                                    unsigned base, unsigned idx, unsigned pp,
                                    unsigned map, unsigned w) {
  unsigned r = (dst >> 3) & 1u, x = (idx >> 3) & 1u, b = (base >> 3) & 1u;
  x64_put(s, 0xc4, 1);
  x64_put(s, (uint8_t)(((r ^ 1u) << 7) | ((x ^ 1u) << 6) | ((b ^ 1u) << 5) |
                      (map & 0x1fu)), 1);
  x64_put(s, (uint8_t)(((w & 1u) << 7) | ((~src1 & 0xfu) << 3) | (1u << 2) |
                      (pp & 3u)), 1);
}

static inline void x64_ymm_load(X64Stream *s, unsigned ymm, unsigned base,
                               int32_t disp) {
  x64_vex256(s, ymm, 0, base, 2); /* vmovdqu ymm, [base+disp] */
  x64_put(s, 0x6f, 1);
  x64_mem_disp(s, ymm, base, disp);
}
static inline void x64_ymm_load_aligned(X64Stream *s, unsigned ymm, unsigned base,
                                       int32_t disp) {
  x64_vex256(s, ymm, 0, base, 0); /* vmovaps ymm, [base+disp] */
  x64_put(s, 0x28, 1);
  x64_mem_disp(s, ymm, base, disp);
}
static inline void x64_ymm_load_scaled_disp(X64Stream *s, unsigned ymm, unsigned base,
                                            unsigned idx, unsigned scale, int32_t disp) {
  if (ymm >= 16 || base >= 16 || idx >= 16 || idx == 4u || scale > 3u) {
    s->failed = 1; return;
  }
  x64_vex256_sib_w(s, ymm, 0, base, idx, 2, 1, 0);
  x64_put(s, 0x6f, 1);
  x64_mem_scaled_disp(s, ymm, base, idx, scale, disp);
}

static inline void x64_ymm_store(X64Stream *s, unsigned ymm, unsigned base,
                                int32_t disp) {
  x64_vex256(s, ymm, 0, base, 2); /* vmovdqu [base+disp], ymm */
  x64_put(s, 0x7f, 1);
  x64_mem_disp(s, ymm, base, disp);
}
static inline void x64_ymm_store_aligned(X64Stream *s, unsigned ymm, unsigned base,
                                        int32_t disp) {
  x64_vex256(s, ymm, 0, base, 0); /* vmovaps [base+disp], ymm */
  x64_put(s, 0x29, 1);
  x64_mem_disp(s, ymm, base, disp);
}
static inline void x64_ymm_store_scaled_disp(X64Stream *s, unsigned ymm, unsigned base,
                                             unsigned idx, unsigned scale, int32_t disp) {
  if (ymm >= 16 || base >= 16 || idx >= 16 || idx == 4u || scale > 3u) {
    s->failed = 1; return;
  }
  x64_vex256_sib_w(s, ymm, 0, base, idx, 2, 1, 0);
  x64_put(s, 0x7f, 1);
  x64_mem_scaled_disp(s, ymm, base, idx, scale, disp);
}

/* Three-operand VEX.256 register operation: dst = src1 OP src2. */
static inline void x64_ymm_op(X64Stream *s, unsigned dst, unsigned src1,
                             unsigned src2, unsigned pp, unsigned opcode) {
  x64_vex256(s, dst, src1, src2, pp);
  x64_put(s, (uint8_t)opcode, 1);
  x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (src2 & 7u)), 1);
}

/* Memory form: dst = src1 OP [base]. */
static inline void x64_ymm_op_mem(X64Stream *s, unsigned dst, unsigned src1,
                                unsigned base, unsigned pp, unsigned opcode) {
  x64_vex256(s, dst, src1, base, pp);
  x64_put(s, (uint8_t)opcode, 1);
  x64_mem_disp(s, dst, base, 0);
}

/* ---- 512-bit AVX-512F EVEX ZMM emitters (pure AVX-512F, zmm0..zmm15) ----
 * Using EVEX mod=10 (unscaled disp32) for nonzero displacements avoids tuple-
 * size disp8*N scaling subtleties across load/store/broadcast instructions. */
static inline void x64_evex512(X64Stream *s, unsigned reg, unsigned nds,
                               unsigned rm, unsigned pp, unsigned map,
                               unsigned w) {
  unsigned r = (reg >> 3) & 1u, b = (rm >> 3) & 1u;
  x64_put(s, 0x62, 1);
  x64_put(s, (uint8_t)(((r ^ 1u) << 7) | (1u << 6) | ((b ^ 1u) << 5) |
                       (1u << 4) | (map & 3u)), 1);
  x64_put(s, (uint8_t)(((w & 1u) << 7) | ((~nds & 0xfu) << 3) | (1u << 2) |
                       (pp & 3u)), 1);
  x64_put(s, 0x48, 1); /* z=0, L'L=10 (512-bit), b=0, V'=1, aaa=000 */
}

static inline void x64_evex_mem_disp(X64Stream *s, unsigned reg, unsigned base,
                                     int32_t disp) {
  unsigned r = reg & 7u, b = base & 7u;
  if (disp == 0 && b != 5u) {
    x64_put(s, (uint8_t)((r << 3) | b), 1);
    if (b == 4u) x64_put(s, 0x24, 1);
  } else {
    x64_put(s, (uint8_t)(0x80u | (r << 3) | b), 1);
    if (b == 4u) x64_put(s, 0x24, 1);
    x64_put(s, (uint32_t)disp, 4);
  }
}

static inline void x64_vmovapd_zmm(X64Stream *s, unsigned dst, unsigned src) {
  if (dst == src) return;
  x64_evex512(s, dst, 0, src, 1, 1, 1); /* vmovapd zmm, zmm */
  x64_put(s, 0x28, 1);
  x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (src & 7u)), 1);
}

static inline void x64_zmm_load(X64Stream *s, unsigned zmm, unsigned base,
                                int32_t disp) {
  x64_evex512(s, zmm, 0, base, 1, 1, 1); /* vmovupd zmm, [base+disp] */
  x64_put(s, 0x10, 1);
  x64_evex_mem_disp(s, zmm, base, disp);
}

static inline void x64_zmm_store(X64Stream *s, unsigned zmm, unsigned base,
                                 int32_t disp) {
  x64_evex512(s, zmm, 0, base, 1, 1, 1); /* vmovupd [base+disp], zmm */
  x64_put(s, 0x11, 1);
  x64_evex_mem_disp(s, zmm, base, disp);
}

static inline void x64_zmm_op(X64Stream *s, unsigned dst, unsigned src1,
                              unsigned src2, unsigned pp, unsigned map,
                              unsigned w, unsigned opcode) {
  x64_evex512(s, dst, src1, src2, pp, map, w);
  x64_put(s, (uint8_t)opcode, 1);
  x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (src2 & 7u)), 1);
}

static inline void x64_zmm_op_imm(X64Stream *s, unsigned dst, unsigned src1,
                                  unsigned src2, unsigned pp, unsigned map,
                                  unsigned w, unsigned opcode, unsigned imm8) {
  x64_evex512(s, dst, src1, src2, pp, map, w);
  x64_put(s, (uint8_t)opcode, 1);
  x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (src2 & 7u)), 1);
  x64_put(s, (uint8_t)imm8, 1);
}

/* Pure AVX-512F kmovw r32, k1 (zero-extends 16-bit mask into 64-bit GPR). */
static inline void x64_kmovw_r_k1(X64Stream *s, unsigned dst_gpr) {
  unsigned r = (dst_gpr >> 3) & 1u;
  x64_put(s, 0xc4, 1);
  x64_put(s, (uint8_t)(((r ^ 1u) << 7) | (1u << 6) | (1u << 5) | 1u), 1);
  x64_put(s, 0x78, 1);
  x64_put(s, 0x93, 1);
  x64_put(s, (uint8_t)(0xc0u | ((dst_gpr & 7u) << 3) | 1u), 1);
}

/* PSRA(D) with an immediate; the group opcode lives in ModRM.reg. */
static inline void x64_psrad_imm(X64Stream *s, unsigned xmm, unsigned imm) {
  x64_put(s, 0x66, 1);
  x64_put_rex_opt(s, 0, 0, 0, xmm);
  x64_put(s, 0x0f, 1);
  x64_put(s, 0x72, 1);
  x64_put(s, (uint8_t)(0xc0u | (4u << 3) | (xmm & 7u)), 1);
  x64_put(s, (uint8_t)imm, 1);
}

/* Legacy SSE / VEX.128 packed-single op with imm8 (e.g. shufps 0xC6). */
static inline void x64_ps_op_imm(X64Stream *s, unsigned opcode, unsigned dst,
                                 unsigned src, unsigned imm) {
  if (s->use_vex_sse) {
    x64_vex128_sib_w(s, dst, dst, src, 0, 0, 1, 0);
    x64_put(s, (uint8_t)opcode, 1);
  } else {
    x64_put_rex_opt(s, 0, dst, 0, src);
    x64_put(s, 0x0f, 1);
    x64_put(s, (uint8_t)opcode, 1);
  }
  x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (src & 7u)), 1);
  x64_put(s, (uint8_t)imm, 1);
}

/* Legacy SSE / VEX.128 op with an 8-bit immediate: dst = src OP imm. */
static inline void x64_pd_op_imm(X64Stream *s, unsigned opcode, unsigned dst,
                                unsigned src, unsigned imm) {
  if (s->use_vex_sse) {
    unsigned nds = (opcode == 0x70) ? 0u : dst;
    x64_vex128_sib_w(s, dst, nds, src, 0, 1, 1, 0);
    x64_put(s, (uint8_t)opcode, 1);
  } else {
    x64_put(s, 0x66, 1);
    x64_put_rex_opt(s, 0, dst, 0, src);
    x64_put(s, 0x0f, 1);
    x64_put(s, (uint8_t)opcode, 1);
  }
  x64_put(s, (uint8_t)(0xc0u | ((dst & 7u) << 3) | (src & 7u)), 1);
  x64_put(s, (uint8_t)imm, 1);
}

/* Legacy SSE memory form: xmm = xmm OP [base]. */
static inline void x64_pd_op_mem(X64Stream *s, unsigned opcode, unsigned xmm,
                               unsigned base, int32_t disp) {
  x64_put(s, 0x66, 1);
  x64_put_rex_opt(s, 0, xmm, 0, base);
  x64_put(s, 0x0f, 1);
  x64_put(s, (uint8_t)opcode, 1);
  x64_mem_disp(s, xmm, base, disp);
}

static inline void x64_copy_run_disp(X64Stream *s, unsigned dst, int32_t dst_disp,
                                     unsigned src, int32_t src_disp,
                                     unsigned tmp, unsigned xmm, size_t size,
                                     int backward, int use_sse) {
  int32_t off = backward ? (int32_t)size : 0;
  int32_t rem = (int32_t)size;
  while (use_sse && rem >= 16) {
    if (backward) off -= 16;
    x64_movdqu_ldst(s, xmm, src, src_disp + off, 0);
    x64_movdqu_ldst(s, xmm, dst, dst_disp + off, 1);
    if (!backward) off += 16;
    rem -= 16;
  }
  for (int w = 8; w >= 1; w >>= 1) {
    while (rem >= w) {
      if (backward) off -= w;
      x64_load_mem(s, tmp, src, src_disp + off, w, 0);
      x64_store_mem(s, dst, dst_disp + off, tmp, w);
      if (!backward) off += w;
      rem -= w;
    }
  }
}

static inline void x64_copy_run(X64Stream *s, unsigned dst, unsigned src,
                                unsigned tmp, unsigned xmm, size_t size, int backward,int use_sse) {
  x64_copy_run_disp(s, dst, 0, src, 0, tmp, xmm, size, backward, use_sse);
}

static inline void x64_memcpy_small_disp(X64Stream *s, unsigned dst, int32_t dst_disp,
                                         unsigned src, int32_t src_disp,
                                         unsigned tmp, unsigned xmm, unsigned xmm2,
                                         size_t size, int use_sse) {
  /* A single chunk loads every source byte before its only store. Even
   * overlapping and identical addresses need no direction check. */
  if (size == 1 || size == 2 || size == 4 || size == 8 || (size == 16 && use_sse)) {
    x64_copy_run_disp(s, dst, dst_disp, src, src_disp, tmp, xmm, size, 0, use_sse);
    return;
  }
  /* Two overlapping 16-byte chunks cover 17..32 bytes. Every load precedes
   * every store, so the copy stays correct for any source/destination
   * overlap (memmove semantics) with no direction branch: the second store
   * supplies the final value for the overlap. */
  if (use_sse && size > 16 && size <= 32) {
    int32_t tail = (int32_t)size - 16;
    x64_movdqu_ldst(s, xmm, src, src_disp + tail, 0);
    x64_movdqu_ldst(s, xmm2, src, src_disp, 0);
    x64_movdqu_ldst(s, xmm2, dst, dst_disp, 1);
    x64_movdqu_ldst(s, xmm, dst, dst_disp + tail, 1);
    return;
  }
  if (dst_disp || src_disp) { s->failed = 1; return; }
  x64_cmp_rr(s, dst, src);
  unsigned jbe_site = x64_jcc_rel32(s, 0x6); /* jbe fwd */
  x64_copy_run(s, dst, src, tmp, xmm, size, 1,use_sse);
  unsigned jmp_site = x64_jmp_rel32(s);
  unsigned fwd_pc = s->len;
  uint32_t d1 = fwd_pc - (jbe_site + 4);
  if (!s->failed && jbe_site + 4 <= s->len) memcpy(s->bytes + jbe_site, &d1, 4);
  x64_copy_run(s, dst, src, tmp, xmm, size, 0,use_sse);
  unsigned end_pc = s->len;
  uint32_t d2 = end_pc - (jmp_site + 4);
  if (!s->failed && jmp_site + 4 <= s->len) memcpy(s->bytes + jmp_site, &d2, 4);
}

static inline void x64_memcpy_small(X64Stream *s, unsigned dst, unsigned src,
                                    unsigned tmp, unsigned xmm, unsigned xmm2,
                                    size_t size,int use_sse) {
  x64_memcpy_small_disp(s, dst, 0, src, 0, tmp, xmm, xmm2, size, use_sse);
}

static inline void x64_memset_small_disp(X64Stream *s, unsigned dst, int32_t dst_disp,
                                         unsigned tmp, unsigned xmm, size_t size,
                                         unsigned byte, int use_sse) {
  uint64_t magic = air_small_fill_word(byte);
  int32_t off = dst_disp, rem = (int32_t)size;
  const int vectors = use_sse && rem >= 16;
  /* Zero and all-ones vectors need no GPR broadcast. Only materialize
   * the scalar word if no vector is emitted or a scalar tail uses it. */
  const int uniform = !magic || magic == UINT64_MAX;
  if (!vectors || !uniform || (rem & 15)) x64_imm(s, tmp, magic);
  if (vectors) {
    if (uniform) {
      /* Comparing each dword with itself makes all 128 bits one. */
      x64_pd_op(s, magic ? 0x76 : 0xef, xmm, xmm); /* pcmpeqd or pxor */
    } else {
      x64_movq_i2f(s, xmm, tmp, 0);
      x64_pd_op(s, 0x6c, xmm, xmm); /* punpcklqdq xmm, xmm */
    }
    while (rem >= 16) {
      x64_movdqu_ldst(s, xmm, dst, off, 1);
      off += 16;
      rem -= 16;
    }
  }
  while (rem > 0) {
    int w = (int)air_small_fill_scalar_chunk((unsigned)rem);
    x64_store_mem(s, dst, off, tmp, w);
    off += w;
    rem -= w;
  }
}

static inline void x64_memset_small(X64Stream *s, unsigned dst, unsigned tmp,
                                    unsigned xmm, size_t size, unsigned byte,int use_sse) {
  x64_memset_small_disp(s, dst, 0, tmp, xmm, size, byte, use_sse);
}

/* VEX.NDS.256 encodings; src1=0 gives encoded vvvv=1111 for
 * two-operand instructions. This path requires explicit target AVX2. */
static inline void x64_vex_ymm(X64Stream *s, unsigned map, unsigned pp,
                               unsigned reg, unsigned src1, unsigned rm) {
  x64_put(s,0xc4,1);
  x64_put(s, (reg < 8 ? 0x80 : 0) | 0x40 | (rm < 8 ? 0x20 : 0) | map,1);
  x64_put(s, ((~src1 & 15u) << 3) | 4u | pp,1);
}
/* VFMADD213SS/SD xmmDst, xmmMul, xmmAdd/m32/m64. A negative add
 * register selects the rbp-based scalar stack home. */
static inline void x64_fmadd213(X64Stream *s, unsigned dst, unsigned mul,
                               int add, int32_t disp, int is_f32) {
  unsigned rm = add < 0 ? 5u : (unsigned)add;
  x64_put(s, 0xc4, 1);
  x64_put(s, (dst < 8 ? 0x80 : 0) | 0x40 | (rm < 8 ? 0x20 : 0) | 2, 1);
  x64_put(s, (is_f32 ? 0 : 0x80) | ((~mul & 15u) << 3) | 1, 1);
  x64_put(s, 0xa9, 1);
  if (add < 0) x64_mem_disp(s, dst, rm, disp);
  else x64_put(s, x64_modrm(dst, rm), 1);
}
/* VFMADD231PS/PD xmmAddDst, xmmMul, m128. L=0 selects 128 bits.
 * The memory operand is independent of the legacy aligned move rules. */
static inline void x64_fmadd231_mem128(X64Stream *s, unsigned dst, unsigned mul,
                                      unsigned base, int is_f32) {
  x64_put(s,0xc4,1);
  x64_put(s,(dst<8?0x80:0)|0x40|(base<8?0x20:0)|2,1);
  x64_put(s,(is_f32?0:0x80)|((~mul&15u)<<3)|1,1);
  x64_put(s,0xb8,1);
  x64_mem_disp(s,dst,base,0);
}
/* VFMADD231PS/PD ymmAddDst, ymmMul, m256. L=1 selects 256 bits (AVX2+FMA3). */
static inline void x64_fmadd231_mem256(X64Stream *s, unsigned dst, unsigned mul,
                                      unsigned base, int is_f32) {
  x64_put(s,0xc4,1);
  x64_put(s,(dst<8?0x80:0)|0x40|(base<8?0x20:0)|2,1);
  x64_put(s,(is_f32?0:0x80)|((~mul&15u)<<3)|5,1);
  x64_put(s,0xb8,1);
  x64_mem_disp(s,dst,base,0);
}
static inline void x64_memcmp_avx2(X64Stream *s, unsigned out, unsigned lhs,
                                   unsigned rhs, unsigned acc, unsigned tmp, unsigned size) {
  for (unsigned j=0; j*32<size; j++) {
    unsigned off = air_cmp_chunk(j,size,32), r = j ? tmp : acc;
    x64_vex_ymm(s,1,2,r,0,lhs); x64_put(s,0x6f,1); x64_mem_disp(s,r,lhs,off); /* vmovdqu */
    x64_vex_ymm(s,1,1,r,r,rhs); x64_put(s,0xef,1); x64_mem_disp(s,r,rhs,off); /* vpxor */
    if (j) {
      x64_vex_ymm(s,1,1,acc,acc,r); x64_put(s,0xeb,1); x64_put(s,x64_modrm(acc,r),1);
    }
  }
  x64_vex_ymm(s,2,1,acc,0,acc); x64_put(s,0x17,1); x64_put(s,x64_modrm(acc,acc),1); /* vptest */
  x64_setcc(s,5,out);
  x64_put(s,0x77f8c5,3); /* vzeroupper: only scalar XMM values can live across this op. */
}

/* Patch a rel32 site once its target is known. */
static inline void x64_patch_jump(X64Stream *s, unsigned site, unsigned target) {
  uint32_t delta = target - (site + 4);
  if (!s->failed && site + 4 <= s->len) memcpy(s->bytes + site, &delta, 4);
}

/* TZCNT encoding; on CPUs without BMI1 the F3 prefix is ignored and BSF
 * runs, which is exact for a nonzero input (both loops only use it on a
 * nonzero mask). */
static inline void x64_tzcnt64(X64Stream *s, unsigned dst, unsigned src) {
  if (dst >= 16 || src >= 16) { s->failed = 1; return; }
  x64_put(s, 0xf3, 1);
  x64_put(s, x64_rex(dst, src), 1);
  x64_put(s, 0xbc0f, 2);
  x64_put(s, x64_modrm(dst, src), 1);
}

/* Hardware 64-bit POPCNT (F3 REX.W 0F B8 /r). */
static inline void x64_popcnt64(X64Stream *s, unsigned dst, unsigned src) {
  if (dst >= 16 || src >= 16) { s->failed = 1; return; }
  x64_put(s, 0xf3, 1);
  x64_put(s, x64_rex(dst, src), 1);
  x64_put(s, 0xb80f, 2);
  x64_put(s, x64_modrm(dst, src), 1);
}

/* Branchless 64-bit SWAR popcount fallback for pre-Nehalem x86-64.
 * dst, t1, t2 must be distinct; src may alias dst. */
static inline void x64_popcnt64_swar(X64Stream *s, unsigned dst, unsigned src,
                                     unsigned t1, unsigned t2) {
  x64_mov(s, dst, src);
  x64_mov(s, t1, dst);
  x64_shift_imm(s, 5, t1, 1);
  x64_imm(s, t2, UINT64_C(0x5555555555555555));
  x64_rr(s, 0x23, t1, t2);
  x64_rr(s, 0x2b, dst, t1);
  x64_mov(s, t1, dst);
  x64_shift_imm(s, 5, t1, 2);
  x64_imm(s, t2, UINT64_C(0x3333333333333333));
  x64_rr(s, 0x23, dst, t2);
  x64_rr(s, 0x23, t1, t2);
  x64_rr(s, 0x03, dst, t1);
  x64_mov(s, t1, dst);
  x64_shift_imm(s, 5, t1, 4);
  x64_rr(s, 0x03, dst, t1);
  x64_imm(s, t2, UINT64_C(0x0f0f0f0f0f0f0f0f));
  x64_rr(s, 0x23, dst, t2);
  x64_imm(s, t1, UINT64_C(0x0101010101010101));
  x64_put(s, x64_rex(dst, t1), 1);
  x64_put(s, 0xaf0f, 2);
  x64_put(s, x64_modrm(dst, t1), 1);
  x64_shift_imm(s, 5, dst, 56);
}

/* Hardware Intel PCLMULQDQ 64x64 carryless multiply: hi=0 -> lo64, hi!=0 -> hi64.
 * Clobbers xmm0 and xmm1. */
static inline void x64_clmul_hw(X64Stream *s, unsigned dst, unsigned src_a,
                                unsigned src_b, int hi) {
  if (dst >= 16 || src_a >= 16 || src_b >= 16) { s->failed = 1; return; }
  x64_put(s, 0x66, 1);
  x64_put(s, x64_rex(0, src_a), 1);
  x64_put(s, 0x6e0f, 2);
  x64_put(s, x64_modrm(0, src_a), 1);
  x64_put(s, 0x66, 1);
  x64_put(s, x64_rex(1, src_b), 1);
  x64_put(s, 0x6e0f, 2);
  x64_put(s, x64_modrm(1, src_b), 1);
  /* pclmulqdq xmm0, xmm1, 0x00 */
  x64_put(s, 0x66, 1);
  x64_put(s, 0x3a0f, 2);
  x64_put(s, 0x44, 1);
  x64_put(s, 0xc1, 1);
  x64_put(s, 0x00, 1);
  if (hi) {
    /* psrldq xmm0, 8 */
    x64_put(s, 0x66, 1);
    x64_put(s, 0x730f, 2);
    x64_put(s, 0xd8, 1);
    x64_put(s, 0x08, 1);
  }
  x64_put(s, 0x66, 1);
  x64_put(s, x64_rex(0, dst), 1);
  x64_put(s, 0x7e0f, 2);
  x64_put(s, x64_modrm(0, dst), 1);
}

/* Portable inline 64x64 carryless multiply fallback (4 distinct GPRs). */
static inline void x64_clmul_sw(X64Stream *s, unsigned out, unsigned A,
                                unsigned B, unsigned K, int hi) {
  x64_zero(s, out);
  if (!hi) {
    x64_imm(s, K, 64);
    unsigned loop = s->len;
    x64_shift_imm(s, 5, B, 1); /* shr B, 1 -> CF = old bit 0 */
    unsigned skip = x64_jcc_rel32(s, 0x3); /* jnc skip */
    x64_rr(s, 0x33, out, A);   /* xor out, A */
    x64_patch_jump(s, skip, s->len);
    x64_shift_imm(s, 4, A, 1); /* shl A, 1 */
    x64_alu_imm32(s, 5, K, 1);
    unsigned back = x64_jcc_rel32(s, 0x5);
    x64_patch_jump(s, back, loop);
  } else {
    x64_shift_imm(s, 5, B, 1); /* bit 0 does not contribute to hi64 */
    x64_imm(s, K, 63);
    unsigned loop = s->len;
    x64_shift_imm(s, 5, B, 1); /* shr B, 1 -> CF = bit (1..63) */
    unsigned skip = x64_jcc_rel32(s, 0x3); /* jnc skip */
    x64_rr(s, 0x33, out, A);   /* xor out, A */
    x64_patch_jump(s, skip, s->len);
    x64_shift_imm(s, 5, out, 1); /* shr out, 1 */
    x64_alu_imm32(s, 5, K, 1);
    unsigned back = x64_jcc_rel32(s, 0x5);
    x64_patch_jump(s, back, loop);
  }
}

/* Inline Compare Until Substring Equal (portable x64 version of IBM Z CUSE).
 * All 8 registers (out, S1, S2, Len, Idx, Run, T1, T2) must be distinct. */
static inline void x64_cuse(X64Stream *s, unsigned out, unsigned S1, unsigned S2,
                            unsigned Len, unsigned Idx, unsigned Run,
                            unsigned T1, unsigned T2, uint8_t need) {
  if (need == 0) { x64_zero(s, out); return; }
  x64_mov(s, out, Len);
  x64_zero(s, Idx);
  x64_zero(s, Run);
  unsigned loop = s->len;
  x64_cmp_rr(s, Idx, Len);
  unsigned to_done = x64_jcc_rel32(s, 0x3); /* jae done */
  x64_mov(s, T1, S1);
  x64_rr(s, 0x03, T1, Idx);
  x64_load_mem(s, T1, T1, 0, 1, 0);
  x64_mov(s, T2, S2);
  x64_rr(s, 0x03, T2, Idx);
  x64_load_mem(s, T2, T2, 0, 1, 0);
  x64_cmp_rr(s, T1, T2);
  unsigned to_neq = x64_jcc_rel32(s, 0x5); /* jne neq */
  x64_alu_imm32(s, 0, Run, 1);
  x64_alu_imm32(s, 7, Run, (int32_t)need);
  unsigned to_next_eq = x64_jcc_rel32(s, 0x2); /* jb next */
  x64_mov(s, out, Idx);
  x64_alu_imm32(s, 0, out, 1);
  x64_alu_imm32(s, 5, out, (int32_t)need);
  unsigned to_found = x64_jmp_rel32(s);
  x64_patch_jump(s, to_neq, s->len);
  x64_zero(s, Run);
  unsigned next = s->len;
  x64_patch_jump(s, to_next_eq, next);
  x64_alu_imm32(s, 0, Idx, 1);
  unsigned back = x64_jmp_rel32(s);
  x64_patch_jump(s, back, loop);
  unsigned done = s->len;
  x64_patch_jump(s, to_done, done);
  x64_patch_jump(s, to_found, done);
}

/* Inline NUL-terminated string copy returning pointer to terminating NUL in dst.
 * All 4 registers (out, D, S, T) must be distinct. */
static inline void x64_strcpy(X64Stream *s, unsigned out, unsigned D,
                              unsigned S, unsigned T) {
  unsigned loop = s->len;
  x64_load_mem(s, T, S, 0, 1, 0);
  x64_store_mem(s, D, 0, T, 1);
  x64_test_rr(s, T, T);
  unsigned to_done = x64_jcc_rel32(s, 0x4); /* jz done */
  x64_alu_imm32(s, 0, D, 1);
  x64_alu_imm32(s, 0, S, 1);
  unsigned back = x64_jmp_rel32(s);
  x64_patch_jump(s, back, loop);
  x64_patch_jump(s, to_done, s->len);
  x64_mov(s, out, D);
}

/* SSE2 16B/iter color-keyed 8-bit blit: copies S[i] -> D[i] when S[i] != key.
 * All 5 registers (out, D, S, Len, T) must be distinct; clobbers xmm0..xmm3. */
static inline void x64_blit_key8(X64Stream *s, unsigned out, unsigned D,
                                 unsigned S, unsigned Len, unsigned T,
                                 uint8_t key) {
  x64_mov(s, out, D);
  x64_test_rr(s, Len, Len);
  unsigned to_zero = x64_jcc_rel32(s, 0xeu); /* jle done */
  if (key == 0xffu) {
    x64_pd_op(s, 0x74, 2, 2); /* pcmpeqb xmm2, xmm2 -> all 0xff */
  } else {
    x64_imm(s, T, (uint64_t)key * UINT64_C(0x0101010101010101));
    x64_put(s, 0x66, 1);
    x64_put(s, x64_rex(0, T), 1);
    x64_put(s, 0x0f, 1);
    x64_put(s, 0x6e, 1);
    x64_put(s, x64_modrm(2, T), 1);
    x64_pd_op(s, 0x6c, 2, 2); /* punpcklqdq xmm2, xmm2 */
  }
  unsigned vloop = s->len;
  x64_alu_imm32(s, 7, Len, 16);
  unsigned to_tail = x64_jcc_rel32(s, 0x2u); /* jb tail */
  x64_movdqu_ldst(s, 0, S, 0, 0); /* xmm0 = src[0..15] */
  x64_movdqu_ldst(s, 1, D, 0, 0); /* xmm1 = dst[0..15] */
  x64_pd_op(s, 0x28, 3, 0);       /* movapd xmm3, xmm0 */
  x64_pd_op(s, 0x74, 3, 2);       /* pcmpeqb xmm3, xmm2 (ff where src==key) */
  x64_pd_op(s, 0xdb, 1, 3);       /* pand xmm1, xmm3 (keep dst where key) */
  x64_pd_op(s, 0xdf, 3, 0);       /* pandn xmm3, xmm0 (keep src where !key) */
  x64_pd_op(s, 0xeb, 1, 3);       /* por xmm1, xmm3 */
  x64_movdqu_ldst(s, 1, D, 0, 1); /* dst[0..15] = xmm1 */
  x64_alu_imm32(s, 0, S, 16);
  x64_alu_imm32(s, 0, D, 16);
  x64_alu_imm32(s, 0, Len, -16);
  unsigned vback = x64_jmp_rel32(s);
  x64_patch_jump(s, vback, vloop);
  unsigned tail = s->len;
  x64_patch_jump(s, to_tail, tail);
  unsigned sloop = s->len;
  x64_test_rr(s, Len, Len);
  unsigned to_done = x64_jcc_rel32(s, 0x4u); /* jz done */
  x64_load_mem(s, T, S, 0, 1, 0);
  x64_alu_imm32(s, 7, T, (int32_t)key);
  unsigned to_skip = x64_jcc_rel32(s, 0x4u); /* je skip */
  x64_store_mem(s, D, 0, T, 1);
  unsigned skip = s->len;
  x64_patch_jump(s, to_skip, skip);
  x64_alu_imm32(s, 0, S, 1);
  x64_alu_imm32(s, 0, D, 1);
  x64_alu_imm32(s, 0, Len, -1);
  unsigned sback = x64_jmp_rel32(s);
  x64_patch_jump(s, sback, sloop);
  unsigned done = s->len;
  x64_patch_jump(s, to_done, done);
  x64_patch_jump(s, to_zero, done);
}

/* Hardware Intel GFNI 8x8 GF(2) affine byte-matrix transform:
 * movq xmm0, src_x; movq xmm1, src_m; gf2p8affineqb xmm0, xmm1, imm8; movq dst, xmm0. */
static inline void x64_gf2p8affine_hw(X64Stream *s, unsigned dst, unsigned src_x,
                                      unsigned src_m, uint8_t imm8) {
  if (dst >= 16 || src_x >= 16 || src_m >= 16) { s->failed = 1; return; }
  x64_put(s, 0x66, 1);
  x64_put(s, x64_rex(0, src_x), 1);
  x64_put(s, 0x6e0f, 2);
  x64_put(s, x64_modrm(0, src_x), 1);
  x64_put(s, 0x66, 1);
  x64_put(s, x64_rex(1, src_m), 1);
  x64_put(s, 0x6e0f, 2);
  x64_put(s, x64_modrm(1, src_m), 1);
  x64_put(s, 0x66, 1);
  x64_put(s, 0x3a0f, 2);
  x64_put(s, 0xce, 1);
  x64_put(s, 0xc1, 1);
  x64_put(s, imm8, 1);
  x64_put(s, 0x66, 1);
  x64_put(s, x64_rex(0, dst), 1);
  x64_put(s, 0x7e0f, 2);
  x64_put(s, x64_modrm(0, dst), 1);
}

/* Portable inline GF(2) 8x8 affine transform fallback when GFNI is absent.
 * Uses x86-64's hardware PF parity flag on low 8 bits + ror M,8.
 * All 7 registers (out, X, M, K, J, B, T) must be distinct. */
static inline void x64_gf2p8affine_sw(X64Stream *s, unsigned out, unsigned X,
                                      unsigned M, unsigned K, unsigned J,
                                      unsigned B, unsigned T, uint8_t imm8) {
  x64_imm(s, out, 0);
  x64_imm(s, K, 8);
  unsigned outer = s->len;
  x64_imm(s, B, 0);
  x64_imm(s, J, 8);
  unsigned inner = s->len;
  x64_mov(s, T, X);
  x64_rr(s, 0x23, T, M);
  x64_shift_imm(s, 4, B, 1); /* shl B, 1 */
  /* TEST t_lo, t_lo: sets PF=1 for even parity of low 8 bits, PF=0 for odd. */
  x64_put(s, 0x40u | ((T >= 8u) ? 5u : 0u), 1);
  x64_put(s, 0x84, 1);
  x64_put(s, x64_modrm(T, T), 1);
  unsigned even_j = x64_jcc_rel32(s, 0xa); /* jp (PF==1 -> even) */
  x64_alu_imm32(s, 1, B, 1);               /* or B, 1 */
  x64_patch_jump(s, even_j, s->len);
  x64_shift_imm(s, 1, M, 8);               /* ror M, 8 (restores M after 8 steps) */
  x64_alu_imm32(s, 5, J, 1);
  unsigned back_in = x64_jcc_rel32(s, 0x5);
  x64_patch_jump(s, back_in, inner);
  if (imm8) x64_alu_imm32(s, 6, B, (int32_t)imm8); /* xor B, imm8 */
  x64_shift_imm(s, 5, out, 8);             /* shr out, 8 */
  x64_shift_imm(s, 4, B, 56);              /* shl B, 56 */
  x64_rr(s, 0x0b, out, B);                 /* or out, B */
  x64_shift_imm(s, 5, X, 8);               /* shr X, 8 */
  x64_alu_imm32(s, 5, K, 1);
  unsigned back_out = x64_jcc_rel32(s, 0x5);
  x64_patch_jump(s, back_out, outer);
}

/* Inline 256-byte LUT in-place byte translate: dst[0..len-1] = lut[dst[i]].
 * All 5 registers (out, D, L, Tbl, Tmp) must be distinct. */
static inline void x64_byte_xlat(X64Stream *s, unsigned out, unsigned D,
                                 unsigned L, unsigned Tbl, unsigned Tmp) {
  x64_mov(s, out, D);
  x64_test_rr(s, L, L);
  unsigned to_done = x64_jcc_rel32(s, 0x4);
  unsigned loop = s->len;
  x64_load_mem(s, Tmp, D, 0, 1, 0);
  x64_rr(s, 0x03, Tmp, Tbl);
  x64_load_mem(s, Tmp, Tmp, 0, 1, 0);
  x64_store_mem(s, D, 0, Tmp, 1);
  x64_alu_imm32(s, 0, D, 1);
  x64_alu_imm32(s, 5, L, 1);
  unsigned back = x64_jcc_rel32(s, 0x5); /* jnz loop */
  x64_patch_jump(s, back, loop);
  x64_patch_jump(s, to_done, s->len);
}

/* Inline 256-byte LUT scan: advance S until lut[*S] != 0; return S in out.
 * All 4 registers (out, S, Tbl, Tmp) must be distinct. */
static inline void x64_byte_scan_lut(X64Stream *s, unsigned out, unsigned S,
                                     unsigned Tbl, unsigned Tmp) {
  unsigned loop = s->len;
  x64_load_mem(s, Tmp, S, 0, 1, 0);
  x64_rr(s, 0x03, Tmp, Tbl);
  x64_load_mem(s, Tmp, Tmp, 0, 1, 0);
  x64_test_rr(s, Tmp, Tmp);
  unsigned to_done = x64_jcc_rel32(s, 0x5); /* jnz done */
  x64_alu_imm32(s, 0, S, 1);
  unsigned back = x64_jmp_rel32(s);
  x64_patch_jump(s, back, loop);
  x64_patch_jump(s, to_done, s->len);
  x64_mov(s, out, S);
}

/* Bytes before the first NUL, page-safe and word-at-a-time after aligning.
 * A=address (advances), S=start, W=word, T=temp, R1=0x0101.., R2=0x8080...
 * All eight registers (including out) are distinct. The final length is in
 * out; A is clobbered. */
static inline void x64_strlen(X64Stream *s, unsigned out, unsigned A,
                                   unsigned S, unsigned W, unsigned T,
                                   unsigned R1, unsigned R2) {
  x64_mov(s, S, A);
  unsigned align = s->len;
  x64_mov(s, T, A);
  x64_alu_imm32(s, 4, T, 7);          /* and T, 7 */
  unsigned to_words = x64_jcc_rel32(s, 0x4); /* jz words */
  x64_load_mem(s, W, A, 0, 1, 0);
  x64_test_rr(s, W, W);
  unsigned to_done_probe = x64_jcc_rel32(s, 0x4);
  x64_alu_imm32(s, 0, A, 1);
  unsigned back_align = x64_jmp_rel32(s);
  x64_patch_jump(s, back_align, align);

  unsigned words = s->len;
  x64_patch_jump(s, to_words, words);
  x64_imm(s, R1, UINT64_C(0x0101010101010101));
  x64_imm(s, R2, UINT64_C(0x8080808080808080));

  unsigned setup_page = s->len;
  x64_mov(s, T, A);
  x64_alu_imm32(s, 4, T, 4095);
  x64_alu_imm32(s, 7, T, 4088);       /* cmp T, 4088 */
  unsigned to_page = x64_jcc_rel32(s, 0x7); /* ja page (unsigned above) */

  x64_load_mem(s, W, A, 0, 8, 0);
  x64_mov(s, T, W);
  x64_rr(s, 0x2b, T, R1);             /* sub T, ones */
  x64_not(s, W);
  x64_rr(s, 0x23, T, W);              /* and T, ~x */
  x64_rr(s, 0x23, T, R2);             /* and T, high */
  unsigned no_zero = x64_jcc_rel32(s, 0x4); /* jz next */

  x64_tzcnt64(s, T, T);
  x64_shift_imm(s, 5, T, 3);          /* shr T, 3 */
  x64_rr(s, 0x03, A, T);              /* add A, T */
  unsigned to_done_word = x64_jmp_rel32(s);

  unsigned next = s->len;
  x64_patch_jump(s, no_zero, next);
  x64_alu_imm32(s, 0, A, 8);
  unsigned back_words = x64_jmp_rel32(s);
  x64_patch_jump(s, back_words, setup_page);

  unsigned page = s->len;
  x64_patch_jump(s, to_page, page);
  x64_load_mem(s, W, A, 0, 1, 0);
  x64_test_rr(s, W, W);
  unsigned to_done_page = x64_jcc_rel32(s, 0x4);
  x64_alu_imm32(s, 0, A, 1);
  x64_mov(s, T, A);
  x64_alu_imm32(s, 4, T, 4095);
  unsigned back_page = x64_jcc_rel32(s, 0x5); /* jnz page */
  x64_patch_jump(s, back_page, page);
  unsigned back_words2 = x64_jmp_rel32(s);
  x64_patch_jump(s, back_words2, setup_page);

  unsigned done = s->len;
  x64_patch_jump(s, to_done_probe, done);
  x64_patch_jump(s, to_done_word, done);
  x64_patch_jump(s, to_done_page, done);
  x64_rr(s, 0x2b, A, S);              /* sub A, S */
  x64_mov(s, out, A);
}

/* First needle match or zero, page-safe and word-at-a-time after aligning.
 * A=address (advances), C=count (advances down), N=needle (broadcast),
 * W=word, T=temp, R1/R2 the haszero constants, out=result. The scan never
 * reads past A+C: words require at least 8 remaining bytes. */
static inline void x64_memchr(X64Stream *s, unsigned out, unsigned A,
                                   unsigned C, unsigned N, unsigned W,
                                   unsigned T, unsigned R1, unsigned R2) {
  x64_zero(s, out);
  x64_test_rr(s, C, C);
  unsigned to_notfound0 = x64_jcc_rel32(s, 0x4);
  x64_alu_imm32(s, 4, N, 0xff);
  x64_mov(s, R1, N);                  /* needle byte for the byte paths */
  x64_mov(s, T, N);
  x64_shift_imm(s, 4, T, 8);
  x64_rr(s, 0x09, T, N);              /* or N, T */
  x64_mov(s, T, N);
  x64_shift_imm(s, 4, T, 16);
  x64_rr(s, 0x09, T, N);
  x64_mov(s, T, N);
  x64_shift_imm(s, 4, T, 32);
  x64_rr(s, 0x09, T, N);

  unsigned align = s->len;
  x64_test_rr(s, C, C);
  unsigned to_notfound_align = x64_jcc_rel32(s, 0x4);
  x64_mov(s, T, A);
  x64_alu_imm32(s, 4, T, 7);
  unsigned to_words = x64_jcc_rel32(s, 0x4);
  x64_load_mem(s, W, A, 0, 1, 0);
  x64_rr(s, 0x33, W, N);
  x64_alu_imm32(s, 4, W, 0xff);
  unsigned to_found_b = x64_jcc_rel32(s, 0x4);
  x64_alu_imm32(s, 0, A, 1);
  x64_alu_imm32(s, 5, C, 1);
  unsigned back_align = x64_jmp_rel32(s);
  x64_patch_jump(s, back_align, align);

  unsigned words = s->len;
  x64_patch_jump(s, to_words, words);
  x64_imm(s, R1, UINT64_C(0x0101010101010101));
  x64_imm(s, R2, UINT64_C(0x8080808080808080));

  unsigned setup = s->len;
  x64_alu_imm32(s, 7, C, 8);          /* cmp C, 8 */
  unsigned short_count = x64_jcc_rel32(s, 0x2); /* jb tail */
  x64_mov(s, T, A);
  x64_alu_imm32(s, 4, T, 4095);
  x64_alu_imm32(s, 7, T, 4088);
  unsigned to_page = x64_jcc_rel32(s, 0x7); /* ja page */

  x64_load_mem(s, W, A, 0, 8, 0);
  x64_rr(s, 0x33, W, N);              /* xor W, N */
  x64_mov(s, T, W);
  x64_rr(s, 0x2b, T, R1);
  x64_not(s, W);
  x64_rr(s, 0x23, T, W);
  x64_rr(s, 0x23, T, R2);
  unsigned no_match = x64_jcc_rel32(s, 0x4);

  x64_tzcnt64(s, T, T);
  x64_shift_imm(s, 5, T, 3);
  x64_rr(s, 0x03, A, T);              /* add A, T */
  x64_mov(s, out, A);
  unsigned to_done_word = x64_jmp_rel32(s);

  unsigned next = s->len;
  x64_patch_jump(s, no_match, next);
  x64_alu_imm32(s, 0, A, 8);
  x64_alu_imm32(s, 5, C, 8);
  unsigned back_setup = x64_jmp_rel32(s);
  x64_patch_jump(s, back_setup, setup);

  unsigned page = s->len;
  x64_patch_jump(s, to_page, page);
  x64_test_rr(s, C, C);
  unsigned to_notfound_p = x64_jcc_rel32(s, 0x4);
  x64_load_mem(s, W, A, 0, 1, 0);
  x64_rr(s, 0x33, W, N);
  x64_alu_imm32(s, 4, W, 0xff);
  unsigned to_found_p = x64_jcc_rel32(s, 0x4);
  x64_alu_imm32(s, 0, A, 1);
  x64_alu_imm32(s, 5, C, 1);
  x64_mov(s, T, A);
  x64_alu_imm32(s, 4, T, 4095);
  unsigned back_page = x64_jcc_rel32(s, 0x5); /* jnz page */
  x64_patch_jump(s, back_page, page);
  unsigned back_setup2 = x64_jmp_rel32(s);
  x64_patch_jump(s, back_setup2, setup);

  unsigned tail = s->len;
  x64_patch_jump(s, short_count, tail);
  x64_test_rr(s, C, C);
  unsigned to_notfound_t = x64_jcc_rel32(s, 0x4);
  x64_load_mem(s, W, A, 0, 1, 0);
  x64_rr(s, 0x33, W, N);
  x64_alu_imm32(s, 4, W, 0xff);
  unsigned to_found_t = x64_jcc_rel32(s, 0x4);
  x64_alu_imm32(s, 0, A, 1);
  x64_alu_imm32(s, 5, C, 1);
  unsigned back_tail = x64_jmp_rel32(s);
  x64_patch_jump(s, back_tail, tail);

  unsigned found = s->len;
  x64_mov(s, out, A);
  unsigned done = s->len;
  x64_patch_jump(s, to_notfound0, done);
  x64_patch_jump(s, to_notfound_align, done);
  x64_patch_jump(s, to_notfound_p, done);
  x64_patch_jump(s, to_notfound_t, done);
  x64_patch_jump(s, to_found_b, found);
  x64_patch_jump(s, to_found_p, found);
  x64_patch_jump(s, to_found_t, found);
  x64_patch_jump(s, to_done_word, done);
}

static inline void x64_memcmp_small(X64Stream *s, unsigned out, unsigned lhs,
                                    unsigned rhs, unsigned t1, unsigned acc, size_t size) {
  x64_zero(s, acc);
  int32_t off = 0, rem = (int32_t)size;
  for (int w = 8; w >= 1; w >>= 1) {
    while (rem >= w) {
      x64_load_mem(s, t1, lhs, off, w, 0);
      /* xor t1, [rhs + off] */
      if (w == 1) {
        if (t1 >= 4 || rhs >= 8) x64_put(s, x64_rex_w(0, t1, 0, rhs), 1);
        x64_put(s, 0x32, 1);
        x64_mem_disp(s, t1, rhs, off);
      } else if (w == 2) {
        x64_put(s, 0x66, 1);
        x64_put_rex_opt(s, 0, t1, 0, rhs);
        x64_put(s, 0x33, 1);
        x64_mem_disp(s, t1, rhs, off);
      } else if (w == 4) {
        x64_put_rex_opt(s, 0, t1, 0, rhs);
        x64_put(s, 0x33, 1);
        x64_mem_disp(s, t1, rhs, off);
      } else {
        x64_put(s, x64_rex(t1, rhs), 1);
        x64_put(s, 0x33, 1);
        x64_mem_disp(s, t1, rhs, off);
      }
      x64_rr(s, 0x0b, acc, t1); /* or acc, t1 */
      off += w;
      rem -= w;
    }
  }
  x64_test_rr(s, acc, acc);
  x64_setcc(s, 0x5, out); /* setne + movzx */
}
