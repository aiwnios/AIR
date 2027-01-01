#include "private.h"
#include <stdio.h>
#include <time.h>
#if defined(_WIN32)
#include <windows.h>
#endif
#include "air/tier.h"
#include "air/tier_observe.h"
#include "tier_prepare.h"
#if defined(AIR_TIER_OWNER_QUEUE_TEST) && defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
#include "scalar_profile.h"
#endif
#include "air/block_ssa.h"
#include "air/block_aa.h"
#include "air/block_licm.h"
#include "air/block_tco.h"
#include "air/block_cfg.h"
#include "air/block_vectorize_counted.h"
#include "air/block_slp_f32.h"
#include "air/integer_lowering.h"
#include "air/block_svec.h"
#include "air/emitters/x86_64.h"
#include "air/emitters/risc64.h"
#include "air/emitters/s390x.h"

struct AirTierEntry {
  void *volatile target;        /* Atomic dispatch target read by entry stub. */
  int32_t counter;              /* Tier-0 -> Tier-1 countdown. */
  int32_t t1_counter;           /* Tier-1 -> Tier-2 countdown. */
  int32_t t2_counter;           /* Tier-2 -> Tier-3 countdown (Tier 3 only). */
  int32_t state;                /* AIR_TIER_STATE_* (atomic CAS). */
  uint8_t active_tier;          /* Actual published tier (0..3; atomic). */
  uint32_t t0_calls;            /* Initial T0 threshold (used for PGO entry count). */
  uint32_t t1_calls;            /* Initial T1 threshold (used for PGO entry count). */
  uint32_t t2_calls;            /* Initial T2 threshold (Tier 3 only). */
  AirTarget target_arch;
  int t1_sched_mode;
  int t2_sched_mode;
  int t3_sched_mode;
  uint8_t direct_patch;
  uint8_t skip_t0;
  uint8_t skip_t1;
  uint8_t has_loop;
  uint8_t enable_t3;
  uint8_t disable_unroll;
  AirUnrollCaps unroll_caps;
  uint8_t disable_slp;
  AirSlpCaps slp_caps;
  const AirSlpCertificate *slp_certificate;
  AirUnrollCaps t3_unroll_caps;
  AirSlpCaps t3_slp_caps;
  const AirSlpCertificate *t3_slp_certificate;
  uint8_t disable_jump_thread;
  uint8_t disable_remat;
  void *volatile *dispatch_slot;
  void *entry_stub;             /* Immutable RX entry trampoline address. */
  void *tier0_code;             /* Raw Tier-0 body (no countdown prefix). */
  void *tier1_code;             /* Raw Tier-1 body (no countdown prefix). */
  void *tier2_code;             /* Raw Tier-2 body (no countdown prefix). */
  void *tier3_code;             /* Raw Tier-3 body (no countdown prefix). */
  void *handles[4];             /* Host alloc_code handles for T0..T3. */
  AirTierObserver observer;
  AirTierHost host;
  AirFunction f;                /* Deep-cloned pre-opt IR snapshot for T1/T2. */
  AirTierDataBlob *blobs;       /* Deep-cloned data/external descriptors. */
  uint8_t **blob_owned;         /* Owned payload copies for blobs[i].bytes. */
  size_t nblobs;
  char *name;
  int enable_live_pgo;          /* >= 0 enables Tier-1 counter instrumentation. */
  AirPgoProfile *pgo_profile;   /* Optional external profile (seed &/or record). */
  int vectorize_loops;          /* >= 0 enables counted-loop vectorization. */
  uint8_t vectorize_unroll;
  uint16_t vectorize_max_values;
  int cross_ssa;                /* 0=default(T2+), 1=T1+, 2=T2+, 3=T3, <0=off */
  uint64_t *pgo_counters;       /* Live Tier-1 counters (freed at entry_free only). */
  unsigned pgo_nblocks;         /* Number of blocks matching te->pgo_counters. */
  unsigned *pgo_orig_map;       /* Optional T1->pre-unroll block index map. */
  unsigned pgo_orig_nb;         /* Pre-unroll block count for pgo_orig_map. */
  AirPgoHints pgo_hints;        /* Measured Tier-2 hints (freed at entry_free). */
  uint8_t pgo_hints_ready;      /* Atomic release/acquire guard for pgo_hints. */
  AirTierTelemetry *telemetry;  /* Optional caller-owned TP-2 record. */
  uint64_t tier_start_ns;       /* Internal timing mark for the current tier. */
};

typedef void *(*AirTierHelperFn)(AirTierEntry *te);

static void *tier_promote_t3(AirTierEntry *te);

/* ---- Optional TP-2 telemetry ------------------------------------------------
 * All recording is behind a NULL check on the caller-owned record. When it is
 * NULL no counters or clocks are touched, and no AIR IR is changed either way,
 * so generated code is identical with telemetry on or off. */
static uint64_t tier_now_ns(void) {
#if defined(TIME_UTC)
  struct timespec ts;
  if (timespec_get(&ts, TIME_UTC) != TIME_UTC) return 0;
  return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
#elif defined(_WIN32)
  LARGE_INTEGER freq, ctr;
  if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) return 0;
  QueryPerformanceCounter(&ctr);
  return (uint64_t)((double)ctr.QuadPart * 1e9 / (double)freq.QuadPart);
#else
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
#endif
}

static void tier_tel_begin(AirTierEntry *te) {
  if (te->telemetry) te->tier_start_ns = tier_now_ns();
}

static uint64_t tier_tel_entries(uint32_t threshold, int32_t left) {
  if (left < 0) return (uint64_t)threshold + (uint64_t)(-(int64_t)left);
  if ((uint32_t)left <= threshold) return (uint64_t)threshold - (uint32_t)left;
  return 0;
}

static uint64_t tier_tel_backedges(const AirTierEntry *te) {
  const AirPgoHints *h = &te->pgo_hints;
  if (!te->pgo_hints_ready || !h->block_counts || h->nb != te->f.nb) return 0;
  uint64_t sum = 0;
  for (unsigned k = 0; k < te->f.nb; k++) {
    const AirBlock *b = &te->f.block[k];
    if (air_block_has_backedge(b, k)) {
      uint32_t c = h->block_counts[k];
      sum = sum > UINT64_MAX - c ? UINT64_MAX : sum + c;
    }
  }
  return sum;
}

static void tier_tel_record(AirTierEntry *te, unsigned tier, uint32_t threshold,
                            int32_t counter_left, int published,
                            AirTierPromoteReason reason) {
  AirTierTelemetry *tel = te->telemetry;
  if (!tel || tier > 3) return;
  uint64_t now = tier_now_ns();
  AirTierTelemetryTier *row = &tel->tier[tier];
  if (te->tier_start_ns && now > te->tier_start_ns)
    row->compile_ns += now - te->tier_start_ns;
  te->tier_start_ns = 0;
  row->threshold = threshold;
  row->counter_left = counter_left;
  row->entry_count = tier_tel_entries(threshold, counter_left);
  row->backedge_count = tier_tel_backedges(te);
  row->published = (uint8_t)(published != 0);
  row->reason = (uint8_t)reason;
  if (published && tier) tel->promotions++;
}

typedef struct {
  size_t stub_bytes;
  size_t prefix_bytes;
} AirTierArchSizes;

int air_tier_supported(AirTarget target) {
  switch (target) {
  case AIR_TARGET_X64_SYSV:
  case AIR_TARGET_X64_WIN64:
  case AIR_TARGET_AARCH64:
  case AIR_TARGET_RV64:
  case AIR_TARGET_S390X:
    return 1;
  default:
    return 0;
  }
}

static size_t tier_align_up(size_t v, size_t align) {
  if (!align) align = 1;
  return (v + align - 1u) & ~(align - 1u);
}

static void *tier_dup_mem(const void *src, size_t n) {
  if (!n) return NULL;
  void *p = malloc(n);
  if (p) memcpy(p, src, n);
  return p;
}

static void tier_write_le32(uint8_t *dst, int32_t v) {
  uint32_t u = (uint32_t)v;
  dst[0] = (uint8_t)u;
  dst[1] = (uint8_t)(u >> 8);
  dst[2] = (uint8_t)(u >> 16);
  dst[3] = (uint8_t)(u >> 24);
}

static int tier_has_backedge(const AirFunction *f) {
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (air_block_has_backedge(b, k))
      return 1;
  }
  return 0;
}

static AirTierArchSizes tier_arch_sizes(AirTarget target) {
  switch (target) {
  case AIR_TARGET_X64_SYSV:
  case AIR_TARGET_X64_WIN64:
    /* 32B stub: bytes 0..7 hold an 8-byte-aligned patch slot (`jmp +6` + 6B
     * NOP) that hosts can atomically overwrite with a 5-byte `jmp rel32`
     * without touching the indirect trampoline at bytes 8..20. */
    return (AirTierArchSizes){32, 32};
  case AIR_TARGET_AARCH64:
    return (AirTierArchSizes){32, 48};
  case AIR_TARGET_RV64:
    return (AirTierArchSizes){48, 64};
  case AIR_TARGET_S390X:
    return (AirTierArchSizes){32, 48};
  default:
    return (AirTierArchSizes){0, 0};
  }
}

void air_function_free(AirFunction *f) {
  if (!f) return;
  free(f->v);
  free(f->block);
  free(f->switches);
  free(f->switch_cases);
  free(f->vars);
  free(f->calls);
  free(f->call_args);
  if (f->asms) {
    for (unsigned i = 0; i < f->nasms; i++)
      free((void *)f->asms[i].bytes);
    free(f->asms);
  }
  free(f->param_f64);
  free(f->param_restrict);
  free((void *)f->param_stack);
  free(f->obj_facts);
  free(f->call_effects);
  memset(f, 0, sizeof *f);
}

int air_function_clone(const AirFunction *src, AirFunction *dst) {
  if (!src || !dst) return 0;
  *dst = *src;
  /* Zero all pointer/capacity fields first so failure cleanup never frees
   * caller-owned arrays or stale borrowed pointers. */
  dst->v = NULL; dst->vcap = 0;
  dst->block = NULL; dst->bcap = 0;
  dst->switches = NULL; dst->switchcap = 0;
  dst->switch_cases = NULL; dst->switch_casecap = 0;
  dst->vars = NULL; dst->varcap = 0;
  dst->calls = NULL; dst->callcap = 0;
  dst->call_args = NULL; dst->call_argcap = 0;
  dst->asms = NULL; dst->asmcap = 0;
  dst->param_f64 = NULL; dst->param_cap = 0;
  dst->param_restrict = NULL;
  dst->param_stack = NULL;
  dst->obj_facts = NULL; dst->obj_fact_cap = 0;
  dst->call_effects = NULL; dst->call_effect_cap = 0;
  /* Non-owning frontend callbacks, stats, and PGO pointers must not outlive
   * the initial compilation frame across deferred Tier 1 / Tier 2 compiles. */
  dst->x64_opt_stats = NULL;
  /* A deferred compilation has a new code address, not the C ELF entry. */
  dst->x64_opt_flags &= ~(uint32_t)(AIR_OPT_FEATURES | AIR_X64_OPT_ICACHE_ELF_ENTRY | AIR_X64_OPT_ICACHE_SELECTIVE16 | AIR_X64_OPT_ICACHE_COLD16 | AIR_X64_OPT_ICACHE_SWITCH | AIR_X64_OPT_LABEL_SCHED | AIR_X64_OPT_LABEL_COMBINE | AIR_OPT_CROSS_SNAPSHOTS);
  dst->x64_icache_entry_align = 0;
  dst->features=(AirFeatures){0};
  dst->source_hints=NULL; /* borrowed only during synchronous native compilation */
  dst->x64_icache_tuning=(AirX64IcacheTuning){0};
  dst->c_void_result=0;
  dst->c_fp_literals=0;
  dst->x64_cfi = NULL;
  dst->x64_cfi_context = NULL;
  dst->x64_debug = NULL;
  dst->x64_debug_context = NULL;
  dst->x64_place_raw = NULL;
  dst->x64_place_raw_context = NULL;
  dst->e2k_stats = NULL;
  dst->e2k_blocks = NULL;
  dst->block_counts = NULL;
  dst->branch_prob = NULL;
  /* Certificate storage is caller-owned host memory that RISC scheduling
   * dereferences; a deferred Tier-1/Tier-2 compile must not reach it after
   * the frontend context is gone.  (bc_base/bc_span/bc_shadow/bc_fail_fn are
   * guest addresses embedded in generated code, not host pointers, so they
   * are copied and remain the caller's responsibility.) */
  dst->cir_hazard_certs = NULL;
  dst->ncir_hazard_certs = 0;
  /* abi_profile is intentionally retained, unlike the borrowed pointers
   * above: it is explicit calling-convention state (argument registers and
   * stack slots) that tier installs/snapshots and link-index clones rely on,
   * and it takes precedence over the TLS and target-native ABI defaults. */

  int ok = 1;
  if (src->nv) {
    if (!src->v) ok = 0;
    else {
      dst->v = (AirValue *)tier_dup_mem(src->v, (size_t)src->nv * sizeof *src->v);
      dst->vcap = src->nv;
      ok &= dst->v != NULL;
    }
  }
  if (ok && src->nb) {
    if (!src->block) ok = 0;
    else {
      dst->block = (AirBlock *)tier_dup_mem(src->block, (size_t)src->nb * sizeof *src->block);
      dst->bcap = src->nb;
      ok &= dst->block != NULL;
    }
  }
  if (ok && src->nswitches) {
    if (!src->switches) ok = 0;
    else {
      dst->switches = (AirSwitch *)tier_dup_mem(src->switches, (size_t)src->nswitches * sizeof *src->switches);
      dst->switchcap = src->nswitches;
      ok &= dst->switches != NULL;
    }
  }
  if (ok && src->nswitch_cases) {
    if (!src->switch_cases) ok = 0;
    else {
      dst->switch_cases = (AirSwitchCase *)tier_dup_mem(src->switch_cases, (size_t)src->nswitch_cases * sizeof *src->switch_cases);
      dst->switch_casecap = src->nswitch_cases;
      ok &= dst->switch_cases != NULL;
    }
  }
  if (ok && src->nvars) {
    if (!src->vars) ok = 0;
    else {
      dst->vars = (AirVar *)tier_dup_mem(src->vars, (size_t)src->nvars * sizeof *src->vars);
      dst->varcap = src->nvars;
      ok &= dst->vars != NULL;
    }
  }
  if (ok && src->ncalls) {
    if (!src->calls) ok = 0;
    else {
      dst->calls = (AirCall *)tier_dup_mem(src->calls, (size_t)src->ncalls * sizeof *src->calls);
      dst->callcap = src->ncalls;
      ok &= dst->calls != NULL;
    }
  }
  if (ok && src->ncall_args) {
    if (!src->call_args) ok = 0;
    else {
      dst->call_args = (AirCallArg *)tier_dup_mem(src->call_args, (size_t)src->ncall_args * sizeof *src->call_args);
      dst->call_argcap = src->ncall_args;
      ok &= dst->call_args != NULL;
    }
  }
  if (ok && src->nasms) {
    if (!src->asms) ok = 0;
    else {
      dst->asms = (AirRawAsm *)tier_dup_mem(src->asms, (size_t)src->nasms * sizeof *src->asms);
      dst->asmcap = src->nasms;
      if (!dst->asms) {
        ok = 0;
      } else {
        /* Clear bytes first so partial-OOM cleanup via air_function_free never
         * frees caller-owned pointers. */
        for (unsigned i = 0; i < src->nasms; i++) dst->asms[i].bytes = NULL;
        for (unsigned i = 0; i < src->nasms; i++) {
          if (src->asms[i].len) {
            if (!src->asms[i].bytes) { ok = 0; break; }
            uint8_t *copy = (uint8_t *)tier_dup_mem(src->asms[i].bytes, src->asms[i].len);
            if (!copy) { ok = 0; break; }
            dst->asms[i].bytes = copy;
          }
        }
      }
    }
  }
  if (ok && src->argc) {
    if (src->param_f64) {
      dst->param_f64 = (uint8_t *)tier_dup_mem(src->param_f64, src->argc);
      dst->param_cap = src->argc;
      ok &= dst->param_f64 != NULL;
    }
    if (ok && src->param_restrict) {
      dst->param_restrict = (uint8_t *)tier_dup_mem(src->param_restrict, src->argc);
      ok &= dst->param_restrict != NULL;
    }
    if (ok && src->param_stack) {
      dst->param_stack = (const AirStackArg *)tier_dup_mem(src->param_stack, (size_t)src->argc * sizeof *src->param_stack);
      ok &= dst->param_stack != NULL;
    }
  }
  if (ok && src->nobj_facts && src->obj_facts) {
    dst->obj_facts = (AirObjFact *)tier_dup_mem(src->obj_facts, (size_t)src->nobj_facts * sizeof *src->obj_facts);
    dst->obj_fact_cap = src->nobj_facts;
    ok &= dst->obj_facts != NULL;
  } else {
    dst->nobj_facts = 0;
  }
  if (ok && src->ncall_effects && src->call_effects) {
    dst->call_effects = (AirCallEffect *)tier_dup_mem(src->call_effects, (size_t)src->ncall_effects * sizeof *src->call_effects);
    dst->call_effect_cap = src->ncall_effects;
    ok &= dst->call_effects != NULL;
  } else {
    dst->ncall_effects = 0;
  }
  if (!ok) air_function_free(dst);
  return ok;
}

/* ---- Structured multi-arch stub, countdown prefix, and slowpath emission ---- */

