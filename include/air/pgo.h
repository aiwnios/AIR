#ifndef AIR_PGO_H
#define AIR_PGO_H

#include <stddef.h>
#include <stdint.h>

#include "block_ir.h"
#include "ir.h"

#ifdef __cplusplus
extern "C" {
#endif

/* AIPGO001 profile file, version 2:
 *   header: magic[8] | version u32 | nfuncs u32 | total_execs u64 | build_id u64 | reserved u64
 *   record: cfg_hash u64 | nblocks u32 | name_len u16 | flags u16 | name | counts u64[n] | branch_prob u16[n]
 * Version 1 (no build_id) profiles are rejected: they carry no build identity
 * and could silently apply counts collected from a different source/flags
 * configuration. `cfg_hash` stores a full air_pgo_fn_fingerprint(). */
#define AIR_PGO_MAGIC "AIPGO001"
#define AIR_PGO_MAGIC_LEN 8u
#define AIR_PGO_VERSION 2u
#define AIR_PGO_HEADER_SIZE 40u
#define AIR_PGO_PROB_NEUTRAL 32768u

/* AIRPGO02 block-map trailer, version 2 (appended to HCRT2.BIN):
 *   entries... | magic[8] | nfuncs u32 | total_counters u32 |
 *   payload_bytes u64 | build_id u64
 * The build id identifies the instrumented image so a training run records it
 * in the profile header and a later use run can reject a stale profile. */
#define AIR_PGO_MAP_MAGIC "AIRPGO02"
#define AIR_PGO_MAP_MAGIC_LEN 8u
#define AIR_PGO_MAP_ENTRY_HDR_SIZE 20u
#define AIR_PGO_MAP_FOOTER_SIZE 32u
#define AIR_PGO_MAX_INSTRUMENT_BLOCKS 4096u

/* Consumer-agnostic binary profile entry mapping (name, cfg_hash, nblocks)
 * to accumulated 64-bit basic-block execution counts. */
typedef struct {
  char *name;
  uint64_t cfg_hash;
  unsigned nblocks;
  uint64_t *counts;
  uint16_t *branch_prob; /* Optional cached Q16 probabilities (nblocks, or NULL). */
} AirPgoEntry;

/* Zero a profile entry before filling it in (owned pointers included). */
static inline void air_pgo_entry_init(AirPgoEntry *e) {
  if (e) *e = (AirPgoEntry){0};
}

/* Thread-safe in-memory profile container backed by deterministic AIPGO001
 * little-endian binary profile files. */
typedef struct {
  AirPgoEntry *entries;
  unsigned count;
  unsigned cap;
  uint64_t total_execs;
  uint64_t build_id; /* Identity of the instrumented build these counts came from. */
  unsigned *ht;
  unsigned ht_cap;
  uint32_t lock;
} AirPgoProfile;

/* Derived CFG-aware PGO hints ready to attach to AirFunction. */
typedef struct {
  uint32_t *block_counts; /* f->nb entries (saturated uint32_t). */
  uint16_t *branch_prob;  /* f->nb entries (Q16 taken probability [0..65535]). */
  unsigned nb;
} AirPgoHints;

/* ---- Profile container API ---- */

void air_pgo_profile_init(AirPgoProfile *prof);
void air_pgo_profile_free(AirPgoProfile *prof);

/* Accumulate counts[0..nblocks-1] into (name, nblocks) using saturating uint64
 * arithmetic. Returns 1 on success, 0 on invalid arguments or OOM. */
int air_pgo_profile_add(AirPgoProfile *prof, const char *name,
                        const uint64_t *counts, unsigned nblocks);

/* Extended accumulation supporting a function fingerprint (see
 * air_pgo_fn_fingerprint(); 0 means an unhashed legacy entry) and optional
 * cached Q16 branch probabilities (may be NULL). */
int air_pgo_profile_add_ex(AirPgoProfile *prof, const char *name,
                           uint64_t cfg_hash, const uint64_t *counts,
                           unsigned nblocks, const uint16_t *branch_prob);

/* Thread-safe lookup for (name, nblocks). Copies nblocks counts into
 * caller-owned `counts_out` (may be NULL to query existence only) while
 * holding the profile lock. Returns 1 if found, 0 if absent or invalid. */
int air_pgo_profile_find(const AirPgoProfile *prof, const char *name,
                         unsigned nblocks, uint64_t *counts_out);

/* Thread-safe name-only lookup for module-level call-edge layout planning.
 * Rejects ambiguous duplicate names across TUs (returns 0 if >1 entry matches).
 * Copies min(e->nblocks, buf_cap) block counts into counts_buf if non-NULL. */
int air_pgo_profile_find_by_name(const AirPgoProfile *prof, const char *name,
                                 uint64_t *entry_count_out,
                                 unsigned *nblocks_out,
                                 uint64_t *counts_buf, unsigned buf_cap);

/* Extended thread-safe lookup matching (name, nblocks, cfg_hash) (or
 * cfg_hash == 0 wildcard). Under the profile lock, copies nblocks entries into
 * caller-owned `counts_out` (if non-NULL) and `branch_prob_out` (if non-NULL;
 * fills AIR_PGO_PROB_NEUTRAL when no cached probabilities exist). If
 * `has_branch_prob_out` is non-NULL, stores 1 when cached probabilities were
 * present and 0 otherwise. Returns 1 if found, 0 otherwise. */
int air_pgo_profile_find_ex(const AirPgoProfile *prof, const char *name,
                            uint64_t cfg_hash, unsigned nblocks,
                            uint64_t *counts_out, uint16_t *branch_prob_out,
                            int *has_branch_prob_out);

/* Load an AIPGO001 binary profile file into `prof`, replacing prior entries. */
int air_pgo_profile_load(AirPgoProfile *prof, const char *path);

/* Losslessly merge `prof` with any existing AIPGO001 file at `path` (saturating
 * uint64 accumulation) and atomically replace `path` (POSIX rename / Windows
 * atomic replace). When a destination profile already exists its build
 * identity must equal `prof`'s; a fresh destination adopts it. Mixing an
 * anonymous profile with an identified one returns 0 instead of making the
 * header describe counts of unknown origin. */
int air_pgo_profile_merge_save(const AirPgoProfile *prof, const char *path);

/* ---- CFG-aware hint derivation & attachment ---- */

/* Deterministic 64-bit FNV-1a structural CFG hash of f's block exit topology. */
uint64_t air_pgo_cfg_hash(const AirFunction *f);

/* Derive the build identity stored in profile/map headers from a caller
 * configuration word (target ABI, optimization level, inline/tier switches...).
 * Both the instrumented and the profile-consuming build must pass the same
 * configuration word; the PGO environment variables themselves are excluded. */
uint64_t air_pgo_build_id(uint64_t config_bits);

/* Strong per-function identity: version tag, build id, function name, ABI
 * parameters, variables, block topology and every IR operand (opcode, type,
 * a/b/c, aux and non-address immediates). Two functions with identical block
 * topology but different constants, operators or call targets get different
 * fingerprints, so a profile trained on one source cannot be silently reused
 * for a changed source. Address-like AIR_IMM operands consumed as direct call
 * targets are excluded so ASLR/JIT layout does not destabilize the hash. */
uint64_t air_pgo_fn_fingerprint(const AirFunction *f, const char *name,
                               uint64_t build_id);

/* Set/query the build identity expected/produced by a profile. */
void air_pgo_profile_set_build_id(AirPgoProfile *prof, uint64_t build_id);
uint64_t air_pgo_profile_get_build_id(const AirPgoProfile *prof);

/* Derive saturated uint32_t block_counts[] and Q16 branch_prob[] from
 * raw_counts[0..ncounts-1]. Requires ncounts == f->nb. Returns 1 on success. */
int air_pgo_derive_hints(const AirFunction *f, const uint64_t *raw_counts,
                         unsigned ncounts, AirPgoHints *out);

void air_pgo_hints_free(AirPgoHints *h);

/* Look up `name` in `prof` by exact air_pgo_fn_fingerprint(f, name,
 * prof->build_id) match. Only when the profile carries no build identity
 * (build_id == 0) does it fall back to unhashed cfg_hash == 0 entries with
 * matching nblocks, preserving legacy tests; a fingerprinted profile never
 * wildcard-matches a changed function. Derives hints into `out` and attaches
 * `f->block_counts` and `f->branch_prob`. Returns 1 on match. */
int air_pgo_attach(AirFunction *f, const AirPgoProfile *prof,
                   const char *name, AirPgoHints *out);

/* ---- IR-level basic-block counter instrumentation ---- */

/* Append one AirValue to an AirFunction builder (used by emit_counter_ptr
 * callbacks). Returns the new value ID, or UINT32_MAX on OOM / overflow. */
unsigned air_pgo_emit_value(AirFunction *f, AirValue v);

/* Splice lightweight 64-bit block-entry counter increments
 * (`lock xadd [ptr], 1` via AIR_ATOMIC_RMW) at the top of every basic block in
 * `f`, so concurrently executing threads never lose counter updates.
 * `emit_counter_ptr(ctx, builder_f, block_idx)` emits IR value(s) producing the
 * uint64_t* address of block_idx's counter and returns that value ID (or
 * UINT32_MAX on failure). Leading AIR_ARG values stay at block entry; block
 * ranges, intra-block operands, exit results, AIR_CALL callees/args, and
 * vargc_val are remapped and validated via air_valid() before committing. */
int air_pgo_instrument_cb(AirFunction *f,
                          unsigned (*emit_counter_ptr)(void *ctx, AirFunction *f,
                                                       unsigned block_idx),
                          void *ctx);

/* Convenience wrapper for JIT/direct memory counters: splices AIR_IMM(&counters[b])
 * increments for b = 0..f->nb-1 (requires f->nb <= max_counters). */
int air_pgo_instrument_direct(AirFunction *f, uint64_t *counters,
                              unsigned max_counters, unsigned *used_out);
/* Non-atomic variant for Tier-1 JIT live-PGO heuristic counters: avoids
 * per-block LOCK/barrier stalls while preserving single-thread exactness. */
int air_pgo_instrument_direct_relaxed(AirFunction *f, uint64_t *counters,
                                      unsigned max_counters, unsigned *used_out);

/* ---- AOT block-map, counter-session & LE serialization ---- */

typedef struct {
  char *name;
  uint64_t cfg_hash;
  uint32_t base_idx;
  uint32_t nb;
  uint32_t pending; /* Internal: a function is not yet ready to publish. */
} AirPgoMapFn;

/* AOT function-to-counter block map with deterministic little-endian
 * AIRPGO02 serialization. Reserve/finalize and serialize are synchronized.
 * Inspect fields or free/replace the map only with other users quiescent. */
typedef struct {
  AirPgoMapFn *fns;
  uint32_t count; /* Includes in-flight instrumentation reservations. */
  uint32_t cap;
  uint32_t total_counters; /* Index high-water mark, including holes. */
  uint32_t max_counters; /* 0 = UINT32_MAX. */
  /* Bound of the counter buffer currently bound to a session, if known.
   * pgo_map_alloc() reserves nothing past it; 0 means no extra bound. */
  uint32_t counter_limit;
  uint32_t pending_count;
  uint32_t lock;
  uint64_t build_id; /* Embedded in the AIRPGO02 trailer for training runs. */
} AirPgoMap;

void air_pgo_map_init(AirPgoMap *map, uint32_t max_counters);
void air_pgo_map_free(AirPgoMap *map);

/* Set the build identity carried by the block map into HCRT2.BIN. */
void air_pgo_map_set_build_id(AirPgoMap *map, uint64_t build_id);

/* Reserve `nb` contiguous counters for `(name, cfg_hash)`. Returns 1 on success
 * and writes the starting counter index to `*base_idx_out`. */
int air_pgo_map_alloc(AirPgoMap *map, const char *name, uint32_t nb,
                      uint64_t cfg_hash, uint32_t *base_idx_out);

/* Encode `map` in deterministic little-endian wire format followed by a
 * 32-byte AIRPGO02 footer into a newly malloc()d buffer. Returns 1 on success.
 * Returns 0 (retry after instrumentation completes) while a reservation is
 * in flight, so an incomplete training map cannot be published. */
int air_pgo_map_serialize(const AirPgoMap *map, uint8_t **buf_out,
                          size_t *size_out);

/* Append the serialized AIRPGO02 block-map trailer to `path`. Writes total
 * trailer byte count to `*bytes_written_out` if non-NULL. Returns 1 on ok. */
int air_pgo_map_append_file(const AirPgoMap *map, const char *path,
                            size_t *bytes_written_out);

/* Decode an AIRPGO02 block-map trailer from the tail of `image[0..size)`,
 * replacing `map->fns` on success and leaving `map` unchanged on failure.
 * Replace only when no code or worker is using the previous mapping. */
int air_pgo_map_deserialize(AirPgoMap *map, const void *image, size_t size);

typedef struct {
  uint32_t executed_fns;
  uint32_t total_fns;
  uint64_t run_execs;
} AirPgoFlushStats;

typedef struct {
  uint32_t matched;
  uint32_t hot;
  uint32_t cold;
  uint32_t missed;
  uint64_t total_execs;
} AirPgoUseStats;

/* Shared AOT/JIT PGO session managing a block-map, counter buffer, lazy
 * thread-safe AIPGO001 profile loading, attachment stats, and profile flush. */
typedef struct {
  AirPgoMap map;
  uint64_t *counters;
  uint32_t counter_cap;
  uint32_t owns_counters;
  uint32_t flushed;
  AirPgoProfile use_prof;
  char *use_path;
  uint32_t use_lock;
  int use_loaded;
  int use_has_data;
  uint64_t build_id; /* Expected build identity for loaded profiles. */
  uint32_t stat_matched;
  uint32_t stat_hot;
  uint32_t stat_cold;
  uint32_t stat_missed;
} AirPgoSession;

/* Counter storage is borrowed unless allocated by the session. Supply aligned
 * 64-bit counters and keep storage valid and bound at a fixed address while
 * generated code or a flush may access it. Init, rebind, allocate and free
 * require all such producers and consumers to be quiescent. */
void air_pgo_session_init(AirPgoSession *sess, uint64_t *counters,
                          uint32_t max_counters);
void air_pgo_session_free(AirPgoSession *sess);

/* Set the expected build identity (and the identity written by map/flush).
 * A loaded profile whose header identity differs is rejected when hints are
 * attached, never silently reused. */
void air_pgo_session_set_build_id(AirPgoSession *sess, uint64_t build_id);

/* Bind an external counter buffer (or pass NULL to unbind). */
int air_pgo_session_bind_counters(AirPgoSession *sess, uint64_t *counters,
                                  uint32_t counter_cap);

/* Allocate and zero-initialize an owned counter buffer sized to
 * `sess->map.total_counters`. Returns 1 on success. */
int air_pgo_session_alloc_counters(AirPgoSession *sess);

/* Configure the AIPGO001 profile path used by air_pgo_session_use_profile()
 * and air_pgo_session_attach(). Resets cached load state. */
int air_pgo_session_set_use_path(AirPgoSession *sess, const char *path);

/* Thread-safe lazy loader returning the active AirPgoProfile, or NULL if no
 * use_path is set or loading failed. */
AirPgoProfile *air_pgo_session_use_profile(AirPgoSession *sess);

/* Attach PGO hints to `f` via `sess` and update matched/hot/cold/missed stats. */
int air_pgo_session_attach(AirPgoSession *sess, AirFunction *f,
                           const char *name, AirPgoHints *hints_out);

/* Snapshot current attachment statistics. */
void air_pgo_session_use_stats(const AirPgoSession *sess, AirPgoUseStats *out);

/* Idempotently aggregate `sess->counters` using `sess->map` and merge-save to
 * `gen_path`. Each mapped counter is sampled once with a relaxed atomic load;
 * statistics and persisted counts use that same sample. Concurrent writers
 * must update counters atomically. For final counts or non-atomic writers,
 * quiesce the producers before flushing; live samples are not simultaneous.
 * Returns 1 on success, 0 on skip/already-flushed/error. A flush attempted
 * while reservations are in flight can be retried later. */
int air_pgo_session_flush(AirPgoSession *sess, const char *gen_path,
                          AirPgoFlushStats *stats_out);

/* ---- Generic AOT IR counter-pointer splicing ---- */

typedef struct {
  int data_idx;
} AirPgoCounterPtrCtx;

/* Default counter-pointer callback for air_pgo_instrument_cb(): emits
 * AIR_DATA_ADDR(ctx->data_idx) -> AIR_LOAD(8) -> + block_idx*8. */
unsigned air_pgo_emit_counter_ptr(void *ctx, AirFunction *f,
                                  unsigned block_idx);

/* Backend slot-reservation hook invoked by air_pgo_instrument_fn() after
 * reserving [base_idx, base_idx + nblocks) in `map`. The caller owns any
 * side effects of the hook; do not use that counter range on failure. */
typedef int (*AirPgoReserveSlotFn)(void *ctx, uint32_t base_idx,
                                   uint32_t nblocks, int *data_idx_out);

/* Generic AOT IR basic-block counter instrumentation driver:
 *   1. Enforces block/value/asm/pin guards (f->nb in [1..4096], !f->nasms,
 *      !f->npins, f->nv + f->nb * 8 <= AIR_MAX_VALUES).
 *   2. Reserves f->nb counters in `map` under (fn_name, cfg_hash).
 *   3. Invokes `reserve_slot(ctx, base_idx, f->nb, &data_idx)` if non-NULL.
 *   4. Splices block-entry increments via `emit_counter_ptr` (or
 *      air_pgo_emit_counter_ptr(&slot_ctx) when `emit_counter_ptr` is NULL).
 *   5. Recomputes liveness (`alloc->last[]`) via air_optimize_target_scratch()
 *      when `alloc` is non-NULL.
 * Publishes the reservation only after the IR and liveness are ready. On
 * guard/callback/OOM failure the IR and allocation are unchanged (optimizer
 * scratch is workspace and may grow). The pending map
 * entry is removed, without moving any other counter range. A failed interior
 * range leaves a hole until all higher ranges are removed. Hooks may reserve
 * other counters, but must not replace or free this map. */
int air_pgo_instrument_fn(
    AirFunction *f, AirPgoMap *map, const char *fn_name,
    uint64_t cfg_hash, int has_cfg_hash,
    AirAllocation *alloc, AirOptimizerScratch *opt_scratch,
    AirPgoReserveSlotFn reserve_slot,
    unsigned (*emit_counter_ptr)(void *ctx, AirFunction *f,
                                 unsigned block_idx),
    void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* AIR_PGO_H */
