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

/* Shared strict leaf gate. Check both the source and selected/lowered
 * function: a source leaf may acquire a helper/ABI call during lowering.
 * Opaque/custom ABI/debug/stack policy keeps the prior native path. */
static inline int air_x64_leaf_linear_eligible(const AirFunction *f) {
  return f && f->nb>=2 && !f->ncalls && !f->nasms && !f->npins &&
    !f->has_setjmp && !f->x64_gnu_setjmp && !f->is_vararg && !f->sysv_ret_abi &&
    !f->c_preserve_none && !f->x64_realign_rsp && !f->abi_profile && !f->bc_fail_fn &&
    !f->x64_cfi && !f->x64_debug && !f->x64_place_raw;
}
static inline AirX64RaPolicy air_x64_leaf_policy(const AirFunction *f) {
  if(!air_x64_leaf_linear_eligible(f))return AIR_X64_RA_DEFAULT;
  if(!f->is_aot&&air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_LEAF_CHEAP))
    return AIR_X64_RA_LEAF_CHEAP;
  return air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_LEAF_LINEAR)
      ? AIR_X64_RA_LEAF_LINEAR : AIR_X64_RA_DEFAULT;
}
static inline int air_x64_leaf_linear_requested(const AirFunction *f) {
  return air_x64_leaf_policy(f)>=AIR_X64_RA_LEAF_LINEAR;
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
