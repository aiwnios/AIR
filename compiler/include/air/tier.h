/* Multi-architecture tiered JIT compilation subsystem for AIR.
 *
 * Lifecycle:
 *   Tier 0 (Baseline):
 *     Minimal-latency baseline compile (no SSA, LICM, inlining, or scheduling).
 *     Publishes an immutable RX entry stub that tail-jumps through an atomic
 *     RW dispatch pointer (`te->target`) to a countdown prefix + Tier-0 body.
 *
 *   Tier 1 (Warm Optimizing):
 *     Runs host leaf-inlining (if provided), target optimization, global SSA,
 *     fast Apter-64 list scheduling (`AIR_SCHED_MODE_FAST`), and sibling TCO.
 *     Atomically updates `te->target` to a Tier-1 countdown prefix + body.
 *
 *   Tier 2 (Hot Optimizing + PGO + E-Graph):
 *     Synthesizes runtime PGO block execution counts from observed call counts
 *     and loop backedges, runs global SSA, bounded multi-pass LICM, e-graph
 *     saturation + bidirectional scheduling (`AIR_SCHED_MODE_EGRAPH`), and
 *     sibling TCO. Atomically updates `te->target` to the Tier-2 body (zero
 *     counter overhead) or, when Tier 3 is enabled, a Tier-2 countdown prefix
 *     whose slowpath promotes to Tier 3.
 *
 *   Tier 3 (Super-Aggressive, opt-in):
 *     Disabled by default (`AirTierConfig.enable_t3 == 0`). When enabled it
 *     runs the aggressive bucket: bounded unroll (larger caps remain parked), certified SLP,
 *     optional jump-threading / rematerialization host hooks, another
 *     inlining round, deeper LICM, and e-graph scheduling. Publishes the final
 *     body and frees the IR snapshot.
 *
 * Supported targets:
 *   AIR_TARGET_X64_SYSV, AIR_TARGET_X64_WIN64, AIR_TARGET_AARCH64,
 *   AIR_TARGET_RV64, AIR_TARGET_S390X.
 */
#ifndef AIR_TIER_H
#define AIR_TIER_H

#include "air.h"
#include "block_sched.h"
#include "block_slp.h"
#include "block_ssa.h"
#include "block_unroll.h"
#include "pgo.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  AIR_TIER_STATE_T0 = 0,
  AIR_TIER_STATE_COMPILING_T1 = 1,
  AIR_TIER_STATE_T1 = 2,
  AIR_TIER_STATE_COMPILING_T2 = 3,
  AIR_TIER_STATE_T2 = 4,
  AIR_TIER_STATE_COMPILING_T3 = 5,
  AIR_TIER_STATE_T3 = 6,
} AirTierState;

/* Host-supplied static data or external symbol/veneer descriptor. */
typedef struct {
  int kind;             /* Opaque host-defined blob kind (0 = ordinary data). */
  size_t len;           /* Payload bytes in data section (0 for external/veneer refs). */
  size_t align;         /* Alignment in bytes (0 defaults to 8). */
  size_t off;           /* Assigned by AIR relative to data_off for payload blobs. */
  const uint8_t *bytes; /* Payload bytes copied into data region (or NULL). */
  void *user;           /* Opaque host pointer (e.g. external callee entry). */
} AirTierDataBlob;

enum {
  AIR_TIER_PGO_STATIC = 0,  /* Synthesized from call counts + loop backedges. */
  AIR_TIER_PGO_LIVE = 1,    /* Derived from measured Tier-1 basic-block counters. */
  AIR_TIER_PGO_PROFILE = 2, /* Derived from pre-seeded AirPgoProfile. */
};

/* Why a tier transition happened. */
typedef enum {
  AIR_TIER_REASON_NONE = 0,     /* Tier never promoted. */
  AIR_TIER_REASON_COUNTDOWN = 1,/* Countdown prefix expired. */
  AIR_TIER_REASON_EXPLICIT = 2, /* air_tier_promote() request. */
  AIR_TIER_REASON_SKIP_T1 = 3,  /* Direct T0->T2 due to skip_t1. */
  AIR_TIER_REASON_FALLBACK = 4, /* Target tier failed; best published tier kept. */
} AirTierPromoteReason;

/* Optional per-function tier telemetry (TP-2). Caller-owned; pass through
 * AirTierConfig.telemetry. NULL means disabled and no counters are touched.
 * One record per entry: read/export only after its promotion writers quiesce. */
typedef struct {
  uint64_t compile_ns;    /* Wall time spent compiling this tier. */
  uint64_t entry_count;   /* Calls consumed by this tier's countdown. */
  uint64_t backedge_count;/* PGO-weighted backedges observed at promotion. */
  uint32_t threshold;     /* Countdown threshold for this tier (0 for T3 final). */
  int32_t counter_left;   /* Counter value when the transition was recorded. */
  uint8_t published;      /* Tier body was successfully published. */
  uint8_t reason;         /* AirTierPromoteReason. */
} AirTierTelemetryTier;

