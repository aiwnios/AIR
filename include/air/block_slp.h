/* Policy contract for an optional SLP-style widening pass.
 *
 * The pass itself may live in a client (the AIRcc C23 optimizer lane). AIR
 * owns only the policy shape so every client applies the same profitability
 * guards and code-growth cap:
 *   - only straight-line, side-effect-free value groups with proven
 *     independence and no address/control-flow escapes;
 *   - the result must not add basic blocks;
 *   - added values and widenings must stay under the caps below;
 *   - a caller with PGO may use block_counts/branch_prob to prefer hot groups,
 *     but cold blocks must not be widened.
 *
 * The pass is a strict no-op unless the client also supplies a typed-CIR
 * provenance certificate. AIR treats the certificate as opaque: the SLP
 * implementation that produced it validates it. A hook returns the number of
 * widenings it performed; 0 means it declined. */
#pragma once

typedef struct {
  unsigned max_growth_values; /* Added AIR values (0 = default). */
  unsigned max_growth_blocks; /* Added AIR blocks; SLP should use 0 growth. */
  unsigned max_widenings;     /* Widened groups per function (0 = default). */
} AirSlpCaps;

/* Opaque to AIR. Defined and checked by the SLP client that consumed the
 * frontend's typed CIR provenance. A NULL pointer means "not certified". */
typedef struct AirSlpCertificate AirSlpCertificate;

static inline AirSlpCaps air_slp_caps_default(void) {
  return (AirSlpCaps){.max_growth_values = 256,
                      .max_growth_blocks = 0,
                      .max_widenings = 8};
}
