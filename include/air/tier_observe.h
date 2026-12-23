/* Optional x64 body observation. Existing host and config records are
 * unchanged. */
#ifndef AIR_TIER_OBSERVE_H
#define AIR_TIER_OBSERVE_H
#include "tier.h"
#include "x64_observe.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
  void *ctx;
  void (*cfi)(void *, size_t, int, int);
  void (*debug)(void *, size_t, unsigned);
  AirX64LayoutObserver layout;
} AirTierSinks;
typedef struct {
  void *ctx;
  /* Fill borrowed sinks for this synchronous final emission only. No copied
   * callback from a frontend IR snapshot is ever invoked. */
  void (*begin)(void *, unsigned, AirTierSinks *);
  /* One call after final mapping/fixups/flush but before any dispatch switch.
   * Raw body excludes entry stub, countdown, slowpath, data, and veneers.
   * A host that defers RX protection must also defer external registration.
   * Return 0 to reject/unmap. Never called for discarded relocation retries. */
  int (*accept)(void *, unsigned, void *handle, const void *body, size_t size);
  /* Called immediately BEFORE freeing each accepted allocation. Caller must
   * already have quiesced execution before freeing the entire entry. */
  void (*retire)(void *, unsigned, void *handle);
} AirTierObserver;
/* Callback context must outlive the entry, including final retirement. */
AirTierEntry *air_tier_compile_x64_observed(AirTarget, const AirFunction *,
                                            const AirTierDataBlob *, size_t,
                                            const AirTierConfig *,
                                            const AirTierHost *,
                                            AirCompileError *,
                                            const AirTierObserver *);
#ifdef __cplusplus
}
#endif
#endif
