/* E-graph + Apter-64 pre-RA instruction scheduler for AIR.
 *
 * Operates in-place per basic block on AirFunction before target register
 * allocation. Combines:
 *   1. E-graph equality saturation & target-cost extraction (AIR_SCHED_MODE_EGRAPH):
 *      hashconsed GVN/CSE with rebuilding & congruence closure, algebraic
 *      identities, power-of-2 strength reduction, constant reassociation,
 *      distributive factoring, and associative tree-height balancing with
 *      monotonic acyclic extraction to reduce critical-path latency and
 *      register pressure before scheduling.
 *   2. Hybrid Apter-64 columnar bitmask (N <= 64, L1d-resident; zero heap
 *      allocation when nvars <= 64 and per-op unique operands <= 32) /
 *      CSR (N > 64, heap-allocated edge lists) dependency DAG covering SSA RAW,
 *      AirVar RAW/WAR/WAW, frame-disambiguated memory aliasing, and
 *      call/atomic/trap barriers.
 *   3. Target-parameterized bidirectional register-pressure + critical-path +
 *      stall + resource list scheduler, gated by PGO block_counts / branch_prob.
 *   4. Strict air_can_schedule(f) bypass for inline asm or pinned registers. */
#pragma once

#include "air.h"
#include "block_ir.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One row of a per-opcode machine model, indexed by AirOp. Values come from
 * Agner Fog's instruction tables for the modelled core. lat is the dependency
 * latency in cycles, rtq the reciprocal throughput in quarter cycles (4 means
 * one instruction per cycle, 2 means two), uops the macro-op count and unit the
 * execution class (0 integer ALU, 1 floating point/SIMD, 2 memory). A zero lat
 * falls back to the scalar class latencies in AirSchedTarget. */
typedef struct {
  uint8_t lat, rtq, uops, unit;
} AirSchedOpCost;

struct AirPassState;

typedef struct {
  unsigned gpr_limit;     /* GPR live budget before spilling begins. */
  unsigned fpr_limit;     /* FPR/XMM live budget before spilling begins. */
  unsigned issue_width;   /* Nominal instructions issued per cycle. */
  unsigned alu_units;     /* Integer ALU pipelines per cycle. */
  unsigned fp_units;      /* Floating-point / SIMD pipelines per cycle. */
  unsigned mem_units;     /* Memory load/store pipelines per cycle. */
  uint8_t lat_alu;        /* Simple integer arithmetic latency. */
  uint8_t lat_mul;        /* Integer multiply latency. */
  uint8_t lat_div;        /* Integer divide/modulo latency. */
  uint8_t lat_load;       /* Memory load latency. */
  uint8_t lat_fadd;       /* FP add/sub/cmp/convert latency. */
  uint8_t lat_fmul;       /* FP multiply latency. */
  uint8_t lat_fdiv;       /* FP divide/sqrt latency. */
  uint8_t prefer_latency; /* Non-zero for in-order/VLIW targets (RV64, E2K). */
  /* Optional shared-CIR hazard certificates indexed by block number
   * (air/hazard_certificate.h). When present, a conservative memory edge
   * between two values the typed CIR proved independent is not added. NULL
   * keeps the existing behavior. */
  const AirCirHazardCertificate *hazard_certs;
  unsigned nhazard_certs;
  /* Built-in cost-model ID; zero is the scalar class fallback. */
  uint8_t cost_model;
  /* Optional borrowed per-function analysis cache (air/pass_state.h).
   * NULL keeps standalone rebuild behavior. */
  struct AirPassState *pass_state;
} AirSchedTarget;
enum { AIR_WORD_COST_BMI_CTZ = AIR_WORD_OP_COUNT,
       AIR_MODE_COST_CMP_LE128 = AIR_WORD_OP_COUNT+1,
       AIR_MODE_COST_CMP_LE256 = AIR_WORD_OP_COUNT+2,
       AIR_MODE_COST_MEMORY_COPY = AIR_WORD_OP_COUNT+3,
       AIR_MODE_COST_MEMORY_FILL = AIR_WORD_OP_COUNT+4,
       AIR_MODE_COST_MEMORY_COMPARE = AIR_WORD_OP_COUNT+5,
       AIR_MODE_COST_COUNT = AIR_WORD_OP_COUNT+6 };
