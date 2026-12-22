#pragma once

#include "air/block_ir.h"

/* Architectural register identities, NOT binary operand encodings. With
 * rbs=32 pairs and no rotation, offset r>=64 denotes %b[r-64], disjoint
 * from %r0..%r63. The caller excludes bridge, scratch and outgoing registers.
 * Neither globals nor the native register-window stack are allocator storage. */
enum { AIR_E2K_GPRS = 192 };

/* Bounds checks are conditional calls. Their slow path needs the same
 * liveness mask as an ordinary guest call, but their fast path is local. */
static inline int air_e2k_call_site(const AirFunction *f, const AirValue *v) {
  return v->op == AIR_CALL || (v->op == AIR_BOUNDS_CHECK && f->bc_fail_fn);
}
typedef struct {
  unsigned at;                /* AIR value id, not AirCall index (may repeat). */
  unsigned count;
  uint64_t regs[AIR_E2K_GPRS/64];
} AirE2kCallLive;

typedef struct {
  unsigned high;              /* Exclusive GPR high-water, at least first. */
  unsigned call_slots;        /* Maximum simultaneously saved guest GPRs. */
  unsigned ncalls;
  AirE2kCallLive *calls;      /* Sorted by increasing AIR value id. */
} AirE2kPlan;

/* Requires validated AIR and the last-use data produced by air_optimize.
 * Assign [first,limit) in a->reg, normal 8-byte frame slots in a->spill,
 * or (-1,-1) for dead results and rematerializable immediates. Read all
 * operands (including the call target) before writing an instruction's result.
 * An arbitrary call may overwrite the entire pool; save only the sorted bits
 * in that call's record to consecutive slots starting at a->slots. Private
 * mutable AirVars are separate from this block-local SSA pool. */
int air_e2k_allocate(const AirFunction *f, AirAllocation *a, unsigned first,
                     unsigned limit, AirE2kPlan *plan);
int air_e2k_allocate_ex(const AirFunction *f, AirAllocation *a, unsigned first,
                        unsigned limit, unsigned opt_flags, AirE2kPlan *plan);
const AirE2kCallLive *air_e2k_call_live(const AirE2kPlan *plan, unsigned at);
void air_e2k_plan_dispose(AirE2kPlan *plan);
