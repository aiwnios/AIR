/* Shared pure word-intrinsic selection after frontend type checking. */
#pragma once
#include <stdbool.h>
#include "air/ir.h"

typedef unsigned (*AirWordIntrinsicEmit)(void *, AirValue);

static inline unsigned air_word_intrinsic_const_op(void *ctx,
    AirWordIntrinsicEmit emit, AirOp op, unsigned a, uint64_t imm) {
  unsigned b = emit(ctx, (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=imm});
  return emit(ctx, (AirValue){.op=op, .type=AIR_U64, .a=a, .b=b});
}

/* x denotes one already-evaluated, unsigned, zero-extended operand. Each
 * stage swaps neighboring byte groups within width; no memory operation,
 * target feature, or ABI action is hidden in this recipe. The frontends
 * retain ownership of the source type/return ABI, not just its GPR home.
 * AIR value zero is a valid ID, not an emitter failure sentinel. */
static inline bool air_lower_word_bswap(void *ctx, AirWordIntrinsicEmit emit,
                                      unsigned width, unsigned x,
                                      unsigned *result) {
  if ((width!=16 && width!=32 && width!=64) || !result || !emit) return false;
  const uint64_t masks[] = {UINT64_C(0x00ff00ff00ff00ff),
                           UINT64_C(0x0000ffff0000ffff)};
  const unsigned half = width / 2;
  for (unsigned shift=8, i=0; shift<half; shift*=2, ++i) {
    const uint64_t mask = masks[i];
    unsigned lo = air_word_intrinsic_const_op(ctx, emit, AIR_AND, x, mask);
    unsigned hi = air_word_intrinsic_const_op(ctx, emit, AIR_SHR, x, shift);
    hi = air_word_intrinsic_const_op(ctx, emit, AIR_AND, hi, mask);
    lo = air_word_intrinsic_const_op(ctx, emit, AIR_SHL, lo, shift);
    x = emit(ctx, (AirValue){.op=AIR_OR, .type=AIR_U64, .a=lo, .b=hi});
  }

  /* At this stage x still fits in width bits. The right shift already
     zero-fills the upper half, and only the left shift needs truncation.
     For a 64-bit operand the AIR shift does that implicitly. */
  unsigned hi = air_word_intrinsic_const_op(ctx, emit, AIR_SHR, x, half);
  unsigned lo = air_word_intrinsic_const_op(ctx, emit, AIR_SHL, x, half);
  x = emit(ctx, (AirValue){.op=AIR_OR, .type=AIR_U64, .a=lo, .b=hi});
  if (width < 64)
    x = emit(ctx, (AirValue){.op=AIR_ZEXT, .type=AIR_U64, .a=x, .aux=(int)width/8});
  *result = x;
  return true;
}

typedef enum {
  AIR_WORD_POPCOUNT, AIR_WORD_LEADING_ZEROS, AIR_WORD_TRAILING_ZEROS,
  AIR_WORD_PARITY
} AirWordCount;

typedef enum {
  AIR_WORD_PORTABLE, AIR_WORD_BASELINE_X64
} AirWordCapabilities;

static inline unsigned air_word_intrinsic_bin(void *ctx,
    AirWordIntrinsicEmit emit, AirOp op, unsigned a, unsigned b) {
  return emit(ctx, (AirValue){.op=op, .type=AIR_U64, .a=a, .b=b});
}

/* Popcount(0) is zero; a zero word has width leading/trailing zeroes. The
 * caller supplies a single evaluated word and keeps its own result ABI.
 * On baseline x64 the existing CTZ operation already implements this
 * contract without BMI. The portable fallback needs no target features. */
