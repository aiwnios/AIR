#ifndef AIR_PGO_H
#define AIR_PGO_H

#include <stddef.h>
#include <stdint.h>

#include "ir.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AIR_PGO_MAGIC "AIPGO001"
#define AIR_PGO_MAGIC_LEN 8u
#define AIR_PGO_VERSION 1u
#define AIR_PGO_PROB_NEUTRAL 32768u

/* Consumer-agnostic binary profile entry mapping (name, cfg_hash, nblocks)
 * to accumulated 64-bit basic-block execution counts. */
typedef struct {
  char *name;
  uint64_t cfg_hash;
  unsigned nblocks;
  uint64_t *counts;
  uint16_t *branch_prob; /* Optional cached Q16 probabilities (nblocks, or NULL). */
} AirPgoEntry;

/* Thread-safe in-memory profile container backed by deterministic AIPGO001
 * little-endian binary profile files. */
typedef struct {
  AirPgoEntry *entries;
  unsigned count;
  unsigned cap;
  uint64_t total_execs;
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

/* Extended accumulation supporting a structural cfg_hash and optional cached
 * Q16 branch probabilities (may be NULL). */
int air_pgo_profile_add_ex(AirPgoProfile *prof, const char *name,
                           uint64_t cfg_hash, const uint64_t *counts,
                           unsigned nblocks, const uint16_t *branch_prob);

/* Thread-safe lookup for (name, nblocks). Copies nblocks counts into
 * caller-owned `counts_out` (may be NULL to query existence only) while
 * holding the profile lock. Returns 1 if found, 0 if absent or invalid. */
int air_pgo_profile_find(const AirPgoProfile *prof, const char *name,
                         unsigned nblocks, uint64_t *counts_out);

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
 * atomic replace). */
int air_pgo_profile_merge_save(const AirPgoProfile *prof, const char *path);

/* ---- CFG-aware hint derivation & attachment ---- */

/* Deterministic 64-bit FNV-1a structural CFG hash of f's block exit topology. */
uint64_t air_pgo_cfg_hash(const AirFunction *f);

/* Derive saturated uint32_t block_counts[] and Q16 branch_prob[] from
 * raw_counts[0..ncounts-1]. Requires ncounts == f->nb. Returns 1 on success. */
int air_pgo_derive_hints(const AirFunction *f, const uint64_t *raw_counts,
                         unsigned ncounts, AirPgoHints *out);

void air_pgo_hints_free(AirPgoHints *h);

/* Look up `name` in `prof` (preferring an exact cfg_hash match and falling back
 * to cfg_hash == 0 entries with matching nblocks), derive CFG-aware hints into
 * `out`, and attach `f->block_counts` and `f->branch_prob`. Returns 1 on match. */
int air_pgo_attach(AirFunction *f, const AirPgoProfile *prof,
                   const char *name, AirPgoHints *out);

/* ---- IR-level basic-block counter instrumentation ---- */

/* Append one AirValue to an AirFunction builder (used by emit_counter_ptr
 * callbacks). Returns the new value ID, or UINT32_MAX on OOM / overflow. */
unsigned air_pgo_emit_value(AirFunction *f, AirValue v);

/* Splice lightweight 64-bit block-entry counter increments (`cur = LOAD64(ptr);
 * next = ADD(cur, 1); STORE64(ptr, next)`) at the top of every basic block in `f`.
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

#ifdef __cplusplus
}
#endif

#endif /* AIR_PGO_H */
