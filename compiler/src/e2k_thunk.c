#include "e2k_thunk.h"
#include "e2k_bridge.h"
#include "e2k_encode.h"
#include <string.h>

/* Two packets for a scalar import (any arity), two to five for STK_*.
 * The first packet prepares the transfer while the rest marshal args.
 * Never read beyond arity: high guest slots may contain diagnostic tags. */
size_t air_e2k_thunk(uint8_t *out, size_t capacity, uint64_t gate,
                     uint64_t native, unsigned argc, unsigned flags) {
  if (!gate || !native || ((gate | native) & 7) || argc > AIR_E2K_ARG_WORDS ||
      (flags & ~(AIR_E2K_THUNK_STK | AIR_E2K_THUNK_VOID)))
    return 0;
  AirE2kBundle packet = {0};
  uint8_t bytes[AIR_E2K_THUNK_MAX];
  const unsigned stk = flags & AIR_E2K_THUNK_STK;
  if (!air_e2k_setwd(&packet, 12, 1, 0) ||
      !air_e2k_movtd(&packet, 1, air_e2k_literal64(gate)) ||
      !air_e2k_add(&packet, 3, AIR_E2K_ADDD, air_e2k_r(15), air_e2k_u5(0),
                   air_e2k_imm(!!(flags & AIR_E2K_THUNK_VOID))))
    return 0;
  unsigned i = 0;
  if (stk) {
    if (!air_e2k_add(&packet, 1, AIR_E2K_ADDD, air_e2k_r(AIR_E2K_NATIVE_ARGS),
                     air_e2k_r(AIR_E2K_ENTRY), air_e2k_imm(AIR_E2K_E_WORDS)))
      return 0;
  } else {
    static const unsigned channels[] = {1, 2, 4, 5};
    for (; i < argc && i < 4; ++i)
      if (!air_e2k_add(&packet, channels[i], AIR_E2K_ADDD,
                       air_e2k_r(AIR_E2K_NATIVE_ARGS + i), air_e2k_u5(0),
                       air_e2k_reg(air_e2k_r(i))))
        return 0;
  }
  size_t used = air_e2k_pack(&packet, bytes, sizeof(bytes));
  if (!used)
    return 0;
  packet = (AirE2kBundle){0};
  if (!air_e2k_add(&packet, 0, AIR_E2K_ADDD, air_e2k_r(AIR_E2K_NATIVE_TARGET),
                   air_e2k_u5(0), air_e2k_literal64(native)))
    return 0;
  do {
    if (stk) {
      for (unsigned ch = 2; ch <= 5 && i < argc; ch += 3, ++i)
        if (!air_e2k_add(&packet, ch, AIR_E2K_STD, air_e2k_r(i),
                         air_e2k_r(AIR_E2K_ENTRY),
                         air_e2k_imm(AIR_E2K_E_WORDS + 8*i)))
          return 0;
    } else {
      for (; i < argc; ++i)
        if (!air_e2k_add(&packet, i - 3, AIR_E2K_ADDD,
                         air_e2k_r(AIR_E2K_NATIVE_ARGS + i), air_e2k_u5(0),
                         air_e2k_reg(air_e2k_r(i))))
          return 0;
    }
    if (i == argc && !air_e2k_ct(&packet, 1, AIR_E2K_ALWAYS))
      return 0;
    size_t n = air_e2k_pack(&packet, bytes + used, sizeof(bytes) - used);
    if (!n)
      return 0;
    used += n;
    packet = (AirE2kBundle){0};
  } while (i < argc);
  if (out) {
    if (capacity < used)
      return 0;
    memcpy(out, bytes, used);
  }
  return used;
}
