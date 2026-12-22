#ifndef AIR_INTERPRET_H
#define AIR_INTERPRET_H

#include "ir.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Experimental semantic profiles, not a bytecode file-format version. */
enum {
  AIR_INTERPRET_PROFILE = 1,
  AIR_INTERPRET_PROFILE_VM = 4
};

typedef enum {
  AIR_INTERPRET_OK = 0,
  AIR_INTERPRET_INVALID,
  AIR_INTERPRET_UNSUPPORTED,
  AIR_INTERPRET_NO_MEMORY,
  AIR_INTERPRET_FUEL_EXHAUSTED,
  AIR_INTERPRET_TRAP,
  AIR_INTERPRET_UNINITIALIZED,
  AIR_INTERPRET_MEMORY_BOUNDS, /* private guest memory access outside the region */
  AIR_INTERPRET_CALL_DEPTH,    /* direct call stack depth cap exceeded */
  AIR_INTERPRET_DIV_BY_ZERO,   /* division or remainder by zero */
  AIR_INTERPRET_UNWIND,        /* uncaught longjmp / structured unwind */
  AIR_INTERPRET_HOST_ERROR     /* host-FFI import signaled failure */
} AirInterpretStatus;

/* Return a stable lowercase diagnostic token for an interpreter/VM status. */
const char *air_interpret_status_name(AirInterpretStatus status);

/* Run one scalar function without generating or executing native code.
 * Each visited SSA instruction and block terminator costs one fuel unit.
 * Rejected programs are not executed, even if an unsupported block is
 * unreachable. On non-OK return, *result is unchanged. Value/block/variable
 * arrays must be readable for their declared counts, and the function and
 * args must not be changed concurrently. No caller array is modified.
 * For serialized input use air_text_parse or air_bytecode_decode first;
 * see docs/AIR_INTERPRETER.md. Do not pass serialized C structs.
 */
AirInterpretStatus air_interpret_scalar(const AirFunction *function,
                                        const uint64_t *args, size_t argc,
                                        uint64_t fuel, uint64_t *result);

/* Same contract with a zeroed guest address space of guest_bytes, which is
 * required to execute scalar loads and stores. Addresses are offsets into
 * that space; the caller's memory is never read or written. */
AirInterpretStatus air_interpret_memory(const AirFunction *function,
                                        const uint64_t *args, size_t argc,
                                        uint64_t fuel, size_t guest_bytes,
                                        uint64_t *result);

/* Bounded in-memory bundle of internal scalar functions with direct calls.
 * Interpreter-only; no host pointers, imports, callbacks, indirect calls,
 * guest memory, native JIT routing, or AIRBC v1.0/v1.1 wire encoding. */
enum {
  AIR_SCALAR_BUNDLE_MAX_FUNCS = 64,
  AIR_SCALAR_BUNDLE_MAX_ARGS = 64,
  AIR_SCALAR_BUNDLE_MAX_CALLS = 1024,
  AIR_SCALAR_BUNDLE_MAX_CALL_ARGS = 4096,
  AIR_SCALAR_BUNDLE_MAX_DEPTH = 64,
  AIR_SCALAR_BUNDLE_MAX_RECORDS = 16384
};

typedef struct AirScalarBundle AirScalarBundle;

typedef struct {
  const AirFunction *function;
  const AirType *arg_types; /* argc entries of AIR_I64/AIR_U64/AIR_BOOL; NULL when argc==0 */
  AirType ret_type;         /* AIR_I64, AIR_U64, or AIR_BOOL */
} AirScalarBundleFn;

/* Validate and deep-copy a bounded set of internal scalar functions into an
 * immutable verified bundle. Direct calls use AIR_CALL with is_short=1 and a
 * validated integer function index in short_data_idx ([0, count)).
 * Per bundle, the sum of values, blocks, slots, call records, call arguments,
 * and signature arguments must fit AIR_SCALAR_BUNDLE_MAX_RECORDS.
 * Source arrays must be readable and stable through this call; they may
 * be mutated or freed after it returns. */
AirScalarBundle *air_scalar_bundle_create(const AirScalarBundleFn *functions,
                                          size_t count,
                                          AirInterpretStatus *error);
void air_scalar_bundle_free(AirScalarBundle *bundle);

/* Execute entry function index in an immutable verified bundle under a single
 * program-wide fuel budget and explicit call-depth cap
 * (1 <= max_depth <= AIR_SCALAR_BUNDLE_MAX_DEPTH).
 * Each visited SSA instruction (including AIR_CALL) and block terminator costs
 * one fuel unit. On success, *result and optional *fuel_used are written.
 * They cannot alias. On any non-OK status both are unchanged. Use distinct
 * output storage for concurrent runs and synchronize with bundle disposal. */
AirInterpretStatus air_scalar_bundle_run(const AirScalarBundle *bundle,
                                         unsigned entry,
                                         const uint64_t *args, size_t argc,
                                         uint64_t fuel, unsigned max_depth,
                                         uint64_t *result,
                                         uint64_t *fuel_used);

/* Read-only accessors allowing Profile 4 (AirBcVm) to load a verified bundle
 * without exposing the bundle's private storage layout. Returned pointers
 * borrow the bundle and remain valid until air_scalar_bundle_free(). */
size_t air_scalar_bundle_func_count(const AirScalarBundle *bundle);
int air_scalar_bundle_get_func(const AirScalarBundle *bundle, size_t index,
                               AirScalarBundleFn *out);

#ifdef __cplusplus
}
#endif

#endif
