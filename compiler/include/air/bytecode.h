#ifndef AIR_BYTECODE_H
#define AIR_BYTECODE_H

#include "interpret.h"

#ifdef __cplusplus
extern "C" {
#endif

/* AIRBC 1.0 scalar, 1.1 private guest memory, and 1.2 bundle profiles.
 * required_features bit 0 enables AIR_UDIV/AIR_UMOD (wire tags 25/26),
 * bit 1 enables AIR_SDIV/AIR_SMOD (wire tags 27/28). */
enum {
  AIR_BYTECODE_MAX_ARGS = 1u << 16,
  AIR_BYTECODE_MAX_SLOTS = 1u << 16,
  AIR_BYTECODE_MAX_BLOCKS = 1u << 14,
  AIR_BYTECODE_MAX_VALUES = 1u << 18,
  AIR_BYTECODE_MAX_BYTES = 8u << 20,
  AIR_BYTECODE_MAX_GUEST_BYTES = 64u << 10,
  AIR_BYTECODE_FEATURE_UDIV = 1u << 0,
  AIR_BYTECODE_FEATURE_SDIV = 1u << 1
};

typedef enum {
  AIR_BYTECODE_OK = 0,
  AIR_BYTECODE_INVALID,
  AIR_BYTECODE_VERSION,
  AIR_BYTECODE_UNSUPPORTED,
  AIR_BYTECODE_LIMIT,
  AIR_BYTECODE_NO_MEMORY
} AirBytecodeStatus;

typedef struct {
  AirBytecodeStatus status;
  size_t offset;       /* Offset in input, or SIZE_MAX if not applicable. */
  const char *message; /* Static diagnostic, NULL on success. */
} AirBytecodeError;

typedef struct AirBytecodeProgram AirBytecodeProgram;
typedef struct { uint8_t *bytes; size_t size; } AirBytecodeBuffer;

/* out must be zeroed or disposed; left unchanged on failure. As with the
 * interpreter, IR arrays must be readable for their declared counts. */
AirBytecodeStatus air_bytecode_encode(const AirFunction *function,
                                      AirBytecodeBuffer *out,
                                      AirBytecodeError *error);
/* Encode profile 2 explicitly. AIR_LOAD and AIR_STORE then use private
 * guest byte offsets, not host addresses. Their type is AIR_U64 and aux is
 * an access width of 1, 2, 4, or 8. Loads zero-extend, stores have no result.
 * The declared 1..AIR_BYTECODE_MAX_GUEST_BYTES bytes start zeroed per run. */
AirBytecodeStatus air_bytecode_encode_memory(const AirFunction *function,
                                             size_t guest_bytes,
                                             AirBytecodeBuffer *out,
                                             AirBytecodeError *error);
/* Profile 3 (AIRBC 1.2) is a separate, interpreter-only direct-call
 * bundle envelope. Encode a verified immutable bundle. Decode owns all
 * storage and does not retain bytes; free with air_scalar_bundle_free().
 * The older single-function APIs do not accept this profile. */
AirBytecodeStatus air_bytecode_bundle_encode(const AirScalarBundle *bundle,
                                             AirBytecodeBuffer *out,
                                             AirBytecodeError *error);
AirScalarBundle *air_bytecode_bundle_decode(const void *bytes, size_t size,
                                            AirBytecodeError *error);

void air_bytecode_buffer_dispose(AirBytecodeBuffer *buffer);

/* Independent owning decode, exact input length and canonical records. No
 * code is executed and input storage may be released after this returns. */
AirBytecodeProgram *air_bytecode_decode(const void *bytes, size_t size,
                                        AirBytecodeError *error);
/* Borrowed immutable view, including every array/pointee. C's shallow
 * const does not enforce this; do not write through any field. Valid until
 * program is freed. The caller must synchronize access with disposal.
 * Returns NULL for profile 2: its memory semantics are not native AIR. */
const AirFunction *air_bytecode_function(const AirBytecodeProgram *program);
/* Profile-2-aware view for executors that provide a guest address space.
 * Memory operands are private guest byte offsets into at least
 * air_bytecode_guest_size() bytes (zero for profile 1, whose IR is also
 * returned here). Same borrowing and lifetime rules as above. */
const AirFunction *air_bytecode_guest_function(const AirBytecodeProgram *program);
size_t air_bytecode_guest_size(const AirBytecodeProgram *program);
void air_bytecode_program_free(AirBytecodeProgram *program);

typedef enum {
  AIR_BYTECODE_INTERPRET_ONLY = 0,
  AIR_BYTECODE_ALLOW_HOST_JIT
} AirBytecodeRunMode;

typedef enum {
  AIR_BYTECODE_PATH_NONE = 0,
  AIR_BYTECODE_PATH_INTERPRETER,
  AIR_BYTECODE_PATH_NATIVE
} AirBytecodeRunPath;

/* Default to the interpreter. If explicitly requested, a bounded
 * platform-specific subset may use the host JIT. No host capabilities are
 * available to bytecode. Fallback preserves interpreter status and fuel
 * behavior; result is unchanged on failure. Optional path reports actual
 * execution (NONE for invalid API arguments). Do not mutate program storage
 * concurrently, or edit the function returned by air_bytecode_function().
 * See docs/AIR_INTERPRETER.md for the native admission and trust boundary. */
AirInterpretStatus air_bytecode_run(const AirBytecodeProgram *program,
                                    const uint64_t *args, size_t argc,
                                    uint64_t fuel, AirBytecodeRunMode mode,
                                    uint64_t *result, AirBytecodeRunPath *path);

#ifdef __cplusplus
}
#endif

#endif
