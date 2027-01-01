#pragma once
#include "air.h"
#include <stdlib.h>
#include <string.h>

/* Native producers resolve policies once per TU, never modify the process
 * environment. Unmarked library/tier callers retain the old exact-1 knobs.
 * A NULL legacy name denotes a typed-only option. */
static inline int air_native_cross_enabled(const AirFunction *f,AirOptFeatureId id,const char *legacy) {
  if (f->x64_opt_flags & AIR_OPT_FEATURES)
    return air_function_feature_enabled(f,id);
  const char *value = legacy ? getenv(legacy) : NULL;
  return value && !strcmp(value, "1");
}

/* Stable identities across AIR scheduling. Apter indices refer to the
 * producer's existing arena, never to pointers into a growable array. */
typedef struct {
  uint32_t cir, apter;
  AirType type;
  uint8_t local, bits, is_unsigned;
} AirCrossSource;
typedef struct {
  const AirCrossSource *source;
  unsigned count;
  int gvn, pre, use_loop_invariants;
  unsigned promoted, phis, inputs, reused, partial, splits, licm_hoists, licm_loads;
  int applied;
  int allocate, allocated;
  unsigned trivial, ranges, residents, merged, stack, copies;
  unsigned hole_local, hole_segments, hole_frames, hole_vars;
  int use_direct_exports;
  unsigned direct_exports, direct_reads, direct_rejected, placement_steps;
  int native_scalar_residency; /* producer requests the new scalar engine when enabled */
  const char *trace_name; /* borrowed diagnostic identity; no semantic decisions */
} AirCrossRequest;

/* Private SysV experiment. A NULL request retains the normal small-function
 * pipeline on rollback, otherwise retry the original scalar request. */
int air_compile_cross_simd(AirFunction *, AirMachineCode *, AirRelocs *,
                           AirCompileError *, AirCrossRequest *);
int air_compile_cross(AirFunction *, AirMachineCode *, AirRelocs *,
                      AirCompileError *, AirCrossRequest *);
int air_compile_cross_target(AirTarget, AirFunction *, AirMachineCode *, AirRelocs *,
                             AirCompileError *, AirCrossRequest *);
