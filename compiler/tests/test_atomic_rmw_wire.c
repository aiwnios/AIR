#undef NDEBUG
#include "air/atomic_rmw.h"
#include <assert.h>

int main(void) {
  /* Deliberately keep this oracle independent of the descriptor's enum. */
  static const AirRmwOp kinds[] = {
    AIR_RMW_ADD, AIR_RMW_SUB, AIR_RMW_AND, AIR_RMW_OR, AIR_RMW_XOR,
  };
  static const AirOp math[] = {AIR_ADD, AIR_SUB, AIR_AND, AIR_OR, AIR_XOR};
  unsigned n = 0;
  for (unsigned op = 0; op < 5; ++op) {
    assert(air_rmw_binary_op(kinds[op]) == math[op]);
    for (unsigned bytes = 1; bytes <= 8; bytes *= 2)
      for (unsigned sign = 0; sign < 2; ++sign)
        for (unsigned t = 0; t < 2; ++t) {
          AirType word = t ? AIR_I64 : AIR_U64;
          int wire = (int)(bytes | (op << 4) | (sign << 8));
          AirValue value = {0};
          assert(air_rmw_value(word, 3, 5, (AirRmw){ kinds[op], bytes, sign }, &value));
          assert(value.op == AIR_ATOMIC_RMW && value.type == word && value.aux == wire);
          assert(value.a == 3 && value.b == 5 && value.c == 0 && value.imm == 0);
          AirRmw decoded = air_rmw_decode(wire);
          assert(decoded.op == kinds[op] && decoded.bytes == bytes && decoded.signed_old == sign);
          ++n;
        }
  }
  assert(n == 80);
  const AirRmw bad[] = {
    {AIR_RMW_ADD, 0, false}, {AIR_RMW_XOR, 3, true}, {AIR_RMW_AND, 16, false},
    {(AirRmwOp)5, 1, false}, {(AirRmwOp)-1, 4, true},
  };
  AirValue value = {.op = AIR_IMM, .imm = 71};
  for (unsigned i = 0; i < sizeof bad / sizeof *bad; ++i) {
    assert(!air_rmw_value(AIR_U64, 3, 5, bad[i], &value));
    assert(value.op == AIR_IMM && value.imm == 71);
  }
  AirRmw valid = {AIR_RMW_ADD, 4, false};
  assert(!air_rmw_value(AIR_F64, 3, 5, valid, &value));
  assert(value.op == AIR_IMM && value.imm == 71);
  assert(!air_rmw_value(AIR_I64, 3, 5, valid, NULL));
  assert(air_rmw_binary_op((AirRmwOp)5) == AIR_NOP);
}