/* Emit the entry trampoline (at offset 0 of Tier 0, 16-byte aligned).
 * Why: Bytes 0..7 are a single 8-byte-aligned patch slot containing `jmp +6`
 * (2 bytes) + 6-byte NOP, jumping over to the untouched indirect trampoline at
 * bytes 8..20 (`mov r11, &te->target; jmp [r11]`). Because both the initial
 * 2-byte `jmp +6` and a host's 5-byte `jmp rel32` replacement live completely
 * within the aligned first qword [0..7] and never fall through, an aligned
 * 8-byte atomic store at offset 0 switches live callers directly to T2/T3
 * without cross-modifying-code tearing across the 10-byte `mov r11, imm64`. */
static int tier_emit_stub_x64(uint8_t *dst, size_t max_len, AirTierEntry *te) {
  static const uint8_t jmp_slot[8] = {
      0xEBu, 0x06u, 0x66u, 0x0Fu, 0x1Fu, 0x44u, 0x00u, 0x00u};
  if (max_len < 24u) return 0;
  memcpy(dst, jmp_slot, sizeof jmp_slot);
  X64Stream s = {.bytes = dst + 8u, .cap = (unsigned)(max_len - 8u)};
  /* r11 is caller-saved and never an argument register in SysV or Win64. */
  x64_imm(&s, 11, (uint64_t)(uintptr_t)&te->target);
  x64_jmp_mem(&s, 11, 0);
  if (s.failed || s.len > max_len - 8u) return 0;
  while (s.len < max_len - 8u) x64_nop(&s);
  return !s.failed;
}

static int tier_emit_stub_risc(uint8_t *dst, size_t max_len, int rv, AirTierEntry *te) {
  AirRiscCode s = {.bytes = dst, .cap = (unsigned)max_len, .rv = rv};
  /* Leading 4-byte NOP slot at offset 0 allows hosts to atomically patch a
   * single-instruction PC-relative branch (ARMv8-A B2.2.5 `b imm26` / RV64
   * `jal x0, imm20`) directly to T2/T3 without touching the indirect trampoline.
   * AArch64: x16 (IP0) is the AAPCS64 intra-procedure scratch register.
   * RV64: t0 (x5) is volatile scratch outside a0..a7. */
  risc_nop(&s);
  unsigned scratch = rv ? 5u : 16u;
  unsigned tmp = rv ? 6u : 17u;
  risc_imm(&s, scratch, (uint64_t)(uintptr_t)&te->target);
  risc_mem(&s, 1, scratch, scratch, 0, 8, 0, 0, tmp);
  risc_indirect(&s, scratch, 0);
  if (s.failed || s.len > max_len) return 0;
  while (s.len < max_len) risc_nop(&s);
  return !s.failed;
}

static int tier_emit_stub_s390x(uint8_t *dst, size_t max_len, AirTierEntry *te) {
  AirS390xCode s = {.bytes = dst, .cap = (unsigned)max_len};
  /* %r1 is volatile scratch outside %r2..%r6 argument registers and %r14/%r15.
   * Unlike %r0, %r1 is valid as a base register in RXY instructions. */
  s390x_imm(&s, 1, (uint64_t)(uintptr_t)&te->target);
  s390x_mem(&s, 1, 1, 1, 0, 8, 0, 0, 0);
  s390x_rr(&s, 0x07u, 15, 1); /* br %r1 */
  if (s.failed || s.len > max_len) return 0;
  while (s.len < max_len) s390x_nop(&s);
  return !s.failed;
}

/* Emit the hot-path countdown prefix immediately preceding Tier-0 or Tier-1 code.
 * Why: Decrements *counter_ptr in a non-argument scratch register and branches
 * to slow_off once it reaches <= 0. On RISC/s390x, the store is skipped once
 * negative so heavy concurrent callers during compilation cannot underflow the
 * 32-bit counter back to positive, and the final slowpath jump uses a full-range
 * PC-relative branch (+-128 MiB ARM64 / +-2 GiB RV64 / +-4 GiB s390x) so large
 * functions never overflow a short conditional displacement. */
static int tier_emit_prefix_x64(uint8_t *dst, size_t prefix_off, size_t max_len,
                                size_t slow_off, int32_t *counter_ptr) {
  X64Stream s = {.bytes = dst + prefix_off, .cap = (unsigned)max_len};
  /* Clamp-safe register countdown: sign-extend *counter_ptr into r10,
   * decrement in register, skip the store if already < 0 (jl slow) so
   * concurrent callers while compiling can never underflow INT32_MIN, store
   * the decremented count (including 0 on the triggering call; MOV preserves
   * flags), and branch to slowpath on == 0 (je slow). */
  x64_imm(&s, 11, (uint64_t)(uintptr_t)counter_ptr);
  x64_load_mem(&s, 10, 11, 0, 4, 1);
  x64_alu_imm32(&s, 5 /* sub */, 10, 1);
  unsigned jl_slow = x64_jcc_rel32(&s, 0xc /* jl */);
  x64_store_mem(&s, 11, 0, 10, 4);
  unsigned je_slow = x64_jcc_rel32(&s, 0x4 /* je */);
  if (s.failed || s.len > max_len) return 0;
  int64_t d1 = (int64_t)slow_off - (int64_t)(prefix_off + jl_slow + 4);
  int64_t d2 = (int64_t)slow_off - (int64_t)(prefix_off + je_slow + 4);
  if (d1 < INT32_MIN || d1 > INT32_MAX || d2 < INT32_MIN || d2 > INT32_MAX)
    return 0;
  tier_write_le32(dst + prefix_off + jl_slow, (int32_t)d1);
  tier_write_le32(dst + prefix_off + je_slow, (int32_t)d2);
  while (s.len < max_len) x64_nop(&s);
  return !s.failed;
}

static int tier_emit_prefix_risc(uint8_t *dst, size_t prefix_off, size_t max_len,
                                 size_t slow_off, int rv, int32_t *counter_ptr) {
  AirRiscCode s = {.bytes = dst + prefix_off, .cap = (unsigned)max_len, .rv = rv};
  if (!rv) {
    /* x16 = &counter; ldr w17, [x16]; subs w17, w17, #1;
     * b.lt +12 (skip str+b.gt -> b slow_off); str w17, [x16]; b.gt +8; b slow_off. */
    risc_imm(&s, 16, (uint64_t)(uintptr_t)counter_ptr);
    risc_mem(&s, 1, 17, 16, 0, 4, 0, 0, 17);
    arm_subs32_imm12(&s, 17, 17, 1);
    arm_b_cond(&s, 11 /* LT */, 12);
    risc_mem(&s, 0, 17, 16, 0, 4, 0, 0, 17);
    arm_b_cond(&s, 12 /* GT */, 8);
    unsigned br_site = s.len;
    risc_relative(&s, 16, 1);
    if (s.failed || s.len > max_len) return 0;
    if (!risc_patch_relative(dst + prefix_off + br_site, 0,
                             (int64_t)slow_off - (int64_t)(prefix_off + br_site)))
      return 0;
  } else {
    /* t0(5) = &counter; lw t1(6), 0(t0); addi t1, t1, -1;
     * blt t1, zero, +12 (skip sw+blt -> auipc+jr slow_off); sw t1, 0(t0);
     * blt zero, t1, +12 (skip 8-byte auipc+jalr); auipc+jalr slow_off. */
    risc_imm(&s, 5, (uint64_t)(uintptr_t)counter_ptr);
    risc_mem(&s, 1, 6, 5, 0, 4, 0, 1, 6);
    risc_word(&s, rv_i(0x13, 6, 6, -1));
    risc_word(&s, rv_branch_cmp(4 /* blt */, 6, 0, 12));
    risc_mem(&s, 0, 6, 5, 0, 4, 0, 0, 6);
    risc_word(&s, rv_branch_cmp(4 /* blt */, 0, 6, 12));
    unsigned br_site = s.len;
    risc_relative(&s, 5, 1);
    if (s.failed || s.len > max_len) return 0;
    if (!risc_patch_relative(dst + prefix_off + br_site, 1,
                             (int64_t)slow_off - (int64_t)(prefix_off + br_site)))
      return 0;
  }
  while (s.len < max_len) risc_nop(&s);
  return !s.failed;
}

static int tier_emit_prefix_s390x(uint8_t *dst, size_t prefix_off, size_t max_len,
                                  size_t slow_off, int32_t *counter_ptr) {
  AirS390xCode s = {.bytes = dst + prefix_off, .cap = (unsigned)max_len};
  /* %r1 = &counter; lgf %r0, 0(%r1); aghi %r0, -1 (sets CC);
   * brc 4, 7 (+14 bytes past sty+brc -> brcl slow_off); sty %r0, 0(%r1);
   * brc 2, 5 (+10 bytes past brcl -> body); brcl 15, slow_off.
   * Note sty and brc preserve CC set by aghi. */
  s390x_imm(&s, 1, (uint64_t)(uintptr_t)counter_ptr);
  s390x_mem(&s, 1, 0, 1, 0, 4, 0, 1, 1);
  s390x_ri(&s, 0xa7u, 0, 0xbu, -1);
  s390x_brc(&s, 4u, 7);
  s390x_mem(&s, 0, 0, 1, 0, 4, 0, 0, 1);
  s390x_brc(&s, 2u, 5);
  unsigned br_site = s.len;
  s390x_brcl(&s, 15u, 0);
  if (s.failed || s.len > max_len) return 0;
  if (!s390x_patch_relative(dst + prefix_off + br_site,
                            (int64_t)slow_off - (int64_t)(prefix_off + br_site)))
    return 0;
  while (s.len < max_len) s390x_nop(&s);
  return !s.failed;
}

/* Emit the out-of-line ABI-preserving promotion slowpath.
 * Why: The slowpath executes only when the countdown triggers, saves every ABI
 * argument register (GPR + FP/SIMD, plus SysV AL/AX vararg count and ARM64 x8
 * indirect result register), guarantees 16-byte stack alignment + ABI-required
 * frame/shadow/save areas across the C helper call, restores all argument and
 * frame state verbatim, and tail-jumps directly to the compiled target body
 * returned by helper(te) so incoming stack arguments remain at their original
 * caller offsets. */
static size_t tier_emit_slowpath(AirTarget target, uint8_t *dst, size_t cap,
                                 AirTierEntry *te, AirTierHelperFn helper) {
  switch (target) {
  case AIR_TARGET_X64_SYSV: {
    static const unsigned gprs[7] = {7, 6, 2, 1, 8, 9, 0}; /* rdi,rsi,rdx,rcx,r8,r9,rax */
    X64Stream s = {.bytes = dst, .cap = (unsigned)cap};
    x64_push(&s, 5);                      /* push rbp */
    x64_mov(&s, 5, 4);                    /* mov rbp, rsp */
    x64_alu_imm32(&s, 4 /* and */, 4, -16);
    /* 128B (xmm0..7) + 56B (7 GPRs) = 184B -> 192B keeps rsp 16-byte aligned. */
    x64_alu_imm32(&s, 5 /* sub */, 4, 192);
    for (unsigned r = 0; r < 8; r++)
      x64_movups_ldst(&s, r, 4, (int32_t)(r * 16u), 1);
    for (unsigned i = 0; i < 7; i++)
      x64_store_mem(&s, 4, (int32_t)(128u + i * 8u), gprs[i], 8);
    x64_imm(&s, 7 /* rdi */, (uint64_t)(uintptr_t)te);
    x64_imm(&s, 0 /* rax */, (uint64_t)(uintptr_t)helper);
    x64_call_reg(&s, 0);
    x64_mov(&s, 11 /* r11 */, 0 /* rax */);
    for (unsigned i = 0; i < 7; i++)
      x64_load_mem(&s, gprs[i], 4, (int32_t)(128u + i * 8u), 8, 0);
    for (unsigned r = 0; r < 8; r++)
      x64_movups_ldst(&s, r, 4, (int32_t)(r * 16u), 0);
    x64_mov(&s, 4, 5);
    x64_pop(&s, 5);
    x64_jmp_reg(&s, 11);
    return s.failed ? 0 : s.len;
  }
  case AIR_TARGET_X64_WIN64: {
    static const unsigned gprs[5] = {1, 2, 8, 9, 0}; /* rcx,rdx,r8,r9,rax */
    X64Stream s = {.bytes = dst, .cap = (unsigned)cap};
    x64_push(&s, 5);
    x64_mov(&s, 5, 4);
    x64_alu_imm32(&s, 4 /* and */, 4, -16);
    /* Reserve [rsp+0..31] as Win64 home/shadow space required by helper(te);
     * xmm0..3 sit at [rsp+32..80], and 5 GPRs sit at [rsp+96..128] -> 160B. */
    x64_alu_imm32(&s, 5 /* sub */, 4, 160);
    for (unsigned r = 0; r < 4; r++)
      x64_movups_ldst(&s, r, 4, (int32_t)(32u + r * 16u), 1);
    for (unsigned i = 0; i < 5; i++)
      x64_store_mem(&s, 4, (int32_t)(96u + i * 8u), gprs[i], 8);
    x64_imm(&s, 1 /* rcx */, (uint64_t)(uintptr_t)te);
    x64_imm(&s, 0 /* rax */, (uint64_t)(uintptr_t)helper);
    x64_call_reg(&s, 0);
    x64_mov(&s, 11 /* r11 */, 0 /* rax */);
    for (unsigned i = 0; i < 5; i++)
      x64_load_mem(&s, gprs[i], 4, (int32_t)(96u + i * 8u), 8, 0);
    for (unsigned r = 0; r < 4; r++)
      x64_movups_ldst(&s, r, 4, (int32_t)(32u + r * 16u), 0);
    x64_mov(&s, 4, 5);
    x64_pop(&s, 5);
    x64_jmp_reg(&s, 11);
    return s.failed ? 0 : s.len;
  }
  case AIR_TARGET_AARCH64: {
    AirRiscCode s = {.bytes = dst, .cap = (unsigned)cap, .rv = 0};
    /* 16B (x29,x30) + 72B (x0..x8) + 8B pad + 128B (q0..q7) = 224B (16B aligned).
     * Callee-saved x19..x28 (including fixed x28) are preserved by C helper. */
    risc_addr(&s, 31, 31, -224, 16);
    arm_stp_ldp(&s, 0, 29, 30, 31, 0);
    /* Use ADD x29, sp, #0 (not ORR) because register 31 encodes XZR in ORR. */
    risc_addr(&s, 29, 31, 0, 16);
    for (unsigned r = 0; r < 9; r++)
      risc_mem(&s, 0, r, 31, (int64_t)(16u + r * 8u), 8, 0, 0, 16);
    for (unsigned r = 0; r < 8; r++)
      arm_qreg_mem(&s, 0, r, 31, (int64_t)(96u + r * 16u));
    risc_imm(&s, 0, (uint64_t)(uintptr_t)te);
    risc_imm(&s, 16, (uint64_t)(uintptr_t)helper);
    risc_indirect(&s, 16, 1); /* blr x16 */
    risc_mov(&s, 16, 0);      /* x16 = returned target */
    for (unsigned r = 0; r < 8; r++)
      arm_qreg_mem(&s, 1, r, 31, (int64_t)(96u + r * 16u));
    for (unsigned r = 0; r < 9; r++)
      risc_mem(&s, 1, r, 31, (int64_t)(16u + r * 8u), 8, 0, 0, 17);
    arm_stp_ldp(&s, 1, 29, 30, 31, 0);
    risc_addr(&s, 31, 31, 224, 17);
    risc_indirect(&s, 16, 0); /* br x16 */
    return s.failed ? 0 : s.len;
  }
  case AIR_TARGET_RV64: {
    AirRiscCode s = {.bytes = dst, .cap = (unsigned)cap, .rv = 1};
    /* 16B (ra,s0) + 64B (a0..a7) + 64B (fa0..fa7) = 144B (16B aligned). */
    risc_addr(&s, 2, 2, -144, 5);
    risc_mem(&s, 0, 1, 2, 0, 8, 0, 0, 5);
    risc_mem(&s, 0, 8, 2, 8, 8, 0, 0, 5);
    risc_addr(&s, 8, 2, 144, 5);
    for (unsigned r = 0; r < 8; r++)
      risc_mem(&s, 0, 10u + r, 2, (int64_t)(16u + r * 8u), 8, 0, 0, 5);
    for (unsigned r = 0; r < 8; r++)
      risc_mem(&s, 0, 10u + r, 2, (int64_t)(80u + r * 8u), 8, 1, 0, 5);
    risc_imm(&s, 10, (uint64_t)(uintptr_t)te);
    risc_imm(&s, 5, (uint64_t)(uintptr_t)helper);
    risc_indirect(&s, 5, 1); /* jalr ra, 0(t0) */
    risc_mov(&s, 5, 10);     /* t0 = returned target */
    for (unsigned r = 0; r < 8; r++)
      risc_mem(&s, 1, 10u + r, 2, (int64_t)(80u + r * 8u), 8, 1, 0, 6);
    for (unsigned r = 0; r < 8; r++)
      risc_mem(&s, 1, 10u + r, 2, (int64_t)(16u + r * 8u), 8, 0, 0, 6);
    risc_mem(&s, 1, 1, 2, 0, 8, 0, 0, 6);
    risc_mem(&s, 1, 8, 2, 8, 8, 0, 0, 6);
    risc_addr(&s, 2, 2, 144, 6);
    risc_indirect(&s, 5, 0); /* jr t0 */
    return s.failed ? 0 : s.len;
  }
  case AIR_TARGET_S390X: {
    AirS390xCode s = {.bytes = dst, .cap = (unsigned)cap};
    /* Linux-on-Z ELF ABI: save caller-preserved r6..r15 in caller's 160-byte
     * save area (48..120, which also preserves incoming 5th int arg r6 and r14/r15),
     * allocate 224B frame (160B outgoing save area + 32B r2..r5 + 32B f0/f2/f4/f6)
     * with backchain [r15+0] = caller_sp, call helper(te), restore FP + r2..r5,
     * atomically restore r6..r15 from caller's save area, and tail-jump via br r1. */
    s390x_rsy(&s, 0xebu, 0x24u, 6, 15, 15, 48); /* stmg r6,r15,48(r15) */
    s390x_mov(&s, 0, 15);
    s390x_addr(&s, 15, 15, -224, 1);
    s390x_mem(&s, 0, 0, 15, 0, 8, 0, 0, 1);
    s390x_rsy(&s, 0xebu, 0x24u, 2, 5, 15, 160); /* stmg r2,r5,160(r15) */
    for (unsigned i = 0; i < 4; i++)
      s390x_mem(&s, 0, i * 2u, 15, (int64_t)(192u + i * 8u), 8, 1, 0, 1);
    s390x_imm(&s, 2, (uint64_t)(uintptr_t)te);
    s390x_imm(&s, 1, (uint64_t)(uintptr_t)helper);
    s390x_rr(&s, 0x0du, 14, 1); /* basr r14, r1 */
    s390x_mov(&s, 1, 2);        /* r1 = returned target */
    for (unsigned i = 0; i < 4; i++)
      s390x_mem(&s, 1, i * 2u, 15, (int64_t)(192u + i * 8u), 8, 1, 0, 0);
    s390x_rsy(&s, 0xebu, 0x04u, 2, 5, 15, 160);       /* lmg r2,r5,160(r15) */
    s390x_rsy(&s, 0xebu, 0x04u, 6, 15, 15, 224 + 48);  /* lmg r6,r15,272(r15) */
    s390x_rr(&s, 0x07u, 15, 1);                        /* br r1 */
    return s.failed ? 0 : s.len;
  }
  default:
    return 0;
  }
}

