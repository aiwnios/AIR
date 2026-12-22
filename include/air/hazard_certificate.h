/* Scheduler-facing hazard certificate for one basic block.
 *
 * The shared typed CIR (air/cir.h) analyzes exact value, storage-home,
 * volatile/atomic and control hazards. A certificate projects that graph onto
 * the AIR value ids of the block and closes it transitively, so a consumer can
 * ask whether two AIR values were proven reorderable without carrying the
 * whole CIR arena into the AIR pipeline.
 *
 * Reordering is proven only when BOTH values appear in the certificate, their
 * recorded AIR value fingerprints still match, and the later one has no direct
 * or transitive predecessor path to the earlier one. Anything else means "no
 * proof" and the consumer must keep its conservative ordering.
 *
 * Storage is caller-owned and variable-sized (up to AIR_CERT_MAX_NODES), so a
 * certificate can cover the full pre-RA scheduling window instead of the fixed
 * 64-node Apter view.
 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Largest CIR block a certificate covers; matches SCHED_WINDOW_FULL (256). */
#define AIR_CERT_MAX_NODES 256

typedef struct {
  /* Direct hazard edges, count rows of `words` 64-bit words each. */
  uint64_t *preds;
  /* Transitive predecessor closure: row hi has bit lo when lo precedes hi. */
  uint64_t *reach;
  /* AIR value id per slot; UINT32_MAX when the CIR node has no AIR value.
   * Unmapped slots still participate in `reach` so paths through them keep
   * their ordering. */
  uint32_t *air_ids;
  /* Fingerprint of the AIR value at build time; a consumer rejects the proof
   * when the value changed after the certificate was produced. */
  uint64_t *air_fps;
  uint32_t count;
} AirCirHazardCertificate;

static inline uint32_t air_cert_words(uint32_t count) {
  return (count + 63u) / 64u;
}

/* FNV-1a over the fields that define an AIR value's identity. Shared by the
 * certificate producer and consumer (ir.h wraps it for AirValue). */
static inline uint64_t air_hazard_fingerprint(unsigned op, unsigned type,
                                              unsigned a, unsigned b,
                                              unsigned c, int aux,
                                              uint64_t imm) {
  const uint64_t prime = UINT64_C(0x100000001b3);
  uint64_t h = UINT64_C(0xcbf29ce484222325);
  h = (h ^ op) * prime;
  h = (h ^ type) * prime;
  h = (h ^ a) * prime;
  h = (h ^ b) * prime;
  h = (h ^ c) * prime;
  h = (h ^ (unsigned)aux) * prime;
  h = (h ^ imm) * prime;
  return h;
}

/* Return true when the certificate proves `air_a` and `air_b` may be
 * reordered. False means unproven (or equal/unknown ids). Fingerprints are
 * checked by the consumer, which owns the AIR function. */
static inline int air_cir_certificate_proves_independent(
    const AirCirHazardCertificate *c, uint32_t air_a, uint32_t air_b) {
  if (!c || !c->count || !c->reach || !c->air_ids || air_a == air_b)
    return 0;
  int ia = -1, ib = -1;
  for (uint32_t i = 0; i < c->count; ++i) {
    if (c->air_ids[i] == air_a) ia = (int)i;
    if (c->air_ids[i] == air_b) ib = (int)i;
  }
  if (ia < 0 || ib < 0)
    return 0;
  uint32_t lo = (uint32_t)(ia < ib ? ia : ib);
  uint32_t hi = (uint32_t)(ia < ib ? ib : ia);
  uint32_t words = air_cert_words(c->count);
  return ((c->reach[(size_t)hi * words + lo / 64u] >> (lo % 64u)) & 1u) == 0;
}

#ifdef __cplusplus
}
#endif
