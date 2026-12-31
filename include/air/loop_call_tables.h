/* Call-side metadata for loop transforms that renumber value IDs. */
#pragma once
#include "ir.h"
#include <stdlib.h>
#include <string.h>

/* trial is a shallow copy of src with its new value/block arrays installed.
 * Publish private copies of the active call rows only after both allocations
 * succeed. Empty tables stay borrowed. Capacity policy belongs to the caller:
 * an in-place pass copies back into src, while a new function adopts the rows. */
static inline int air_loop_stage_calls(AirFunction *trial, const AirFunction *src,
                                       const unsigned *map) {
  AirCall *calls = NULL;
  AirCallArg *args = NULL;
  if (src->ncalls) {
    size_t bytes = (size_t)src->ncalls * sizeof *calls;
    calls = malloc(bytes);
    if (!calls) return 0;
    memcpy(calls, src->calls, bytes);
    for (unsigned j = 0; j < src->ncalls; ++j) {
      if (calls[j].has_vargc_val) calls[j].vargc_val = map[calls[j].vargc_val];
    }
  }
  if (src->ncall_args) {
    size_t bytes = (size_t)src->ncall_args * sizeof *args;
    args = malloc(bytes);
    if (!args) {
      free(calls);
      return 0;
    }
    memcpy(args, src->call_args, bytes);
    for (unsigned j = 0; j < src->ncall_args; ++j) {
      if (args[j].val < src->nv) args[j].val = map[args[j].val];
    }
  }
  if (calls) trial->calls = calls;
  if (args) trial->call_args = args;
  return 1;
}

static inline void air_loop_discard_calls(AirFunction *trial, const AirFunction *src) {
  if (trial->calls != src->calls) free(trial->calls);
  if (trial->call_args != src->call_args) free(trial->call_args);
  trial->calls = src->calls;
  trial->call_args = src->call_args;
}

/* Keep the caller's arrays and capacities; only their used entries change. */
static inline void air_loop_commit_calls(AirFunction *dst, AirFunction *trial) {
  if (trial->calls != dst->calls)
  memcpy(dst->calls, trial->calls, (size_t)dst->ncalls * sizeof *dst->calls);
  if (trial->call_args != dst->call_args)
  memcpy(dst->call_args, trial->call_args, (size_t)dst->ncall_args * sizeof *dst->call_args);
  air_loop_discard_calls(trial, dst);
}
