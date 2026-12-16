#ifndef AIR_E2K_THUNK_H
#define AIR_E2K_THUNK_H

#include <stddef.h>
#include <stdint.h>

enum {
  AIR_E2K_THUNK_STK = 1, /* one C pointer to an int64_t[] */
  AIR_E2K_THUNK_VOID = 2,
  AIR_E2K_THUNK_MAX = 192
};

/* Adapt a guest jump to air_e2k_native_thunk. Fixed-arity scalar words
 * only; native variadics/aggregates require a separate native C wrapper.
 * Returns required capacity if out is NULL. Zero on failure, leaving
 * the output unmodified. Callers must place the thunk at a safe target. */
size_t air_e2k_thunk(uint8_t *out, size_t capacity, uint64_t gate,
                     uint64_t native, unsigned argc, unsigned flags);

#endif
