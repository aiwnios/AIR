#ifndef AIR_INTERNAL_TIER_PREPARE_H
#define AIR_INTERNAL_TIER_PREPARE_H

#include "air/tier.h"

/* In-memory output of whole-function Tier-1 optimization/codegen. These are
 * owned ordinary heap bytes and relocations, never executable mappings. */
typedef struct {
  AirMachineCode code;
  AirRelocs relocs;
  AirTierPromoteStats stats;
} AirTier1Body;

/* Consumes no entry/heap lifetime. Caller owns an exclusive mutable IR
 * snapshot and a zeroed result. The snapshot may be changed even on error.
 * If used off the owner thread, the caller must first strip all borrowed
 * state/callbacks and prepare or exclude host inlining and PGO inputs.
 * No AirTierHost callbacks, relocation or executable mappings are started
 * here. The underlying codegen still honors callbacks in its IR input, so
 * stripping borrowed state is required for any future worker caller. */
int air_tier1_prepare_body(AirTarget target, int sched_mode,
                           AirFunction *snapshot, AirTier1Body *out);

void air_tier1_body_dispose(AirTier1Body *body);

#if defined(AIWN_EXPERIMENTAL_TIER_LIFECYCLE)
/* Host's original opaque allocation, not an interior executable address.
 * Read only before initial guest publication, while caller owns the entry. */
void *air_tier_initial_allocation(const AirTierEntry *entry);
#endif


#if defined(AIR_TIER_OWNER_QUEUE_TEST) && defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
/* Private cooperative host experiment. The host must enforce a safe point
 * excluding concurrent entry changes while taking the snapshot, and own
 * the entry/mapping lifetime throughout publication. Queue generations are
 * checked by that host; the worker must never receive this entry pointer. */
int air_tier1_owner_snapshot(const AirTierEntry *entry, AirFunction *snapshot,
                              int *sched_mode);

typedef enum {
  AIR_TIER1_OWNER_PUBLISHED, AIR_TIER1_OWNER_SUPERSEDED, AIR_TIER1_OWNER_FAILED,
} AirTier1OwnerPublish;

/* Body is from the matching detached snapshot. Dispose it after any outcome
 * (a successful or attempted installation may already have consumed it). */
AirTier1OwnerPublish air_tier1_owner_publish(AirTierEntry *entry, AirTier1Body *body);
#endif

#endif
