/* Bit-precise companion to WP. Entry-point arguments are unconstrained in
 * CBMC. Compare the production folds before and after the simplification;
 * the only observation is the unsigned value written to a 1/2/4-byte store.
 * No frontend use-count or machine emitter is modeled by this harness. */
#include "air/block_ir.h"

static uint64_t stored_bits(uint64_t x, unsigned bytes) {
  switch (bytes) {
  case 1: return (uint8_t)x;
  case 2: return (uint16_t)x;
  default: return (uint32_t)x;
  }
}

static void verify_store_arith_width(AirOp op, unsigned bytes, uint64_t x, uint64_t y) {
  uint64_t wide = air_fold_bin(op, x, y);
  uint64_t narrow = air_fold_bin(op, stored_bits(x, bytes), stored_bits(y, bytes));
  __CPROVER_assert(stored_bits(wide, bytes) == stored_bits(narrow, bytes),
                   "narrowing operands preserves all stored bits");
}

void verify_store_arith(uint64_t x, uint64_t y) {
  /* No symbolic op/width mux around the multiply: compare the low product
   * bits structurally, rather than make SAT rediscover a distributive law. */
  static const AirOp ops[] = {AIR_ADD, AIR_SUB, AIR_MUL, AIR_AND, AIR_OR, AIR_XOR};
  for (unsigned i = 0; i < sizeof(ops) / sizeof(ops[0]); ++i) {
    verify_store_arith_width(ops[i], 1, x, y);
    verify_store_arith_width(ops[i], 2, x, y);
    verify_store_arith_width(ops[i], 4, x, y);
  }
}

void verify_store_ext(AirOp op, unsigned bytes, int from, uint64_t x) {
  __CPROVER_assume(bytes == 1 || bytes == 2 || bytes == 4);
  __CPROVER_assume(from == 1 || from == 2 || from == 4);
  __CPROVER_assume(bytes <= (unsigned)from);
  __CPROVER_assume(op == AIR_SEXT || op == AIR_ZEXT);
  uint64_t ext = 0;
  int ok = air_fold_un(op, from, x, &ext);
  __CPROVER_assert(ok == 1 && stored_bits(x, bytes) == stored_bits(ext, bytes),
                   "removing an extension preserves all stored bits");
}
