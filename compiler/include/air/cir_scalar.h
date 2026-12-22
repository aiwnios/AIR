/* Shared typed CIR scalar binary helper built on top of air/cir.h.
 * Retains the narrow 6-op AirCirScalarBinary entry point for existing trace
 * pilots while mapping directly onto the unified AirCirOp vocabulary. */
#pragma once
#include "air/cir.h"

#ifndef AIR_EXPERIMENTAL_SHARED_CIR_SCALAR
#define AIR_EXPERIMENTAL_SHARED_CIR_SCALAR 0
#endif

typedef enum {
  AIR_CIR_SCALAR_ADD, AIR_CIR_SCALAR_SUB, AIR_CIR_SCALAR_MUL,
  AIR_CIR_SCALAR_AND, AIR_CIR_SCALAR_OR, AIR_CIR_SCALAR_XOR,
  AIR_CIR_SCALAR_BINARY_COUNT
} AirCirScalarBinaryOp;

typedef struct {
  AirCirScalarBinaryOp op;
  AirType result, lhs_type, rhs_type;
  unsigned lhs, rhs;
} AirCirScalarBinary;

static inline AirCirOp air_cir_scalar_to_op(AirCirScalarBinaryOp op) {
  static const AirCirOp map[AIR_CIR_SCALAR_BINARY_COUNT] = {
    [AIR_CIR_SCALAR_ADD] = AIR_CIR_OP_ADD,
    [AIR_CIR_SCALAR_SUB] = AIR_CIR_OP_SUB,
    [AIR_CIR_SCALAR_MUL] = AIR_CIR_OP_MUL,
    [AIR_CIR_SCALAR_AND] = AIR_CIR_OP_AND,
    [AIR_CIR_SCALAR_OR]  = AIR_CIR_OP_OR,
    [AIR_CIR_SCALAR_XOR] = AIR_CIR_OP_XOR,
  };
  return (unsigned)op < AIR_CIR_SCALAR_BINARY_COUNT ? map[op] : AIR_CIR_OP_NOP;
}

/* Return 1 on success; a rejected record leaves the destination unchanged. */
static inline int air_cir_lower_scalar_binary(AirCirScalarBinary i, AirValue *out) {
  if (i.result != AIR_I64 || i.lhs_type != AIR_I64 || i.rhs_type != AIR_I64 ||
      !i.lhs || !i.rhs || (unsigned)i.op >= AIR_CIR_SCALAR_BINARY_COUNT)
    return 0;
  static const AirOp ops[AIR_CIR_SCALAR_BINARY_COUNT] = {
    [AIR_CIR_SCALAR_ADD] = AIR_ADD, [AIR_CIR_SCALAR_SUB] = AIR_SUB,
    [AIR_CIR_SCALAR_MUL] = AIR_MUL, [AIR_CIR_SCALAR_AND] = AIR_AND,
    [AIR_CIR_SCALAR_OR] = AIR_OR, [AIR_CIR_SCALAR_XOR] = AIR_XOR,
  };
  *out = (AirValue){.op = ops[i.op], .type = AIR_I64, .a = i.lhs, .b = i.rhs};
  return 1;
}
