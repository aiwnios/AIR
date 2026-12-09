#ifndef AIR_AIR_H
#define AIR_AIR_H

#include "ir.h"

/* C literals can borrow mutable arrays with no allocation or serialization.
 * Optional passes that grow the IR require caller-owned heap storage. */
#define AIR_ARRAY_COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define AIR_LITERAL(values, blocks)                                           \
  .v = (values), .nv = AIR_ARRAY_COUNT(values),                                \
  .block = (blocks), .nb = AIR_ARRAY_COUNT(blocks)

typedef enum {
  AIR_TARGET_X64_SYSV,
  AIR_TARGET_X64_WIN64,
  AIR_TARGET_AARCH64,
  AIR_TARGET_RV64,
} AirTarget;

typedef struct {
  uint8_t *bytes;
  size_t size;
} AirMachineCode;

#ifdef __cplusplus
extern "C" {
#endif

/* Compile trusted IR in place with the baseline optimization pass. This API
 * emits self-contained code only. Use backend layouts directly for host
 * symbol/blob relocation and raw assembly. Output must be zero-initialized
 * (or disposed); on success it owns bytes. No executable memory is allocated. */
int air_compile(AirTarget target, AirFunction *f, AirMachineCode *out);
/* Compile without changing the source arrays. Useful for comparing targets.
 * The regular air_compile path remains zero-copy. */
int air_compile_copy(AirTarget target, const AirFunction *f, AirMachineCode *out);
void air_machine_code_dispose(AirMachineCode *out);

#ifdef __cplusplus
}
#endif

#endif
