#pragma once
#include <stddef.h>
/* Large-transfer threshold shared by the native compiler and AIR runtime.
 * This is a conservative dispatch policy, not an ISA capability. */
enum { AIR_MEM_BULK_RUNTIME_MIN = 1u << 17 };

/* Explicit, caller-owned policy for a transfer whose destination is not
 * expected to be reused promptly. Zero disables non-temporal stores.
 * A caller may use air_cpu_l3_bytes()/2 as a cache-domain-specific trial
 * threshold; it need not be profitable for every workload or processor.
 * No global policy, CPU cache state, or environment lookup is introduced. */
typedef struct AirMemTransferPolicy {
  size_t non_temporal_min;
} AirMemTransferPolicy;

/* Memmove semantics, even for an overlapping range. */
void *air_memmove_with_policy(void *dst, const void *src, size_t n,
                              AirMemTransferPolicy policy);