/* Hoist AIR_TIER_CROSS_SSA once per process so tier promotions never repeat
 * getenv(). Default (2) activates Cross-SSA at Tier-2+ (keeping Tier-1 cheap
 * and preserving live-PGO counters into Tier-2). */
static int tier_default_cross_ssa(void) {
  static int cached = -99;
  int v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
  if (v == -99) {
    v = 2; /* Tier-2+ default */
    const char *e = getenv("AIR_TIER_CROSS_SSA");
    if (e && *e) {
      long p = strtol(e, NULL, 10);
      if (p < 0) v = -1;
      else if (p >= 1 && p <= 3) v = (int)p;
      else if (p == 0) v = -1;
    }
    __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
  }
  return v;
}

static int tier_want_cross_ssa(int cfg_val, unsigned tier) {
  if (tier == 0) return 0;
  int mode = cfg_val ? cfg_val : tier_default_cross_ssa();
  return mode > 0 && (int)tier >= mode;
}

static int tier_codegen(AirTarget target, AirFunction *f, AirAllocation *alloc,
                        AirMachineCode *code, AirRelocs *relocs,
                        AirCompileError *error, int use_cross) {
  (void)use_cross;
  switch (target) {
#ifndef AIR_E2K_ONLY
#if !defined(AIR_NO_X64_SYSV) || !AIR_NO_X64_SYSV
  case AIR_TARGET_X64_SYSV:
    return use_cross ? air_codegen_x64_sysv_cross(f, alloc, code, relocs, error)
                     : air_codegen_x64_sysv(f, alloc, code, relocs, error);
#endif
#if !defined(AIR_NO_X64_WIN64) || !AIR_NO_X64_WIN64
  case AIR_TARGET_X64_WIN64:
    return air_codegen_x64_win64(f, alloc, code, relocs, error);
#endif
#if !defined(AIR_NO_RISC) || !AIR_NO_RISC
  case AIR_TARGET_AARCH64:
    return use_cross ? air_codegen_risc_cross(f, alloc, code, relocs, error)
                     : air_codegen_risc(0, f, alloc, code, relocs, error);
  case AIR_TARGET_RV64:
    return air_codegen_risc(1, f, alloc, code, relocs, error);
#endif
#if !defined(AIR_NO_S390X) || !AIR_NO_S390X
  case AIR_TARGET_S390X:
    return air_codegen_s390x(f, alloc, code, relocs, error);
#endif
#endif
  default:
    return air_compile_fail(error, "unsupported tiering target", 0);
  }
}

static int tier_emit(const AirTierObserver *obs, unsigned tier, AirTarget target,
    AirFunction *f, AirAllocation *a, AirMachineCode *code, AirRelocs *relocs,
    AirCompileError *error, int use_cross) {
  if (!obs || !obs->begin) return tier_codegen(target,f,a,code,relocs,error,use_cross);
  AirTierSinks sinks={0};
  obs->begin(obs->ctx,tier,&sinks);
  /* Only AIR-owned, exclusive snapshots reach this path. All callback fields
   * on them were cleared by air_function_clone. */
  f->x64_cfi=sinks.cfi; f->x64_cfi_context=sinks.ctx;
  f->x64_debug=sinks.debug; f->x64_debug_context=sinks.ctx;
  extern int air_x64_emit_observed(AirTarget,AirFunction *,AirAllocation *,
      AirMachineCode *,AirRelocs *,AirCompileError *,AirX64LayoutObserver,void *);
  int ok=sinks.layout ? air_x64_emit_observed(target,f,a,code,relocs,error,sinks.layout,sinks.ctx)
                      : tier_codegen(target,f,a,code,relocs,error,use_cross);
  f->x64_cfi=NULL; f->x64_cfi_context=NULL;
  f->x64_debug=NULL; f->x64_debug_context=NULL;
  return ok;
}

static int tier_patch_internal_reloc(AirTarget target, uint8_t *base_rw,
                                     size_t code_off, size_t data_off,
                                     const AirReloc *r, const AirTierDataBlob *blobs,
                                     size_t nblobs) {
  /* Raw inline-asm relocations and explicit short-symbol relocations do not
   * index the data blob table and are delegated to host->patch_relocs. */
  if (r->kind == AIR_RELOC_RAW || r->kind == AIR_RELOC_X64_SHORT_CALL ||
      r->kind == AIR_RELOC_X64_SHORT_ADDR)
    return 0;

  if (r->id >= nblobs) return -1;
  const AirTierDataBlob *b = &blobs[r->id];
  /* Pure external/veneer targets (len == 0 && bytes == NULL) belong to host->patch_relocs. */
  if (!b->bytes && !b->len)
    return 0;

  size_t site = code_off + r->site;
  int64_t tgt = (int64_t)data_off + (int64_t)b->off + r->addend;
  switch (target) {
  case AIR_TARGET_X64_SYSV:
  case AIR_TARGET_X64_WIN64: {
    if (r->kind != AIR_RELOC_X64_DATA) return 0;
    int64_t disp = tgt - ((int64_t)site + 4);
    if (disp < INT32_MIN || disp > INT32_MAX) return -1;
    tier_write_le32(base_rw + site, (int32_t)disp);
    return 1;
  }
  case AIR_TARGET_AARCH64:
  case AIR_TARGET_RV64: {
    int rv = (target == AIR_TARGET_RV64);
    if (r->kind != (rv ? AIR_RELOC_RV64_REL : AIR_RELOC_AARCH64_REL)) return 0;
    if (!risc_patch_relative(base_rw + site, rv, tgt - (int64_t)site)) return -1;
    return 1;
  }
  case AIR_TARGET_S390X: {
    if (r->kind != AIR_RELOC_S390X_REL && r->kind != AIR_RELOC_S390X_PLT) return 0;
    if (!s390x_patch_relative(base_rw + site, tgt - (int64_t)site)) return -1;
    return 1;
  }
  default:
    return -1;
  }
}

/* Small warm-tier placement trial. The final-emission observer lends
 * exact machine offsets; no disassembly, input/IR mutation or second emit.
 * Four possible 16-byte arena residues, three forward positions per residue.
 * Scores are static fetch proxies, not a microarchitecture model. */
typedef struct { uint8_t shift[4]; } TierFetchPlan;
static void tier_fetch_layout(void *ctx, const AirFunction *f,
    const AirAllocation *a, int32_t var_base, const unsigned *block,
    const unsigned *term, const uint8_t *code, size_t size) {
  (void)a; (void)var_base;
  TierFetchPlan *plan = ctx;
  if (f->nb < 2 || f->nb > 16 || size < 48 || size > 512 ||
      f->nasms || f->nswitches || f->block_counts || f->branch_prob ||
      f->x64_cfi || f->x64_debug || f->x64_place_raw ||
      (f->x64_opt_flags & (AIR_X64_OPT_ICACHE_LAYOUT | AIR_X64_OPT_SHARED_EPILOGUE)))
    return;
  uint8_t score[8][16] = {{0}};
  for (unsigned k=0;k<f->nb;k++) {
    unsigned lo=k?block[k]:0, hi=k+1<f->nb?block[k+1]:(unsigned)size;
    const AirBlock *b=f->block+k;
    if (lo>hi || hi>size || term[k]<lo || term[k]>hi ||
        (b->exit!=AIR_JMP && b->exit!=AIR_JNZ &&
         b->exit!=AIR_NEXT && b->exit!=AIR_RET)) return;
    /* Count additional 32B fetch windows and 64B I-cache lines touched by
     * each ordinary block, with extra weight for a branch instruction
     * straddling a boundary. Only inspect the documented final-rel32 Jcc
     * when one of the successors physically follows the block. */
    unsigned ft=b->exit==AIR_JNZ?air_jnz_false(b,k):UINT32_MAX;
    unsigned jcc=UINT32_MAX;
    if (b->exit==AIR_JNZ && k+1<f->nb && (b->target==k+1 || ft==k+1)
        && hi>=term[k]+6 && code[hi-6]==0x0f && (code[hi-5]&0xf0)==0x80)
      jcc=hi-6;
    /* Backedges make unprofiled path frequencies and the single-pass
       worst-path bound invalid. Keep that case on the ordinary path. */
    if ((b->exit==AIR_JMP||b->exit==AIR_JNZ) &&
        (b->target<=k||b->target>=f->nb)) return;
    if (b->exit==AIR_JNZ && (ft<=k||ft>=f->nb)) return;
    if (b->exit==AIR_NEXT && k+1==f->nb) return;
    if (lo==hi) continue;
    for (unsigned r=0;r<8;r++) {
      unsigned d=8*r;
      score[r][k]=(uint8_t)(((hi-1+d)>>5)-((lo+d)>>5)
              +2*(((hi-1+d)>>6)-((lo+d)>>6))
              +(jcc!=UINT32_MAX?3*(((jcc+5+d)>>5)-((jcc+d)>>5)):0));
    }
  }
  /* Prefix is 32B; account for it in the raw-body residue. Require a
     strict material score improvement; prefer short/no shift on ties. */
  for(unsigned r=0;r<4;r++) {
    unsigned base=(r*2+4)&7, shift=0;
    int best=0;
    for(unsigned d=1;d<=2;d++) {
      unsigned phase=(base+d)&7;
      int worst[16], total=1; /* reserve/padding cost */
      /* A placement must not increase the modeled cost of any executable
         source path, independent of branch probabilities. Reverse layout
         DAG propagation is one bounded scan, no CFG allocation. This is
         only a fetch-window proxy, not a proof of runtime improvement. */
      for(unsigned k=f->nb;k--;) {
        const AirBlock *b=f->block+k;
        int local=(int)score[phase][k]-(int)score[base][k], tail=0;
        if(b->exit==AIR_NEXT) tail=worst[k+1];
        else if(b->exit==AIR_JMP) tail=worst[b->target];
        else if(b->exit==AIR_JNZ) {
          int x=worst[b->target], y=worst[air_jnz_false(b,k)];
          tail=x>y?x:y;
        }
        worst[k]=local+tail;
        total+=local;
      }
      if(worst[0]<=0 && total<best) { best=total; shift=8*d; }
    }
    plan->shift[r]=(uint8_t)shift;
  }
}
static int tier_fetch_requested(const AirFunction *f) {
  if(f->nb<2||f->nb>16||f->nv>256||f->is_aot||f->ncalls||
     f->nasms||f->nswitches||f->npins||f->has_setjmp||f->x64_gnu_setjmp||
     f->block_counts||f->branch_prob||f->x64_place_raw) return 0;
  const char *opt=getenv("AIR_T1_FETCH_LAYOUT_TRIAL");
  return opt&&opt[0]=='1'&&!opt[1]&&!tier_has_backedge(f);
}

/* Lay out stub/prefix/body/slowpath/veneers/data, allocate W^X code memory via
 * host->alloc_code, patch internal + external relocations (with veneer retry),
 * and flush before publication. */
static void *tier_publish(AirTierEntry *te, const AirMachineCode *code,
                          const AirRelocs *relocs, int with_stub,
                          int32_t *counter_ptr, AirTierHelperFn helper,
                          int slot_idx, void **raw_body_out, size_t *total_out,
                          AirCompileError *error, const TierFetchPlan *fetch) {
  AirTierArchSizes sz = tier_arch_sizes(te->target_arch);
  size_t stub_bytes = with_stub ? sz.stub_bytes : 0;
  size_t prefix_bytes = counter_ptr ? sz.prefix_bytes : 0;
  size_t prefix_off = stub_bytes;
  size_t code_off = stub_bytes + prefix_bytes;

  uint8_t slow_buf[512];
  size_t slow_off = 0, slow_len = 0;
  if (counter_ptr) {
    slow_off = tier_align_up(code_off + code->size, 16);
    slow_len = tier_emit_slowpath(te->target_arch, slow_buf, sizeof slow_buf, te, helper);
    if (!slow_len) {
      air_compile_fail(error, "failed to emit tier slowpath", 0);
      return NULL;
    }
  }

  AirTierDataBlob *work_blobs = NULL;
  if (te->nblobs) {
    work_blobs = (AirTierDataBlob *)tier_dup_mem(te->blobs, te->nblobs * sizeof *work_blobs);
    if (!work_blobs) {
      air_compile_fail(error, "out of memory for tier data blobs", 0);
      return NULL;
    }
  }

  size_t cur = 0;
  size_t max_align = 16u;
  for (size_t i = 0; i < te->nblobs; i++) {
    if (!work_blobs[i].len && !work_blobs[i].bytes) {
      work_blobs[i].off = 0;
      continue;
    }
    size_t align = work_blobs[i].align ? work_blobs[i].align : 8u;
    if (te->target_arch == AIR_TARGET_S390X && align < 2u) align = 2u;
    /* Normalize non-power-of-two alignments to a power of two for bitwise align. */
    if (align & (align - 1u)) {
      size_t p = 1u;
      while (p < align && p <= (SIZE_MAX >> 1)) p <<= 1;
      align = p;
    }
    if (align > max_align) max_align = align;
    cur = tier_align_up(cur, align);
    work_blobs[i].off = cur;
    cur += work_blobs[i].len;
  }
  size_t data_total = tier_align_up(cur, 16);
  size_t veneer_off = counter_ptr ? tier_align_up(slow_off + slow_len, 16)
                                  : tier_align_up(code_off + code->size, 16);
  size_t data_off = tier_align_up(veneer_off, max_align);

  /* Only the reloc-free unobserved, one-prefix T1 trial is admitted.
     Reserve at most 16 bytes, choose phase after the actual RX base is known.
     Allocation handle remains the host's original base. The unused bytes
     precede the published countdown prefix, never execute. */
  unsigned fetch_reserve = 0;
  if(fetch && !with_stub && counter_ptr && !te->nblobs && !relocs->count &&
     te->target_arch==AIR_TARGET_X64_SYSV && !te->observer.begin &&
     !te->observer.accept && !te->observer.retire && !te->direct_patch && !te->host.patch_relocs && !te->host.on_promote)
    for(unsigned i=0;i<4;i++) if(fetch->shift[i]) fetch_reserve=16;
  void *handle = NULL;
  uint8_t *base_rw = NULL;
  void *exec = NULL;
  size_t total = 0;

  for (int attempt = 0; attempt < 2; attempt++) {
    total = data_off + data_total + fetch_reserve;
    if (!total) total = 16;
    handle = te->host.alloc_code(te->host.ctx, total, max_align, &base_rw, &exec);
    if (!handle || !base_rw || !exec) {
      if (handle) te->host.free_code(te->host.ctx, handle);
      free(work_blobs);
      air_compile_fail(error, "host code allocation failed", 0);
      return NULL;
    }

    if(fetch_reserve && !((uintptr_t)exec&15u)) {
      unsigned shift=fetch->shift[((uintptr_t)exec>>4)&3u];
      prefix_off += shift;
      code_off += shift;
      slow_off = tier_align_up(code_off + code->size,16);
      veneer_off = tier_align_up(slow_off + slow_len,16);
      data_off = tier_align_up(veneer_off,max_align);
      if(data_off>total) {
        te->host.free_code(te->host.ctx,handle);
        free(work_blobs);
        air_compile_fail(error,"tier fetch placement exceeded reserved size",0);
        return NULL;
      }
    }
    memset(base_rw, 0, total);
    if (with_stub) {
      int ok_stub = 0;
      if (te->target_arch == AIR_TARGET_X64_SYSV || te->target_arch == AIR_TARGET_X64_WIN64)
        ok_stub = tier_emit_stub_x64(base_rw, stub_bytes, te);
      else if (te->target_arch == AIR_TARGET_AARCH64 || te->target_arch == AIR_TARGET_RV64)
        ok_stub = tier_emit_stub_risc(base_rw, stub_bytes, te->target_arch == AIR_TARGET_RV64, te);
      else if (te->target_arch == AIR_TARGET_S390X)
        ok_stub = tier_emit_stub_s390x(base_rw, stub_bytes, te);
      if (!ok_stub) {
        te->host.free_code(te->host.ctx, handle);
        free(work_blobs);
        air_compile_fail(error, "failed to emit tier entry stub", 0);
        return NULL;
      }
    }

    if (counter_ptr) {
      int ok_pfx = 0;
      if (te->target_arch == AIR_TARGET_X64_SYSV || te->target_arch == AIR_TARGET_X64_WIN64)
        ok_pfx = tier_emit_prefix_x64(base_rw, prefix_off, prefix_bytes, slow_off, counter_ptr);
      else if (te->target_arch == AIR_TARGET_AARCH64 || te->target_arch == AIR_TARGET_RV64)
        ok_pfx = tier_emit_prefix_risc(base_rw, prefix_off, prefix_bytes, slow_off,
                                       te->target_arch == AIR_TARGET_RV64, counter_ptr);
      else if (te->target_arch == AIR_TARGET_S390X)
        ok_pfx = tier_emit_prefix_s390x(base_rw, prefix_off, prefix_bytes, slow_off, counter_ptr);
      if (!ok_pfx) {
        te->host.free_code(te->host.ctx, handle);
        free(work_blobs);
        air_compile_fail(error, "failed to emit tier countdown prefix", 0);
        return NULL;
      }
    }

    if (code->size) memcpy(base_rw + code_off, code->bytes, code->size);
    if (slow_len) memcpy(base_rw + slow_off, slow_buf, slow_len);

    uint8_t *data_blob = base_rw + data_off;
    for (size_t i = 0; i < te->nblobs; i++) {
      if (work_blobs[i].bytes && work_blobs[i].len)
        memcpy(data_blob + work_blobs[i].off, work_blobs[i].bytes, work_blobs[i].len);
    }

    int unhandled_external = 0;
    for (size_t i = 0; i < relocs->count; i++) {
      int st = tier_patch_internal_reloc(te->target_arch, base_rw, code_off, data_off,
                                         &relocs->items[i], work_blobs, te->nblobs);
      if (st < 0) {
        te->host.free_code(te->host.ctx, handle);
        free(work_blobs);
        air_compile_fail(error, "tier internal relocation overflow", 0);
        return NULL;
      }
      if (st == 0) unhandled_external = 1;
    }

    if (te->host.patch_relocs) {
      size_t extra_veneer = 0;
      int need_retry = 0;
      int ok_rel = te->host.patch_relocs(te->host.ctx, base_rw, exec,
                                         code_off, veneer_off, data_off,
                                         relocs->items, relocs->count,
                                         work_blobs, te->nblobs,
                                         &extra_veneer, &need_retry);
      if (!ok_rel) {
        te->host.free_code(te->host.ctx, handle);
        if (need_retry && attempt == 0 && extra_veneer > 0) {
          data_off = tier_align_up(veneer_off + extra_veneer, max_align);
          continue;
        }
        free(work_blobs);
        air_compile_fail(error, "host relocation patching failed", 0);
        return NULL;
      }
    } else if (unhandled_external) {
      te->host.free_code(te->host.ctx, handle);
      free(work_blobs);
      air_compile_fail(error, "unhandled external relocation with NULL patch_relocs", 0);
      return NULL;
    }

    if (te->host.flush_code)
      te->host.flush_code(te->host.ctx, base_rw, exec, total);
    break;
  }

  free(work_blobs);
  if (te->observer.accept && !te->observer.accept(te->observer.ctx, (unsigned)slot_idx,
      handle, (uint8_t *)exec + code_off, code->size)) {
    te->host.free_code(te->host.ctx,handle);
    air_compile_fail(error,"host rejected final tier allocation",0);
    return NULL;
  }
  te->handles[slot_idx] = handle;
  if (raw_body_out) *raw_body_out = (uint8_t *)exec + code_off;
  if (total_out) *total_out = total;
  return (uint8_t *)exec + prefix_off;
}

