/* Shared typed AIR lowering for integer shifts and rotates (SHL, SHR, SAR,
 * ROL, ROR).
 *
 * Why this lives in shared AIR headers instead of each frontend:
 * Both the C23 frontend (cir_air.c) and the HolyC backend (block_lower.inc)
 * previously duplicated shift opcode selection, signedness checks, and narrow
 * width normalization. Centralizing the descriptor and emission recipe here
 * pins down one contract for width, signedness, count masking, and effects:
 *
 * - Effects & flags: pure SSA value lowering only. No CPU condition flags
 *   (x86 CF/OF/ZF/SF), memory operations, or traps are exposed or relied upon.
 * - Ownership: frontends still own source evaluation order, integer promotion,
 *   lvalue load/store boundaries, and language diagnostics.
 * - Carrier word: callers choose AIR_I64 or AIR_U64 (HolyC carries unsigned
 *   bits in AIR_I64; C23 tracks signedness in the carrier type).
 * - Count masking:
 *   - AIR_SHIFT_MASK_NONE passes the shift count directly to AIR's 64-bit
 *     shift opcodes (which mask modulo 64 on x86-64, AArch64, and RV64).
 *   - AIR_SHIFT_MASK_WIDTH explicitly masks the count modulo bits (for power-
 *     of-two widths 8/16/32/64). Rotates require this mode and compute both
 *     c = count & (bits - 1) and comp = (-count) & (bits - 1) so count == 0
 *     never shifts by bits (avoiding 64-bit wraparound and C shift UB). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "air/ir.h"
#include "air/scalar_storage.h"

typedef enum {
  AIR_SHIFT_SHL = 0,
  AIR_SHIFT_SHR = 1,
  AIR_SHIFT_SAR = 2,
  AIR_ROTATE_ROL = 3,
  AIR_ROTATE_ROR = 4,
} AirShiftRotateOp;

typedef enum {
  AIR_SHIFT_MASK_NONE = 0,
  AIR_SHIFT_MASK_WIDTH = 1,
} AirShiftMaskMode;

typedef struct {
  AirShiftRotateOp op;
  unsigned bits;           /* 1..64 for shifts; 8/16/32/64 for rotates or width-masked shifts */
  bool is_signed;          /* must match SHR (false) / SAR (true); governs narrow result extension */
  AirType carrier;         /* AIR_I64 or AIR_U64 */
  AirShiftMaskMode mask_mode;
  bool normalize_result;   /* canonicalize narrow (<64-bit) results back into carrier */
} AirShiftRotateDesc;

static inline bool air_shift_rotate_is_pow2_byte_width(unsigned bits) {
  return bits == 8 || bits == 16 || bits == 32 || bits == 64;
}

static inline bool air_shift_rotate_desc_valid(AirShiftRotateDesc d) {
  if ((unsigned)d.op > AIR_ROTATE_ROR || (unsigned)d.mask_mode > AIR_SHIFT_MASK_WIDTH)
    return false;
  if (d.carrier != AIR_I64 && d.carrier != AIR_U64 &&
      !((d.carrier == AIR_I32 || d.carrier == AIR_U32) &&
        d.bits == 32 && d.op <= AIR_SHIFT_SAR))
    return false;
  if (d.op == AIR_ROTATE_ROL || d.op == AIR_ROTATE_ROR) {
    /* Rotates are only defined on power-of-two byte widths and always use
     * explicit modulo-width masking so zero and negative counts stay total. */
    return air_shift_rotate_is_pow2_byte_width(d.bits) &&
           d.mask_mode == AIR_SHIFT_MASK_WIDTH;
  }
  if (d.bits == 0 || d.bits > 64)
    return false;
  if (d.op == AIR_SHIFT_SAR && !d.is_signed)
    return false;
  if (d.op == AIR_SHIFT_SHR && d.is_signed)
    return false;
  if (d.mask_mode == AIR_SHIFT_MASK_WIDTH &&
      !air_shift_rotate_is_pow2_byte_width(d.bits))
    return false;
  return true;
}

