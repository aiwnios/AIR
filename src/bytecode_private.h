#ifndef AIR_INTERNAL_BYTECODE_H
#define AIR_INTERNAL_BYTECODE_H
#include "air/bytecode.h"

struct AirBytecodeProgram {
  AirFunction function;
  size_t guest_bytes; /* zero is profile 1; nonzero is interpreter-only profile 2 */
  uint8_t validated;  /* IR passed air_scalar_validate_memory for guest_bytes */
};

enum { AIR_BYTECODE_SUPPORTED_FEATURES = AIR_BYTECODE_FEATURE_UDIV | AIR_BYTECODE_FEATURE_SDIV };

/* Internal repeat-run entry: like air_bytecode_run, but the caller proved that
 * this decoded program already passed validation (p->validated). The public
 * air_bytecode_run keeps validating through air_interpret_memory(). */
AirInterpretStatus air_bytecode_run_validated(const AirBytecodeProgram *p,
                                              const uint64_t *args, size_t argc,
                                              uint64_t fuel, AirBytecodeRunMode mode,
                                              uint64_t *result, AirBytecodeRunPath *path);

static inline unsigned air_bytecode_op_feature(AirOp op) {
  switch (op) {
  case AIR_UDIV: case AIR_UMOD: return AIR_BYTECODE_FEATURE_UDIV;
  case AIR_SDIV: case AIR_SMOD: return AIR_BYTECODE_FEATURE_SDIV;
  default: return 0;
  }
}

static inline const char *air_bytecode_feature_error(unsigned feature) {
  return feature == AIR_BYTECODE_FEATURE_SDIV
      ? "opcode requires AIRBC sdiv feature" : "opcode requires AIRBC udiv feature";
}

#endif
