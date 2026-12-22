/* Typed RV64 direct-control instruction storage shared by normalized
 * Assemblair operands and the HolyC guest. No parser or symbol-table ABI. */
#ifndef AIR_RV64_ASM_CONTROL_H
#define AIR_RV64_ASM_CONTROL_H
#include <stdbool.h>
#include "risc64_bits.h"

enum { AIR_RV64_CONTROL_SIZE=4 };
typedef enum {
  AIR_RV64_CONTROL_NONE, AIR_RV64_CONTROL_BRANCH13, AIR_RV64_CONTROL_JAL21
} AirRv64ControlKind;
typedef enum {
  AIR_RV64_CONTROL_OK, AIR_RV64_CONTROL_INVALID, AIR_RV64_CONTROL_MISALIGNED,
  AIR_RV64_CONTROL_RANGE
} AirRv64ControlStatus;

typedef struct {
  uint32_t word;
  unsigned size;
  AirRv64ControlKind fixup;
} AirRv64Control;

static inline bool air_rv64_branch_funct3(unsigned f3) {
  return f3<2 || (f3>=4 && f3<=7);
}

static inline AirRv64ControlStatus air_rv64_control_delta(AirRv64ControlKind kind,int64_t delta) {
  if (kind!=AIR_RV64_CONTROL_BRANCH13 && kind!=AIR_RV64_CONTROL_JAL21)
    return AIR_RV64_CONTROL_INVALID;
  if (delta%2) return AIR_RV64_CONTROL_MISALIGNED;
  int64_t limit=kind==AIR_RV64_CONTROL_BRANCH13?4096:1048576;
  return delta>=-limit && delta<=limit-2 ? AIR_RV64_CONTROL_OK : AIR_RV64_CONTROL_RANGE;
}

/* BRANCH13 uses f3/rs1/rs2; JAL21 uses rs1_rd as rd and zero f3/rs2.
 * For a symbolic operand, emit exactly one four-byte instruction with
 * a zero immediate, and return a typed fixup to its owner. No relaxation. */
static inline AirRv64ControlStatus air_rv64_control_emit(AirRv64ControlKind kind,unsigned f3,
                                                         unsigned rs1_rd,unsigned rs2,
                                                         int64_t delta,bool symbolic,
                                                         AirRv64Control *out) {
  if (!out || rs1_rd>31 || (symbolic && delta)) return AIR_RV64_CONTROL_INVALID;
  AirRv64ControlStatus status=air_rv64_control_delta(kind,delta);
  if (status!=AIR_RV64_CONTROL_OK) return status;
  uint32_t word;
  if (kind==AIR_RV64_CONTROL_BRANCH13) {
    if (!air_rv64_branch_funct3(f3) || rs2>31) return AIR_RV64_CONTROL_INVALID;
    word=rv_branch_cmp(f3,rs1_rd,rs2,(int)delta);
  } else {
    if (f3 || rs2) return AIR_RV64_CONTROL_INVALID;
    word=rv_jal(rs1_rd,delta);
  }
  *out=(AirRv64Control){word,AIR_RV64_CONTROL_SIZE,symbolic?kind:AIR_RV64_CONTROL_NONE};
  return AIR_RV64_CONTROL_OK;
}

/* Apply a target-minus-instruction delta to an actual little-endian word.
 * Validate size, kind, opcode and displacement before writing any byte,
 * and preserve every non-immediate field, including the JAL destination. */
static inline AirRv64ControlStatus air_rv64_control_fixup(uint8_t *bytes,unsigned size,
                                                          AirRv64ControlKind kind,int64_t delta) {
  if (!bytes || size!=AIR_RV64_CONTROL_SIZE) return AIR_RV64_CONTROL_INVALID;
  AirRv64ControlStatus status=air_rv64_control_delta(kind,delta);
  if (status!=AIR_RV64_CONTROL_OK) return status;
  uint32_t word=(uint32_t)bytes[0] | (uint32_t)bytes[1]<<8 |
                (uint32_t)bytes[2]<<16 | (uint32_t)bytes[3]<<24;
  if (kind==AIR_RV64_CONTROL_BRANCH13) {
    if ((word&127u)!=0x63 || !air_rv64_branch_funct3((word>>12)&7u))
      return AIR_RV64_CONTROL_INVALID;
    word=(word&~UINT32_C(0xfe000f80))|rv_b_imm(delta);
  } else {
    if ((word&127u)!=0x6f) return AIR_RV64_CONTROL_INVALID;
    word=rv_jal((word>>7)&31u,delta);
  }
  for (unsigned i=0;i<AIR_RV64_CONTROL_SIZE;i++) bytes[i]=(uint8_t)(word>>(8*i));
  return AIR_RV64_CONTROL_OK;
}
#endif