static void tier_release_snapshot(AirTierEntry *te) {
  air_function_free(&te->f);
  if (te->blob_owned) {
    for (size_t i = 0; i < te->nblobs; i++)
      free(te->blob_owned[i]);
    free(te->blob_owned);
    te->blob_owned = NULL;
  }
  free(te->blobs);
  te->blobs = NULL;
  te->nblobs = 0;
}

static int tier_legalize_if_needed(AirTarget target, AirFunction *f,
                                   AirFunction *legalized_out, int *used_legalized) {
  *used_legalized = 0;
  if (!air_needs_integer_lowering(f)) return 1;
  if (air_lower_integer_copy(target, f, legalized_out)) {
    *used_legalized = 1;
    return 1;
  }
  air_free_integer_copy(legalized_out);
  return !air_has_narrow_integers(f);
}

static AirSchedMode tier_resolve_sched_mode(int cfg_mode, AirSchedMode def_mode) {
  if (cfg_mode == 0) return def_mode;
  if (cfg_mode < 0) return AIR_SCHED_MODE_OFF;
  if (cfg_mode <= AIR_SCHED_MODE_EGRAPH) return (AirSchedMode)cfg_mode;
  return def_mode;
}

static void tier_publish_target(AirTierEntry *te, void *final_target, uint8_t new_state) {
  /* Publish target before state with release semantics so any caller observing
   * the new state or target sees a completely initialized and flushed code page. */
  __atomic_store_n(&te->target, final_target, __ATOMIC_RELEASE);
  __atomic_store_n(&te->state, (int32_t)new_state, __ATOMIC_RELEASE);
  if (te->direct_patch && te->dispatch_slot)
    __atomic_store_n(te->dispatch_slot, final_target, __ATOMIC_RELEASE);
}

/* Bounded known-trip unroll shared by Tier 1 and Tier 2. On success it
 * replaces only f->v/f->block (the arrays this function owns) and drops PGO
 * hints whose block indices no longer describe f. Tier 1 calls it before
 * counter instrumentation and keeps an optional orig_block_map so Tier 2 can
 * fold unrolled T1 counters back onto the pre-unroll CFG; Tier 2 calls it
 * after PGO-driven inlining and lets static synthesis rebuild weights for the
 * unrolled blocks. */
static void tier_unroll_function(AirTierEntry *te, AirFunction *f,
                                 AirTierPromoteStats *stats,
                                 int *have_real_pgo, AirPgoHints *live_hints,
                                 const AirUnrollCaps *caps_override,
                                 unsigned **orig_block_map_out) {
  if (orig_block_map_out) *orig_block_map_out = NULL;
  if (te->disable_unroll || !f->nb) return;
  AirUnrollCaps caps = caps_override ? *caps_override : te->unroll_caps;
  if (!caps.max_trip) caps = air_unroll_caps_default();
  AirFunction unrolled;
  AirUnrollStats us;
  if (!air_unroll_loop_mapped(f, &unrolled, &caps, &us, orig_block_map_out)) return;
  free(f->v);
  free(f->block);
  f->v = unrolled.v;
  f->block = unrolled.block;
  f->nv = unrolled.nv;
  f->nb = unrolled.nb;
  f->vcap = unrolled.vcap;
  f->bcap = unrolled.bcap;
  f->block_counts = NULL;
  f->branch_prob = NULL;
  f->cir_hazard_certs = NULL;
  f->ncir_hazard_certs = 0;
  stats->unrolled_loops += us.loops;
  stats->unroll_added_values += us.values_added;
  if (have_real_pgo && *have_real_pgo) {
    *have_real_pgo = 0;
    stats->pgo_drop_reason = AIR_TIER_PGO_DROP_UNROLL;
    air_pgo_hints_free(live_hints);
  }
}

/* Counted-loop VPlan vectorization on Tier 1/2/3 IR. Replaces owned v/block
 * arrays and propagates widened frame/feature requirements. */
static int tier_vectorize_function(const AirTierEntry *te, AirFunction *f,
                                   AirTierPromoteStats *stats,
                                   int *have_real_pgo, AirPgoHints *live_hints) {
  if (te->vectorize_loops < 0 || !f->loop_vectorize || !f->nb) return 0;
  if (!air_target_simd_caps(te->target_arch, f).max_vec_bytes) return 0;
  AirFunction widened = {0};
  int nvec = air_vectorize_counted_loop(f, &widened, te->target_arch);
  if (nvec <= 0) return 0;
  free(f->v);
  free(f->block);
  if (widened.vars && widened.vars != f->vars) {
    free(f->vars);
    f->vars = widened.vars;
    f->nvars = widened.nvars;
    f->varcap = widened.varcap;
  }
  if (widened.calls && widened.calls != f->calls) {
    free(f->calls);
    f->calls = widened.calls;
    f->callcap = widened.callcap;
  }
  if (widened.call_args && widened.call_args != f->call_args) {
    free(f->call_args);
    f->call_args = widened.call_args;
    f->call_argcap = widened.call_argcap;
  }
  f->v = widened.v;
  f->block = widened.block;
  f->nv = widened.nv;
  f->nb = widened.nb;
  f->vcap = widened.vcap;
  f->bcap = widened.bcap;
  f->frame_size = widened.frame_size;
  f->target_features = widened.target_features;
  f->cir_hazard_certs = NULL;
  f->ncir_hazard_certs = 0;
  stats->vectorized_loops += (unsigned)nvec;
  if (have_real_pgo && *have_real_pgo && live_hints && widened.block_counts &&
      widened.block_counts != f->block_counts) {
    air_pgo_hints_free(live_hints);
    live_hints->block_counts = (uint32_t *)(uintptr_t)widened.block_counts;
    live_hints->branch_prob = (uint16_t *)(uintptr_t)widened.branch_prob;
    live_hints->nb = widened.nb;
    f->block_counts = live_hints->block_counts;
    f->branch_prob = live_hints->branch_prob;
  } else {
    if (widened.block_counts && widened.block_counts != f->block_counts)
      free((void *)widened.block_counts);
    if (widened.branch_prob && widened.branch_prob != f->branch_prob)
      free((void *)widened.branch_prob);
    f->block_counts = NULL;
    f->branch_prob = NULL;
    if (have_real_pgo && *have_real_pgo) {
      *have_real_pgo = 0;
      air_pgo_hints_free(live_hints);
    }
  }
  return nvec;
}

/* Straight-line 4xF32 SLP packing on Tier 2/3 IR (SSE2/AVX2 + AArch64 NEON).
 * Uses air_aa_facts_build()/air_aa_access_disjoint() for alias proof and
 * replaces owned value/block arrays when at least one 4-lane group packs. */
static int tier_slp_f32_function(const AirTierEntry *te, AirFunction *f,
                                 AirTierPromoteStats *stats,
                                 int *have_real_pgo, AirPgoHints *live_hints) {
  if (te->vectorize_loops < 0 || !f->nb) return 0;
  if (!air_target_simd_caps(te->target_arch, f).max_vec_bytes) return 0;
  AirFunction packed = {0};
  int np = air_slp_f32_pack(f, &packed, te->target_arch);
  if (np <= 0) return 0;
  free(f->v);
  free(f->block);
  f->v = packed.v;
  f->block = packed.block;
  f->nv = packed.nv;
  f->nb = packed.nb;
  f->vcap = packed.vcap;
  f->bcap = packed.bcap;
  f->frame_size = packed.frame_size;
  f->target_features = packed.target_features;
  f->block_counts = NULL;
  f->branch_prob = NULL;
  f->cir_hazard_certs = NULL;
  f->ncir_hazard_certs = 0;
  stats->vectorized_loops += (unsigned)np;
  if (have_real_pgo && *have_real_pgo) {
    *have_real_pgo = 0;
    air_pgo_hints_free(live_hints);
  }
  return np;
}

/* Snapshot live Tier-1 PGO counters into a newly allocated f->nb-element array,
 * folding unrolled Tier-1 clone blocks back onto their original block indices
 * when te->pgo_orig_map is present. Returns 1 with *snap_out allocated on
 * success, or 0 with *drop_reason populated. */
static int tier_fold_live_pgo(const AirTierEntry *te, const AirFunction *f,
                              uint64_t **snap_out, uint8_t *drop_reason) {
  *snap_out = NULL;
  uint64_t *live_ctrs = __atomic_load_n(&te->pgo_counters, __ATOMIC_ACQUIRE);
  if (!live_ctrs || !f->nb) {
    if (drop_reason) *drop_reason = AIR_TIER_PGO_DROP_NO_COUNTERS;
    return 0;
  }
  int direct = (te->pgo_nblocks == f->nb);
  int mapped = (!direct && te->pgo_orig_map && te->pgo_orig_nb == f->nb &&
                te->pgo_nblocks >= f->nb);
  if (!direct && !mapped) {
    if (drop_reason) *drop_reason = AIR_TIER_PGO_DROP_NB_MISMATCH;
    return 0;
  }
  uint64_t *snap = (uint64_t *)calloc((size_t)f->nb, sizeof *snap);
  if (!snap) return 0;
  int has_nonzero = 0;
  if (direct) {
    for (unsigned k = 0; k < f->nb; k++) {
      /* Relaxed atomic load avoids C load tearing if a lagging Tier-1
       * thread is still executing counter stores concurrently. */
      snap[k] = __atomic_load_n(&live_ctrs[k], __ATOMIC_RELAXED);
      if (snap[k] > 0) has_nonzero = 1;
    }
  } else {
    for (unsigned k = 0; k < te->pgo_nblocks; k++) {
      unsigned orig = te->pgo_orig_map[k];
      if (orig >= f->nb) continue;
      uint64_t c = __atomic_load_n(&live_ctrs[k], __ATOMIC_RELAXED);
      if (c > 0) {
        has_nonzero = 1;
        snap[orig] = (snap[orig] > UINT64_MAX - c) ? UINT64_MAX : (snap[orig] + c);
      }
    }
  }
  if (!has_nonzero) {
    free(snap);
    if (drop_reason) *drop_reason = AIR_TIER_PGO_DROP_ALL_ZERO;
    return 0;
  }
  *snap_out = snap;
  return 1;
}

/* Guarded SLP widening. A client must supply both the hook and the typed-CIR
 * provenance certificate; without the certificate this is a strict no-op. */
static void tier_slp_function(AirTierEntry *te, AirFunction *f,
                              AirTierPromoteStats *stats,
                              const AirSlpCaps *caps_override,
                              const AirSlpCertificate *cert_override) {
  const AirSlpCertificate *cert =
      cert_override ? cert_override : te->slp_certificate;
  if (te->disable_slp || !te->host.slp_fn || !cert || !f->nb) return;
  AirSlpCaps caps = caps_override ? *caps_override : te->slp_caps;
  if (!caps.max_growth_values && !caps.max_growth_blocks && !caps.max_widenings)
    caps = air_slp_caps_default();
  stats->slp_widenings += te->host.slp_fn(te->host.ctx, f, &caps, cert);
}

static void *tier_wait_initial_body(AirTierEntry *te) {
  for (;;) {
    int st = __atomic_load_n(&te->state, __ATOMIC_ACQUIRE);
    if (st == AIR_TIER_STATE_T1) {
      void *t1 = __atomic_load_n(&te->tier1_code, __ATOMIC_ACQUIRE);
      if (t1) return t1;
    }
    if (st == AIR_TIER_STATE_T2 || st == AIR_TIER_STATE_T3) {
      void *tgt = __atomic_load_n(&te->target, __ATOMIC_ACQUIRE);
      if (tgt) return tgt;
    }
    if (st == AIR_TIER_STATE_COMPILING_T2) {
      void *t1 = __atomic_load_n(&te->tier1_code, __ATOMIC_ACQUIRE);
      if (t1) return t1;
    }
    if (st == AIR_TIER_STATE_COMPILING_T3) {
      void *t2 = __atomic_load_n(&te->tier2_code, __ATOMIC_ACQUIRE);
      if (t2) return t2;
    }
    void *t0 = __atomic_load_n(&te->tier0_code, __ATOMIC_ACQUIRE);
    if (t0) return t0;
#if defined(__x86_64__) || defined(_M_X64)
    __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#endif
  }
}

/* Lazy Tier-0 fallback only used when a skip_t0 entry fails its initial
 * Tier-1/Tier-2 compile, keeping te->handles[0] (the entry stub) intact. */
static void *tier_compile_t0_fallback(AirTierEntry *te) {
  void *existing = __atomic_load_n(&te->tier0_code, __ATOMIC_ACQUIRE);
  if (existing) return existing;
  if (!te->f.nb) return NULL;
  AirFunction t0_f = {0};
  AirFunction legalized = {0};
  int used_legalized = 0;
  AirAllocation alloc = {0};
  AirMachineCode code = {0};
  AirRelocs relocs = {0};
  int ok = air_function_clone(&te->f, &t0_f);
  if (ok) (void)air_promote_scalar_frame_slots(&t0_f);
  if (ok && !tier_legalize_if_needed(te->target_arch, &t0_f, &legalized, &used_legalized))
    ok = 0;
  AirFunction *opt_f = used_legalized ? &legalized : &t0_f;
  if (ok) ok = air_optimize_target(opt_f, &alloc, 1);
  if (ok) ok = tier_emit(&te->observer, 0, te->target_arch, opt_f, &alloc, &code, &relocs, NULL, 0);
  void *pub = NULL;
  if (ok && code.bytes && code.size) {
    unsigned slot = te->handles[1] ? 2u : 1u;
    pub = tier_publish(te, &code, &relocs, 0, NULL, NULL, slot, NULL, NULL, NULL, NULL);
  }
  air_relocs_dispose(&relocs);
  air_machine_code_dispose(&code);
  air_release_allocation(&alloc);
  if (used_legalized) air_free_integer_copy(&legalized);
  air_function_free(&t0_f);
  if (pub) __atomic_store_n(&te->tier0_code, pub, __ATOMIC_RELEASE);
  return pub;
}

static AirUnrollCaps tier_t3_unroll_caps(const AirTierEntry *te, const AirFunction *f) {
  AirUnrollCaps caps = te->t3_unroll_caps;
  if (!caps.max_trip) {
    /* Only apply aggressive trip=16 unrolling to compact or PGO-hot functions
     * so large cold functions avoid compile-time and I-cache bloat. */
    caps = (f && (f->nv <= 128 || f->block_counts != NULL))
               ? air_unroll_caps_aggressive()
               : air_unroll_caps_default();
  }
  return caps;
}

