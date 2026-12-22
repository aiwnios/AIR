#ifndef AIWN_TIER_LIFECYCLE_H
#define AIWN_TIER_LIFECYCLE_H

#include <stdatomic.h>
#include <stdint.h>

/* Optional native x86-64 metadata only. The invalidation path may run while
 * the same native thread is suspended in a registry operation. In particular,
 * no fallback lock, malloc, callback, or retry loop is permitted here. */
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2, "tier lifecycle needs lock-free 64-bit atomics");
typedef struct {
  _Atomic unsigned long long epoch;
} AiwnTierLifecycle;

#define AIWN_TIER_LIFECYCLE_INIT { 1 }

static inline uint64_t aiwn_tier_epoch(const AiwnTierLifecycle *s) {
  return atomic_load_explicit(&s->epoch, memory_order_acquire);
}

static inline int aiwn_tier_epoch_live(const AiwnTierLifecycle *s,
                                       uint64_t observed) {
  return observed && observed != UINT64_MAX && observed == aiwn_tier_epoch(s);
}

static inline void aiwn_tier_revoke_epoch(AiwnTierLifecycle *s) {
  unsigned long long old = aiwn_tier_epoch(s);
  if (old == UINT64_MAX) return; /* permanent refusal, never cycle to 1 */
  /* A failed strong CAS means another revocation already advanced the epoch
   * during this call. No live entry may debut between owner Free beginning
   * and that Free letting the allocator reuse its allocation. */
  (void)atomic_compare_exchange_strong_explicit(&s->epoch, &old, old + 1,
                                                memory_order_acq_rel,
                                                memory_order_acquire);
}

/* Success hands the existing registry lock to the caller. Failure doesn't
 * own it and must not clear it (it could be the same pthread's outer frame). */
static inline int aiwn_tier_try_revoke(AiwnTierLifecycle *s, atomic_flag *registry) {
  if (!atomic_flag_test_and_set_explicit(registry, memory_order_acquire)) return 1;
  aiwn_tier_revoke_epoch(s);
  return 0;
}

#endif