typedef struct {
  AirTierTelemetryTier tier[4];
  uint64_t promotions;     /* Successful tier transitions (T1..T3). */
  uint32_t t3_threshold;   /* Initial T2->T3 countdown (0 when T3 disabled). */
  int32_t t3_counter_left; /* T2 counter when T3 was published. */
  uint8_t t3_enabled;
} AirTierTelemetry;

/* Zero a telemetry record before passing it to air_tier_compile(). */
void air_tier_telemetry_init(AirTierTelemetry *t);
/* Render a CSV header+rows. Returns the total length excluding the NUL; a
 * return value >= cap means the output was truncated. */
size_t air_tier_telemetry_csv(const AirTierTelemetry *t, const char *name,
                              char *buf, size_t cap);

typedef struct {
  AirSchedStats sched;
  AirSsaStats ssa;
  unsigned licm_hoists;
  unsigned inlined_calls;
  unsigned unrolled_loops;
  unsigned unroll_added_values;
  unsigned slp_widenings;
  unsigned jump_threads;
  unsigned remats;
  size_t code_bytes;
  size_t total_bytes;
  uint8_t pgo_source; /* AIR_TIER_PGO_* used for this promotion. */
} AirTierPromoteStats;

typedef struct {
  void *ctx;
  /* Allocate code+data memory. Supports both unified RWX-until-flush buffers
   * (rw_out == exec_out) and dual-mapped W^X buffers (rw_out != exec_out).
   * Returns an opaque host handle, or NULL on OOM. */
  void *(*alloc_code)(void *ctx, size_t size, size_t align,
                      uint8_t **rw_out, void **exec_out);
  void (*free_code)(void *ctx, void *handle);
  /* Flush instruction cache and/or transition RW mapping to RX before execute. */
  void (*flush_code)(void *ctx, uint8_t *rw, void *exec, size_t size);
  /* Optional relocation / veneer hook called after code+data copy and standard
   * internal data reloc patching, before flush_code.
   *
   * Reloc sites in `relocs[0..nrelocs-1]` are relative to `code_off`, so the
   * instruction site is `base_rw + code_off + r->site` (exec PC:
   * `(const uint8_t *)exec + code_off + r->site`).
   *
   * If external/short calls exceed PC-relative range and need veneer space
   * between `veneer_off` and `data_off` (currently `data_off - veneer_off` bytes
   * available), set `*extra_veneer_bytes`, set `*need_retry_out = 1`, and
   * return 0; AIR frees the buffer, advances `data_off`, reallocates, and
   * retries. Return 1 on success, 0 with `*need_retry_out = 0` on fatal error. */
  int (*patch_relocs)(void *ctx,
                      uint8_t *base_rw,
                      const void *exec,
                      size_t code_off,
                      size_t veneer_off,
                      size_t data_off,
                      const AirReloc *relocs,
                      size_t nrelocs,
                      AirTierDataBlob *blobs,
                      size_t nblobs,
                      size_t *extra_veneer_bytes,
                      int *need_retry_out);
  /* Optional leaf-inlining hook invoked on cloned IR before Tier 1 / Tier 2 opts. */
  unsigned (*inline_fn)(void *ctx, AirFunction *f);
  /* Optional SLP hook. Invoked at Tier 1+ only when both this hook and a
   * typed-CIR provenance certificate are supplied. Must respect AirSlpCaps. */
  unsigned (*slp_fn)(void *ctx, AirFunction *f, const AirSlpCaps *caps,
                     const AirSlpCertificate *cert);
  /* Optional Tier-3 hooks (jump threading / rematerialization). Invoked only
   * when Tier 3 is explicitly enabled and the corresponding disable bit is 0.
   * Each returns the number of rewrites it performed. */
  unsigned (*jump_thread_fn)(void *ctx, AirFunction *f);
  unsigned (*remat_fn)(void *ctx, AirFunction *f);
  /* Optional telemetry hook invoked after atomic publication of Tier 1/2/3. */
  void (*on_promote)(void *ctx, const char *name, uint8_t from_tier,
                     uint8_t to_tier, void *exec,
                     const AirTierPromoteStats *stats);
} AirTierHost;

