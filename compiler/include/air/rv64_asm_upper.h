/* Explicit RV64 U-fields and AIR's existing PC-relative U + I pair. */
#ifndef AIR_RV64_ASM_UPPER_H
#define AIR_RV64_ASM_UPPER_H
#include <stdbool.h>
#include "risc64_bits.h"

enum { AIR_RV64_UPPER_SIZE=4 };
typedef enum {
  AIR_RV64_UPPER_LUI=0x37,
  AIR_RV64_UPPER_AUIPC=0x17
} AirRv64UpperOpcode;
typedef struct { uint32_t word; unsigned size; } AirRv64Upper;

/* A direct operand is an unsigned 20-bit field, not a byte displacement
 * or a request to find a relocation pair. */
static inline bool air_rv64_upper_emit(AirRv64UpperOpcode op,unsigned reg,int64_t field,
                                       AirRv64Upper *out) {
  if (!out || (op!=AIR_RV64_UPPER_AUIPC && op!=AIR_RV64_UPPER_LUI) ||
      reg>31 || field<0 || field>0xfffff)
    return false;
  *out=(AirRv64Upper){rv_u((uint32_t)op,reg,(uint32_t)field),AIR_RV64_UPPER_SIZE};
  return true;
}

typedef struct { uint32_t hi20; int32_t lo12; } AirRv64PcrelI12;

/* The delta is target minus the AUIPC instruction's PC, never the second
 * PC. Preserve AIR's conservative existing signed range, including the
 * positive bound needed to avoid rounded HI20 sign-extension overflow. */
static inline bool air_rv64_pcrel_split_i12(int64_t delta,AirRv64PcrelI12 *out) {
  if (!out || delta<INT32_MIN || delta>INT32_MAX-2048) return false;
  uint32_t bits=(uint32_t)delta, low=bits&4095u;
  int32_t signed_low=(int32_t)low-(low>=2048u?4096:0);
  *out=(AirRv64PcrelI12){(bits+2048u)>>12,signed_low};
  return true;
}
#endif
