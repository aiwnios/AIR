/* Shared AIR scalar read/modify/write descriptor. Frontends own evaluation,
 * pointer scaling, source ordering and whether the expression uses the old
 * value. This recipe describes one existing AIR_ATOMIC_RMW operation. */
#pragma once
#include "air/ir.h"
#include <stdbool.h>

typedef enum {
  AIR_RMW_ADD = 0, AIR_RMW_SUB = 1, AIR_RMW_AND = 2,
  AIR_RMW_OR = 3, AIR_RMW_XOR = 4,
} AirRmwOp;

typedef struct {
  AirRmwOp op;
  unsigned bytes;
  bool signed_old;
} AirRmw;

static inline bool air_rmw_op_valid(AirRmwOp op) {
  return (unsigned)op <= AIR_RMW_XOR;
}

static inline bool air_rmw_width_valid(unsigned bytes) {
  return bytes == 1 || bytes == 2 || bytes == 4 || bytes == 8;
}

static inline AirOp air_rmw_binary_op(AirRmwOp op) {
  static const AirOp ops[] = {
    [AIR_RMW_ADD] = AIR_ADD, [AIR_RMW_SUB] = AIR_SUB, [AIR_RMW_AND] = AIR_AND,
    [AIR_RMW_OR] = AIR_OR, [AIR_RMW_XOR] = AIR_XOR,
  };
  return air_rmw_op_valid(op) ? ops[op] : AIR_NOP;
}

/* This is the incumbent AIR aux layout; keep its values stable for
 * serialized AIR and low-level callers. Decoding fields is not admission:
 * the target still decides which raw IR inputs it accepts. */
static inline AirRmw air_rmw_decode(int aux) {
  unsigned bits = (unsigned)aux;
  return (AirRmw){ .op = (AirRmwOp)((bits >> 4) & 15u),
                   .bytes = bits & 15u, .signed_old = (bits & 256u) != 0 };
}

static inline bool air_rmw_value(AirType word, unsigned address, unsigned rhs,
                                 AirRmw rmw, AirValue *out) {
  if (!out || (word != AIR_I64 && word != AIR_U64) ||
      !air_rmw_op_valid(rmw.op) || !air_rmw_width_valid(rmw.bytes))
    return false;
  *out = (AirValue){ .op = AIR_ATOMIC_RMW, .type = word, .a = address, .b = rhs,
     .aux = (int)(rmw.bytes | ((unsigned)rmw.op << 4) | ((unsigned)rmw.signed_old << 8)) };
  return true;
}