typedef struct {
  uint32_t t0_threshold; /* Calls at T0 before T0->T1 (0 = default: 4 if loop else 16). */
  uint32_t t1_threshold; /* Calls at T1 before T1->T2 (0 = default: t0*2 if loop else t0*8). */
  uint32_t t2_threshold; /* Calls at T2 before T2->T3 (0 = default: t1*2). Tier 3 only. */
  int t1_sched_mode;     /* 0 = default (AIR_SCHED_MODE_FAST), 1..3 = AirSchedMode, -1 = OFF. */
  int t2_sched_mode;     /* 0 = default (AIR_SCHED_MODE_EGRAPH), 1..3 = AirSchedMode, -1 = OFF. */
  int t3_sched_mode;     /* 0 = default (AIR_SCHED_MODE_EGRAPH), 1..3 = AirSchedMode, -1 = OFF. */
  const char *name;      /* Optional function name for diagnostics / on_promote. */
  uint8_t enable_t3;     /* 0 = Tier 3 disabled (default); 1 = allow T2->T3 promotion. */
  uint8_t direct_patch;  /* W^X-safe low-overhead mode: updates optional dispatch_slot and
                          * returns the highest published tier body directly once it
                          * stabilizes (Tier 2 when Tier 3 is disabled, Tier 3 otherwise). */
  void *volatile *dispatch_slot; /* Optional RW function-pointer slot updated atomically on promotion. */
  uint8_t skip_t1;       /* Promote directly T0 -> T2 once t0_threshold expires. */
  int enable_live_pgo;   /* 0 = default (enabled), > 0 = enabled, < 0 = disabled. */
  AirPgoProfile *pgo_profile; /* Optional external PGO profile (seed &/or record). */
  uint8_t disable_unroll; /* 0 = bounded known-trip unroll in Tier 1/2 (default). */
  AirUnrollCaps unroll_caps; /* Zero fields = air_unroll_caps_default(). */
  uint8_t disable_slp;    /* 0 = run the host SLP hook when certified (default). */
  AirSlpCaps slp_caps;    /* Zero fields = air_slp_caps_default(). */
  const AirSlpCertificate *slp_certificate; /* NULL = SLP is a no-op. */
  AirUnrollCaps t3_unroll_caps; /* Tier 3 unroll caps; zero = large defaults. */
  AirSlpCaps t3_slp_caps;       /* Tier 3 SLP caps; zero = air_slp_caps_default(). */
  const AirSlpCertificate *t3_slp_certificate; /* Falls back to slp_certificate. */
  uint8_t disable_jump_thread; /* 0 = run host jump_thread_fn in Tier 3 if present. */
  uint8_t disable_remat;       /* 0 = run host remat_fn in Tier 3 if present. */
  AirTierTelemetry *telemetry; /* Optional TP-2 output; NULL keeps telemetry off. */
} AirTierConfig;

typedef struct AirTierEntry AirTierEntry;

/* Return 1 if `target` supports multi-arch tiered JIT emission, 0 otherwise. */
int air_tier_supported(AirTarget target);

/* Deep-clone all owned arrays of `src` into `dst`. Non-owning callbacks and PGO
 * pointers are cleared so the snapshot can safely outlive the frontend context.
 * Returns 1 on success, 0 on OOM. */
int air_function_clone(const AirFunction *src, AirFunction *dst);

/* Free all arrays owned by `f` and zero the struct. */
void air_function_free(AirFunction *f);

/* Compile `f` at Tier 0 and return an initialized AirTierEntry, or NULL on error. */
AirTierEntry *air_tier_compile(AirTarget target, const AirFunction *f,
                               const AirTierDataBlob *blobs, size_t nblobs,
                               const AirTierConfig *cfg,
                               const AirTierHost *host,
                               AirCompileError *error);

/* Return the callable entry point (the immutable entry stub, or direct Tier-2
 * body once T2 is published when `cfg->direct_patch` was enabled). */
void *air_tier_entry_code(const AirTierEntry *te);

/* Always return the immutable Tier-0 entry stub address. */
void *air_tier_entry_stub(const AirTierEntry *te);

/* Atomically load the current dispatch target (T0 prefix, T1 prefix, or T2 body). */
void *air_tier_entry_target(const AirTierEntry *te);

/* Return the current published tier level (0, 1, 2, or 3). */
uint8_t air_tier_entry_level(const AirTierEntry *te);

/* Return the raw atomic state (`AIR_TIER_STATE_*`). */
uint8_t air_tier_entry_state(const AirTierEntry *te);

/* Return live Tier-1 PGO counters (or NULL if Tier 1 was not instrumented). */
const uint64_t *air_tier_entry_pgo_counters(const AirTierEntry *te,
                                            unsigned *nblocks_out);

/* Return derived Tier-2 PGO hints (or NULL if Tier 2 used static synthesis or
 * has not yet promoted). */
const AirPgoHints *air_tier_entry_pgo_hints(const AirTierEntry *te);

/* Explicitly trigger promotion to `target_tier` (1, 2, or 3). Tier 3 requires
 * `enable_t3`. Returns 1 if promoted or already at/above `target_tier`, 0 on
 * error, disabled Tier 3, or concurrent compilation conflict. */
int air_tier_promote(AirTierEntry *te, uint8_t target_tier);

/* Release all code buffers (via host->free_code), retained snapshot, and entry. */
void air_tier_entry_free(AirTierEntry *te);

#ifdef __cplusplus
}
#endif

#endif /* AIR_TIER_H */
