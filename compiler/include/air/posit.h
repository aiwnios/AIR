#ifndef AIR_POSIT_H
#define AIR_POSIT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Raw 2022-standard posit32 and posit64 words, both with two exponent bits.
 * Zero is all-zero; NaR is the sign bit alone. These functions round once
 * after exact arithmetic. No host floating arithmetic or rounding mode is
 * involved. This API is a numeric kernel, not a C/HolyC type or ABI. */
uint32_t air_posit32_add(uint32_t a, uint32_t b);
uint32_t air_posit32_sub(uint32_t a, uint32_t b);
uint32_t air_posit32_mul(uint32_t a, uint32_t b);
uint64_t air_posit64_add(uint64_t a, uint64_t b);
uint64_t air_posit64_sub(uint64_t a, uint64_t b);
uint64_t air_posit64_mul(uint64_t a, uint64_t b);

uint32_t air_posit32_div(uint32_t a, uint32_t b);
uint64_t air_posit64_div(uint64_t a, uint64_t b);

#ifdef __cplusplus
}
#endif

#endif
