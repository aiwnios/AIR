#pragma once
#include "air.h"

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
  int gvn, pre;
  unsigned promoted, phis, inputs, reused, partial, splits;
  int applied;
  int allocate, allocated;
  unsigned trivial, ranges, residents, merged, stack, copies;
  unsigned hole_local, hole_segments, hole_frames, hole_vars;
  int use_direct_exports;
  unsigned direct_exports, direct_reads, direct_rejected, placement_steps;
} AirCrossRequest;

/* Private SysV experiment. A NULL request retains the normal small-function
 * pipeline on rollback, otherwise retry the original scalar request. */
int air_compile_cross_simd(AirFunction *, AirMachineCode *, AirRelocs *,
                           AirCompileError *, AirCrossRequest *);
int air_compile_cross(AirFunction *, AirMachineCode *, AirRelocs *,
                      AirCompileError *, AirCrossRequest *);
