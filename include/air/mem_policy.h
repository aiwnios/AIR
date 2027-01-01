#pragma once
/* Large-transfer threshold shared by the native compiler and AIR runtime.
 * This is a conservative dispatch policy, not an ISA capability. */
enum { AIR_MEM_BULK_RUNTIME_MIN = 1u << 17 };