/* Built-in cost-model indices, not target ISA enum ordinals. The two x64
 * ABIs share one cost model; target-specific register budgets stay separate. */
enum {
  AIR_SCHED_COST_MODEL_NONE = 0,
  AIR_SCHED_COST_MODEL_X64,
  AIR_SCHED_COST_MODEL_AARCH64,
  AIR_SCHED_COST_MODEL_RV64,
  AIR_SCHED_COST_MODEL_S390X,
  AIR_SCHED_COST_MODEL_E2K,
  AIR_SCHED_COST_MODEL_COUNT
};
typedef struct {
  AirSchedOpCost op[AIR_OP_COUNT];
  AirSchedOpCost mode[AIR_MODE_COST_COUNT];
  uint32_t x64_fold_pairs; /* Explicit policy; aligns each static model to 4 bytes. */
} AirSchedCostModel;

/* Resolve one immutable catalog entry. NONE refers to all-zero costs;
 * unknown IDs return NULL. Public callers must check before using a view. */
const AirSchedCostModel *air_sched_cost_model(uint8_t id);

/* Borrow a resolved non-NULL model. Input AIR nodes have valid opcode IDs. */
static inline AirSchedOpCost air_sched_value_cost(const AirSchedCostModel *model,
                                                   const AirValue *v) {
  unsigned k=AIR_MODE_COST_COUNT;
  if (v->op==AIR_WORD_BUILTIN && air_word_builtin_mode_valid(v->aux))
    k=air_word_builtin_requires_bmi(v->aux)?AIR_WORD_COST_BMI_CTZ:
      (unsigned)air_word_builtin_kind(v->aux);
  else if (((v->op==AIR_V128_LANE_MEM)|(v->op==AIR_V256_LANE_MEM)) &
           air_lane_mem_le((unsigned)v->aux))
    k=v->op==AIR_V128_LANE_MEM?AIR_MODE_COST_CMP_LE128:AIR_MODE_COST_CMP_LE256;
  else if ((v->op==AIR_MEMORY) & air_memory_mode_valid(v->aux))
    k=AIR_MODE_COST_MEMORY_COPY + ((unsigned)v->aux >> 8) - AIR_MEM_COPY_SNAPSHOT;
  if (k<AIR_MODE_COST_COUNT && model->mode[k].lat) return model->mode[k];
  return model->op[v->op];
}

/* Zero a scheduling model before filling it in. All-zero fields mean the
 * target supplies no limits or latencies; air_sched_target_default() is the
 * normal constructor. */
static inline void air_sched_target_init(AirSchedTarget *t) {
  if (t) *t = (AirSchedTarget){0};
}

/* Structural check for an embedder-supplied model. A zero limit or issue
 * width would make every value look over budget, and a certificate count
 * without certificates would be indexed as one. */
static inline int air_sched_target_valid(const AirSchedTarget *t) {
  if (!t) return 0;
  if (!t->gpr_limit || !t->fpr_limit || !t->issue_width || !t->alu_units ||
      !t->fp_units || !t->mem_units || t->prefer_latency > 1 ||
      t->cost_model >= AIR_SCHED_COST_MODEL_COUNT)
    return 0;
  if (t->nhazard_certs && !t->hazard_certs) return 0;
  return 1;
}

/* Execution class of one opcode: the Agner row when the target has one for
 * this opcode, else the caller's scalar class. A row is 'listed' when its
 * latency is nonzero - unit 0 is a valid UNIT_ALU value, so the unit alone
 * cannot distinguish an unlisted opcode from an integer one. */
static inline unsigned air_sched_op_unit(const AirSchedCostModel *model, AirOp op,
                                         unsigned class_unit) {
  if (model && (unsigned)op<AIR_OP_COUNT && model->op[op].lat) return model->op[op].unit;
  return class_unit;
}

