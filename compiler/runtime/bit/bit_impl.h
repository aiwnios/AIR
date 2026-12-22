/* Per-ISA bit primitive entry points. */
#pragma once
#include <stdint.h>

unsigned air_scalar_popcount64(uint64_t x);
unsigned air_scalar_clz64(uint64_t x);
unsigned air_scalar_ctz64(uint64_t x);
unsigned air_scalar_bsr64(uint64_t x);

unsigned air_x86_popcount64(uint64_t x);
unsigned air_x86_clz64(uint64_t x);
unsigned air_x86_ctz64(uint64_t x);
unsigned air_x86_bsr64(uint64_t x);
int air_bit_x86_available(void);

unsigned air_popcount64(uint64_t x);
unsigned air_clz64(uint64_t x);
unsigned air_ctz64(uint64_t x);
unsigned air_bsr64(uint64_t x);