static void *tier_promote_t3(AirTierEntry *te);

/* Unified hot-tier optimization & codegen pipeline shared by Tier 2 and Tier 3.
 * Parameterized by tier policy (vectorize/LICM/unroll/SLP budgets, PGO upload,
 * snapshot ownership, and next-tier countdown wiring). */
static void *tier_promote_hot_impl(AirTierEntry *te, int tier, int from_t0,
                                   AirTierPromoteReason reason) {
  int is_t3 = (tier == 3);
  int expected = is_t3 ? AIR_TIER_STATE_T2
                       : (from_t0 ? AIR_TIER_STATE_T0 : AIR_TIER_STATE_T1);
  int compiling_state = is_t3 ? AIR_TIER_STATE_COMPILING_T3
                              : AIR_TIER_STATE_COMPILING_T2;
  if (!__atomic_compare_exchange_n(&te->state, &expected, compiling_state,
                                   0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    if (expected == AIR_TIER_STATE_T3 || (!is_t3 && expected == AIR_TIER_STATE_T2))
      return __atomic_load_n(&te->target, __ATOMIC_ACQUIRE);
    if (is_t3 || expected == AIR_TIER_STATE_COMPILING_T3) {
      void *t2 = __atomic_load_n(&te->tier2_code, __ATOMIC_ACQUIRE);
      return t2 ? t2 : te->tier0_code;
    }
    void *t1 = __atomic_load_n(&te->tier1_code, __ATOMIC_ACQUIRE);
    if (t1) return t1;
    void *t0 = __atomic_load_n(&te->tier0_code, __ATOMIC_ACQUIRE);
    return t0 ? t0 : tier_wait_initial_body(te);
  }

  tier_tel_begin(te);
  uint64_t promo_start_ns = tier_now_ns();

  AirFunction work_copy = {0};
  int work_cloned = 0;
  AirFunction *f = &te->f;
  if (is_t3) {
    if (!f->nb) {
      /* The snapshot was already released (for example after a failed Tier-2
       * publish). Stay at the best published code instead of compiling junk. */
      void *t2 = __atomic_load_n(&te->tier2_code, __ATOMIC_ACQUIRE);
      void *fallback = t2 ? t2 : te->tier0_code;
      tier_tel_record(te, 3, te->t2_calls,
                      __atomic_load_n(&te->t2_counter, __ATOMIC_RELAXED), 0,
                      AIR_TIER_REASON_FALLBACK);
      tier_publish_target(te, fallback, AIR_TIER_STATE_T2);
      return fallback;
    }
  } else if (te->enable_t3) {
    /* Tier 3 still needs the pristine snapshot, so Tier 2 must not consume it. */
    if (!air_function_clone(&te->f, &work_copy)) {
      void *fallback = __atomic_load_n(&te->tier1_code, __ATOMIC_ACQUIRE);
      if (!fallback) fallback = __atomic_load_n(&te->tier0_code, __ATOMIC_ACQUIRE);
      if (!fallback) fallback = tier_compile_t0_fallback(te);
      tier_tel_record(te, 2, te->t1_calls, 0, 0, AIR_TIER_REASON_FALLBACK);
      tier_release_snapshot(te);
      tier_publish_target(te, fallback, AIR_TIER_STATE_T2);
      return fallback;
    }
    f = &work_copy;
    work_cloned = 1;
  }

  AirFunction legalized = {0};
  int used_legalized = 0;
  AirAllocation alloc = {0};
  AirMachineCode code = {0};
  AirRelocs relocs = {0};
  AirTierPromoteStats stats = {0};
  AirPgoHints live_hints = {0};
  uint32_t *static_pgo_counts = NULL;
  int have_real_pgo = 0;
  int ok = 1;

  /* Derive real measured PGO hints before inline_fn / optimization passes so
   * PGO-gated inlining (air_inline_pgo_budget), frame promotion, regalloc,
   * and e-graph scheduling all observe real block_counts and branch_prob. */
  {
    uint64_t *snap = NULL;
    if (tier_fold_live_pgo(te, f, &snap, &stats.pgo_drop_reason)) {
      if (!is_t3 && te->pgo_profile && te->name && *te->name) {
        uint64_t cfg_hash = air_pgo_fn_fingerprint(
            f, te->name, air_pgo_profile_get_build_id(te->pgo_profile));
        (void)air_pgo_profile_add_ex(te->pgo_profile, te->name, cfg_hash,
                                     snap, f->nb, NULL);
        if (air_pgo_attach(f, te->pgo_profile, te->name, &live_hints)) {
          have_real_pgo = 1;
          stats.pgo_source = AIR_TIER_PGO_LIVE;
          stats.pgo_drop_reason = AIR_TIER_PGO_DROP_NONE;
        }
      }
      if (!have_real_pgo && air_pgo_derive_hints(f, snap, f->nb, &live_hints)) {
        f->block_counts = live_hints.block_counts;
        f->branch_prob = live_hints.branch_prob;
        have_real_pgo = 1;
        stats.pgo_source = AIR_TIER_PGO_LIVE;
        stats.pgo_drop_reason = AIR_TIER_PGO_DROP_NONE;
      }
      free(snap);
    }
  }
  if (!have_real_pgo && te->pgo_profile && te->name && *te->name) {
    if (air_pgo_attach(f, te->pgo_profile, te->name, &live_hints)) {
      int any_nz = 0;
      for (unsigned k = 0; k < live_hints.nb; k++) {
        if (live_hints.block_counts[k] > 0) { any_nz = 1; break; }
      }
      if (any_nz) {
        have_real_pgo = 1;
        stats.pgo_source = AIR_TIER_PGO_PROFILE;
      } else {
        air_pgo_hints_free(&live_hints);
        f->block_counts = NULL;
        f->branch_prob = NULL;
      }
    }
  }

  if (te->host.inline_fn && f->ncalls) {
    stats.inlined_calls += te->host.inline_fn(te->host.ctx, f);
    if (have_real_pgo && f->nb != live_hints.nb) {
      f->block_counts = NULL;
      f->branch_prob = NULL;
      air_pgo_hints_free(&live_hints);
      have_real_pgo = 0;
      stats.pgo_source = AIR_TIER_PGO_STATIC;
      stats.pgo_drop_reason = AIR_TIER_PGO_DROP_INLINE;
    }
  }

  (void)air_promote_scalar_frame_slots(f);
  if (!tier_legalize_if_needed(te->target_arch, f, &legalized, &used_legalized))
    ok = 0;
  AirFunction *opt_f = used_legalized ? &legalized : f;
  if (ok) {
    opt_f->use_cfg_analysis = 1;
    opt_f->heavy_opt = 1;
    if (te->target_arch == AIR_TARGET_X64_SYSV ||
        te->target_arch == AIR_TARGET_X64_WIN64) {
      opt_f->x64_opt_flags |= AIR_X64_OPT_AGGRESSIVE_AOT | AIR_X64_OPT_REMAT |
                              AIR_X64_OPT_CFG_THREAD | AIR_X64_OPT_VECTOR_SSA;
    }
    if (te->vectorize_loops >= 0) {
      opt_f->loop_vectorize = 1;
      opt_f->loop_vectorize_unroll =
          te->vectorize_unroll ? te->vectorize_unroll : 4;
      opt_f->loop_vectorize_max_values =
          te->vectorize_max_values ? te->vectorize_max_values : (is_t3 ? 2048 : 1024);
      opt_f->loop_vectorize_max_loops = is_t3 ? 8 : 4;
      opt_f->loop_vectorize_max_total = is_t3 ? 8192 : 4096;
      (void)tier_vectorize_function(te, opt_f, &stats, &have_real_pgo, &live_hints);
    }
    if (is_t3) {
      AirUnrollCaps caps = tier_t3_unroll_caps(te, opt_f);
      tier_unroll_function(te, opt_f, &stats, &have_real_pgo, &live_hints, &caps, NULL);
    } else {
      tier_unroll_function(te, opt_f, &stats, &have_real_pgo, &live_hints, NULL, NULL);
    }
    (void)tier_slp_f32_function(te, opt_f, &stats, &have_real_pgo, &live_hints);
    ok = air_optimize_target(opt_f, &alloc, 1);
  }
  if (ok) {
    /* Hot JIT tiers: allow 1-slab wide SSA with bounded slot/work caps so
     * large hot functions optimize without blowing interactive JIT latency. */
    AirSsaCaps ssa_caps = {.max_slots = 128, .wide_work = 1u << 21,
                           .allow_wide = 1, .frame_slots = 1};
    stats.ssa = air_global_ssa_caps(opt_f, &alloc, &ssa_caps);
    if (stats.ssa.folds || stats.ssa.dead)
      ok = air_optimize_target(opt_f, &alloc, 1);
  }
  /* Opt-in SCCP after SSA construction; AIWN_SCCP unset keeps this path
   * byte-identical. */
  if (ok && air_sccp_enabled()) {
    AirSccpStats sccp = air_sccp(opt_f);
    if (sccp.folds || sccp.branches)
      ok = air_optimize_target(opt_f, &alloc, 1);
  }
  if (ok) {
    unsigned licm_max = is_t3 ? 8u : 4u;
    unsigned rounds = 0;
    while (rounds < licm_max && air_licm(opt_f, &alloc, 2)) {
      stats.licm_hoists++;
      rounds++;
      if (!air_optimize_target(opt_f, &alloc, 1)) { ok = 0; break; }
    }
  }
  /* Coalesce late IR rewrites (SLP, jump threading, vector SSA, CFG threading)
   * into at most one final air_optimize_target pass across both T2 and T3. */
  unsigned late_ir_changed = 0;
  if (ok) {
    unsigned prev_slp = stats.slp_widenings;
    uint32_t prev_flags = opt_f->x64_opt_flags;
    if (is_t3) {
      AirSlpCaps caps = te->t3_slp_caps;
      const AirSlpCertificate *cert = te->t3_slp_certificate
                                          ? te->t3_slp_certificate
                                          : te->slp_certificate;
      tier_slp_function(te, opt_f, &stats, &caps, cert);
    } else {
      tier_slp_function(te, opt_f, &stats, NULL, NULL);
    }
    if (stats.slp_widenings != prev_slp || opt_f->x64_opt_flags != prev_flags)
      late_ir_changed = 1;
  }
  if (ok && is_t3 && te->host.jump_thread_fn && !te->disable_jump_thread) {
    unsigned jt = te->host.jump_thread_fn(te->host.ctx, opt_f);
    stats.jump_threads += jt;
    if (jt) late_ir_changed = 1;
  }
  if (ok && is_t3 && te->host.remat_fn && !te->disable_remat)
    stats.remats += te->host.remat_fn(te->host.ctx, opt_f);
  if (ok && (te->target_arch == AIR_TARGET_X64_SYSV ||
             te->target_arch == AIR_TARGET_X64_WIN64)) {
    if (air_function_vector_ssa_enabled(opt_f)) {
      AirVSsaStats vs = air_vector_ssa_policy(opt_f, &alloc);
      stats.vssa_rewrites += vs.forwards + vs.copies_dead + vs.reg_phis;
      if (vs.forwards || vs.copies_dead || vs.reg_phis) late_ir_changed = 1;
    }
    if (opt_f->x64_opt_flags & AIR_X64_OPT_CFG_THREAD) {
      unsigned pruned = 0;
      unsigned threaded = air_cfg_thread_jumps(opt_f, 64, &pruned);
      if (threaded) {
        stats.cfg_threads += threaded;
        late_ir_changed = 1;
      }
    }
  }
  if (ok && late_ir_changed) {
    if (have_real_pgo && opt_f->nb != live_hints.nb) {
      opt_f->block_counts = NULL;
      opt_f->branch_prob = NULL;
      air_pgo_hints_free(&live_hints);
      have_real_pgo = 0;
    }
    if ((!opt_f->skip_verify && !air_valid(opt_f)) ||
        !air_optimize_target(opt_f, &alloc, 1))
      ok = 0;
  }
  /* Fall back to static backedge synthesis ONLY when neither live Tier-1
   * counters nor an external AirPgoProfile supplied observed block counts. */
  if (ok && !have_real_pgo && opt_f->nb > 0) {
    static_pgo_counts = (uint32_t *)malloc(opt_f->nb * sizeof *static_pgo_counts);
    if (static_pgo_counts) {
      uint32_t base_cnt = air_pgo_add_sat(te->t0_calls, te->t1_calls);
      if (is_t3) base_cnt = air_pgo_add_sat(base_cnt, te->t2_calls);
      uint32_t min_base = is_t3 ? 32u : 16u;
      if (base_cnt < min_base) base_cnt = min_base;
      uint32_t loop_boost = base_cnt > (UINT32_MAX / 8u) ? UINT32_MAX : base_cnt * 8u;
      for (unsigned k = 0; k < opt_f->nb; k++) static_pgo_counts[k] = base_cnt;
      for (unsigned k = 0; k < opt_f->nb; k++) {
        const AirBlock *b = &opt_f->block[k];
        if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target <= k) {
          for (unsigned j = b->target; j <= k; j++)
            static_pgo_counts[j] = air_pgo_add_sat(static_pgo_counts[j], loop_boost);
        }
        if (b->exit == AIR_JNZ) {
          unsigned ft = air_jnz_false(b, k);
          if (ft <= k && ft != b->target) {
            for (unsigned j = ft; j <= k; j++)
              static_pgo_counts[j] = air_pgo_add_sat(static_pgo_counts[j], loop_boost);
          }
        }
      }
      opt_f->block_counts = static_pgo_counts;
    }
  }
  if (ok) {
    AirSchedMode sm = tier_resolve_sched_mode(
        is_t3 ? te->t3_sched_mode : te->t2_sched_mode,
        te->target_arch == AIR_TARGET_E2K ? AIR_SCHED_MODE_OFF : AIR_SCHED_MODE_EGRAPH);
    if (sm != AIR_SCHED_MODE_OFF)
      ok = air_schedule(opt_f, &alloc, te->target_arch, sm, &stats.sched);
  }
  if (ok && opt_f->ncalls) (void)air_mark_sibling_tail_calls(opt_f);
  if (ok) ok = tier_emit(&te->observer, tier, te->target_arch, opt_f, &alloc, &code, &relocs, NULL,
                         tier_want_cross_ssa(te->cross_ssa, tier));

  void *published = NULL;
  void *raw_t2 = NULL;
  if (ok && code.bytes && code.size) {
    stats.code_bytes = code.size;
    published = tier_publish(te, &code, &relocs, 0,
                             (!is_t3 && te->enable_t3) ? &te->t2_counter : NULL,
                             (!is_t3 && te->enable_t3) ? tier_promote_t3 : NULL,
                             tier,
                             (!is_t3 && te->enable_t3) ? &raw_t2 : NULL,
                             &stats.total_bytes, NULL, NULL);
  }

  opt_f->block_counts = NULL;
  opt_f->branch_prob = NULL;
  f->block_counts = NULL;
  f->branch_prob = NULL;
  free(static_pgo_counts);
  air_relocs_dispose(&relocs);
  air_machine_code_dispose(&code);
  air_release_allocation(&alloc);
  if (used_legalized) air_free_integer_copy(&legalized);
  if (work_cloned) air_function_free(&work_copy);

  void *fallback = NULL;
  if (is_t3) {
    void *t2 = __atomic_load_n(&te->tier2_code, __ATOMIC_ACQUIRE);
    fallback = t2 ? t2 : te->tier0_code;
    air_pgo_hints_free(&live_hints);
    if (published) {
      __atomic_store_n(&te->tier3_code, published, __ATOMIC_RELEASE);
      __atomic_store_n(&te->active_tier, 3, __ATOMIC_RELEASE);
    }
    if (te->telemetry) {
      te->telemetry->t3_counter_left = __atomic_load_n(&te->t2_counter, __ATOMIC_RELAXED);
    }
  } else {
    void *t1 = __atomic_load_n(&te->tier1_code, __ATOMIC_ACQUIRE);
    fallback = t1 ? t1 : __atomic_load_n(&te->tier0_code, __ATOMIC_ACQUIRE);
    if (!published && !fallback) fallback = tier_compile_t0_fallback(te);
    if (published) {
      if (have_real_pgo) {
        te->pgo_hints = live_hints;
        __atomic_store_n(&te->pgo_hints_ready, 1u, __ATOMIC_RELEASE);
      } else {
        air_pgo_hints_free(&live_hints);
      }
      __atomic_store_n(&te->tier2_code,
                       te->enable_t3 && raw_t2 ? raw_t2 : published,
                       __ATOMIC_RELEASE);
      __atomic_store_n(&te->active_tier, 2, __ATOMIC_RELEASE);
    } else {
      air_pgo_hints_free(&live_hints);
    }
  }
  void *final_target = published ? published : fallback;
  tier_tel_record(te, tier, is_t3 ? te->t2_calls : te->t1_calls,
                  __atomic_load_n(is_t3 ? &te->t2_counter : &te->t1_counter, __ATOMIC_RELAXED),
                  published != NULL, published ? reason : AIR_TIER_REASON_FALLBACK);
  {
    uint64_t promo_end_ns = tier_now_ns();
    if (promo_start_ns && promo_end_ns > promo_start_ns)
      stats.compile_ns = promo_end_ns - promo_start_ns;
  }
  if (is_t3 || !published || !te->enable_t3) tier_release_snapshot(te);
  tier_publish_target(te, final_target,
                      (is_t3 && published) ? AIR_TIER_STATE_T3 : AIR_TIER_STATE_T2);
  if (published && te->host.on_promote)
    te->host.on_promote(te->host.ctx, te->name ? te->name : "",
                        is_t3 ? 2 : (from_t0 ? 0 : 1), tier, published, &stats);
  return final_target;
}

