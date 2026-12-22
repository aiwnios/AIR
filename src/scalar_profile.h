#ifndef AIR_INTERNAL_SCALAR_PROFILE_H
#define AIR_INTERNAL_SCALAR_PROFILE_H
#include "air/interpret.h"

AirInterpretStatus air_scalar_validate(const AirFunction *function);

AirInterpretStatus air_scalar_validate_memory(const AirFunction *function, size_t guest_bytes);
AirInterpretStatus air_interpret_memory(const AirFunction *function,
                                        const uint64_t *args, size_t argc,
                                        uint64_t fuel, size_t guest_bytes,
                                        uint64_t *result);

/* Signed 64-bit AIR word division/remainder with a nonzero divisor.
 * Use unsigned magnitudes, so INT64_MIN/-1 wraps to INT64_MIN, with
 * remainder 0, without signed overflow or implementation-defined casts. */
static inline uint64_t air_scalar_signed_divrem(AirOp op, uint64_t lhs, uint64_t rhs) {
  unsigned lhs_negative = (unsigned)(lhs >> 63);
  unsigned rhs_negative = (unsigned)(rhs >> 63);
  uint64_t a = lhs_negative ? 0 - lhs : lhs;
  uint64_t b = rhs_negative ? 0 - rhs : rhs;
  if (op == AIR_SMOD) {
    uint64_t r = a % b;
    return lhs_negative ? 0 - r : r;
  }
  uint64_t q = a / b;
  return lhs_negative != rhs_negative ? 0 - q : q;
}

#endif
