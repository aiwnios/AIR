#ifndef AIR_E2K_H
#define AIR_E2K_H

#include <stdint.h>

#ifndef AIR_EXPERIMENTAL_E2K_SSA
#define AIR_EXPERIMENTAL_E2K_SSA 1
#endif
#ifndef AIR_EXPERIMENTAL_E2K_UNROLL
#define AIR_EXPERIMENTAL_E2K_UNROLL 1
#endif
#ifndef AIR_EXPERIMENTAL_E2K_PACKED
#define AIR_EXPERIMENTAL_E2K_PACKED 1
#endif

/* Opt-in E2K backend optimization flags (AirFunction.e2k_opt_flags).
 * Zero retains legacy stock behavior. AIR reads no environment variable and
 * has no in-tree policy producer: embedders (Aiwnios) set the bits on the
 * AirFunction they hand to the backend, and unit tests set them directly. */
enum {
  AIR_E2K_OPT_ALLOC_RR    = 1u << 0, /* Anti-dep RR GPR allocation + 192-GPR pool */
  AIR_E2K_OPT_GREG_SPILL  = 1u << 1, /* Local-global %g18..%g31 scratch/spill + hot AirVars */
  AIR_E2K_OPT_V5_PIPES    = 1u << 2, /* E8C2 v5 6-wide FP, v5 timings, compound ops */
  AIR_E2K_OPT_SCHED_L1    = 1u << 3, /* Resource-aware LTS/CDS/cluster VLIW scheduler */
  AIR_E2K_OPT_SCHED_L2    = 1u << 4, /* Multi-pass best-of-K scheduler + wider REGION */
  AIR_E2K_OPT_IFCONV      = 1u << 5, /* Predicated if-conversion + safe ,sm + pred rotation */
  AIR_E2K_OPT_IPD_POLICY  = 1u << 6, /* Cycle-lead DISP+CT + smart SS.ipd prefetch control */
  AIR_E2K_OPT_ADDR_FOLD   = 1u << 7, /* [base+imm] load/store folding & private frame buckets */
  AIR_E2K_OPT_FP_OPT      = 1u << 8, /* Exact I2F/U2F fold, pow2 FDIV->FMUL & int pow2, pred/tmp rotation */
  AIR_E2K_OPT_CALLEE_SAVED = 1u << 9, /* Callee-saved guest register bank in %g26..%g31 */
  AIR_E2K_OPT_TCO          = 1u << 10, /* Jump-only tail-call optimization (ct %ctpr1 with restored frame) */
  AIR_E2K_OPT_PLS_PRED     = 1u << 11, /* PLS0 (landp) zero-ALU compound predicate logic fusion */
  AIR_E2K_OPT_HW_LOOP      = 1u << 12, /* E2K-v5 %lsr/%lsr1 hardware counted loops (zero cmp->ct stall) */
  AIR_E2K_OPT_DAM          = 1u << 13, /* E2K-v5 DAM (mas=0x4 lock + mas=0x3 check) speculative load hoisting */
  AIR_E2K_OPT_AAU          = 1u << 14, /* E2K-v5 AAU/APB autonomous stream-DMA prefetch for %lsr1 loops */
  AIR_E2K_OPT_T9_BRANCH    = 1u << 15  /* Type-9 ctcond (%MLOCK || [~]%cmpN) 0c not-taken guards (real silicon) */
};

/* Optional caller-owned output for AIR_TARGET_E2K. Supply at least f->nb
 * entries and keep both the map and its buffer alive through compilation.
 * On success offsets[k] is the byte offset of original AIR block k, relative
 * to code.bytes, or UINT32_MAX when no distinct reachable packet survives.
 * Block zero is entered AFTER the prologue. An address materialized by a
 * reachable AIR_LADDR also counts as an entry; unknown indirect jumps do not
 * invent additional edges. Never use these internal offsets as ABI entries.
 * Failure, other targets and entries past f->nb leave the buffer untouched.
 * NULL AirFunction.e2k_blocks avoids the reachability pass entirely. */
typedef struct AirE2kBlockMap {
  uint32_t *offsets;
  unsigned capacity;
} AirE2kBlockMap;

/* Static instruction counts, not bytes transferred or dynamic events.
 * The counters in one profile fit in 32 bits (AIR_MAX_BYTES per image).
 * Use wider accumulators when aggregating multiple functions. */
typedef struct {
  uint32_t loads, stores;
} AirE2kAccesses;

/* Optional caller-owned output for AIR_TARGET_E2K. Initialize to zero and
 * assign AirFunction.e2k_stats before compilation. Keep it alive until the
 * compile returns; no backend retains it. Success REPLACES the snapshot,
 * including through integer legalization and air_compile_copy. Failure and
 * other targets leave it untouched. Do not share a writable sink between
 * concurrent compilations. Enabling this emits no extra guest instructions. */
typedef struct AirE2kStats {
#if AIR_EXPERIMENTAL_E2K_SSA
  /* Rewritten input AIR, before ordinary scheduling/allocation. */
  uint32_t ssa_slots, ssa_merge_live_ins;
  uint32_t ssa_loads, ssa_stores, ssa_dead_stores;
#endif
  uint32_t code_bytes, padding_bytes;
  uint32_t packet_count, padding_packets;
  uint32_t alu_slots, nop_cycles;
  uint32_t channels[6];  /* ALS operations issued per channel (memory included). */
  uint32_t occupancy[7]; /* Packets with 0..6 active ALU slots, including padding. */

  /* Classifies this function, never an indirect callee. Each call site
   * jumps to its target; it is not an e2k hardware call instruction.
   * Includes conditional bounds reporters, even if never taken at runtime. */
  uint32_t is_leaf, call_sites, return_sites;
  uint32_t frame_bytes;    /* Peak static software stack reservation. */
  uint32_t gpr_high_water; /* Exclusive allocator bound, including ABI/scratch. */
  uint32_t window_gprs;    /* Actual setwd size in GPRs, rounded to pairs. */
  uint32_t spill_slots, save_slots; /* Reserved 8-byte SSA and call-save slots. */

  AirE2kAccesses memory; /* All emitted loads/stores, including those below. */
  AirE2kAccesses spills; /* Actual SSA reloads/spills, excluding caller saves. */
  AirE2kAccesses caller_saves, return_pc, caller_fp;
  AirE2kAccesses variables, argument_homes, outgoing_args;
  /* Only accesses whose source address is an explicit AIR_FRAME_ADDR.
   * Indirect aliases and general guest pointers remain in memory only. */
  AirE2kAccesses direct_frame;
#if AIR_EXPERIMENTAL_E2K_UNROLL
  /* Optional counted-loop versioning. Zero means no loop was changed.
   * Duplicated-body counters include the wide backedge, not its prelude. */
  uint32_t unroll_factor, unroll_exact_iterations;
  uint32_t unroll_body_packets, unroll_body_alu_slots, unroll_body_nop_cycles;
#endif
#if AIR_EXPERIMENTAL_E2K_PACKED
  uint32_t packed_alu, packed_quad_loads, packed_quad_stores, packed_banks;
  uint32_t packed_bulk, packed_dual, packed_peak_loads, packed_peak_stores;
#endif
  uint32_t dam_spec_loads, aau_streams;
} AirE2kStats;

#endif