static void *tier_promote_t2_impl(AirTierEntry *te, int from_t0, AirTierPromoteReason reason) {
  return tier_promote_hot_impl(te, 2, from_t0, reason);
}

static void *tier_promote_t2(AirTierEntry *te) {
  return tier_promote_hot_impl(te, 2, 0, AIR_TIER_REASON_COUNTDOWN);
}

/* Super-aggressive bucket. Only reachable when enable_t3 was requested. */
static void *tier_promote_t3_reason(AirTierEntry *te, AirTierPromoteReason reason) {
  return tier_promote_hot_impl(te, 3, 0, reason);
}

static void *tier_promote_t3(AirTierEntry *te) {
  return tier_promote_hot_impl(te, 3, 0, AIR_TIER_REASON_COUNTDOWN);
}

void air_tier1_body_dispose(AirTier1Body *body) {
  air_relocs_dispose(&body->relocs);
  air_machine_code_dispose(&body->code);
  *body = (AirTier1Body){0};
}

/* Warm-tier constant handoff on a tiny forward-only graph. Do not solve a
 * second general SSA problem: the existing SCCP lattice supplies exact
 * integer facts, and the normal local optimizer folds users/liveness/edges.
 * Only reads of incoming compiler slots (before a local write) are edited. */
enum { AIR_T1_CONST_BLOCKS=16, AIR_T1_CONST_VALUES=256, AIR_T1_CONST_SLOTS=8 };

static inline AirSccpLat tier_const_eval(const AirFunction *f,const AirValue *v,
                                         const AirSccpLat *vl,
                                         const AirSccpLat *state) {
  if(v->symbol_kind||air_int_width(v->type)!=64)return air_sccp_over();
  switch(v->op) {
  case AIR_IMM:
    return v->aux?air_sccp_over():air_sccp_const(v->type,v->imm);
  case AIR_VGET:{
    if(v->aux)return air_sccp_over();
    AirSccpLat r=v->imm<f->nvars?state[v->imm]:air_sccp_over();
    return r.kind==AIR_SCCP_CONST&&r.type==v->type?r:air_sccp_over();
  }
  case AIR_COPY: case AIR_NEG: case AIR_BNOT: case AIR_ZERO:
  case AIR_ADD: case AIR_SUB: case AIR_MUL: case AIR_AND: case AIR_OR:
  case AIR_XOR: case AIR_SHL: case AIR_SHR: case AIR_SAR:
    if(v->aux)return air_sccp_over();
    break;
  case AIR_ICMP: case AIR_SEXT: case AIR_ZEXT:
    break;
  case AIR_SELECT:
    if(v->aux||air_int_width(f->v[v->a].type)!=64||
       f->v[v->b].type!=v->type||f->v[v->c].type!=v->type)
      return air_sccp_over();
    break;
  default:return air_sccp_over();
  }
  return air_sccp_eval(f,v,vl,state);
}

static __attribute__((noinline)) unsigned tier_forward_constants(AirFunction *f,
                                                                 int trace){
  if(f->nb<5||f->nb>AIR_T1_CONST_BLOCKS||f->nv>AIR_T1_CONST_VALUES||
     f->nvars<2||f->nvars>AIR_T1_CONST_SLOTS||f->is_aot||f->ncalls||
     f->nasms||f->npins||f->has_setjmp||f->x64_gnu_setjmp||
     f->bc_fail_fn||f->is_vararg||f->x64_debug||f->x64_cfi||f->ncir_hazard_certs)
    return 0;
  /* A single layout-order walk is valid only if every possible edge is
     strictly forward. No dominance graph, worklist, or heap allocation. */
  for(unsigned k=0;k<f->nb;++k){
    const AirBlock *b=&f->block[k];
    switch(b->exit){
      case AIR_RET:case AIR_TRAP:break;
      case AIR_NEXT:if(k+1>=f->nb)return 0;break;
      case AIR_JNZ:{
        unsigned ft=air_jnz_false(b,k);
        if(ft<=k||ft>=f->nb)return 0;
        /* fall through to check the true edge */
      }
      /* fallthrough */
      case AIR_JMP:if(b->target<=k||b->target>=f->nb)return 0;break;
      default:return 0;
    }
  }
  /* Opaque labels and nonlocal continuations invalidate layout-order facts
     even if the visible terminators look purely forward. */
  for(unsigned i=0;i<f->nv;++i){
    AirOp op=f->v[i].op;
    if(op==AIR_LADDR||op==AIR_RAW_ASM||op==AIR_WASM_TRY||
       op==AIR_WASM_LONGJMP||op==AIR_WASM_AOT_YIELD)return 0;
  }
  AirSccpLat vl[AIR_T1_CONST_VALUES];
  AirSccpLat in[AIR_T1_CONST_BLOCKS][AIR_T1_CONST_SLOTS]={0};
  uint64_t active=1;
  for(unsigned j=0;j<f->nvars;++j)in[0][j]=air_sccp_over();
  unsigned folds=0;
  for(unsigned k=0;k<f->nb;++k){
    if(!(active&air_cfg_bit(k)))continue;
    AirBlock *b=&f->block[k];
    AirSccpLat state[AIR_T1_CONST_SLOTS];
    memcpy(state,in[k],f->nvars*sizeof *state);
    unsigned written=0;
    for(unsigned i=b->start;i<b->end;++i){
      AirValue *v=&f->v[i];
      vl[i]=tier_const_eval(f,v,vl,state);
      if(v->op==AIR_VSET&&v->imm<f->nvars){
        unsigned slot=(unsigned)v->imm;
        AirSccpLat rhs=vl[v->a];
        state[slot]=rhs.kind==AIR_SCCP_CONST&&rhs.type==f->vars[slot].type
                     ?rhs:air_sccp_over();
        written|=1u<<slot;
      }else if(v->op==AIR_VGET&&v->imm<f->nvars&&
               !(written&(1u<<(unsigned)v->imm))&&
               vl[i].kind==AIR_SCCP_CONST){
        /* Exact slot type and value are already proved; leave other ops
           untouched for the shared local optimizer. */
        v->op=AIR_IMM;v->imm=vl[i].imm;v->a=v->b=v->c=0;
        v->aux=0;v->flags=0;
        ++folds;
      }
    }
    uint64_t to=0;
    if(!air_sccp_edge(f,b,k,vl,&to))return folds;
    while(to){
      unsigned q=air_cfg_take(&to);
      active|=air_cfg_bit(q);
      for(unsigned j=0;j<f->nvars;++j)
        (void)air_sccp_join(&in[q][j],state[j]);
    }
  }
  if(trace)fprintf(stderr,"AIR_T1_CONST blocks=%u values=%u slots=%u folds=%u\n",
                   f->nb,f->nv,f->nvars,folds);
  return folds;
}

static int tier_prepare_body(const AirTierObserver *obs, AirTarget target, int sched_mode,
                           int cross_ssa, int known_loop, AirFunction *snapshot, AirTier1Body *out, TierFetchPlan *fetch) {
  AirFunction legalized = {0};
  int used_legalized = 0;
  AirAllocation alloc = {0};
  AirTier1Body body = {0};
  /* This recipe targets multi-slot transfer chains through multiple joins.
     Shallow one-merge functions already fold through local/slot SSA; don't
     pay again or retain dead homes. Public promotion owns loop classification. */
  const char *ct=snapshot->nb>=5&&snapshot->nb<=AIR_T1_CONST_BLOCKS&&
      snapshot->nv<=AIR_T1_CONST_VALUES&&snapshot->nvars>=2&&
      snapshot->nvars<=AIR_T1_CONST_SLOTS&&known_loop!=1
      ?getenv("AIR_T1_ACYCLIC_CONST_TRIAL"):NULL;
  int want_const=ct&&ct[0]=='1'&&!ct[1];
  int ok = tier_legalize_if_needed(target, snapshot, &legalized, &used_legalized);
  AirFunction *opt_f = used_legalized ? &legalized : snapshot;
  unsigned forward_folds=0, forward_nb=opt_f->nb;
  if(ok&&want_const&&(known_loop>=0||!tier_has_backedge(opt_f))) {
    int trace=getenv("AIR_T1_ACYCLIC_CONST_TRACE")!=NULL;
    forward_folds=tier_forward_constants(opt_f,trace);
  }
  if (ok) ok = air_optimize_target(opt_f, &alloc, 1);
  if(ok&&forward_folds&&opt_f->nb<forward_nb&&opt_f->nvars){
    /* Local unread-slot pruning preceded block compaction. When inherited
       constants removed an edge, an unread slot can only now be exposed.
       Reuse the existing sweep/liveness, not another whole optimizer run. */
    air_prune_unread_slot_writes(opt_f,&alloc);
  }
  if (ok) {
    /* Tier 1 (warm JIT): stay strictly on the zero-alloc stack-bitset SSA path
     * (nb <= 64, nv <= 512, max 32 slots); defer heap wide-SSA to Tier 2/3. */
    AirSsaCaps ssa_caps = {.max_slots = 32, .wide_work = 0,
                           .allow_wide = 0, .frame_slots = 1};
    body.stats.ssa = air_global_ssa_caps(opt_f, &alloc, &ssa_caps);
    if (body.stats.ssa.folds || body.stats.ssa.dead)
      ok = air_optimize_target(opt_f, &alloc, 1);
    else if(forward_folds) {
      /* The local pass pruned writes to slots whose incoming reads became
         constants. Legacy SSA compacts only on its own folds/dead writes,
         so invoke its existing remapper here if it did not run. */
      air_ssa_compact_vars(opt_f);
    }
    body.stats.ssa.folds+=forward_folds;
  }
  /* Opt-in SCCP after SSA construction; AIWN_SCCP unset keeps this path
   * byte-identical. */
  if (ok && air_sccp_enabled()) {
    AirSccpStats sccp = air_sccp(opt_f);
    if (sccp.folds || sccp.branches)
      ok = air_optimize_target(opt_f, &alloc, 1);
  }
  if (ok) {
    AirSchedMode sm = tier_resolve_sched_mode(
        sched_mode,
        target == AIR_TARGET_E2K ? AIR_SCHED_MODE_OFF : AIR_SCHED_MODE_FAST);
    if (sm != AIR_SCHED_MODE_OFF)
      ok = air_schedule(opt_f, &alloc, target, sm, &body.stats.sched);
  }
  if (ok && opt_f->ncalls) (void)air_mark_sibling_tail_calls(opt_f);
  int emit_cross = ok && tier_want_cross_ssa(cross_ssa,1);
  if(ok && fetch && target==AIR_TARGET_X64_SYSV && !emit_cross && known_loop!=1
      && tier_fetch_requested(opt_f)) {
    extern int air_x64_emit_observed(AirTarget,AirFunction *,AirAllocation *,
      AirMachineCode *,AirRelocs *,AirCompileError *,AirX64LayoutObserver,void *);
    ok=air_x64_emit_observed(target,opt_f,&alloc,&body.code,&body.relocs,NULL,
                             tier_fetch_layout,fetch);
  } else if (ok) ok = tier_emit(obs,1,target, opt_f, &alloc, &body.code, &body.relocs, NULL,
                         emit_cross);

  air_release_allocation(&alloc);
  if (used_legalized) air_free_integer_copy(&legalized);
  if (!ok || !body.code.bytes || !body.code.size) {
    air_tier1_body_dispose(&body);
    return 0;
  }
  body.stats.code_bytes = body.code.size;
  *out = body;
  return 1;
}

int air_tier1_prepare_body(AirTarget target, int sched_mode,
                           AirFunction *snapshot, AirTier1Body *out) {
  return tier_prepare_body(NULL,target,sched_mode,0,-1,snapshot,out,NULL);
}

/* Keep host-owned code publication, telemetry and failure recovery here.
 * Preparing bytes never acquires an entry lifetime or visits host W^X state. */
static void *tier_finish_t1(AirTierEntry *te, AirFunction *snapshot, AirTier1Body *body,
                            uint64_t *ctrs, unsigned ctrs_nb,
                            unsigned *pgo_orig_map, unsigned pgo_orig_nb,
                            int retryable, AirTierPromoteReason reason, const TierFetchPlan *fetch) {
  void *raw_t1 = NULL;
  void *published = NULL;
  AirTierPromoteStats stats = body->stats;
  if (body->code.bytes) {
    published = tier_publish(te, &body->code, &body->relocs, 0, &te->t1_counter,
                             tier_promote_t2, 1, &raw_t1, &stats.total_bytes, NULL, fetch);
  }

  air_tier1_body_dispose(body);
  air_function_free(snapshot);

  tier_tel_record(te, 1, te->t0_calls,
                  __atomic_load_n(&te->counter, __ATOMIC_RELAXED),
                  published != NULL,
                  published ? reason : AIR_TIER_REASON_FALLBACK);

  if (published) {
    if (ctrs) {
      /* Publish counter array pointer only once Tier-1 code is ready so
       * concurrent air_tier_entry_pgo_counters callers never observe a pointer
       * that gets freed on Tier-1 publication failure. */
      te->pgo_nblocks = ctrs_nb;
      te->pgo_orig_map = pgo_orig_map;
      te->pgo_orig_nb = pgo_orig_nb;
      __atomic_store_n(&te->pgo_counters, ctrs, __ATOMIC_RELEASE);
    } else {
      free(pgo_orig_map);
    }
    __atomic_store_n(&te->tier1_code, raw_t1, __ATOMIC_RELEASE);
    __atomic_store_n(&te->active_tier, 1, __ATOMIC_RELEASE);
    tier_publish_target(te, published, AIR_TIER_STATE_T1);
    if (te->host.on_promote)
      te->host.on_promote(te->host.ctx, te->name ? te->name : "",
                          0, 1, published, &stats);
    return raw_t1;
  }

  /* Tier-1 code was never published, so no thread can ever execute it and
   * te->pgo_counters was never exposed; safe to free local ctrs directly. */
  free(ctrs);
  free(pgo_orig_map);

#ifdef AIR_TIER_OWNER_QUEUE_TEST
  if (retryable) {
    /* The cooperative owner tried to publish a detached body. Failure
     * has not changed the original snapshot, target or countdown. */
    __atomic_store_n(&te->state, AIR_TIER_STATE_T0, __ATOMIC_RELEASE);
    return te->tier0_code;
  }
#else
  (void)retryable;
#endif

  void *fallback = __atomic_load_n(&te->tier0_code, __ATOMIC_ACQUIRE);
  if (!fallback) fallback = tier_compile_t0_fallback(te);
  tier_release_snapshot(te);
  tier_publish_target(te, fallback, AIR_TIER_STATE_T2);
  return fallback;
}

#if defined(AIR_TIER_OWNER_QUEUE_TEST) && defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
static int tier_owner_profile(const AirTierEntry *te) {
  /* No live/external PGO, runtime inlining, direct dispatch mutation, or
   * non-word ABI until the owner can freeze these policies explicitly. */
  const AirFunction *f = &te->f;
  /* Detached generation preparation carries no synchronous host observer.
   * Keep the experimental owner queue off for explicitly observed entries. */
  return !te->observer.begin && !te->observer.accept && !te->observer.retire &&
         te->target_arch == AIR_TARGET_X64_SYSV && !te->skip_t1 &&
         te->enable_live_pgo < 0 && !te->pgo_profile && !te->pgo_counters &&
         !te->host.inline_fn && !te->direct_patch && !te->dispatch_slot &&
         !te->nblobs && !f->nvars && !f->is_aot && !f->use_avx &&
         !f->target_features && !f->x64_realign_rsp &&
         !f->bc_base && !f->bc_span && !f->bc_shadow && !f->bc_fail_fn &&
         f->argc <= 6 && f->nb <= 32 && f->nv <= 256 &&
         air_scalar_validate(f) == AIR_INTERPRET_OK;
}

int air_tier1_owner_snapshot(const AirTierEntry *te, AirFunction *snapshot,
                              int *sched_mode) {
  /* The caller owns a real safe point: no concurrent publication, free or
   * legacy promotion may touch the entry during this short snapshot copy. */
  if (!te || !snapshot || !sched_mode ||
      air_tier_entry_state(te) != AIR_TIER_STATE_T0 || !tier_owner_profile(te))
    return 0;
  if (!air_function_clone(&te->f, snapshot)) return -1;
  *sched_mode = te->t1_sched_mode;
  return 1;
}