static inline bool air_lower_word_count(void *ctx, AirWordIntrinsicEmit emit,
    AirWordCount count, AirWordCapabilities caps, unsigned width,
    unsigned x, unsigned *result) {
  if (!emit || !result || (width != 32 && width != 64) ||
      (unsigned)count > AIR_WORD_PARITY ||
      (unsigned)caps > AIR_WORD_BASELINE_X64)
    return false;
  if (count == AIR_WORD_TRAILING_ZEROS && caps == AIR_WORD_BASELINE_X64) {
    *result = emit(ctx, (AirValue){.op=AIR_WORD_BUILTIN, .type=AIR_U64, .a=x,
                                    .aux=air_word_builtin_mode(AIR_WORD_OP_CTZ,width/8,0)});
    return true;
  }
  if (count == AIR_WORD_LEADING_ZEROS && caps == AIR_WORD_BASELINE_X64) {
    /* BSR is baseline and its input must not be zero. Setting the low bit
     * only changes the highest-set-bit index of zero, then the explicit
     * zero predicate repairs that one count to width. A 32-bit caller
     * supplies its already zero-extended word, as in the portable recipe. */
    unsigned nonzero=air_word_intrinsic_const_op(ctx, emit, AIR_OR, x, 1);
    unsigned high=emit(ctx, (AirValue){.op=AIR_WORD_BUILTIN, .type=AIR_U64, .a=nonzero,
      .aux=air_word_builtin_mode(AIR_WORD_OP_BSR,width/8,0)});
    unsigned leading=air_word_intrinsic_const_op(ctx, emit, AIR_XOR, high, width-1);
    unsigned zero=emit(ctx, (AirValue){.op=AIR_IMM, .type=AIR_U64});
    unsigned was_zero=emit(ctx, (AirValue){.op=AIR_ICMP, .type=AIR_U64,
                                           .a=x, .b=zero, .aux=AIR_CC_EQ});
    *result=air_word_intrinsic_bin(ctx, emit, AIR_ADD, leading, was_zero);
    return true;
  }
  if (count == AIR_WORD_LEADING_ZEROS) {
    for (unsigned shift=1; shift<width; shift*=2) {
      unsigned rhs=air_word_intrinsic_const_op(ctx, emit, AIR_SHR, x, shift);
      x=air_word_intrinsic_bin(ctx, emit, AIR_OR, x, rhs);
    }
    x=emit(ctx, (AirValue){.op=AIR_BNOT, .type=AIR_U64, .a=x});
  } else if (count == AIR_WORD_TRAILING_ZEROS) {
    unsigned neg=emit(ctx, (AirValue){.op=AIR_NEG, .type=AIR_U64, .a=x});
    x=air_word_intrinsic_bin(ctx, emit, AIR_OR, x, neg);
    x=emit(ctx, (AirValue){.op=AIR_BNOT, .type=AIR_U64, .a=x});
  }
  if (width==32)
    x=air_word_intrinsic_const_op(ctx, emit, AIR_AND, x, UINT32_MAX);
  // Sum per pair, nibble, then byte; gather the byte counts into the high byte.
  unsigned hi=air_word_intrinsic_const_op(ctx, emit, AIR_SHR, x, 1);
  hi=air_word_intrinsic_const_op(ctx, emit, AIR_AND, hi, UINT64_C(0x5555555555555555));
  x=air_word_intrinsic_bin(ctx, emit, AIR_SUB, x, hi);
  hi=air_word_intrinsic_const_op(ctx, emit, AIR_SHR, x, 2);
  hi=air_word_intrinsic_const_op(ctx, emit, AIR_AND, hi, UINT64_C(0x3333333333333333));
  x=air_word_intrinsic_const_op(ctx, emit, AIR_AND, x, UINT64_C(0x3333333333333333));
  x=air_word_intrinsic_bin(ctx, emit, AIR_ADD, x, hi);
  hi=air_word_intrinsic_const_op(ctx, emit, AIR_SHR, x, 4);
  x=air_word_intrinsic_bin(ctx, emit, AIR_ADD, x, hi);
  x=air_word_intrinsic_const_op(ctx, emit, AIR_AND, x, UINT64_C(0x0f0f0f0f0f0f0f0f));
  x=air_word_intrinsic_const_op(ctx, emit, AIR_MUL, x, UINT64_C(0x0101010101010101));
  x=air_word_intrinsic_const_op(ctx, emit, AIR_SHR, x, 56);
  *result=count==AIR_WORD_PARITY?
      air_word_intrinsic_const_op(ctx, emit, AIR_AND, x, 1):x;
  return true;
}
