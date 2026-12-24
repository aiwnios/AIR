#ifndef AIR_SLP_H
#define AIR_SLP_H
#include "air.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Positive frontend certificate. AIR memory modes encode explicit effects, but source-language
 * observability is a producer contract. Set this only if every
 * ordinary access to this activation's local frame is nonvolatile, nonatomic
 * and has no access-order/width observation. The pass independently proves
 * private frame provenance, bounds, uses and lack of interfering effects.
 * No certificate (zero) is always a no-op. */
enum {
  AIR_SLP_PLAIN_FRAME = 1u,
  /* Also allow non-trapping modular arithmetic, where only the low lane
   * bits are observable. This cannot enable packing without PLAIN_FRAME.
   * Trapping and checked arithmetic must still be represented explicitly. */
  AIR_SLP_LANE_ARITH = 2u,
  /* Explicit producer confirmation that FP traps are not observable. The
   * pass still requires the ordinary private-frame and effect proof. */
  AIR_SLP_FMA_NONTRAPPING = 4u
};
typedef struct {
  unsigned max_packs;  /* 0 = default (16). */
  unsigned window;     /* 0 = default (512, clamped to <= 512). */
  unsigned max_values; /* 0 = default (4096, clamped to <= 4096). */
} AirSlpFrameCaps;

/* Opt-in in-place transform of valid, writable AIR. Returns count of 16-byte
 * straight-line packs. No allocation, no CFG changes, no change on miss.
 * Call BEFORE normal compilation. Unsupported targets decline. */
unsigned air_slp_pack_frame(AirTarget target, AirFunction *f,
                            unsigned certificate);
unsigned air_slp_pack_frame_ex(AirTarget target, AirFunction *f,
                               unsigned certificate,
                               const AirSlpFrameCaps *caps);
#ifdef __cplusplus
}
#endif
#endif