AirTier1OwnerPublish air_tier1_owner_publish(AirTierEntry *te, AirTier1Body *body) {
  int expected = AIR_TIER_STATE_T0;
  if (!te || !body || !body->code.bytes || !body->code.size || body->relocs.count ||
      body->code.size > 32768)
    return AIR_TIER1_OWNER_FAILED;
  if (!__atomic_compare_exchange_n(&te->state, &expected, AIR_TIER_STATE_COMPILING_T1,
                                   0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    return AIR_TIER1_OWNER_SUPERSEDED;
  if (!tier_owner_profile(te)) {
    __atomic_store_n(&te->state, AIR_TIER_STATE_T0, __ATOMIC_RELEASE);
    return AIR_TIER1_OWNER_FAILED;
  }
  /* COMPILING only covers synchronous owner-side installation, never a
   * parked worker or queued result. The ordinary T1 finish path owns W^X. */
  void *baseline = te->tier0_code;
  return tier_finish_t1(te, NULL, body, NULL, 0, NULL, 0, 1, AIR_TIER_REASON_COUNTDOWN,NULL) != baseline
         ? AIR_TIER1_OWNER_PUBLISHED : AIR_TIER1_OWNER_FAILED;
}
#endif

static void *tier_promote_t1_reason(AirTierEntry *te, AirTierPromoteReason reason);
static void *tier_promote_t1(AirTierEntry *te) {
  return tier_promote_t1_reason(te, AIR_TIER_REASON_COUNTDOWN);
}

static void *tier_promote_t1_reason(AirTierEntry *te, AirTierPromoteReason reason) {
  if (te->skip_t1) {
    return tier_promote_t2_impl(te, 1, reason == AIR_TIER_REASON_COUNTDOWN ? AIR_TIER_REASON_SKIP_T1 : reason);
  }

  int expected = AIR_TIER_STATE_T0;
  if (!__atomic_compare_exchange_n(&te->state, &expected, AIR_TIER_STATE_COMPILING_T1,
                                   0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    if (expected == AIR_TIER_STATE_T1) {
      void *t1 = __atomic_load_n(&te->tier1_code, __ATOMIC_ACQUIRE);
      return t1 ? t1 : __atomic_load_n(&te->target, __ATOMIC_ACQUIRE);
    }
    if (expected == AIR_TIER_STATE_COMPILING_T2) {
      void *t1 = __atomic_load_n(&te->tier1_code, __ATOMIC_ACQUIRE);
      if (t1) return t1;
      void *t0 = __atomic_load_n(&te->tier0_code, __ATOMIC_ACQUIRE);
      return t0 ? t0 : tier_wait_initial_body(te);
    }
    if (expected == AIR_TIER_STATE_T2 || expected == AIR_TIER_STATE_T3)
      return __atomic_load_n(&te->target, __ATOMIC_ACQUIRE);
    if (expected == AIR_TIER_STATE_COMPILING_T3) {
      void *t2 = __atomic_load_n(&te->tier2_code, __ATOMIC_ACQUIRE);
      return t2 ? t2 : te->tier0_code;
    }
    void *t0 = __atomic_load_n(&te->tier0_code, __ATOMIC_ACQUIRE);
    return t0 ? t0 : tier_wait_initial_body(te);
  }

  tier_tel_begin(te);
  uint64_t promo_start_ns = tier_now_ns();

  /* Clone snapshot so Tier 2 still receives clean pre-opt IR if function stays hot. */
  AirFunction f = {0};
  AirTier1Body body = {0};
  AirTierPromoteStats pre_stats = {0};
  unsigned inlined_calls = 0;
  int ok = air_function_clone(&te->f, &f);
  uint64_t *ctrs = NULL;
  unsigned ctrs_nb = 0;
  unsigned *pgo_orig_map = NULL;
  unsigned orig_nb = ok ? f.nb : 0;

  /* Counted-loop VPlan vectorization runs before PGO instrumentation and
   * scalar unroll using Tier 1's capped policy (1 loop, 2 chunks, 192 values)
   * unless vectorize_loops == 2 (Tier-2+ only, which keeps Tier 1 lean and
   * preserves live-PGO counters into Tier 2 where VPlan remaps them).
   * Promote disjoint local frame slots first so HolyC/C loop IVs and array
   * pointers are visible to VPlan and unroll. When a loop vectorizes at T1,
   * skip Tier-1 PGO counters so the vectorized body stays free of counter stores. */
  if (ok) (void)air_promote_scalar_frame_slots(&f);
  if (ok && (te->vectorize_loops == 0 || te->vectorize_loops == 1)) {
    f.loop_vectorize = 1;
    f.loop_vectorize_unroll = te->vectorize_unroll ? te->vectorize_unroll : 2;
    f.loop_vectorize_max_values = te->vectorize_max_values ? te->vectorize_max_values : 192;
    f.loop_vectorize_max_loops = 1;
    f.loop_vectorize_max_total = 512;
    (void)tier_vectorize_function(te, &f, &pre_stats, NULL, NULL);
  }

  /* Unroll before counter instrumentation and keep orig_block_map so Tier 2
   * folds unrolled Tier-1 counters back onto te->f's original block indices.
   * Use lean T1 caps when caller didn't override te->unroll_caps. */
  if (ok) {
    AirUnrollCaps t1_caps = te->unroll_caps.max_trip ? te->unroll_caps
                                                     : air_unroll_caps_t1();
    tier_unroll_function(te, &f, &pre_stats, NULL, NULL, &t1_caps,
                         pre_stats.vectorized_loops ? NULL : &pgo_orig_map);
    /* Straight-line 2xF64 / 4xF32 SLP has a sub-microsecond fast-reject when
     * no float stores exist and rewrites in-place for HolyC F64/F32 math. */
    if (te->vectorize_loops >= 0 &&
        tier_slp_f32_function(te, &f, &pre_stats, NULL, NULL) > 0) {
      free(pgo_orig_map);
      pgo_orig_map = NULL;
    }
  }

  if (ok && te->enable_live_pgo >= 0 && !pre_stats.vectorized_loops && f.nb > 1) {
    ctrs = (uint64_t *)calloc(f.nb, sizeof *ctrs);
    if (ctrs) {
      unsigned used = 0;
      if (air_pgo_instrument_direct_relaxed(&f, ctrs, f.nb, &used) && used == f.nb) {
        ctrs_nb = f.nb;
      } else {
        free(ctrs);
        ctrs = NULL;
      }
    }
  }
  if (!ctrs) {
    free(pgo_orig_map);
    pgo_orig_map = NULL;
    orig_nb = 0;
  }

  if (ok && te->host.inline_fn && f.ncalls)
    inlined_calls = te->host.inline_fn(te->host.ctx, &f);

  if (ok) tier_slp_function(te, &f, &pre_stats, NULL, NULL);
  TierFetchPlan fetch={0};
  TierFetchPlan *use_fetch = !te->nblobs && !te->observer.begin && !te->observer.accept &&
      !te->observer.retire && !te->direct_patch && !te->host.patch_relocs && !te->host.on_promote ? &fetch : NULL;
  if (ok) (void)tier_prepare_body(&te->observer, te->target_arch, te->t1_sched_mode, te->cross_ssa, te->has_loop, &f, &body,use_fetch);
  body.stats.inlined_calls = inlined_calls;
  body.stats.slp_widenings += pre_stats.slp_widenings;
  body.stats.unrolled_loops += pre_stats.unrolled_loops;
  body.stats.unroll_added_values += pre_stats.unroll_added_values;
  body.stats.vectorized_loops += pre_stats.vectorized_loops;
  {
    uint64_t promo_end_ns = tier_now_ns();
    if (promo_start_ns && promo_end_ns > promo_start_ns)
      body.stats.compile_ns = promo_end_ns - promo_start_ns;
  }
  return tier_finish_t1(te, &f, &body, ctrs, ctrs_nb, pgo_orig_map, orig_nb, 0, reason,use_fetch);
}

_Static_assert(sizeof(AirTierAbi) == 8, "AirTierAbi is two uint32_t fields");
_Static_assert(AIR_TIER_ABI_VERSION == 1u, "bump AIR_TIER_ABI_VERSION on incompatible changes");
_Static_assert(AIR_TIER_CONFIG_ABI_OFFSET % _Alignof(AirTierAbi) == 0,
               "AirTierConfig ABI descriptor must stay aligned");
_Static_assert(AIR_TIER_HOST_ABI_OFFSET % _Alignof(AirTierAbi) == 0,
               "AirTierHost ABI descriptor must stay aligned");
_Static_assert(AIR_TIER_CONFIG_ABI_OFFSET + sizeof(AirTierAbi) <= sizeof(AirTierConfig),
               "AirTierConfig ABI descriptor must fit");
_Static_assert(AIR_TIER_HOST_ABI_OFFSET + sizeof(AirTierAbi) <= sizeof(AirTierHost),
               "AirTierHost ABI descriptor must fit");

size_t air_tier_config_size(void) { return sizeof(AirTierConfig); }
size_t air_tier_host_size(void) { return sizeof(AirTierHost); }

void air_tier_config_init(AirTierConfig *cfg) {
  if (!cfg) return;
  memset(cfg, 0, sizeof *cfg);
  cfg->abi.size = (uint32_t)sizeof *cfg;
  cfg->abi.version = AIR_TIER_ABI_VERSION;
}

void air_tier_host_init(AirTierHost *host) {
  if (!host) return;
  memset(host, 0, sizeof *host);
  host->abi.size = (uint32_t)sizeof *host;
  host->abi.version = AIR_TIER_ABI_VERSION;
}

#define AIR_TIER_DEFINE_CONFIG_SETTER(field, type) \
  void air_tier_config_set_##field(AirTierConfig *cfg, type value) { \
    if (cfg) cfg->field = value; \
  }
#define AIR_TIER_DEFINE_HOST_SETTER(field, type) \
  void air_tier_host_set_##field(AirTierHost *host, type value) { \
    if (host) host->field = value; \
  }
AIR_TIER_CONFIG_FIELDS(AIR_TIER_DEFINE_CONFIG_SETTER)
AIR_TIER_HOST_FIELDS(AIR_TIER_DEFINE_HOST_SETTER)
#undef AIR_TIER_DEFINE_CONFIG_SETTER
#undef AIR_TIER_DEFINE_HOST_SETTER

/* Copy one field only when the caller's declared extent covers all of it, so a
 * short record never yields a half-copied pointer or scalar. */
#define AIR_TIER_IMPORT_FIELD(record, dst, src, extent, field, type) \
  do { \
    if ((extent) >= offsetof(record, field) + sizeof(type)) \
      memcpy(&(dst)->field, (const char *)(src) + offsetof(record, field), sizeof(type)); \
  } while (0)

/* Import a caller's AirTierConfig into a full-size zeroed record. Only whole
 * fields covered by `size` and by the caller's ABI descriptor are copied; the
 * rest keep today's defaults. */
static int tier_config_import(AirTierConfig *dst, const AirTierConfig *src,
                              size_t size, AirCompileError *error) {
  AirTierAbi abi = {0};
  memset(dst, 0, sizeof *dst);
  if (src && size >= AIR_TIER_CONFIG_ABI_OFFSET + sizeof abi)
    memcpy(&abi, (const char *)src + AIR_TIER_CONFIG_ABI_OFFSET, sizeof abi);
  size_t extent = 0;
  if (src) {
    if (abi.size) {
      if (abi.version != AIR_TIER_ABI_VERSION)
        return air_compile_fail(error, "tier config ABI version is not supported by this AIR", 0);
      if (abi.size > size)
        return air_compile_fail(error, "tier config ABI size exceeds the caller's record", 0);
      if (abi.size < AIR_TIER_CONFIG_ABI_OFFSET + sizeof abi)
        return air_compile_fail(error, "tier config ABI size is smaller than its descriptor", 0);
      extent = abi.size;
    } else {
      extent = size < AIR_TIER_CONFIG_ABI_OFFSET ? size : AIR_TIER_CONFIG_ABI_OFFSET;
    }
  }
#define X(field, type) AIR_TIER_IMPORT_FIELD(AirTierConfig, dst, src, extent, field, type);
  AIR_TIER_CONFIG_FIELDS(X)
#undef X
  dst->abi = abi;
  return 1;
}

/* Semantic domains after the size-aware import. A caller that declared the
 * full record without air_tier_config_init() otherwise hands AIR whatever
 * was on its stack: a byte that is not 0/1 silently enables Tier 3 or direct
 * patching, and an out-of-range scheduler mode selects a policy by accident. */
static int tier_config_validate(const AirTierConfig *cfg, AirCompileError *error) {
  if (!cfg) return 1;
  if (cfg->enable_t3 > 1 || cfg->direct_patch > 1 || cfg->skip_t0 > 1 ||
      cfg->skip_t1 > 1 || cfg->disable_unroll > 1 || cfg->disable_slp > 1 ||
      cfg->disable_jump_thread > 1 || cfg->disable_remat > 1)
    return air_compile_fail(error, "tier config flag field is not 0 or 1", 0);
  if (cfg->t1_sched_mode < -1 || cfg->t1_sched_mode > AIR_SCHED_MODE_EGRAPH ||
      cfg->t2_sched_mode < -1 || cfg->t2_sched_mode > AIR_SCHED_MODE_EGRAPH ||
      cfg->t3_sched_mode < -1 || cfg->t3_sched_mode > AIR_SCHED_MODE_EGRAPH)
    return air_compile_fail(error, "tier config scheduler mode is out of range", 0);
  return 1;
}

/* The AirTierHost counterpart of tier_config_import(). */
static int tier_host_import(AirTierHost *dst, const AirTierHost *src,
                            size_t size, AirCompileError *error) {
  AirTierAbi abi = {0};
  memset(dst, 0, sizeof *dst);
  if (src && size >= AIR_TIER_HOST_ABI_OFFSET + sizeof abi)
    memcpy(&abi, (const char *)src + AIR_TIER_HOST_ABI_OFFSET, sizeof abi);
  size_t extent = 0;
  if (src) {
    if (abi.size) {
      if (abi.version != AIR_TIER_ABI_VERSION)
        return air_compile_fail(error, "tier host ABI version is not supported by this AIR", 0);
      if (abi.size > size)
        return air_compile_fail(error, "tier host ABI size exceeds the caller's record", 0);
      if (abi.size < AIR_TIER_HOST_ABI_OFFSET + sizeof abi)
        return air_compile_fail(error, "tier host ABI size is smaller than its descriptor", 0);
      extent = abi.size;
    } else {
      extent = size < AIR_TIER_HOST_ABI_OFFSET ? size : AIR_TIER_HOST_ABI_OFFSET;
    }
  }
#define X(field, type) AIR_TIER_IMPORT_FIELD(AirTierHost, dst, src, extent, field, type);
  AIR_TIER_HOST_FIELDS(X)
#undef X
#undef AIR_TIER_IMPORT_FIELD
  dst->abi = abi;
  return 1;
}

/* Legacy entry point: interpret exactly the original record prefixes. */
AirTierEntry *air_tier_compile(AirTarget target, const AirFunction *f,
                               const AirTierDataBlob *blobs, size_t nblobs,
                               const AirTierConfig *cfg,
                               const AirTierHost *host,
                               AirCompileError *error) {
  return air_tier_compile_ex(target, f, blobs, nblobs,
                             cfg, cfg ? AIR_TIER_CONFIG_ABI_OFFSET : 0,
                             host, host ? AIR_TIER_HOST_ABI_OFFSET : 0, error);
}

static AirTierEntry *tier_compile_ex(const AirTierObserver *obs,
                                  AirTarget target, const AirFunction *f,
                                  const AirTierDataBlob *blobs, size_t nblobs,
                                  const AirTierConfig *cfg, size_t cfg_size,
                                  const AirTierHost *host, size_t host_size,
                                  AirCompileError *error) {
  if (error) *error = (AirCompileError){0};
  AirTierHost host_local;
  AirTierConfig cfg_local;
  if (!tier_host_import(&host_local, host, host_size, error)) return NULL;
  if (cfg && !tier_config_import(&cfg_local, cfg, cfg_size, error)) return NULL;
  if (cfg && !tier_config_validate(&cfg_local, error)) return NULL;
  host = &host_local;
  cfg = cfg ? &cfg_local : NULL;
  if (!air_tier_supported(target)) {
    air_compile_fail(error, "target does not support multi-arch tiered JIT", 0);
    return NULL;
  }
  if (!f || !host || !host->alloc_code || !host->free_code ||
      !f->block || (!f->nv && !f->nb) || (f->argc && !f->param_f64) ||
      (nblobs && !blobs)) {
    air_compile_fail(error, "invalid tier compile inputs", 0);
    return NULL;
  }
  if (!f->skip_verify && !air_valid(f)) {
    air_compile_fail(error, "invalid AIR function", 0);
    return NULL;
  }
  if (air_has_svec(f)) {
    AirFunction svec_lowered;
    if (!air_lower_svec_copy(target, f, &svec_lowered)) {
      air_compile_fail(error, "scalable SIMD legalization failed", 0);
      return NULL;
    }
    AirTierEntry *res = tier_compile_ex(obs, target, &svec_lowered, blobs, nblobs,
                                        cfg, cfg ? sizeof cfg_local : 0,
                                        host, sizeof host_local, error);
    air_free_svec_copy(&svec_lowered);
    return res;
  }

  AirTierEntry *te = (AirTierEntry *)calloc(1, sizeof *te);
  if (!te) {
    air_compile_fail(error, "out of memory for AirTierEntry", 0);
    return NULL;
  }
  te->target_arch = target;
  te->host = *host;
  if (obs) te->observer=*obs;
  te->has_loop = (uint8_t)tier_has_backedge(f);
  if (cfg) {
    te->t1_sched_mode = cfg->t1_sched_mode;
    te->t2_sched_mode = cfg->t2_sched_mode;
    te->t3_sched_mode = cfg->t3_sched_mode;
    te->direct_patch = cfg->direct_patch;
    te->dispatch_slot = cfg->dispatch_slot;
    te->skip_t0 = cfg->skip_t0;
    te->skip_t1 = cfg->skip_t1;
    te->enable_live_pgo = cfg->enable_live_pgo;
    te->pgo_profile = cfg->pgo_profile;
    te->disable_unroll = cfg->disable_unroll;
    te->unroll_caps = cfg->unroll_caps;
    te->disable_slp = cfg->disable_slp;
    te->slp_caps = cfg->slp_caps;
    te->slp_certificate = cfg->slp_certificate;
    te->enable_t3 = cfg->enable_t3;
    te->t3_unroll_caps = cfg->t3_unroll_caps;
    te->t3_slp_caps = cfg->t3_slp_caps;
    te->t3_slp_certificate = cfg->t3_slp_certificate;
    te->disable_jump_thread = cfg->disable_jump_thread;
    te->disable_remat = cfg->disable_remat;
    te->telemetry = cfg->telemetry;
    if (te->telemetry) air_tier_telemetry_init(te->telemetry);
    te->vectorize_loops = cfg->vectorize_loops;
    te->vectorize_unroll = cfg->vectorize_unroll;
    te->vectorize_max_values = cfg->vectorize_max_values;
    te->cross_ssa = cfg->cross_ssa;
    if (cfg->name) {
      size_t nlen = strlen(cfg->name) + 1u;
      te->name = (char *)tier_dup_mem(cfg->name, nlen);
      if (!te->name) {
        air_tier_entry_free(te);
        air_compile_fail(error, "out of memory for tier entry name", 0);
        return NULL;
      }
    }
  }

  uint32_t t0_lim = (cfg && cfg->t0_threshold) ? cfg->t0_threshold
                                               : (te->has_loop ? 4u : 16u);
  if (t0_lim > (uint32_t)INT32_MAX) t0_lim = (uint32_t)INT32_MAX;
  uint64_t t1_raw = (cfg && cfg->t1_threshold)
                      ? (uint64_t)cfg->t1_threshold
                      : (uint64_t)t0_lim * (te->has_loop ? 2u : 8u);
  if (t1_raw > (uint64_t)INT32_MAX) t1_raw = (uint64_t)INT32_MAX;
  uint32_t t1_lim = (uint32_t)t1_raw;
  uint64_t t2_raw = (cfg && cfg->t2_threshold)
                      ? (uint64_t)cfg->t2_threshold
                      : (uint64_t)t1_lim * 2u;
  if (t2_raw > (uint64_t)INT32_MAX) t2_raw = (uint64_t)INT32_MAX;
  uint32_t t2_lim = (uint32_t)t2_raw;

  te->counter = (int32_t)t0_lim;
  te->t1_counter = (int32_t)t1_lim;
  te->t2_counter = (int32_t)t2_lim;
  if (te->telemetry) {
    te->telemetry->t3_enabled = te->enable_t3;
    te->telemetry->t3_threshold = te->enable_t3 ? t2_lim : 0;
  }
  te->t0_calls = t0_lim;
  te->t1_calls = t1_lim;
  te->t2_calls = t2_lim;

  if (!air_function_clone(f, &te->f)) {
    air_tier_entry_free(te);
    air_compile_fail(error, "failed to snapshot AIR function", 0);
    return NULL;
  }

  if (nblobs) {
    te->blobs = (AirTierDataBlob *)calloc(nblobs, sizeof *te->blobs);
    te->blob_owned = (uint8_t **)calloc(nblobs, sizeof *te->blob_owned);
    if (!te->blobs || !te->blob_owned) {
      air_tier_entry_free(te);
      air_compile_fail(error, "out of memory for tier data blob table", 0);
      return NULL;
    }
    te->nblobs = nblobs;
    for (size_t i = 0; i < nblobs; i++) {
      te->blobs[i] = blobs[i];
      if (blobs[i].bytes && blobs[i].len) {
        te->blob_owned[i] = (uint8_t *)tier_dup_mem(blobs[i].bytes, blobs[i].len);
        if (!te->blob_owned[i]) {
          air_tier_entry_free(te);
          air_compile_fail(error, "out of memory copying tier data blob", 0);
          return NULL;
        }
        te->blobs[i].bytes = te->blob_owned[i];
      } else {
        te->blobs[i].bytes = NULL;
      }
    }
  }

  /* Optional skip_t0 startup: emit only the immutable entry stub + ABI-preserving
   * lazy-promotion trampoline pointing to tier_promote_t1 (zero Tier-0 body
   * compile). On the first call (when the consumer tries to use Tier 0), the
   * trampoline promotes directly to Tier 1 (or Tier 2 with skip_t1) and invokes
   * host.on_promote(0 -> 1/2) normally. */
  if (te->skip_t0) {
    tier_tel_begin(te);
    AirTierArchSizes sz = tier_arch_sizes(target);
    uint8_t slow_buf[384];
    size_t slow_len = tier_emit_slowpath(target, slow_buf, sizeof slow_buf,
                                         te, tier_promote_t1);
    if (slow_len) {
      size_t slow_off = tier_align_up(sz.stub_bytes, 16);
      size_t total = tier_align_up(slow_off + slow_len, 16);
      uint8_t *base_rw = NULL;
      void *exec = NULL;
      void *handle = te->host.alloc_code(te->host.ctx, total, 16, &base_rw, &exec);
      if (handle && base_rw && exec) {
        memset(base_rw, 0, total);
        int ok_stub = 0;
        if (target == AIR_TARGET_X64_SYSV || target == AIR_TARGET_X64_WIN64)
          ok_stub = tier_emit_stub_x64(base_rw, sz.stub_bytes, te);
        else if (target == AIR_TARGET_AARCH64 || target == AIR_TARGET_RV64)
          ok_stub = tier_emit_stub_risc(base_rw, sz.stub_bytes,
                                        target == AIR_TARGET_RV64, te);
        else if (target == AIR_TARGET_S390X)
          ok_stub = tier_emit_stub_s390x(base_rw, sz.stub_bytes, te);
        if (ok_stub) {
          memcpy(base_rw + slow_off, slow_buf, slow_len);
          if (te->host.flush_code)
            te->host.flush_code(te->host.ctx, base_rw, exec, total);
          void *lazy_target = (uint8_t *)exec + slow_off;
          te->handles[0] = handle;
          te->entry_stub = exec;
          te->tier0_code = NULL;
          tier_tel_record(te, 0, 0, 0, 1, AIR_TIER_REASON_NONE);
          __atomic_store_n(&te->active_tier, 0, __ATOMIC_RELEASE);
          __atomic_store_n(&te->target, lazy_target, __ATOMIC_RELEASE);
          __atomic_store_n(&te->state, AIR_TIER_STATE_T0, __ATOMIC_RELEASE);
          if (te->direct_patch && te->dispatch_slot)
            __atomic_store_n(te->dispatch_slot, lazy_target, __ATOMIC_RELEASE);
          return te;
        }
        te->host.free_code(te->host.ctx, handle);
      } else if (handle) {
        te->host.free_code(te->host.ctx, handle);
      }
    }
  }

  /* Compile Tier-0 baseline from a clone so te->f stays clean for T1/T2.
   * Promote disjoint local scalar frame slots and enable the O(N) 8-slot
   * frame-reload cache even at Tier 0: both are linear-time with zero heap
   * bloat, and keeping loop IVs/locals in registers prevents Tier-0 loops
   * from running slower than an interpreter. Full SSA/LICM/scheduling stay
   * deferred to T1/T2. */
  tier_tel_begin(te);
  AirFunction t0_f = {0};
  AirFunction legalized = {0};
  int used_legalized = 0;
  AirAllocation alloc = {0};
  AirMachineCode code = {0};
  AirRelocs relocs = {0};
  int ok = air_function_clone(&te->f, &t0_f);
  if (ok) (void)air_promote_scalar_frame_slots(&t0_f);
  if (ok && !tier_legalize_if_needed(target, &t0_f, &legalized, &used_legalized))
    ok = 0;
  AirFunction *opt_f = used_legalized ? &legalized : &t0_f;
  if (ok) ok = air_optimize_target(opt_f, &alloc, 1);
  /* #2/#3 at T0+: run bounded private-slot bitset DSE/RSE + cross-block slot
   * RLE on non-escaping frames right at Tier 0 (zero heap allocs for #2/#3,
   * while #5 sparse MemorySSA stays gated to T2+/AOT via use_cfg_analysis). */
  if (ok && (opt_f->x64_opt_flags & AIR_X64_OPT_STRICT_ALIAS) &&
      opt_f->nb <= 64 && !opt_f->has_setjmp) {
    AirAaFacts t0_aa = {0};
    if (air_aa_facts_build(opt_f, &t0_aa)) {
      unsigned t0_fwd = 0;
      if (t0_aa.frame_no_escape &&
          air_aa_eliminate_redundant_loads(opt_f, &t0_aa, &t0_fwd) && t0_fwd) {
        if (alloc.last) {
          memset(alloc.last, 0, opt_f->nv * sizeof *alloc.last);
          for (unsigned k = 0; k < opt_f->nb; k++)
            air_liveness_block(opt_f, &alloc, &opt_f->block[k]);
        }
      }
      air_aa_facts_dispose(&t0_aa);
    }
  }
  /* Tier-0 stays the baseline: no SSA/mem2reg here. Scoped mem2reg runs only
   * on the T1/T2 promotion paths (tier_promote_t1_impl/tier_promote_t2_impl)
   * after inlining, where it is bounded and profitable. */
  if (ok) ok = tier_emit(obs,0,target, opt_f, &alloc, &code, &relocs, error, 0);

  void *raw_t0 = NULL;
  void *t0_prefix = NULL;
  if (ok && code.bytes && code.size) {
    t0_prefix = tier_publish(te, &code, &relocs, 1, &te->counter,
                             tier_promote_t1, 0, &raw_t0, NULL, error, NULL);
  } else if (ok) {
    air_compile_fail(error, "tier 0 codegen produced empty output", 0);
  }
  tier_tel_record(te, 0, t0_lim, __atomic_load_n(&te->counter, __ATOMIC_RELAXED),
                  t0_prefix != NULL, AIR_TIER_REASON_NONE);

  air_relocs_dispose(&relocs);
  air_machine_code_dispose(&code);
  air_release_allocation(&alloc);
  if (used_legalized) air_free_integer_copy(&legalized);
  air_function_free(&t0_f);

  if (!t0_prefix) {
    air_tier_entry_free(te);
    return NULL;
  }

  AirTierArchSizes sz = tier_arch_sizes(target);
  te->entry_stub = (uint8_t *)t0_prefix - sz.stub_bytes;
  te->tier0_code = raw_t0;
  __atomic_store_n(&te->active_tier, 0, __ATOMIC_RELEASE);
  __atomic_store_n(&te->target, t0_prefix, __ATOMIC_RELEASE);
  __atomic_store_n(&te->state, AIR_TIER_STATE_T0, __ATOMIC_RELEASE);
  if (te->direct_patch && te->dispatch_slot)
    __atomic_store_n(te->dispatch_slot, t0_prefix, __ATOMIC_RELEASE);
  return te;
}

AirTierEntry *air_tier_compile_ex(AirTarget target, const AirFunction *f,
                                  const AirTierDataBlob *blobs, size_t nblobs,
                                  const AirTierConfig *cfg, size_t cfg_size,
                                  const AirTierHost *host, size_t host_size,
                                  AirCompileError *error) {
  return tier_compile_ex(NULL, target, f, blobs, nblobs, cfg, cfg_size,
                         host, host_size, error);
}
AirTierEntry *air_tier_compile_x64_observed(AirTarget t,const AirFunction *f,
    const AirTierDataBlob *b,size_t n,const AirTierConfig *c,const AirTierHost *h,
    AirCompileError *e,const AirTierObserver *obs) {
  if (!obs || (t!=AIR_TARGET_X64_SYSV && t!=AIR_TARGET_X64_WIN64)) {
    air_compile_fail(e,"x64 tier observer requires x64 target and observer",0);
    return NULL;
  }
  return tier_compile_ex(obs,t,f,b,n,c,c?AIR_TIER_CONFIG_ABI_OFFSET:0,
                         h,h?AIR_TIER_HOST_ABI_OFFSET:0,e);
}

#if defined(AIWN_EXPERIMENTAL_TIER_LIFECYCLE)
void *air_tier_initial_allocation(const AirTierEntry *te) {
  return te ? te->handles[0] : NULL;
}
#endif

void *air_tier_entry_code(const AirTierEntry *te) {
  if (!te) return NULL;
  if (te->direct_patch) {
    uint8_t level = __atomic_load_n(&te->active_tier, __ATOMIC_ACQUIRE);
    /* While a Tier-2 prefix counts down to Tier 3, keep returning the stub so
     * callers still enter through the counter. Once Tier 3 publishes, patch
     * directly to its final body. */
    if (level == 3) {
      void *t3 = __atomic_load_n(&te->tier3_code, __ATOMIC_ACQUIRE);
      if (t3) return t3;
    } else if (level == 2 && !te->enable_t3) {
      void *t2 = __atomic_load_n(&te->tier2_code, __ATOMIC_ACQUIRE);
      if (t2) return t2;
    }
  }
  return te->entry_stub;
}

void *air_tier_entry_stub(const AirTierEntry *te) {
  return te ? te->entry_stub : NULL;
}

void *air_tier_entry_target(const AirTierEntry *te) {
  return te ? __atomic_load_n(&te->target, __ATOMIC_ACQUIRE) : NULL;
}

uint8_t air_tier_entry_level(const AirTierEntry *te) {
  if (!te) return 0;
  return __atomic_load_n(&te->active_tier, __ATOMIC_ACQUIRE);
}

uint8_t air_tier_entry_state(const AirTierEntry *te) {
  if (!te) return 0;
  return (uint8_t)__atomic_load_n(&te->state, __ATOMIC_ACQUIRE);
}

const uint64_t *air_tier_entry_pgo_counters(const AirTierEntry *te,
                                            unsigned *nblocks_out) {
  if (nblocks_out) *nblocks_out = 0;
  if (!te) return NULL;
  const uint64_t *ctrs = __atomic_load_n(&te->pgo_counters, __ATOMIC_ACQUIRE);
  if (ctrs && nblocks_out) *nblocks_out = te->pgo_nblocks;
  return ctrs;
}

const AirPgoHints *air_tier_entry_pgo_hints(const AirTierEntry *te) {
  if (!te) return NULL;
  if (!__atomic_load_n(&te->pgo_hints_ready, __ATOMIC_ACQUIRE))
    return NULL;
  return &te->pgo_hints;
}

static const char *tier_reason_name(uint8_t reason) {
  switch (reason) {
  case AIR_TIER_REASON_COUNTDOWN: return "countdown";
  case AIR_TIER_REASON_EXPLICIT: return "explicit";
  case AIR_TIER_REASON_SKIP_T1: return "skip_t1";
  case AIR_TIER_REASON_FALLBACK: return "fallback";
  default: return "none";
  }
}

void air_tier_telemetry_init(AirTierTelemetry *t) {
  if (t) memset(t, 0, sizeof *t);
}

size_t air_tier_telemetry_csv(const AirTierTelemetry *t, const char *name,
                              char *buf, size_t cap) {
  if (!t) return 0;
  char safe[128];
  size_t j = 0;
  for (const char *p = name ? name : ""; *p && j + 1 < sizeof safe; p++) {
    char c = *p;
    safe[j++] = (c == ',' || c == '"' || c == '\n' || c == '\r') ? '_' : c;
  }
  safe[j] = '\0';
  size_t used = 0;
  int n;
#define TEL_EMIT(...)                                                          \
  do {                                                                         \
    n = (buf && used < cap) ? snprintf(buf + used, cap - used, __VA_ARGS__)     \
                           : snprintf(NULL, 0, __VA_ARGS__);                    \
    if (n < 0) return used;                                                     \
    used += (size_t)n;                                                         \
  } while (0)
  TEL_EMIT("name,tier,compile_ns,entry_count,backedge_count,threshold,"
           "counter_left,published,reason,t3_enabled,t3_threshold,"
           "t3_counter_left\n");
  for (unsigned k = 0; k < 4; k++) {
    const AirTierTelemetryTier *row = &t->tier[k];
    TEL_EMIT("%s,%u,%llu,%llu,%llu,%u,%d,%u,%s", safe, k,
             (unsigned long long)row->compile_ns,
             (unsigned long long)row->entry_count,
             (unsigned long long)row->backedge_count,
             (unsigned)row->threshold, (int)row->counter_left,
             (unsigned)row->published, tier_reason_name(row->reason));
    if (k == 3)
      TEL_EMIT(",%u,%u,%d", (unsigned)t->t3_enabled, (unsigned)t->t3_threshold,
               (int)t->t3_counter_left);
    else
      TEL_EMIT(",,,");
    TEL_EMIT("\n");
  }
#undef TEL_EMIT
  return used;
}

int air_tier_promote(AirTierEntry *te, uint8_t target_tier) {
  if (!te || target_tier == 0 || target_tier > 3) return 0;
  if (target_tier >= 3 && !te->enable_t3) return 0;
  if (air_tier_entry_level(te) >= target_tier) return 1;
  if (air_tier_entry_level(te) == 0) {
    if (target_tier >= 2 && te->skip_t1) {
      (void)tier_promote_t2_impl(te, 1, AIR_TIER_REASON_EXPLICIT);
    } else {
      (void)tier_promote_t1_reason(te, AIR_TIER_REASON_EXPLICIT);
    }
  }
  if (target_tier >= 2 && air_tier_entry_level(te) == 1) {
    (void)tier_promote_t2_impl(te, 0, AIR_TIER_REASON_EXPLICIT);
  }
  if (target_tier >= 3 && air_tier_entry_level(te) == 2) {
    (void)tier_promote_t3_reason(te, AIR_TIER_REASON_EXPLICIT);
  }
  return air_tier_entry_level(te) >= target_tier;
}

void air_tier_entry_free(AirTierEntry *te) {
  if (!te) return;
  for (int i = 0; i < 4; i++) {
    if (te->handles[i] && te->observer.retire)
      te->observer.retire(te->observer.ctx,(unsigned)i,te->handles[i]);
    if (te->handles[i] && te->host.free_code)
      te->host.free_code(te->host.ctx, te->handles[i]);
    te->handles[i] = NULL;
  }
  tier_release_snapshot(te);
  /* Safe to free live Tier-1 PGO counters here once all entry callers are done. */
  free(te->pgo_counters);
  te->pgo_counters = NULL;
  te->pgo_nblocks = 0;
  free(te->pgo_orig_map);
  te->pgo_orig_map = NULL;
  te->pgo_orig_nb = 0;
  air_pgo_hints_free(&te->pgo_hints);
  free(te->name);
  free(te);
}