typedef enum {
  AIR_SCHED_MODE_OFF = 0,    /* Tier 0: bypass scheduling completely. */
  AIR_SCHED_MODE_FAST = 1,   /* Tier 1: fast Apter-64 / top-down list sched. */
  AIR_SCHED_MODE_FULL = 2,   /* Bidirectional pressure+latency (no e-graph). */
  AIR_SCHED_MODE_EGRAPH = 3, /* Tier 2 / AOT: e-graph saturation + bidir sched. */
} AirSchedMode;

/* Shared native entry-point policy. Keep non-AOT FAST even if the caller
 * supplied an AOT selector. The original x64 bit never selects a RISC mode. */
static inline AirSchedMode air_native_sched_mode(const AirFunction *f, AirTarget target) {
  if (!f->is_aot) return AIR_SCHED_MODE_FAST;
  int legacy_x64_full = (target == AIR_TARGET_X64_SYSV || target == AIR_TARGET_X64_WIN64)
      && (f->x64_opt_flags & AIR_X64_OPT_NO_EGRAPH);
  return f->native_schedule_full || legacy_x64_full
      ? AIR_SCHED_MODE_FULL : AIR_SCHED_MODE_EGRAPH;
}

typedef struct {
  unsigned blocks_considered;
  unsigned blocks_scheduled;
  unsigned blocks_reordered;
  unsigned blocks_pgo_skipped;
  unsigned blocks_hot;
  unsigned apter64_regions;
  unsigned csr_regions;
  unsigned egraph_rewrites;
  unsigned egraph_nodes_saved;
  unsigned peak_gpr_before;
  unsigned peak_gpr_after;
  unsigned peak_fpr_before;
  unsigned peak_fpr_after;
  unsigned crit_cycles_before;
  unsigned crit_cycles_after;
  unsigned cert_edges_skipped; /* conservative alias edges dropped by proof */
  unsigned aa_loads_forwarded; /* redundant loads eliminated by AirAaFacts */
  unsigned aa_edges_skipped; /* memory dependence edges dropped by AirAaFacts */
  unsigned tbaa_edges_skipped; /* additional distinct scalar-source type proofs */
} AirSchedStats;

/* Return the scheduling model for a target architecture. */
AirSchedTarget air_sched_target_default(AirTarget target);

/* Schedule basic blocks of f in place and refresh alloc->last if alloc != NULL.
 * Returns 1 on success (including clean bypass), 0 on invalid model or failure. */
int air_schedule(AirFunction *f, AirAllocation *alloc, AirTarget target,
                 AirSchedMode mode, AirSchedStats *stats);

/* Same as air_schedule() with an explicit target scheduling model. */
int air_schedule_with_target(AirFunction *f, AirAllocation *alloc,
                             const AirSchedTarget *tgt, AirSchedMode mode,
                             AirSchedStats *stats);
/* Native pipeline can lend immutable loop membership from its CFG epoch. */
/* Live-through names consume a bounded share of each bank independently of
 * the scheduler's exact within-window peak. Hints never change dependencies. */
typedef struct { uint8_t gpr,fpr,hot; } AirSchedResidency;
int air_schedule_with_residency(AirFunction *,AirAllocation *,const AirSchedTarget *,
                                AirSchedMode,AirSchedStats *,const uint8_t *,const AirSchedResidency *);
/* Explicit rare custom-model path. The borrowed descriptor overrides the
 * built-in ID for this call, including an explicit x64 folding policy.
 * No global registration, allocation, or per-target table pointer. */
int air_schedule_with_custom_costs(AirFunction *,AirAllocation *,const AirSchedTarget *,
                                   AirSchedMode,AirSchedStats *,const uint8_t *,
                                   const AirSchedResidency *,const AirSchedCostModel *);
int air_schedule_with_loop_hints(AirFunction *f, AirAllocation *alloc,
                                 const AirSchedTarget *tgt, AirSchedMode mode,
                                 AirSchedStats *stats,const uint8_t *loop_hint);

#ifdef __cplusplus
}
#endif
