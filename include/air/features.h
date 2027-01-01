#pragma once
#include <stdint.h>
#include <stddef.h>

/* Stable IDs, not masks. Explicit optimization requests are independent of
 * the target's ISA capability promise and the JIT promotion/tier policy.
 * Reserve the IDs agreed with native producers before wiring consumers;
 * this enum is not a serialized record and must grow by appending IDs. */
typedef enum {
  AIR_OPT_FEATURE_CROSS_SSA = 0,
  AIR_OPT_FEATURE_CROSS_ALLOC,
  AIR_OPT_FEATURE_CROSS_SIMD,
  AIR_OPT_FEATURE_CROSS_LOOP_LOANS,
  AIR_OPT_FEATURE_CROSS_SNAPSHOTS,
  AIR_OPT_FEATURE_VECTOR_SSA,
  AIR_OPT_FEATURE_KEEP_X,
  AIR_OPT_FEATURE_STRIPE_TILE,
  AIR_OPT_FEATURE_RETAINED_PRIVATE,
  AIR_OPT_FEATURE_IMMUTABLE_EXPORTS,
  AIR_OPT_FEATURE_DIRECT_ENTRY_LOCALS,
  AIR_OPT_FEATURE_DIRECT_RISC_FRAME,
  AIR_OPT_FEATURE_WIDE_FLOW,
  AIR_OPT_FEATURE_TIER_SCCP,
  AIR_OPT_FEATURE_NO_BITSET_DSE,
  AIR_OPT_FEATURE_NO_XBLK_RLE,
  AIR_OPT_FEATURE_NO_MSSA,
  AIR_OPT_FEATURE_CROSS_DIRECT_EXPORTS,
  AIR_OPT_FEATURE_LOOP_CACHE,
  AIR_OPT_FEATURE_NO_SCHED_HAZARD_CERT,
  /* Reserved for the independent resident phi-edge transfer experiment. */
  AIR_OPT_FEATURE_CROSS_EDGE_TRANSFERS,
  AIR_OPT_FEATURE_LOOP_FORWARD,
  AIR_OPT_FEATURE_ICACHE_TUNING,
  /* Requires the separate native C void-result witness. */
  AIR_OPT_FEATURE_VOID_RETURN,
  AIR_OPT_FEATURE_NARROW_STORE_LOAD,
  AIR_OPT_FEATURE_UNROLL_JAM,
  AIR_OPT_FEATURE_C_SROA_COPY_OUT,
  AIR_OPT_FEATURE_C_SROA_SNAPSHOT,
  AIR_OPT_FEATURE_REGIONAL_SPLIT,
  AIR_OPT_FEATURE_SOURCE_HINTS,
  AIR_OPT_FEATURE_X64_BUCKET_LAYOUT,
  /* IDs 31..33 reserved for independent frontend and CFG experiments. */
  AIR_OPT_FEATURE_DOMINATED_FACTS = 34,
  /* IDs 35..36 reserved for separate x64 conversion and load selectors. */
  AIR_OPT_FEATURE_X64_SCALAR_FP_MEM = 37,
  AIR_OPT_FEATURE_C_INLINE_CONSTANT_DISPATCH = 38,
  AIR_OPT_FEATURE_NO_SIBLING_TCO = 39, /* C producer veto, including late marking */
  AIR_OPT_FEATURE_C_DIRECT_SCALAR_HOMES = 40,
  /* Force the physical RBP chain. Does not authorize dropping any real
   * frame/scratch allocation on a shared or serialized function. */
  AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN = 41,
  AIR_OPT_FEATURE_X64_PAIR_RETURN = 42, /* Allow folding a dedicated SysV result home. */
  AIR_OPT_FEATURE_X64_ZEXT32,
  AIR_OPT_FEATURE_C_SCRUB_UNREACHABLE,
  AIR_OPT_FEATURE_C_OUTPUT_INLINE,
  AIR_OPT_FEATURE_CROSS_FIXEDPOINT,
  AIR_OPT_FEATURE_CROSS_FIXEDPOINT_DENSE,
  AIR_OPT_FEATURE_CROSS_FIXEDPOINT_LITERALS,
  AIR_OPT_FEATURE_X64_ABI_TRANSFER, /* C AOT: honor proven private SysV ABI transfers. */
  AIR_OPT_FEATURE_C_RECORD_SELECT_INLINE, /* Native C: join plain private records by value. */
  AIR_OPT_FEATURE_C_PRIVATE_RECORD_COPY, /* exact two-word snapshots in private C helpers */
  AIR_OPT_FEATURE_X64_LEAF_LINEAR, /* explicit bounded native leaf allocation policy */
  AIR_OPT_FEATURE_X64_LEAF_CHEAP, /* scalar native JIT canonical-home policy */
  AIR_OPT_FEATURE_COUNT
} AirOptFeatureId;
enum { AIR_OPT_FEATURE_WORDS = (AIR_OPT_FEATURE_COUNT + 63) / 64 };
/* Explicit native x64 register allocation policy. DEFAULT preserves the
 * existing optimizer tier/feature policy. AUCTION requests the existing
 * CrossSSA auction; the two leaf policies share the strict leaf proof. */
typedef enum {
  AIR_X64_RA_DEFAULT=0, AIR_X64_RA_AUCTION=1,
  AIR_X64_RA_LEAF_LINEAR=2, AIR_X64_RA_LEAF_CHEAP=3
} AirX64RaPolicy;
typedef struct { uint64_t words[AIR_OPT_FEATURE_WORDS]; } AirFeatures;

/* Payload for ICACHE_TUNING, not a layout enable or ELF placement proof.
 * align_plus1: 0 = default 64B, 1 = no header alignment, 5/6/7 = 16/32/64B.
 * pad: extra dead bytes for the placement-sensitivity experiment (0..64). */
typedef struct { uint8_t align_plus1, pad; } AirX64IcacheTuning;
static inline int air_x64_icache_tuning_valid(AirX64IcacheTuning t) {
  return (t.align_plus1 <= 1 || (t.align_plus1 >= 5 && t.align_plus1 <= 7)) &&
         t.pad <= 64;
}

static inline int air_features_test(const AirFeatures *features, AirOptFeatureId id) {
  unsigned n = (unsigned)id;
  return features && n < AIR_OPT_FEATURE_COUNT &&
      (features->words[n / 64] & (UINT64_C(1) << (n % 64))) != 0;
}
/* Return false for invalid IDs without modifying the record. */
static inline int air_features_set(AirFeatures *features, AirOptFeatureId id, int on) {
  unsigned n = (unsigned)id;
  if (!features || n >= AIR_OPT_FEATURE_COUNT) return 0;
  uint64_t mask = UINT64_C(1) << (n % 64);
  if (on) features->words[n / 64] |= mask;
  else features->words[n / 64] &= ~mask;
  return 1;
}
/* Only the final word may have unused bits. Avoid shifting by 64 at an
 * exact boundary; future multiword growth needs no helper changes. */
static inline int air_features_valid(const AirFeatures *features) {
  if (!features) return 0;
  unsigned rem = AIR_OPT_FEATURE_COUNT % 64;
  return !rem || !(features->words[AIR_OPT_FEATURE_WORDS - 1] >> rem);
}