static inline unsigned air_shift_rotate_normalize(void *ctx, AirScalarEmit emit,
                                                  unsigned val, unsigned bits,
                                                  bool is_signed, AirType carrier) {
  if (bits >= 64 || air_int_width(carrier) == bits)
    return val;
  if (bits == 8 || bits == 16 || bits == 32) {
    return emit(ctx, air_integer_extend_bytes(val, bits / 8u, is_signed, carrier));
  }
  if (!is_signed) {
    unsigned mask = emit(ctx, (AirValue){
        .op = AIR_IMM, .type = AIR_U64, .imm = (UINT64_C(1) << bits) - 1u});
    return emit(ctx, (AirValue){.op = AIR_AND, .type = carrier, .a = val, .b = mask});
  }
  unsigned shift = emit(ctx, (AirValue){
      .op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(64u - bits)});
  unsigned left = emit(ctx, (AirValue){.op = AIR_SHL, .type = carrier, .a = val, .b = shift});
  return emit(ctx, (AirValue){.op = AIR_SAR, .type = carrier, .a = left, .b = shift});
}

/* Lower one evaluated shift or rotate into typed AIR values.
 * AIR value 0 is a valid value ID, so success is returned as bool and the
 * emitted value ID is written to *result only on success. */
static inline bool air_lower_shift_rotate(void *ctx, AirScalarEmit emit,
                                          AirShiftRotateDesc desc,
                                          unsigned lhs, unsigned count,
                                          unsigned *result) {
  if (!emit || !result || !air_shift_rotate_desc_valid(desc))
    return false;

  if (desc.op == AIR_ROTATE_ROL || desc.op == AIR_ROTATE_ROR) {
    /* Strip any sign-extended or garbage upper bits before the right-shift leg
     * so bits above desc.bits cannot bleed down into the rotated lane. */
    unsigned x = lhs;
    if (desc.bits < 64)
      x = emit(ctx, air_integer_extend_bytes(x, desc.bits / 8u, 0, AIR_U64));
    unsigned mask = emit(ctx, (AirValue){
        .op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(desc.bits - 1u)});
    unsigned c = emit(ctx, (AirValue){.op = AIR_AND, .type = AIR_U64, .a = count, .b = mask});
    unsigned neg = emit(ctx, (AirValue){.op = AIR_NEG, .type = AIR_U64, .a = count});
    unsigned comp = emit(ctx, (AirValue){.op = AIR_AND, .type = AIR_U64, .a = neg, .b = mask});
    AirOp primary = desc.op == AIR_ROTATE_ROL ? AIR_SHL : AIR_SHR;
    AirOp secondary = desc.op == AIR_ROTATE_ROL ? AIR_SHR : AIR_SHL;
    unsigned a = emit(ctx, (AirValue){.op = primary, .type = AIR_U64, .a = x, .b = c});
    unsigned b = emit(ctx, (AirValue){.op = secondary, .type = AIR_U64, .a = x, .b = comp});
    unsigned out = emit(ctx, (AirValue){.op = AIR_OR, .type = desc.carrier, .a = a, .b = b});
    if (desc.bits < 64) {
      /* Even when normalize_result is false, a narrow left-shift leg leaves
       * bits above desc.bits set; zero-extend them away unless signed
       * canonicalization was requested. */
      out = air_shift_rotate_normalize(ctx, emit, out, desc.bits,
                                       desc.normalize_result && desc.is_signed,
                                       desc.carrier);
    }
    *result = out;
    return true;
  }

  unsigned shift_count = count;
  if (desc.mask_mode == AIR_SHIFT_MASK_WIDTH) {
    unsigned mask = emit(ctx, (AirValue){
        .op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(desc.bits - 1u)});
    shift_count = emit(ctx, (AirValue){
        .op = AIR_AND, .type = AIR_U64, .a = count, .b = mask});
  }
  AirOp op = desc.op == AIR_SHIFT_SHL ? AIR_SHL
           : desc.op == AIR_SHIFT_SHR ? AIR_SHR
                                      : AIR_SAR;
  unsigned out = emit(ctx, (AirValue){
      .op = op, .type = desc.carrier, .a = lhs, .b = shift_count});
  if (desc.normalize_result && desc.bits < 64) {
    out = air_shift_rotate_normalize(ctx, emit, out, desc.bits,
                                     desc.is_signed, desc.carrier);
  }
  *result = out;
  return true;
}
