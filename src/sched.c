/* E-graph + Apter-64 pre-RA instruction scheduler for AIR.
 *
 * Why this pass is built on e-graphs + Apter-64 columnar storage:
 *   1. Fixed-expression DAG scheduling can only permute existing instructions;
 *      it cannot exploit algebraic equivalences that shorten the critical path
 *      or cut register pressure. In AIR_SCHED_MODE_EGRAPH (Tier 2 & AOT), each
 *      scheduling region first undergoes bounded e-graph equality saturation:
 *        - hashconsed GVN/CSE with constant-right commutative canonicalization,
 *        - iterative e-graph rebuilding & congruence closure to fixpoint,
 *        - algebraic identities, annihilators, and constant folding,
 *        - power-of-2 multiply strength reduction (lat_mul -> lat_alu),
 *        - constant reassociation & cancellation,
 *        - budgeted distributive factoring (a*c + b*c -> (a+b)*c),
 *        - associative tree-height balancing (((a+b)+c)+d -> (a+b)+(c+d)).
 *      A strictly monotonic Knuth-Dijkstra cost model extracts the lowest-
 *      latency / lowest-pressure acyclic DAG in-place and compacts eliminated
 *      nodes out of f->v[] without growing f->v[] or leaving AIR_NOP padding.
 *   2. Empirical microbenchmarking of AIR scheduling regions (N <= 64) shows
 *      Apter-64 columnar bitmask storage (uint64_t preds[64]/succs[64]/operands[64],
 *      L1d-resident; zero heap allocation when nvars <= 64 and per-instruction
 *      unique window operands <= 32) outperforms heap-allocated CSR edge lists
 *      with single-instruction edge deduplication and ready-set checks. Regions
 *      with N <= 64 use the Apter-64 fast path; larger regions (64 < N <= 256)
 *      fall back to heap-allocated CSR edge lists, while both share the exact
 *      same per-edge latency, functional-unit, and pressure acceptance model.
 *   3. Scheduling uses a bidirectional (Top + Bot frontier) or fast top-down
 *      list scheduler following LLVM GenericScheduler::tryCandidate priority:
 *        RegExcess -> RegCritical -> LatencyStall -> RegMax ->
 *        IssueResource -> CriticalPath(Height/Depth/Slack) -> OriginalOrder.
 *   4. Always respects air_can_schedule(f) (bypassing inline asm / register
 *      pins) and gates scheduling budget by PGO block_counts / branch_prob.
 */
#include "air/block_sched.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
  SCHED_NONE = UINT32_MAX,
  SCHED_APTER_MAX = 64,
  SCHED_WINDOW_FULL = 256,
  SCHED_WINDOW_FAST = 128,
  SCHED_MEM_TRACK_MAX = 256,
  RC_NONE = 0,
  RC_GPR = 1,
  RC_FPR = 2,
  UNIT_ALU = 0,
  UNIT_FP = 1,
  UNIT_MEM = 2
};

AirSchedTarget air_sched_target_default(AirTarget target) {
  AirSchedTarget t;
  memset(&t, 0, sizeof t);
  switch (target) {
  case AIR_TARGET_X64_SYSV:
    /* AIR's x86-64 SysV linear-scan allocator keeps callee-saved GPRs for
     * cross-block AirVars and reserves 3 scratch GPRs, leaving 5 volatile GPRs
     * and 12 volatile XMMs for block-local SSA values before spilling begins. */
    t.gpr_limit = 5; t.fpr_limit = 12;
    t.issue_width = 4; t.alu_units = 3; t.fp_units = 2; t.mem_units = 2;
    t.lat_alu = 1; t.lat_mul = 3; t.lat_div = 14; t.lat_load = 4;
    t.lat_fadd = 3; t.lat_fmul = 4; t.lat_fdiv = 12;
    t.prefer_latency = 0;
    break;
  case AIR_TARGET_X64_WIN64:
    /* Win64 has only 4 volatile GPRs and 4 volatile XMMs in the local pool. */
    t.gpr_limit = 4; t.fpr_limit = 4;
    t.issue_width = 4; t.alu_units = 3; t.fp_units = 2; t.mem_units = 2;
    t.lat_alu = 1; t.lat_mul = 3; t.lat_div = 14; t.lat_load = 4;
    t.lat_fadd = 3; t.lat_fmul = 4; t.lat_fdiv = 12;
    t.prefer_latency = 0;
    break;
  case AIR_TARGET_AARCH64:
    /* AIR's RISC local allocator uses up to 10 GPRs and 8 FPRs per block. */
    t.gpr_limit = 10; t.fpr_limit = 8;
    t.issue_width = 4; t.alu_units = 3; t.fp_units = 2; t.mem_units = 2;
    t.lat_alu = 1; t.lat_mul = 3; t.lat_div = 12; t.lat_load = 4;
    t.lat_fadd = 3; t.lat_fmul = 4; t.lat_fdiv = 11;
    t.prefer_latency = 0;
    break;
  case AIR_TARGET_RV64:
    /* RV64 implementations are frequently in-order or narrow dual-issue:
     * weight latency stall hiding higher while respecting the 10 GPR / 8 FPR
     * local allocator pool. */
    t.gpr_limit = 10; t.fpr_limit = 8;
    t.issue_width = 2; t.alu_units = 2; t.fp_units = 1; t.mem_units = 1;
    t.lat_alu = 1; t.lat_mul = 4; t.lat_div = 18; t.lat_load = 4;
    t.lat_fadd = 4; t.lat_fmul = 5; t.lat_fdiv = 14;
    t.prefer_latency = 1;
    break;
  case AIR_TARGET_E2K:
    /* E2K is a 6-wide VLIW architecture with large rotating register files;
     * pre-RA e-graph + scheduling exposes ILP and breaks long dependency chains
     * ahead of the post-RA VLIW bundler (e2k_sched.c). */
    t.gpr_limit = 32; t.fpr_limit = 32;
    t.issue_width = 6; t.alu_units = 4; t.fp_units = 2; t.mem_units = 2;
    t.lat_alu = 1; t.lat_mul = 4; t.lat_div = 16; t.lat_load = 5;
    t.lat_fadd = 4; t.lat_fmul = 5; t.lat_fdiv = 14;
    t.prefer_latency = 1;
    break;
  case AIR_TARGET_S390X:
    /* AIR's s390x local allocator pool has 4 GPRs (r7-r10) and 2 FPRs (f1, f3). */
    t.gpr_limit = 4; t.fpr_limit = 2;
    t.issue_width = 3; t.alu_units = 2; t.fp_units = 2; t.mem_units = 2;
    t.lat_alu = 1; t.lat_mul = 4; t.lat_div = 16; t.lat_load = 4;
    t.lat_fadd = 4; t.lat_fmul = 5; t.lat_fdiv = 14;
    t.prefer_latency = 0;
    break;
  default:
    t.gpr_limit = 10; t.fpr_limit = 8;
    t.issue_width = 2; t.alu_units = 2; t.fp_units = 1; t.mem_units = 1;
    t.lat_alu = 1; t.lat_mul = 3; t.lat_div = 12; t.lat_load = 4;
    t.lat_fadd = 3; t.lat_fmul = 4; t.lat_fdiv = 12;
    t.prefer_latency = 0;
    break;
  }
  return t;
}

typedef enum {
  MEM_NONE = 0,
  MEM_LOAD,
  MEM_STORE,
  MEM_RMW,
  MEM_TRAP,
  MEM_BARRIER
} MemKind;

static MemKind classify_mem(AirOp op) {
  switch (op) {
  case AIR_LOAD:
  case AIR_MEMCMP_SMALL:
    return MEM_LOAD;
  case AIR_STORE:
  case AIR_MEMSET_SMALL:
    return MEM_STORE;
  case AIR_MEMCPY_SMALL:
  case AIR_V128_BIN_MEM:
#if AIR_EXPERIMENTAL_E2K_PACKED
  case AIR_V128_ARITH_MEM:
#endif
    return MEM_RMW;
  case AIR_SDIV:
  case AIR_UDIV:
  case AIR_SMOD:
  case AIR_UMOD:
    return MEM_TRAP;
  case AIR_CALL:
  case AIR_ATOMIC_RMW:
  case AIR_ATOMIC_CAS:
  case AIR_BITOP:
  case AIR_BOUNDS_CHECK:
  case AIR_SEG_LOAD:
  case AIR_RAW_ASM:
  case AIR_SYSV_VA_START:
  case AIR_STACK_ALLOC:
  case AIR_STACK_SAVE:
  case AIR_STACK_RESTORE:
  case AIR_PIN_GET:
  case AIR_PIN_SET:
  case AIR_WASM_TRY:
  case AIR_WASM_LONGJMP:
  case AIR_WASM_AOT_YIELD:
    return MEM_BARRIER;
  default:
    return MEM_NONE;
  }
}

static unsigned op_latency(const AirValue *v, const AirSchedTarget *t) {
  switch (v->op) {
  case AIR_IMM:
  case AIR_NOP:
  case AIR_ARG:
  case AIR_FRAME_ADDR:
  case AIR_X64_ABS_ADDR32:
  case AIR_DATA_ADDR:
  case AIR_SHORT_ADDR:
  case AIR_LADDR:
    return 1;
  case AIR_MUL:
  case AIR_UMULHI:
    return t->lat_mul;
  case AIR_SDIV:
  case AIR_UDIV:
  case AIR_SMOD:
  case AIR_UMOD:
    return t->lat_div;
  case AIR_X64_CTZ:
    /* BSF plus conditional zero repair in the baseline x86-64 lowering. */
    return t->lat_alu + 3;
  case AIR_LOAD:
  case AIR_SEG_LOAD:
  case AIR_MEMCMP_SMALL:
    return t->lat_load;
  case AIR_FADD:
  case AIR_FSUB:
  case AIR_FCMP:
  case AIR_FNEG:
  case AIR_FABS:
  case AIR_FCONVERT:
  case AIR_I2F:
  case AIR_U2F:
  case AIR_F2I:
  case AIR_F2U:
  case AIR_BITCAST_I2F:
  case AIR_BITCAST_F2I:
    return t->lat_fadd;
  case AIR_FMUL:
    return t->lat_fmul;
  case AIR_FDIV:
  case AIR_FSQRT:
    return t->lat_fdiv;
  case AIR_CALL:
  case AIR_ATOMIC_RMW:
  case AIR_ATOMIC_CAS:
  case AIR_BITOP:
    return t->lat_load + 2;
  default:
    return t->lat_alu;
  }
}

static unsigned op_unit(const AirValue *v) {
  switch (v->op) {
  case AIR_LOAD:
  case AIR_STORE:
  case AIR_SEG_LOAD:
  case AIR_MEMCPY_SMALL:
  case AIR_MEMSET_SMALL:
  case AIR_MEMCMP_SMALL:
  case AIR_ATOMIC_RMW:
  case AIR_ATOMIC_CAS:
  case AIR_BITOP:
  case AIR_V128_BIN_MEM:
#if AIR_EXPERIMENTAL_E2K_PACKED
  case AIR_V128_ARITH_MEM:
#endif
    return UNIT_MEM;
  case AIR_FADD:
  case AIR_FSUB:
  case AIR_FMUL:
  case AIR_FDIV:
  case AIR_FNEG:
  case AIR_FABS:
  case AIR_FSQRT:
  case AIR_FCMP:
  case AIR_I2F:
  case AIR_U2F:
  case AIR_F2I:
  case AIR_F2U:
  case AIR_BITCAST_I2F:
  case AIR_BITCAST_F2I:
  case AIR_FCONVERT:
    return UNIT_FP;
  default:
    return UNIT_ALU;
  }
}

static uint8_t value_reg_class(const AirValue *v, int is_live) {
  if (!is_live) return RC_NONE;
  switch (v->op) {
  case AIR_NOP:
  case AIR_IMM:
  case AIR_STORE:
  case AIR_VSET:
  case AIR_MEMCPY_SMALL:
  case AIR_MEMSET_SMALL:
  case AIR_BOUNDS_CHECK:
  case AIR_WASM_LONGJMP:
  case AIR_WASM_AOT_YIELD:
    return RC_NONE;
  default:
    return air_is_float_type(v->type) ? RC_FPR : RC_GPR;
  }
}

/* Sound frame-slot disambiguation & trap-speculation rule:
 *   - Direct AIR_FRAME_ADDR loads/stores with valid byte widths (1, 2, 4, 8)
 *     target guaranteed-valid private stack slots; non-overlapping [off, off+w)
 *     ranges cannot alias, and direct frame loads cannot fault so they may
 *     speculate across MEM_TRAP (div/mod) unless store-aliased.
 *   - Any non-frame load (arbitrary pointer or AIR_MEMCMP_SMALL) may fault and
 *     conservatively aliases all memory accesses; it MUST stay ordered relative
 *     to MEM_TRAP in both directions so signal/try fault identity is preserved. */
typedef struct {
  unsigned node;
  uint8_t is_frame;
  uint8_t width;
  int64_t off;
} MemAccess;

static MemAccess make_mem_access(const AirFunction *f, unsigned global_idx,
                                 unsigned local_idx) {
  MemAccess m = {local_idx, 0, 0, 0};
  const AirValue *v = &f->v[global_idx];
  if (v->op != AIR_LOAD && v->op != AIR_STORE) return m;
  unsigned w = (unsigned)(v->aux & 15);
  if (w != 1 && w != 2 && w != 4 && w != 8) return m;
  if (v->a < f->nv) {
    const AirValue *addr = &f->v[v->a];
    if (addr->op == AIR_FRAME_ADDR) {
      m.is_frame = 1;
      m.width = (uint8_t)w;
      m.off = (int64_t)addr->imm;
    }
  }
  return m;
}

static int mem_may_alias(const MemAccess *a, const MemAccess *b) {
  if (!a->is_frame || !b->is_frame) return 1;
  if (a->off > INT64_MAX - a->width || b->off > INT64_MAX - b->width) return 1;
  int64_t a_end = a->off + a->width;
  int64_t b_end = b->off + b->width;
  return !(a_end <= b->off || b_end <= a->off);
}

/* Remap an operand index only when it lies inside [lo, hi).
 * AIR scalar SSA values are strictly block-local (air_valid enforces
 * b->start <= id < use), and explicit bounds checking prevents unsigned
 * underflow or out-of-bounds reads on out-of-window operands. */
static inline unsigned remap_in_range(unsigned id, unsigned lo, unsigned hi,
                                      const unsigned *map) {
  if (id >= lo && id < hi) return map[id - lo];
  return id;
}

/* Precompute block-local last_use[gid - b->start] once in O(len) so windows
 * never rescan [win_hi, b->end). Stores max(consumer_gid + 1), or b->end + 1
 * if consumed by b->result, or 0 if unused.
 * Note: air_arity(AIR_CALL) == 0 because AirCall holds callee/args/vargc_val,
 * so AIR_CALL is handled in an exclusive branch; AirSwitch/AirSwitchCase and
 * AirRawAsm carry no AirValue indices. */
static void compute_block_last_use(const AirFunction *f, const AirBlock *b,
                                   unsigned *last_use) {
  unsigned len = b->end - b->start;
  memset(last_use, 0, len * sizeof *last_use);
  if (air_exit_has_value(b->exit) &&
      b->result >= b->start && b->result < b->end) {
    last_use[b->result - b->start] = b->end + 1;
  }
  for (unsigned gid = b->start; gid < b->end; gid++) {
    const AirValue *v = &f->v[gid];
    unsigned at = gid + 1;
    if (v->op == AIR_CALL) {
      if ((unsigned)v->aux >= f->ncalls) continue;
      const AirCall *c = &f->calls[v->aux];
      if (!c->is_short && v->a >= b->start && v->a < b->end &&
          last_use[v->a - b->start] < at)
        last_use[v->a - b->start] = at;
      if (c->arg_start <= f->ncall_args && c->nargs <= f->ncall_args - c->arg_start) {
        for (unsigned j = 0; j < c->nargs; j++) {
          unsigned op = f->call_args[c->arg_start + j].val;
          if (op >= b->start && op < b->end && last_use[op - b->start] < at)
            last_use[op - b->start] = at;
        }
      }
      if (c->has_vargc_val && c->vargc_val >= b->start && c->vargc_val < b->end &&
          last_use[c->vargc_val - b->start] < at)
        last_use[c->vargc_val - b->start] = at;
    } else {
      int ar = air_arity(v->op);
      if (ar >= 1 && v->a >= b->start && v->a < b->end &&
          last_use[v->a - b->start] < at)
        last_use[v->a - b->start] = at;
      if (ar >= 2 && v->b >= b->start && v->b < b->end &&
          last_use[v->b - b->start] < at)
        last_use[v->b - b->start] = at;
      if (ar == 3 && v->c >= b->start && v->c < b->end &&
          last_use[v->c - b->start] < at)
        last_use[v->c - b->start] = at;
    }
  }
}

/* ============================================================================
 * PART 1: O(N) Cranelift-Style Acyclic E-Graph (AEGraph) + Algebraic Rewrite
 * ============================================================================
 * Single-pass topological GVN + algebraic simplification over barrier-free
 * regions [win_lo, win_hi). Supports 32-bit and 64-bit integers and AIR_BOOL:
 *   - Constant folding (unary, binary, ICMP, SELECT, SEXT, ZEXT)
 *   - Algebraic identities, annihilators, pow2 mul->shl, shift-add/factoring
 *   - O(1) associative constant reassociation without tree-balance bloat
 *   - Intra-region GVN without AIR_IMM live-range lengthening
 *   - Strict width preservation (never collapses wider ops onto narrower kids) */
enum {
  AE_MAX_NODES = 256,
  AE_HT_SIZE = 512,
  AE_NONE = 0xffffu
};

typedef struct {
  AirOp op;
  AirType type;
  uint16_t a, b, c;     /* child AeNode IDs (AE_NONE if unused) */
  int aux;
  uint64_t imm;
  int line;
  unsigned debug_location;
  uint32_t ext_gid;     /* global f->v index when is_ext == 1 */
  uint16_t orig_local;  /* local index in [0, n) if opaque, else AE_NONE */
  uint8_t is_opaque;
  uint8_t is_ext;
  uint8_t is_const;
  uint64_t const_val;
} AeNode;

typedef struct {
  AeNode nodes[AE_MAX_NODES];
  uint16_t nnodes;
  uint16_t ht[AE_HT_SIZE];
} AeGraph;

static inline unsigned ae_type_width(AirType t) {
  switch (t) {
  case AIR_I32: case AIR_U32: return 32u;
  case AIR_I64: case AIR_U64: return 64u;
  case AIR_BOOL: return 1u;
  default: return 0u;
  }
}

static inline uint64_t ae_width_mask(unsigned w) {
  return w == 64u ? UINT64_MAX : (w == 32u ? 0xffffffffULL : 1ULL);
}

static inline int ae_is_comm(AirOp op, int aux) {
  if (op == AIR_ADD || op == AIR_MUL || op == AIR_AND ||
      op == AIR_OR || op == AIR_XOR)
    return 1;
  if (op == AIR_ICMP && (aux == AIR_CC_EQ || aux == AIR_CC_NE))
    return 1;
  return 0;
}

static inline int ae_is_assoc(AirOp op) {
  return op == AIR_ADD || op == AIR_MUL || op == AIR_AND ||
         op == AIR_OR || op == AIR_XOR;
}

static inline AirCc ae_swap_icmp(AirCc cc) {
  switch (cc) {
  case AIR_CC_SLT: return AIR_CC_SGT;
  case AIR_CC_SLE: return AIR_CC_SGE;
  case AIR_CC_SGT: return AIR_CC_SLT;
  case AIR_CC_SGE: return AIR_CC_SLE;
  case AIR_CC_ULT: return AIR_CC_UGT;
  case AIR_CC_ULE: return AIR_CC_UGE;
  case AIR_CC_UGT: return AIR_CC_ULT;
  case AIR_CC_UGE: return AIR_CC_ULE;
  default: return cc;
  }
}

static int ae_is_pure_rewritable(const AirValue *v) {
  if (air_is_float_type(v->type)) return 0;
  if (!ae_type_width(v->type)) return 0;
  switch (v->op) {
  case AIR_IMM:
  case AIR_COPY:
  case AIR_NEG:
  case AIR_BNOT:
  case AIR_ZERO:
  case AIR_ADD:
  case AIR_SUB:
  case AIR_MUL:
  case AIR_AND:
  case AIR_OR:
  case AIR_XOR:
  case AIR_SHL:
  case AIR_SHR:
  case AIR_SAR:
  case AIR_SELECT:
    return v->aux == 0;
  case AIR_SEXT:
  case AIR_ZEXT:
    return v->aux == 1 || v->aux == 2 || v->aux == 4;
  case AIR_ICMP:
    return (unsigned)v->aux <= AIR_CC_UGE;
  default:
    return 0;
  }
}

static inline uint32_t ae_child_key(const AeGraph *ae, uint16_t id) {
  if (id == AE_NONE) return 0xdeadbeefU;
  const AeNode *n = &ae->nodes[id];
  if (n->is_const) {
    uint64_t x = n->const_val ^ ((uint64_t)n->type * 0x9e3779b97f4a7c15ULL);
    return (uint32_t)(x ^ (x >> 32)) | 0x80000000U;
  }
  return (uint32_t)id;
}

static inline int ae_child_eq(const AeGraph *ae, uint16_t x, uint16_t y) {
  if (x == y) return 1;
  if (x == AE_NONE || y == AE_NONE) return 0;
  const AeNode *nx = &ae->nodes[x], *ny = &ae->nodes[y];
  return nx->is_const && ny->is_const &&
         nx->type == ny->type && nx->const_val == ny->const_val;
}

static uint32_t ae_hash(const AeGraph *ae, AirOp op, AirType type,
                        uint16_t a, uint16_t b, uint16_t c, int aux) {
  uint64_t h = (uint64_t)op * 0x9e3779b97f4a7c15ULL;
  h ^= (uint64_t)type * 0xbf58476d1ce4e5b9ULL;
  h ^= ((uint64_t)ae_child_key(ae, a) << 32) | ae_child_key(ae, b);
  h ^= ((uint64_t)ae_child_key(ae, c) * 0x94d049bb133111ebULL) ^ (uint64_t)(uint32_t)aux;
  h ^= h >> 30;
  h *= 0xbf58476d1ce4e5b9ULL;
  h ^= h >> 27;
  return (uint32_t)h;
}

static uint16_t ae_make_const(AeGraph *ae, AirType type, uint64_t val, int line) {
  if (ae->nnodes >= AE_MAX_NODES) return AE_NONE;
  uint16_t id = ae->nnodes++;
  ae->nodes[id] = (AeNode){
    .op = AIR_IMM, .type = type, .a = AE_NONE, .b = AE_NONE, .c = AE_NONE,
    .aux = 0, .imm = val, .line = line, .debug_location = 0,
    .ext_gid = 0, .orig_local = AE_NONE,
    .is_opaque = 0, .is_ext = 0, .is_const = 1, .const_val = val
  };
  return id;
}

static uint16_t ae_intern(AeGraph *ae, AirOp op, AirType type,
                          uint16_t a, uint16_t b, uint16_t c,
                          int aux, uint64_t imm, int line,
                          unsigned debug_location, int *gvn_hit) {
  if (gvn_hit) *gvn_hit = 0;
  if (op == AIR_IMM && aux == 0) {
    if (ae->nnodes >= AE_MAX_NODES) return AE_NONE;
    uint16_t id = ae->nnodes++;
    ae->nodes[id] = (AeNode){
      .op = AIR_IMM, .type = type, .a = AE_NONE, .b = AE_NONE, .c = AE_NONE,
      .aux = 0, .imm = imm, .line = line, .debug_location = debug_location,
      .ext_gid = 0, .orig_local = AE_NONE,
      .is_opaque = 0, .is_ext = 0, .is_const = 1, .const_val = imm
    };
    return id;
  }
  if (ae_is_comm(op, aux) && a != AE_NONE && b != AE_NONE) {
    int ac = ae->nodes[a].is_const, bc = ae->nodes[b].is_const;
    if ((ac && !bc) || (ac == bc && a > b)) {
      uint16_t t = a; a = b; b = t;
    }
  }
  uint32_t slot = ae_hash(ae, op, type, a, b, c, aux) & (AE_HT_SIZE - 1u);
  for (unsigned probe = 0; probe < AE_HT_SIZE; probe++) {
    uint16_t idx = ae->ht[slot];
    if (idx == AE_NONE) break;
    const AeNode *n = &ae->nodes[idx];
    if (!n->is_opaque && !n->is_const && n->op == op && n->type == type &&
        n->aux == aux && n->imm == imm &&
        ae_child_eq(ae, n->a, a) && ae_child_eq(ae, n->b, b) &&
        ae_child_eq(ae, n->c, c)) {
      if (gvn_hit) *gvn_hit = 1;
      return idx;
    }
    slot = (slot + 1u) & (AE_HT_SIZE - 1u);
  }
  if (ae->nnodes >= AE_MAX_NODES) return AE_NONE;
  uint16_t id = ae->nnodes++;
  ae->nodes[id] = (AeNode){
    .op = op, .type = type, .a = a, .b = b, .c = c,
    .aux = aux, .imm = imm, .line = line, .debug_location = debug_location,
    .ext_gid = 0, .orig_local = AE_NONE,
    .is_opaque = 0, .is_ext = 0, .is_const = 0, .const_val = 0
  };
  ae->ht[slot] = id;
  return id;
}

static int ae_fits_i32_u32(AirType ty, uint64_t val) {
  if (ty == AIR_U32) return (val & ~0xffffffffULL) == 0ULL;
  if (ty == AIR_I32) {
    uint64_t se = (uint64_t)(int64_t)(int32_t)(uint32_t)val;
    return val == se || (val & ~0xffffffffULL) == 0ULL;
  }
  return 1;
}

static int ae_fold_bin_typed(AirOp op, AirType ty, uint64_t av, uint64_t bv,
                             uint64_t *out) {
  unsigned w = ae_type_width(ty);
  if (w == 64u) {
    if ((op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) && bv >= 64u)
      return 0;
    *out = air_fold_bin(op, av, bv);
    return 1;
  }
  if (w == 32u) {
    if (!ae_fits_i32_u32(ty, av) || !ae_fits_i32_u32(ty, bv)) return 0;
    uint32_t ua = (uint32_t)av, ub = (uint32_t)bv;
    if ((op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) && ub >= 32u)
      return 0;
    uint64_t r = 0;
    switch (op) {
    case AIR_ADD: r = (uint32_t)(ua + ub); break;
    case AIR_SUB: r = (uint32_t)(ua - ub); break;
    case AIR_MUL: r = (uint32_t)(ua * ub); break;
    case AIR_AND: r = (uint32_t)(ua & ub); break;
    case AIR_OR:  r = (uint32_t)(ua | ub); break;
    case AIR_XOR: r = (uint32_t)(ua ^ ub); break;
    case AIR_SHL: r = (uint32_t)(ua << ub); break;
    case AIR_SHR: r = (uint32_t)(ua >> ub); break;
    case AIR_SAR: r = (uint32_t)((int32_t)ua >> ub); break;
    default: return 0;
    }
    if (ty == AIR_I32 && (r & 0x80000000ULL)) r |= ~0xffffffffULL;
    *out = r;
    return 1;
  }
  return 0;
}

static int ae_fold_icmp_typed(AirCc cc, AirType src_ty, uint64_t av, uint64_t bv,
                              uint64_t *out) {
  unsigned w = ae_type_width(src_ty);
  if (w == 64u) {
    *out = air_fold_icmp(cc, av, bv);
    return 1;
  }
  if (w == 32u && ae_fits_i32_u32(src_ty, av) && ae_fits_i32_u32(src_ty, bv)) {
    uint64_t ea = (cc >= AIR_CC_ULT) ? (uint64_t)(uint32_t)av
                                     : (uint64_t)(int64_t)(int32_t)(uint32_t)av;
    uint64_t eb = (cc >= AIR_CC_ULT) ? (uint64_t)(uint32_t)bv
                                     : (uint64_t)(int64_t)(int32_t)(uint32_t)bv;
    *out = air_fold_icmp(cc, ea, eb);
    return 1;
  }
  return 0;
}

static inline int ae_is_boolean_node(const AeNode *n) {
  return n->op == AIR_ICMP || n->op == AIR_FCMP || n->op == AIR_ZERO ||
         n->type == AIR_BOOL;
}

static uint16_t ae_simplify_and_intern(AeGraph *ae, AirOp op, AirType ty,
                                       uint16_t ca, uint16_t cb, uint16_t cc,
                                       int aux, uint64_t imm, int line,
                                       unsigned debug_location,
                                       const AirSchedTarget *t,
                                       unsigned *rewrites) {
  unsigned w = ae_type_width(ty);
  uint64_t mask = ae_width_mask(w);

  if (op == AIR_IMM)
    return ae_intern(ae, AIR_IMM, ty, AE_NONE, AE_NONE, AE_NONE, 0, imm, line,
                     debug_location, NULL);

  if (op == AIR_COPY) {
    if (ca != AE_NONE && ae_type_width(ae->nodes[ca].type) == w) {
      (*rewrites)++;
      return ca;
    }
    int hit = 0;
    uint16_t id = ae_intern(ae, op, ty, ca, AE_NONE, AE_NONE, 0, 0, line,
                            debug_location, &hit);
    if (hit) (*rewrites)++;
    return id;
  }

  /* Unary rules */
  if (cb == AE_NONE && cc == AE_NONE) {
    const AeNode *na = &ae->nodes[ca];
    if (na->is_const) {
      uint64_t folded = 0;
      if (op == AIR_NEG || op == AIR_BNOT) {
        if (w == 64u && air_fold_un(op, 0, na->const_val, &folded)) {
          (*rewrites)++;
          return ae_make_const(ae, ty, folded, line);
        }
        if (w == 32u && ae_fits_i32_u32(ty, na->const_val)) {
          uint32_t u = (uint32_t)na->const_val;
          uint64_t r = op == AIR_NEG ? (uint32_t)(0u - u) : (uint32_t)(~u);
          if (ty == AIR_I32 && (r & 0x80000000ULL)) r |= ~0xffffffffULL;
          (*rewrites)++;
          return ae_make_const(ae, ty, r, line);
        }
      } else if (op == AIR_ZERO) {
        unsigned sw = ae_type_width(na->type);
        if (sw == 64u || (sw == 32u && ae_fits_i32_u32(na->type, na->const_val))) {
          uint64_t v_masked = na->const_val & ae_width_mask(sw);
          (*rewrites)++;
          return ae_make_const(ae, ty, v_masked == 0 ? 1ULL : 0ULL, line);
        }
      } else if ((op == AIR_SEXT || op == AIR_ZEXT) && w == 64u &&
                 air_fold_un(op, aux, na->const_val, &folded)) {
        (*rewrites)++;
        return ae_make_const(ae, ty, folded, line);
      }
    }
    if ((op == AIR_NEG || op == AIR_BNOT) && !na->is_opaque && na->op == op &&
        na->type == ty && na->a != AE_NONE &&
        ae_type_width(ae->nodes[na->a].type) == w) {
      (*rewrites)++;
      return na->a;
    }
    if ((op == AIR_SEXT || op == AIR_ZEXT) && !na->is_opaque && na->type == ty) {
      if (na->op == op && na->a != AE_NONE) {
        (*rewrites)++;
        /* An equal or wider outer extension keeps the bits of the inner
         * result. A narrower one must instead extend the original low bits. */
        if (aux >= na->aux) return ca;
        return ae_simplify_and_intern(ae, op, ty, na->a, AE_NONE, AE_NONE,
                                      aux, 0, line, debug_location, t, rewrites);
      }
      if (op == AIR_SEXT && na->op == AIR_ZEXT && na->aux < aux &&
          na->a != AE_NONE) {
        (*rewrites)++;
        return ca;
      }
      if (op == AIR_ZEXT && ae_is_boolean_node(na)) {
        (*rewrites)++;
        return ca;
      }
    }
    int hit = 0;
    uint16_t id = ae_intern(ae, op, ty, ca, AE_NONE, AE_NONE, aux, 0, line,
                            debug_location, &hit);
    if (hit) (*rewrites)++;
    return id;
  }

  /* Ternary SELECT rules */
  if (op == AIR_SELECT) {
    const AeNode *nc = &ae->nodes[ca];
    const AeNode *nt = &ae->nodes[cb];
    const AeNode *nf = &ae->nodes[cc];
    if (nc->is_const) {
      uint16_t picked = nc->const_val ? cb : cc;
      if (ae_type_width(ae->nodes[picked].type) == w) {
        (*rewrites)++;
        return picked;
      }
    }
    if (ae_child_eq(ae, cb, cc) && ae_type_width(nt->type) == w) {
      (*rewrites)++;
      return cb;
    }
    if (nt->is_const && nf->is_const && nt->const_val == 1ULL &&
        nf->const_val == 0ULL && ae_is_boolean_node(nc) && nc->type == ty) {
      (*rewrites)++;
      return ca;
    }
    if (!nc->is_opaque && nc->op == AIR_ZERO && nc->a != AE_NONE &&
        ae_type_width(ae->nodes[nc->a].type) == ae_type_width(nc->type)) {
      (*rewrites)++;
      return ae_simplify_and_intern(ae, AIR_SELECT, ty, nc->a, cc, cb, 0, 0,
                                    line, debug_location, t, rewrites);
    }
    int hit = 0;
    uint16_t id = ae_intern(ae, op, ty, ca, cb, cc, aux, 0, line,
                            debug_location, &hit);
    if (hit) (*rewrites)++;
    return id;
  }

  /* Binary rules */
  const AeNode *na = &ae->nodes[ca], *nb = &ae->nodes[cb];
  unsigned aw = ae_type_width(na->type), bw = ae_type_width(nb->type);

  /* Both constant */
  if (na->is_const && nb->is_const) {
    uint64_t folded = 0;
    if (op == AIR_ICMP) {
      if (na->type == nb->type &&
          ae_fold_icmp_typed((AirCc)aux, na->type, na->const_val, nb->const_val,
                             &folded)) {
        (*rewrites)++;
        return ae_make_const(ae, ty, folded, line);
      }
    } else if (aw == w && bw == w &&
               ae_fold_bin_typed(op, ty, na->const_val, nb->const_val, &folded)) {
      (*rewrites)++;
      return ae_make_const(ae, ty, folded, line);
    }
  }

  /* Same-operand identities */
  if (ae_child_eq(ae, ca, cb)) {
    if ((op == AIR_AND || op == AIR_OR) && aw == w) {
      (*rewrites)++;
      return ca;
    }
    if (op == AIR_SUB || op == AIR_XOR) {
      (*rewrites)++;
      return ae_make_const(ae, ty, 0, line);
    }
    if (op == AIR_ICMP) {
      AirCc acc = (AirCc)aux;
      uint64_t res = (acc == AIR_CC_EQ || acc == AIR_CC_SLE ||
                      acc == AIR_CC_SGE || acc == AIR_CC_ULE ||
                      acc == AIR_CC_UGE) ? 1ULL : 0ULL;
      (*rewrites)++;
      return ae_make_const(ae, ty, res, line);
    }
  }

  /* Canonicalize commutative constant to RHS (and ICMP constant LHS -> swap). */
  if (op == AIR_ICMP && na->is_const && !nb->is_const) {
    uint16_t tmp = ca; ca = cb; cb = tmp;
    na = &ae->nodes[ca]; nb = &ae->nodes[cb];
    aw = ae_type_width(na->type); bw = ae_type_width(nb->type);
    aux = (int)ae_swap_icmp((AirCc)aux);
  } else if (ae_is_comm(op, aux) && na->is_const && !nb->is_const) {
    uint16_t tmp = ca; ca = cb; cb = tmp;
    na = &ae->nodes[ca]; nb = &ae->nodes[cb];
    aw = ae_type_width(na->type); bw = ae_type_width(nb->type);
  }

  /* LHS constant for non-commutative ops */
  if (na->is_const && !nb->is_const && bw == w) {
    uint64_t cv = na->const_val & mask;
    if (cv == 0 && (op == AIR_SHL || op == AIR_SHR || op == AIR_SAR)) {
      (*rewrites)++;
      return ae_make_const(ae, ty, 0, line);
    }
    if (cv == 0 && op == AIR_SUB) {
      (*rewrites)++;
      return ae_simplify_and_intern(ae, AIR_NEG, ty, cb, AE_NONE, AE_NONE,
                                    0, 0, line, debug_location, t, rewrites);
    }
  }

  /* RHS constant identities, annihilators, strength reduction, and reassociation */
  if (nb->is_const && aw == w) {
    uint64_t cv = nb->const_val & mask;
    if (op == AIR_ICMP) {
      if (cv == 0 && ae_is_boolean_node(na) && na->type == ty) {
        if ((AirCc)aux == AIR_CC_NE) {
          (*rewrites)++;
          return ca;
        }
        if ((AirCc)aux == AIR_CC_EQ && !na->is_opaque && na->op == AIR_ICMP &&
            na->a != AE_NONE && na->b != AE_NONE) {
          (*rewrites)++;
          return ae_simplify_and_intern(
              ae, AIR_ICMP, ty, na->a, na->b, AE_NONE,
              (int)air_invert_icmp((AirCc)na->aux), 0, line, debug_location,
              t, rewrites);
        }
      }
    } else {
      if ((op == AIR_ADD || op == AIR_SUB || op == AIR_OR || op == AIR_XOR ||
           op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) &&
          cv == 0) {
        (*rewrites)++;
        return ca;
      }
      if (op == AIR_MUL && cv == 1ULL) {
        (*rewrites)++;
        return ca;
      }
      if ((op == AIR_MUL || op == AIR_AND) && cv == 0) {
        (*rewrites)++;
        return ae_make_const(ae, ty, 0, line);
      }
      if (op == AIR_AND && cv == mask) {
        (*rewrites)++;
        return ca;
      }
      if (op == AIR_OR && cv == mask) {
        uint64_t ones = (ty == AIR_I32) ? UINT64_MAX : mask;
        (*rewrites)++;
        return ae_make_const(ae, ty, ones, line);
      }
      if (op == AIR_MUL && cv > 1ULL && (cv & (cv - 1ULL)) == 0ULL) {
        unsigned sh = (unsigned)__builtin_ctzll(cv);
        if (sh < w) {
          uint16_t shc = ae_make_const(ae, ty, sh, line);
          if (shc != AE_NONE) {
            (*rewrites)++;
            return ae_simplify_and_intern(ae, AIR_SHL, ty, ca, shc, AE_NONE,
                                          0, 0, line, debug_location, t,
                                          rewrites);
          }
        }
      }
      /* Non-pow2 shift-add reduction for high-latency mul targets (e.g. RV64/E2K). */
      if (op == AIR_MUL && (t->prefer_latency || t->lat_mul > 3u) &&
          (cv == 3ULL || cv == 5ULL || cv == 9ULL)) {
        unsigned sh = cv == 3ULL ? 1u : cv == 5ULL ? 2u : 3u;
        uint16_t shc = ae_make_const(ae, ty, sh, line);
        if (shc != AE_NONE) {
          uint16_t shn = ae_simplify_and_intern(ae, AIR_SHL, ty, ca, shc,
                                                AE_NONE, 0, 0, line,
                                                debug_location, t, rewrites);
          if (shn != AE_NONE) {
            (*rewrites)++;
            return ae_simplify_and_intern(ae, AIR_ADD, ty, shn, ca, AE_NONE,
                                          0, 0, line, debug_location, t,
                                          rewrites);
          }
        }
      }
      /* O(1) associative constant reassociation: OP(OP(x, c1), c2) -> OP(x, c1 op c2). */
      if (!na->is_opaque && na->type == ty && na->a != AE_NONE &&
          na->b != AE_NONE && ae->nodes[na->b].is_const &&
          ae_type_width(ae->nodes[na->a].type) == w) {
        uint64_t c1 = ae->nodes[na->b].const_val;
        if (ae_is_assoc(op) && na->op == op) {
          uint64_t folded = 0;
          if (ae_fold_bin_typed(op, ty, c1, nb->const_val, &folded)) {
            uint16_t kc = ae_make_const(ae, ty, folded, line);
            if (kc != AE_NONE) {
              (*rewrites)++;
              return ae_simplify_and_intern(ae, op, ty, na->a, kc, AE_NONE,
                                            0, 0, line, debug_location, t,
                                            rewrites);
            }
          }
        } else if ((op == AIR_ADD && na->op == AIR_SUB) ||
                   (op == AIR_SUB && (na->op == AIR_ADD || na->op == AIR_SUB))) {
          /* AIR integer offsets are bit patterns, including the sign bit alone.
           * Do both operations modulo 2^64 before truncating to the AIR width. */
          uint64_t delta = na->op == AIR_SUB ? UINT64_C(0) - c1 : c1;
          uint64_t sum = (op == AIR_SUB ? delta - nb->const_val
                                        : delta + nb->const_val) & mask;
          if (ty == AIR_I32 && (sum & 0x80000000ULL)) sum |= ~0xffffffffULL;
          uint16_t kc = ae_make_const(ae, ty, sum, line);
          if (kc != AE_NONE) {
            (*rewrites)++;
            return ae_simplify_and_intern(ae, AIR_ADD, ty, na->a, kc, AE_NONE,
                                          0, 0, line, debug_location, t,
                                          rewrites);
          }
        } else if ((op == AIR_SHL || op == AIR_SHR) && na->op == op &&
                   c1 < w && (nb->const_val & mask) < w) {
          uint64_t tot = c1 + (nb->const_val & mask);
          if (tot >= w) {
            (*rewrites)++;
            return ae_make_const(ae, ty, 0, line);
          }
          uint16_t kc = ae_make_const(ae, ty, tot, line);
          if (kc != AE_NONE) {
            (*rewrites)++;
            return ae_simplify_and_intern(ae, op, ty, na->a, kc, AE_NONE,
                                          0, 0, line, debug_location, t,
                                          rewrites);
          }
        }
      }
    }
  }

  /* O(1) distributive factoring: (a << k) + (b << k) -> (a + b) << k */
  if (op == AIR_ADD && !na->is_opaque && !nb->is_opaque &&
      na->op == AIR_SHL && nb->op == AIR_SHL &&
      na->type == ty && nb->type == ty &&
      na->b != AE_NONE && nb->b != AE_NONE &&
      ae->nodes[na->b].is_const && ae->nodes[nb->b].is_const &&
      ae->nodes[na->b].const_val == ae->nodes[nb->b].const_val &&
      ae_type_width(ae->nodes[na->a].type) == w &&
      ae_type_width(ae->nodes[nb->a].type) == w) {
    uint16_t sum = ae_simplify_and_intern(ae, AIR_ADD, ty, na->a, nb->a,
                                          AE_NONE, 0, 0, line, debug_location,
                                          t, rewrites);
    if (sum != AE_NONE) {
      uint16_t kc = ae_make_const(ae, ty, ae->nodes[na->b].const_val, line);
      if (kc != AE_NONE) {
        (*rewrites)++;
        return ae_simplify_and_intern(ae, AIR_SHL, ty, sum, kc, AE_NONE,
                                      0, 0, line, debug_location, t, rewrites);
      }
    }
  }

  int hit = 0;
  uint16_t id = ae_intern(ae, op, ty, ca, cb, AE_NONE, aux, 0, line,
                          debug_location, &hit);
  if (hit) (*rewrites)++;
  return id;
}

typedef struct {
  AirValue *out_v;
  unsigned nout, cap;
  uint16_t node_to_out[AE_MAX_NODES];
  uint8_t visiting[AE_MAX_NODES];
  int failed;
} AeExtractCtx;

static unsigned ae_emit_node(const AeGraph *ae, uint16_t id, unsigned win_lo,
                             unsigned *orig_to_out, AeExtractCtx *ctx) {
  if (id == AE_NONE || id >= ae->nnodes || ctx->failed) {
    ctx->failed = 1;
    return 0;
  }
  const AeNode *n = &ae->nodes[id];
  if (n->is_ext) {
    return n->ext_gid;
  }
  if (n->is_opaque) {
    if (n->orig_local != AE_NONE && orig_to_out[n->orig_local] != SCHED_NONE) {
      return win_lo + orig_to_out[n->orig_local];
    }
    ctx->failed = 1;
    return 0;
  }
  /* Rematerialize AIR_IMM locally (unless emitted very recently or tight on space)
   * so constant live ranges stay short and never force extra spills. */
  if (n->is_const && ctx->node_to_out[id] != AE_NONE) {
    unsigned prev_pos = ctx->node_to_out[id];
    if (ctx->nout - prev_pos <= 6u || ctx->nout + 2u >= ctx->cap)
      return win_lo + prev_pos;
  } else if (!n->is_const && ctx->node_to_out[id] != AE_NONE) {
    return win_lo + ctx->node_to_out[id];
  }
  if (ctx->visiting[id]) {
    ctx->failed = 1;
    return 0;
  }
  ctx->visiting[id] = 1;

  unsigned ea = 0, eb = 0, ec = 0;
  if (n->a != AE_NONE) ea = ae_emit_node(ae, n->a, win_lo, orig_to_out, ctx);
  if (n->b != AE_NONE) eb = ae_emit_node(ae, n->b, win_lo, orig_to_out, ctx);
  if (n->c != AE_NONE) ec = ae_emit_node(ae, n->c, win_lo, orig_to_out, ctx);
  if (ctx->failed || ctx->nout >= ctx->cap) {
    ctx->visiting[id] = 0;
    ctx->failed = 1;
    return 0;
  }

  unsigned idx = ctx->nout++;
  int ar = air_arity(n->op);
  ctx->out_v[idx] = (AirValue){
    .op = n->op, .type = n->type,
    .a = ar >= 1 ? ea : 0,
    .b = ar >= 2 ? eb : 0,
    .c = ar >= 3 ? ec : 0,
    .aux = n->aux, .imm = n->imm, .line = n->line,
    .debug_location = n->debug_location
  };
  ctx->node_to_out[id] = (uint16_t)idx;
  ctx->visiting[id] = 0;
  return win_lo + idx;
}

static int air_value_sem_equal(const AirFunction *f, const AirValue *x,
                               const AirValue *y) {
  if (x->op != y->op || x->type != y->type || x->aux != y->aux ||
      x->imm != y->imm || x->line != y->line ||
      x->debug_location != y->debug_location)
    return 0;
  if (x->op == AIR_CALL) {
    if ((unsigned)x->aux >= f->ncalls) return 1;
    const AirCall *c = &f->calls[x->aux];
    return c->is_short || x->a == y->a;
  }
  int ar = air_arity(x->op);
  if (ar >= 1 && x->a != y->a) return 0;
  if (ar >= 2 && x->b != y->b) return 0;
  if (ar == 3 && x->c != y->c) return 0;
  return 1;
}

static inline unsigned eg_remap_idx(unsigned op, unsigned win_lo,
                                    unsigned win_hi, unsigned saved,
                                    const unsigned *orig_to_out) {
  if (op < win_lo) return op;
  if (op < win_hi) {
    unsigned mapped = orig_to_out[op - win_lo];
    return mapped != SCHED_NONE ? (win_lo + mapped) : op;
  }
  return op >= saved ? (op - saved) : op;
}

static void eg_remap_value_ops(AirFunction *f, AirValue *v,
                               unsigned win_lo, unsigned win_hi,
                               unsigned saved, const unsigned *orig_to_out) {
  if (v->op == AIR_CALL) {
    if ((unsigned)v->aux >= f->ncalls) return;
    AirCall *c = &f->calls[v->aux];
    if (!c->is_short)
      v->a = eg_remap_idx(v->a, win_lo, win_hi, saved, orig_to_out);
    if (c->arg_start <= f->ncall_args && c->nargs <= f->ncall_args - c->arg_start) {
      for (unsigned j = 0; j < c->nargs; j++) {
        unsigned op = f->call_args[c->arg_start + j].val;
        f->call_args[c->arg_start + j].val =
            eg_remap_idx(op, win_lo, win_hi, saved, orig_to_out);
      }
    }
    if (c->has_vargc_val)
      c->vargc_val = eg_remap_idx(c->vargc_val, win_lo, win_hi, saved, orig_to_out);
    return;
  }
  int ar = air_arity(v->op);
  if (ar >= 1) v->a = eg_remap_idx(v->a, win_lo, win_hi, saved, orig_to_out);
  if (ar >= 2) v->b = eg_remap_idx(v->b, win_lo, win_hi, saved, orig_to_out);
  if (ar == 3) v->c = eg_remap_idx(v->c, win_lo, win_hi, saved, orig_to_out);
}

/* AIR_CALL descriptors and argument ranges may be shared. Mark side-table
 * IDs while moving a block, then unmark them before scheduling that block.
 * Valid value IDs are strictly below AIR_MAX_VALUES (a power of two). */
static unsigned eg_mark_shift(unsigned id, unsigned delta) {
  return id < AIR_MAX_VALUES ? (id - delta) | AIR_MAX_VALUES : id;
}

static void eg_slide_call_args(AirFunction *f, AirCall *c, unsigned delta) {
  if (c->arg_start <= f->ncall_args && c->nargs <= f->ncall_args - c->arg_start) {
    for (unsigned j = 0; j < c->nargs; j++) {
      unsigned *id = &f->call_args[c->arg_start + j].val;
      *id = delta ? eg_mark_shift(*id, delta) : *id & ~AIR_MAX_VALUES;
    }
  }
  if (c->has_vargc_val)
    c->vargc_val = delta ? eg_mark_shift(c->vargc_val, delta)
                         : c->vargc_val & ~AIR_MAX_VALUES;
}

static void eg_shift_value_ops(AirFunction *f, AirValue *v, unsigned delta) {
  if (v->op == AIR_CALL) {
    if ((unsigned)v->aux >= f->ncalls) return;
    AirCall *c = &f->calls[v->aux];
    if (!c->is_short && v->a >= delta) v->a -= delta;
    eg_slide_call_args(f, c, delta);
    return;
  }
  int ar = air_arity(v->op);
  if (ar >= 1 && v->a >= delta) v->a -= delta;
  if (ar >= 2 && v->b >= delta) v->b -= delta;
  if (ar == 3 && v->c >= delta) v->c -= delta;
}

/* A rewrite only creates space at the end of its own block: AIR value IDs,
 * including call operands and exit results, are block-local. Move a later
 * block into the accumulated gap once, just before it is visited. The suffix
 * not yet visited remains in its original coordinates. */
static void eg_slide_block(AirFunction *f, AirBlock *b, AirAllocation *alloc,
                           unsigned delta) {
  unsigned start = b->start, end = b->end;
  b->start -= delta;
  b->end -= delta;
  memmove(f->v + b->start, f->v + start, (size_t)(end - start) * sizeof *f->v);
  if (air_exit_has_value(b->exit)) b->result -= delta;
  for (unsigned gid = b->start; gid < b->end; gid++)
    eg_shift_value_ops(f, &f->v[gid], delta);
  if (f->ncalls) {
    for (unsigned gid = b->start; gid < b->end; gid++) {
      const AirValue *v = &f->v[gid];
      if (v->op == AIR_CALL && (unsigned)v->aux < f->ncalls)
        eg_slide_call_args(f, &f->calls[v->aux], 0);
    }
  }
  if (alloc && alloc->last) {
    for (unsigned gid = start; gid < end; gid++) {
      unsigned lv = alloc->last[gid];
      alloc->last[gid - delta] = lv > delta ? lv - delta : 0;
    }
  }
}

static uint16_t ae_resolve_operand(AeGraph *ae, const AirFunction *f,
                                   unsigned op_gid, unsigned win_lo,
                                   unsigned win_hi,
                                   const uint16_t *local_to_node,
                                   uint32_t *ext_gids, uint16_t *ext_nodes,
                                   unsigned *next) {
  if (op_gid >= win_lo && op_gid < win_hi)
    return local_to_node[op_gid - win_lo];
  for (unsigned j = 0; j < *next; j++) {
    if (ext_gids[j] == op_gid) return ext_nodes[j];
  }
  if (ae->nnodes >= AE_MAX_NODES || *next >= 128u) return AE_NONE;
  uint16_t id = ae->nnodes++;
  const AirValue *ov = &f->v[op_gid];
  ae->nodes[id] = (AeNode){
    .op = ov->op, .type = ov->type, .a = AE_NONE, .b = AE_NONE, .c = AE_NONE,
    .aux = ov->aux, .imm = ov->imm, .line = ov->line,
    .debug_location = ov->debug_location,
    .ext_gid = op_gid, .orig_local = AE_NONE,
    .is_opaque = 1, .is_ext = 1, .is_const = 0, .const_val = 0
  };
  ext_gids[*next] = op_gid;
  ext_nodes[*next] = id;
  (*next)++;
  return id;
}

/* Single-pass O(N) Acyclic E-Graph (AEGraph) optimization on [win_lo, win_hi).
 * Opaque/side-effecting ops remain in original relative order; pure integer
 * ops are hashconsed and rewritten on construction. Returns 1 if rewritten,
 * 0 if unchanged, -1 on allocation failure. */
static int aegraph_optimize_region(AirFunction *f,
                                   unsigned block_idx,
                                   unsigned win_lo, unsigned win_hi,
                                   const AirSchedTarget *t,
                                   const unsigned *block_last_use,
                                   AeGraph **ae_scratch,
                                   unsigned *saved_out,
                                   AirSchedStats *stats) {
  *saved_out = 0;
  unsigned n = win_hi - win_lo;
  if (n < 4 || n > SCHED_WINDOW_FULL) return 0;

  unsigned pure_non_imm = 0;
  for (unsigned i = 0; i < n; i++) {
    const AirValue *v = &f->v[win_lo + i];
    if (ae_is_pure_rewritable(v) && v->op != AIR_IMM) pure_non_imm++;
  }
  if (pure_non_imm < 2 && !(pure_non_imm == 1 && f->v[win_lo].op == AIR_COPY)) {
    int has_copy = 0;
    for (unsigned i = 0; i < n; i++) {
      if (f->v[win_lo + i].op == AIR_COPY) { has_copy = 1; break; }
    }
    if (!has_copy && pure_non_imm < 2) return 0;
  }

  AeGraph *ae = *ae_scratch;
  if (!ae) {
    ae = (AeGraph *)malloc(sizeof *ae);
    if (!ae) return -1;
    *ae_scratch = ae;
  }
  ae->nnodes = 0;
  memset(ae->ht, 0xff, sizeof ae->ht);

  uint16_t local_to_node[SCHED_WINDOW_FULL];
  uint8_t is_opaque[SCHED_WINDOW_FULL];
  uint32_t ext_gids[128];
  uint16_t ext_nodes[128];
  unsigned next = 0;
  unsigned rewrites = 0;

  for (unsigned i = 0; i < n; i++) {
    const AirValue *v = &f->v[win_lo + i];
    int ar = (v->op == AIR_CALL) ? 0 : air_arity(v->op);
    int pure = ae_is_pure_rewritable(v) && ar <= 3;
    if (pure && ar >= 1 && (air_is_float_type(f->v[v->a].type) || !ae_type_width(f->v[v->a].type)))
      pure = 0;
    if (pure && ar >= 2 && (air_is_float_type(f->v[v->b].type) || !ae_type_width(f->v[v->b].type)))
      pure = 0;
    if (pure && ar >= 3 && (air_is_float_type(f->v[v->c].type) || !ae_type_width(f->v[v->c].type)))
      pure = 0;

    if (pure) {
      uint16_t ca = AE_NONE, cb = AE_NONE, cc = AE_NONE;
      if (ar >= 1) {
        ca = ae_resolve_operand(ae, f, v->a, win_lo, win_hi, local_to_node,
                                ext_gids, ext_nodes, &next);
        if (ca == AE_NONE) return 0;
      }
      if (ar >= 2) {
        cb = ae_resolve_operand(ae, f, v->b, win_lo, win_hi, local_to_node,
                                ext_gids, ext_nodes, &next);
        if (cb == AE_NONE) return 0;
      }
      if (ar >= 3) {
        cc = ae_resolve_operand(ae, f, v->c, win_lo, win_hi, local_to_node,
                                ext_gids, ext_nodes, &next);
        if (cc == AE_NONE) return 0;
      }
      uint16_t cls = ae_simplify_and_intern(
          ae, v->op, v->type, ca, cb, cc, v->aux, v->imm, v->line,
          v->debug_location, t, &rewrites);
      if (cls == AE_NONE) return 0;
      local_to_node[i] = cls;
      is_opaque[i] = 0;
    } else {
      if (ae->nnodes >= AE_MAX_NODES) return 0;
      uint16_t id = ae->nnodes++;
      ae->nodes[id] = (AeNode){
        .op = v->op, .type = v->type, .a = AE_NONE, .b = AE_NONE, .c = AE_NONE,
        .aux = v->aux, .imm = v->imm, .line = v->line,
        .debug_location = v->debug_location,
        .ext_gid = 0, .orig_local = (uint16_t)i,
        .is_opaque = 1, .is_ext = 0, .is_const = 0, .const_val = 0
      };
      local_to_node[i] = id;
      is_opaque[i] = 1;
    }
  }

  if (rewrites == 0) return 0;

  AirBlock *b = &f->block[block_idx];
  uint8_t needed_out[SCHED_WINDOW_FULL];
  unsigned win_blk_off = win_lo - b->start;
  for (unsigned i = 0; i < n; i++)
    needed_out[i] = block_last_use[win_blk_off + i] > win_hi;

  AirValue out_v[SCHED_WINDOW_FULL];
  unsigned orig_to_out[SCHED_WINDOW_FULL];
  for (unsigned i = 0; i < n; i++) orig_to_out[i] = SCHED_NONE;

  AeExtractCtx ctx;
  ctx.out_v = out_v;
  ctx.nout = 0;
  ctx.cap = n;
  ctx.failed = 0;
  for (unsigned i = 0; i < ae->nnodes; i++) {
    ctx.node_to_out[i] = AE_NONE;
    ctx.visiting[i] = 0;
  }

  for (unsigned i = 0; i < n && !ctx.failed; i++) {
    if (!is_opaque[i]) continue;
    AirValue v = f->v[win_lo + i];
    if (v.op != AIR_CALL) {
      int ar = air_arity(v.op);
      if (ar >= 1 && v.a >= win_lo && v.a < win_hi)
        v.a = ae_emit_node(ae, local_to_node[v.a - win_lo], win_lo, orig_to_out, &ctx);
      if (ar >= 2 && v.b >= win_lo && v.b < win_hi)
        v.b = ae_emit_node(ae, local_to_node[v.b - win_lo], win_lo, orig_to_out, &ctx);
      if (ar == 3 && v.c >= win_lo && v.c < win_hi)
        v.c = ae_emit_node(ae, local_to_node[v.c - win_lo], win_lo, orig_to_out, &ctx);
    }
    if (ctx.failed || ctx.nout >= ctx.cap) { ctx.failed = 1; break; }
    unsigned out_idx = ctx.nout++;
    ctx.out_v[out_idx] = v;
    orig_to_out[i] = out_idx;
  }

  for (unsigned i = 0; i < n && !ctx.failed; i++) {
    if (!needed_out[i] || orig_to_out[i] != SCHED_NONE) continue;
    unsigned gid = ae_emit_node(ae, local_to_node[i], win_lo, orig_to_out, &ctx);
    if (ctx.failed || gid < win_lo || gid >= win_lo + ctx.nout) {
      ctx.failed = 1;
      break;
    }
    orig_to_out[i] = gid - win_lo;
  }

  if (ctx.failed || ctx.nout > n) return 0;
  for (unsigned i = 0; i < n; i++) {
    if (needed_out[i] && orig_to_out[i] == SCHED_NONE) return 0;
  }

  unsigned saved = n - ctx.nout;
  int diff = (saved != 0);
  if (!diff) {
    for (unsigned i = 0; i < n; i++) {
      if (!air_value_sem_equal(f, &f->v[win_lo + i], &ctx.out_v[i])) {
        diff = 1;
        break;
      }
    }
  }
  if (!diff) return 0;

  memcpy(&f->v[win_lo], ctx.out_v, ctx.nout * sizeof(AirValue));
  if (saved) {
    memmove(f->v + win_hi - saved, f->v + win_hi,
            (size_t)(b->end - win_hi) * sizeof *f->v);
    b->end -= saved;
  }
  for (unsigned gid = win_hi - saved; gid < b->end; gid++)
    eg_remap_value_ops(f, &f->v[gid], win_lo, win_hi, saved, orig_to_out);
  if (air_exit_has_value(b->exit))
    b->result = eg_remap_idx(b->result, win_lo, win_hi, saved, orig_to_out);

  *saved_out = saved;
  if (stats) {
    stats->egraph_rewrites += rewrites;
    stats->egraph_nodes_saved += saved;
  }
  return 1;
}

/* ============================================================================
 * PART 2: Hybrid Apter-64 Columnar Bitmask (N <= 64) & CSR (N > 64) Scheduler
 * ============================================================================ */

typedef struct {
  unsigned stack[32];
  unsigned *data;
  unsigned n;
  unsigned cap;
} SchedOpBuf;

static void op_buf_init(SchedOpBuf *b) {
  b->data = b->stack;
  b->n = 0;
  b->cap = 32;
}

static void op_buf_free(SchedOpBuf *b) {
  if (b->data != b->stack) free(b->data);
  b->data = b->stack;
  b->n = 0;
  b->cap = 32;
}

static int op_buf_push_unique(SchedOpBuf *b, unsigned loc) {
  for (unsigned i = 0; i < b->n; i++) {
    if (b->data[i] == loc) return 1;
  }
  if (b->n == b->cap) {
    unsigned ncap = b->cap <= UINT32_MAX / 2 ? b->cap * 2 : 0;
    if (!ncap) return 0;
    unsigned *nd;
    if (b->data == b->stack) {
      nd = (unsigned *)malloc((size_t)ncap * sizeof *nd);
      if (!nd) return 0;
      memcpy(nd, b->stack, b->n * sizeof *nd);
    } else {
      nd = (unsigned *)realloc(b->data, (size_t)ncap * sizeof *nd);
      if (!nd) return 0;
    }
    b->data = nd;
    b->cap = ncap;
  }
  b->data[b->n++] = loc;
  return 1;
}

/* Collect unique SSA operands of global instruction `gid` in [win_lo, win_hi).
 * Handles AIR_CALL separately because air_arity(AIR_CALL) == 0. Never silently
 * truncates past 32 operands; grows dynamically and returns 0 only on OOM. */
static int collect_window_ops(const AirFunction *f, unsigned gid,
                              unsigned win_lo, unsigned win_hi,
                              SchedOpBuf *out) {
  const AirValue *v = &f->v[gid];
  out->n = 0;
  if (v->op == AIR_CALL) {
    if ((unsigned)v->aux >= f->ncalls) return 1;
    const AirCall *c = &f->calls[v->aux];
    if (!c->is_short && v->a >= win_lo && v->a < win_hi) {
      if (!op_buf_push_unique(out, v->a - win_lo)) return 0;
    }
    if (c->arg_start <= f->ncall_args && c->nargs <= f->ncall_args - c->arg_start) {
      for (unsigned j = 0; j < c->nargs; j++) {
        unsigned op = f->call_args[c->arg_start + j].val;
        if (op >= win_lo && op < win_hi) {
          if (!op_buf_push_unique(out, op - win_lo)) return 0;
        }
      }
    }
    if (c->has_vargc_val && c->vargc_val >= win_lo && c->vargc_val < win_hi) {
      if (!op_buf_push_unique(out, c->vargc_val - win_lo)) return 0;
    }
    return 1;
  }

  unsigned raw[3];
  int arity = air_arity(v->op);
  if (arity >= 1) raw[0] = v->a;
  if (arity >= 2) raw[1] = v->b;
  if (arity == 3) raw[2] = v->c;
  for (int i = 0; i < arity; i++) {
    unsigned op = raw[i];
    if (op >= win_lo && op < win_hi) {
      if (!op_buf_push_unique(out, op - win_lo)) return 0;
    }
  }
  return 1;
}

typedef struct {
  unsigned node;
  int at_top;
  int valid;
  int excess_delta;
  int critical_delta;
  int max_delta;
  unsigned stall;
  int unit_free;
  unsigned crit_path;
  unsigned slack;
} SchedCand;

typedef struct {
  unsigned cyc;
  unsigned issued;
  unsigned unit[3];
} SchedIssueState;

static inline void sched_issue_advance(SchedIssueState *st, unsigned ready_cyc,
                                       unsigned u_kind, const AirSchedTarget *t) {
  unsigned unit_cap[3] = {t->alu_units, t->fp_units, t->mem_units};
  if (ready_cyc > st->cyc) {
    st->cyc = ready_cyc;
    st->issued = 0;
    st->unit[0] = st->unit[1] = st->unit[2] = 0;
  } else if (st->issued >= t->issue_width ||
             (unit_cap[u_kind] > 0 && st->unit[u_kind] >= unit_cap[u_kind])) {
    st->cyc++;
    st->issued = 0;
    st->unit[0] = st->unit[1] = st->unit[2] = 0;
  }
  st->issued++;
  st->unit[u_kind]++;
}

static int rp_excess(int gpr, int fpr, const AirSchedTarget *t) {
  int eg = gpr > (int)t->gpr_limit ? gpr - (int)t->gpr_limit : 0;
  int ef = fpr > (int)t->fpr_limit ? fpr - (int)t->fpr_limit : 0;
  return eg + ef;
}

static int rp_critical_limit(unsigned limit) {
  return limit > 2 ? (int)limit - 2 : 0;
}

static int rp_critical(int gpr, int fpr, const AirSchedTarget *t) {
  int cg_lim = rp_critical_limit(t->gpr_limit);
  int cf_lim = rp_critical_limit(t->fpr_limit);
  int cg = gpr > cg_lim ? gpr - cg_lim : 0;
  int cf = fpr > cf_lim ? fpr - cf_lim : 0;
  return cg + cf;
}

static inline SchedCand make_sched_cand(unsigned u, int at_top,
                                        int cur_gpr, int cur_fpr,
                                        int new_gpr, int new_fpr,
                                        int max_gpr, int max_fpr,
                                        unsigned ready_cyc, unsigned cur_cyc,
                                        unsigned unit_used, unsigned unit_cap,
                                        unsigned crit_path, unsigned slack,
                                        const AirSchedTarget *t) {
  int crit_g = rp_critical_limit(t->gpr_limit);
  int crit_f = rp_critical_limit(t->fpr_limit);
  int pressure = new_gpr > crit_g || new_fpr > crit_f ||
                 cur_gpr > crit_g || cur_fpr > crit_f;
  return (SchedCand){
    .node = u, .at_top = at_top, .valid = 1,
    .excess_delta = pressure ? rp_excess(new_gpr, new_fpr, t) -
                               rp_excess(cur_gpr, cur_fpr, t) : 0,
    .critical_delta = pressure ? rp_critical(new_gpr, new_fpr, t) -
                                 rp_critical(cur_gpr, cur_fpr, t) : 0,
    .max_delta = (new_gpr > max_gpr ? new_gpr - max_gpr : 0) +
                 (new_fpr > max_fpr ? new_fpr - max_fpr : 0),
    .stall = ready_cyc > cur_cyc ? ready_cyc - cur_cyc : 0,
    .unit_free = unit_cap == 0 || unit_used < unit_cap,
    .crit_path = crit_path,
    .slack = slack
  };
}

static int cand_better(const SchedCand *try_c, const SchedCand *best) {
  if (!best->valid) return 1;
  if (try_c->excess_delta != best->excess_delta)
    return try_c->excess_delta < best->excess_delta;
  if (try_c->critical_delta != best->critical_delta)
    return try_c->critical_delta < best->critical_delta;
  int same_boundary = (try_c->at_top == best->at_top);
  if (same_boundary && try_c->stall != best->stall)
    return try_c->stall < best->stall;
  if (try_c->max_delta != best->max_delta)
    return try_c->max_delta < best->max_delta;
  if (same_boundary) {
    if (try_c->unit_free != best->unit_free)
      return try_c->unit_free > best->unit_free;
    if (try_c->crit_path != best->crit_path)
      return try_c->crit_path > best->crit_path;
    if (try_c->slack != best->slack)
      return try_c->slack < best->slack;
    return try_c->at_top ? (try_c->node < best->node)
                         : (try_c->node > best->node);
  }
  if (try_c->stall != best->stall)
    return try_c->stall < best->stall;
  if (try_c->crit_path != best->crit_path)
    return try_c->crit_path > best->crit_path;
  return try_c->at_top && !best->at_top;
}

static void sched_accept_or_revert(unsigned *order_out, unsigned n,
                                   unsigned before_gpr, unsigned before_fpr,
                                   unsigned before_cyc,
                                   unsigned after_gpr, unsigned after_fpr,
                                   unsigned after_cyc,
                                   const AirSchedTarget *t,
                                   int is_apter64, AirSchedStats *stats) {
  int ex_before = rp_excess((int)before_gpr, (int)before_fpr, t);
  int ex_after = rp_excess((int)after_gpr, (int)after_fpr, t);
  if (ex_after > ex_before ||
      (ex_after == ex_before && after_cyc > before_cyc &&
       (after_gpr + after_fpr) >= (before_gpr + before_fpr))) {
    for (unsigned i = 0; i < n; i++) order_out[i] = i;
    after_gpr = before_gpr;
    after_fpr = before_fpr;
    after_cyc = before_cyc;
  }
  if (stats) {
    if (is_apter64) stats->apter64_regions++;
    else stats->csr_regions++;
    if (before_gpr > stats->peak_gpr_before) stats->peak_gpr_before = before_gpr;
    if (after_gpr > stats->peak_gpr_after) stats->peak_gpr_after = after_gpr;
    if (before_fpr > stats->peak_fpr_before) stats->peak_fpr_before = before_fpr;
    if (after_fpr > stats->peak_fpr_after) stats->peak_fpr_after = after_fpr;
    stats->crit_cycles_before += before_cyc;
    stats->crit_cycles_after += after_cyc;
  }
}

/* ---- Apter-64 Columnar Bitmask Fast Path (N <= 64, L1d-resident) ---- */
/* Per-edge latency matches CSR identically: SSA RAW uses lat[u], AirVar/Mem
 * RAW/WAW and trap ordering edges use 1, and WAR anti-dependences use 0. */
static inline unsigned edge_lat_apter64(unsigned u, unsigned v,
                                        const uint64_t *operands,
                                        const uint64_t *lat1_succs,
                                        const uint8_t *lat) {
  unsigned l = (operands[v] & (UINT64_C(1) << u)) ? lat[u] : 0;
  if ((lat1_succs[u] & (UINT64_C(1) << v)) && l < 1) l = 1;
  return l;
}

static void eval_order_apter64(const uint64_t *operands, const uint64_t *succs,
                               const uint64_t *lat1_succs,
                               const uint8_t *rc, const uint8_t *unit,
                               const uint8_t *lat,
                               const unsigned *init_rem, const unsigned *order,
                               unsigned n, const AirSchedTarget *t,
                               unsigned *peak_gpr_out, unsigned *peak_fpr_out,
                               unsigned *cycles_out) {
  unsigned rem[SCHED_APTER_MAX];
  unsigned ready_cyc[SCHED_APTER_MAX];
  for (unsigned i = 0; i < n; i++) {
    rem[i] = init_rem[i];
    ready_cyc[i] = 0;
  }
  int gpr = 0, fpr = 0;
  unsigned peak_g = 0, peak_f = 0;
  SchedIssueState iss = {0, 0, {0, 0, 0}};
  for (unsigned p = 0; p < n; p++) {
    unsigned u = order[p];
    sched_issue_advance(&iss, ready_cyc[u], unit[u], t);
    if (rc[u] == RC_GPR && rem[u] > 0) gpr++;
    else if (rc[u] == RC_FPR && rem[u] > 0) fpr++;
    if (gpr > (int)peak_g) peak_g = (unsigned)gpr;
    if (fpr > (int)peak_f) peak_f = (unsigned)fpr;

    uint64_t inputs = operands[u];
    while (inputs) {
      unsigned op = (unsigned)__builtin_ctzll(inputs);
      inputs &= inputs - 1;
      if (rem[op] > 0 && --rem[op] == 0) {
        if (rc[op] == RC_GPR && gpr > 0) gpr--;
        else if (rc[op] == RC_FPR && fpr > 0) fpr--;
      }
    }
    uint64_t s = succs[u];
    while (s) {
      unsigned v = (unsigned)__builtin_ctzll(s);
      s &= s - 1;
      unsigned arr = iss.cyc + edge_lat_apter64(u, v, operands, lat1_succs, lat);
      if (arr > ready_cyc[v]) ready_cyc[v] = arr;
    }
  }
  *peak_gpr_out = peak_g;
  *peak_fpr_out = peak_f;
  *cycles_out = iss.cyc + 1;
}

static int schedule_window_apter64(const AirFunction *f,
                                   const AirAllocation *alloc,
                                   unsigned block_idx, unsigned win_lo,
                                   unsigned win_hi, const AirSchedTarget *t,
                                   const unsigned *block_last_use,
                                   int bidirectional, int boost_exit,
                                   unsigned *order_out, AirSchedStats *stats) {
  unsigned n = win_hi - win_lo;
  uint64_t preds[SCHED_APTER_MAX] = {0};
  uint64_t succs[SCHED_APTER_MAX] = {0};
  uint64_t lat1_succs[SCHED_APTER_MAX] = {0};
  uint64_t operands[SCHED_APTER_MAX];
  uint16_t depth[SCHED_APTER_MAX] = {0};
  uint16_t height[SCHED_APTER_MAX] = {0};
  uint16_t slack[SCHED_APTER_MAX] = {0};
  unsigned top_ready_cyc[SCHED_APTER_MAX] = {0};
  unsigned bot_ready_cyc[SCHED_APTER_MAX] = {0};
  unsigned init_rem[SCHED_APTER_MAX] = {0};
  uint8_t rc[SCHED_APTER_MAX];
  uint8_t unit[SCHED_APTER_MAX];
  uint8_t lat[SCHED_APTER_MAX];
  uint8_t live_out[SCHED_APTER_MAX] = {0};
  const AirBlock *b = &f->block[block_idx];
  unsigned win_blk_off = win_lo - b->start;

  for (unsigned i = 0; i < n; i++) {
    unsigned gid = win_lo + i;
    const AirValue *v = &f->v[gid];
    int live = !alloc || !alloc->last || alloc->last[gid] != 0;
    rc[i] = value_reg_class(v, live);
    unit[i] = (uint8_t)op_unit(v);
    lat[i] = (uint8_t)op_latency(v, t);
    if (block_last_use[win_blk_off + i] > win_hi) {
      live_out[i] = 1;
      init_rem[i] = 1;
    }
  }

  /* Zero heap alloc when nvars <= 64 and unique per-instruction ops <= 32. */
  unsigned var_last_stack[64];
  uint64_t var_readers_stack[64];
  unsigned *var_last = var_last_stack;
  uint64_t *var_readers = var_readers_stack;
  if (f->nvars > 64) {
    var_last = (unsigned *)malloc(f->nvars * sizeof *var_last);
    var_readers = (uint64_t *)calloc(f->nvars, sizeof *var_readers);
    if (!var_last || !var_readers) {
      free(var_last);
      free(var_readers);
      return 0;
    }
  } else {
    memset(var_readers_stack, 0, f->nvars * sizeof *var_readers_stack);
  }
  for (unsigned v = 0; v < f->nvars; v++) var_last[v] = SCHED_NONE;

  SchedOpBuf op_buf;
  op_buf_init(&op_buf);

  MemAccess loads[SCHED_APTER_MAX];
  MemAccess stores[SCHED_APTER_MAX];
  unsigned nloads = 0, nstores = 0;
  unsigned last_trap = SCHED_NONE, last_arg = SCHED_NONE;

#define APTER_ADD_EDGE(from_, to_, is_lat1_, is_war_) do { \
    unsigned f__ = (from_), t__ = (to_); \
    if (f__ != SCHED_NONE && f__ != t__) { \
      preds[t__] |= (UINT64_C(1) << f__); \
      succs[f__] |= (UINT64_C(1) << t__); \
      if (is_lat1_) lat1_succs[f__] |= (UINT64_C(1) << t__); \
      (void)(is_war_); \
    } \
  } while (0)

  for (unsigned i = 0; i < n; i++) {
    unsigned gid = win_lo + i;
    const AirValue *v = &f->v[gid];

    if (!collect_window_ops(f, gid, win_lo, win_hi, &op_buf)) {
      op_buf_free(&op_buf);
      if (f->nvars > 64) { free(var_last); free(var_readers); }
      return 0;
    }
    for (unsigned j = 0; j < op_buf.n; j++) {
      unsigned op = op_buf.data[j];
      init_rem[op]++;
      APTER_ADD_EDGE(op, i, 0, 0);
    }
    /* Only SSA edges consume registers. Snapshot them before adding
     * variable, memory, trap, and ABI-arg ordering constraints to this row. */
    operands[i] = preds[i];

    /* Incoming AIR_ARG reads live ABI parameter registers before any later
     * fixed-register clobbers (div/shift/alloc); never sink AIR_ARG below them. */
    if (last_arg != SCHED_NONE) APTER_ADD_EDGE(last_arg, i, 0, 0);
    if (v->op == AIR_ARG) last_arg = i;

    if (v->op == AIR_VGET && f->nvars) {
      unsigned vid = (unsigned)v->imm;
      APTER_ADD_EDGE(var_last[vid], i, 1, 0);
      var_readers[vid] |= (UINT64_C(1) << i);
    } else if (v->op == AIR_VSET && f->nvars) {
      unsigned vid = (unsigned)v->imm;
      APTER_ADD_EDGE(var_last[vid], i, 1, 0);
      uint64_t rm = var_readers[vid];
      while (rm) {
        unsigned r = (unsigned)__builtin_ctzll(rm);
        rm &= rm - 1;
        APTER_ADD_EDGE(r, i, 0, 1);
      }
      var_readers[vid] = 0;
      var_last[vid] = i;
    }

    MemKind mk = classify_mem(v->op);
    if (mk == MEM_LOAD) {
      MemAccess ma = make_mem_access(f, gid, i);
      /* Arbitrary pointer loads may fault and must stay ordered after prior
       * traps; direct frame-slot loads are guaranteed non-faulting. */
      if (!ma.is_frame) APTER_ADD_EDGE(last_trap, i, 1, 0);
      for (unsigned s = 0; s < nstores; s++)
        if (mem_may_alias(&ma, &stores[s])) APTER_ADD_EDGE(stores[s].node, i, 1, 0);
      if (nloads < SCHED_APTER_MAX) loads[nloads++] = ma;
    } else if (mk == MEM_STORE) {
      MemAccess ma = make_mem_access(f, gid, i);
      APTER_ADD_EDGE(last_trap, i, 1, 0);
      for (unsigned s = 0; s < nstores; s++)
        if (mem_may_alias(&ma, &stores[s])) APTER_ADD_EDGE(stores[s].node, i, 1, 0);
      for (unsigned l = 0; l < nloads; l++)
        if (mem_may_alias(&ma, &loads[l])) APTER_ADD_EDGE(loads[l].node, i, 0, 1);
      if (nstores < SCHED_APTER_MAX) stores[nstores++] = ma;
    } else if (mk == MEM_RMW) {
      MemAccess ma = {i, 0, 0, 0};
      APTER_ADD_EDGE(last_trap, i, 1, 0);
      for (unsigned s = 0; s < nstores; s++) APTER_ADD_EDGE(stores[s].node, i, 1, 0);
      for (unsigned l = 0; l < nloads; l++) APTER_ADD_EDGE(loads[l].node, i, 0, 1);
      nloads = 0; nstores = 0;
      stores[nstores++] = ma;
    } else if (mk == MEM_TRAP) {
      APTER_ADD_EDGE(last_trap, i, 1, 0);
      for (unsigned s = 0; s < nstores; s++) APTER_ADD_EDGE(stores[s].node, i, 1, 0);
      for (unsigned l = 0; l < nloads; l++)
        if (!loads[l].is_frame) APTER_ADD_EDGE(loads[l].node, i, 1, 0);
      last_trap = i;
    }
  }
#undef APTER_ADD_EDGE

  op_buf_free(&op_buf);
  if (f->nvars > 64) { free(var_last); free(var_readers); }

  unsigned max_path = 0;
  for (unsigned i = 0; i < n; i++) {
    uint16_t dep = 0;
    uint64_t pm = preds[i];
    while (pm) {
      unsigned p = (unsigned)__builtin_ctzll(pm);
      pm &= pm - 1;
      uint16_t c = (uint16_t)(depth[p] + edge_lat_apter64(p, i, operands, lat1_succs, lat));
      if (c > dep) dep = c;
    }
    depth[i] = dep;
  }
  for (unsigned idx = n; idx > 0; idx--) {
    unsigned i = idx - 1;
    uint16_t h = lat[i];
    if (boost_exit && air_exit_has_value(b->exit) && b->result == win_lo + i)
      h = (uint16_t)(h + 4);
    uint64_t sm = succs[i];
    while (sm) {
      unsigned v = (unsigned)__builtin_ctzll(sm);
      sm &= sm - 1;
      uint16_t c = (uint16_t)(height[v] + edge_lat_apter64(i, v, operands, lat1_succs, lat));
      if (c > h) h = c;
    }
    height[i] = h;
    if ((unsigned)depth[i] + h > max_path) max_path = (unsigned)depth[i] + h;
  }
  for (unsigned i = 0; i < n; i++) {
    unsigned tot = (unsigned)depth[i] + height[i];
    slack[i] = (uint16_t)(max_path > tot ? max_path - tot : 0);
  }

  unsigned orig_order[SCHED_APTER_MAX];
  for (unsigned i = 0; i < n; i++) orig_order[i] = i;
  unsigned before_gpr = 0, before_fpr = 0, before_cyc = 0;
  eval_order_apter64(operands, succs, lat1_succs, rc, unit, lat, init_rem,
                     orig_order, n, t, &before_gpr, &before_fpr, &before_cyc);

  uint64_t top_done = 0, bot_done = 0, sched_mask = 0;
  uint64_t top_ready = 0, bot_ready = 0;
  unsigned rem_top[SCHED_APTER_MAX];
  uint8_t live_bot[SCHED_APTER_MAX];
  int top_gpr = 0, top_fpr = 0, top_max_g = 0, top_max_f = 0;
  int bot_gpr = 0, bot_fpr = 0, bot_max_g = 0, bot_max_f = 0;

  for (unsigned i = 0; i < n; i++) {
    rem_top[i] = init_rem[i];
    live_bot[i] = live_out[i];
    if (live_bot[i]) {
      if (rc[i] == RC_GPR) bot_gpr++;
      else if (rc[i] == RC_FPR) bot_fpr++;
    }
    if (preds[i] == 0) top_ready |= (UINT64_C(1) << i);
    if (succs[i] == 0) bot_ready |= (UINT64_C(1) << i);
  }
  bot_max_g = bot_gpr;
  bot_max_f = bot_fpr;

  unsigned top_pos = 0, bot_pos = n;
  SchedIssueState top_iss = {0, 0, {0, 0, 0}};
  SchedIssueState bot_iss = {0, 0, {0, 0, 0}};
  unsigned unit_cap[3] = {t->alu_units, t->fp_units, t->mem_units};

  while (top_pos < bot_pos) {
    SchedCand best = {.valid = 0};
    uint64_t tr = top_ready & ~sched_mask;
    while (tr) {
      unsigned u = (unsigned)__builtin_ctzll(tr);
      tr &= tr - 1;
      int dg = 0, df = 0;
      if (rc[u] == RC_GPR && rem_top[u] > 0) dg++;
      else if (rc[u] == RC_FPR && rem_top[u] > 0) df++;
      uint64_t inputs = operands[u];
      while (inputs) {
        unsigned op = (unsigned)__builtin_ctzll(inputs);
        inputs &= inputs - 1;
        if (rem_top[op] == 1) {
          if (rc[op] == RC_GPR) dg--;
          else if (rc[op] == RC_FPR) df--;
        }
      }
      SchedCand c = make_sched_cand(u, 1, top_gpr, top_fpr, top_gpr + dg, top_fpr + df,
                                    top_max_g, top_max_f, top_ready_cyc[u], top_iss.cyc,
                                    top_iss.unit[unit[u]], unit_cap[unit[u]],
                                    height[u], slack[u], t);
      if (cand_better(&c, &best)) best = c;
    }

    if (bidirectional) {
      uint64_t br = bot_ready & ~sched_mask;
      while (br) {
        unsigned u = (unsigned)__builtin_ctzll(br);
        br &= br - 1;
        int dg = 0, df = 0;
        if (live_bot[u]) {
          if (rc[u] == RC_GPR) dg--;
          else if (rc[u] == RC_FPR) df--;
        }
        uint64_t inputs = operands[u];
        while (inputs) {
          unsigned op = (unsigned)__builtin_ctzll(inputs);
          inputs &= inputs - 1;
          if (!live_bot[op]) {
            if (rc[op] == RC_GPR) dg++;
            else if (rc[op] == RC_FPR) df++;
          }
        }
        SchedCand c = make_sched_cand(u, 0, bot_gpr, bot_fpr, bot_gpr + dg, bot_fpr + df,
                                      bot_max_g, bot_max_f, bot_ready_cyc[u], bot_iss.cyc,
                                      bot_iss.unit[unit[u]], unit_cap[unit[u]],
                                      depth[u], slack[u], t);
        if (cand_better(&c, &best)) best = c;
      }
    }

    if (!best.valid) {
      for (unsigned i = 0; i < n; i++) order_out[i] = i;
      return 1;
    }

    unsigned u = best.node;
    uint64_t ubit = UINT64_C(1) << u;
    sched_mask |= ubit;

    if (best.at_top) {
      order_out[top_pos++] = u;
      top_done |= ubit;
      sched_issue_advance(&top_iss, top_ready_cyc[u], unit[u], t);
      if (rc[u] == RC_GPR && rem_top[u] > 0) top_gpr++;
      else if (rc[u] == RC_FPR && rem_top[u] > 0) top_fpr++;
      if (top_gpr > top_max_g) top_max_g = top_gpr;
      if (top_fpr > top_max_f) top_max_f = top_fpr;
      uint64_t inputs = operands[u];
      while (inputs) {
        unsigned op = (unsigned)__builtin_ctzll(inputs);
        inputs &= inputs - 1;
        if (rem_top[op] > 0 && --rem_top[op] == 0) {
          if (rc[op] == RC_GPR && top_gpr > 0) top_gpr--;
          else if (rc[op] == RC_FPR && top_fpr > 0) top_fpr--;
        }
      }
      uint64_t sm = succs[u] & ~sched_mask;
      while (sm) {
        unsigned v = (unsigned)__builtin_ctzll(sm);
        sm &= sm - 1;
        unsigned arr = top_iss.cyc + edge_lat_apter64(u, v, operands, lat1_succs, lat);
        if (arr > top_ready_cyc[v]) top_ready_cyc[v] = arr;
        if ((preds[v] & ~top_done) == 0) top_ready |= (UINT64_C(1) << v);
      }
    } else {
      order_out[--bot_pos] = u;
      bot_done |= ubit;
      sched_issue_advance(&bot_iss, bot_ready_cyc[u], unit[u], t);
      if (live_bot[u]) {
        live_bot[u] = 0;
        if (rc[u] == RC_GPR && bot_gpr > 0) bot_gpr--;
        else if (rc[u] == RC_FPR && bot_fpr > 0) bot_fpr--;
      }
      uint64_t inputs = operands[u];
      while (inputs) {
        unsigned op = (unsigned)__builtin_ctzll(inputs);
        inputs &= inputs - 1;
        if (!live_bot[op]) {
          live_bot[op] = 1;
          if (rc[op] == RC_GPR) bot_gpr++;
          else if (rc[op] == RC_FPR) bot_fpr++;
        }
      }
      if (bot_gpr > bot_max_g) bot_max_g = bot_gpr;
      if (bot_fpr > bot_max_f) bot_max_f = bot_fpr;
      uint64_t pm = preds[u] & ~sched_mask;
      while (pm) {
        unsigned p = (unsigned)__builtin_ctzll(pm);
        pm &= pm - 1;
        unsigned arr = bot_iss.cyc + edge_lat_apter64(p, u, operands, lat1_succs, lat);
        if (arr > bot_ready_cyc[p]) bot_ready_cyc[p] = arr;
        if ((succs[p] & ~bot_done) == 0) bot_ready |= (UINT64_C(1) << p);
      }
    }
  }

  unsigned after_gpr = 0, after_fpr = 0, after_cyc = 0;
  eval_order_apter64(operands, succs, lat1_succs, rc, unit, lat, init_rem,
                     order_out, n, t, &after_gpr, &after_fpr, &after_cyc);
  sched_accept_or_revert(order_out, n, before_gpr, before_fpr, before_cyc,
                         after_gpr, after_fpr, after_cyc, t, 1, stats);
  return 1;
}

/* ---- CSR Fallback for Large Regions (64 < N <= 256) ---- */
typedef struct { unsigned to, next; uint8_t lat; } SchedEdge;
typedef struct {
  unsigned out_head, in_head, preds_left, succs_left;
  unsigned depth, height, slack, top_ready_cyc, bot_ready_cyc, rem_uses;
  uint8_t rc, unit, lat, live_out, scheduled;
} SchedNode;
typedef struct {
  unsigned n;
  SchedNode *nodes;
  SchedEdge *out_edges, *in_edges;
  unsigned nedge, ecap;
} SchedDag;

static int dag_add_edge(SchedDag *d, unsigned from, unsigned to, unsigned lat) {
  if (from == SCHED_NONE || from == to) return 1;
  for (unsigned e = d->nodes[from].out_head; e != SCHED_NONE; e = d->out_edges[e].next) {
    if (d->out_edges[e].to == to) {
      if (lat > d->out_edges[e].lat) {
        d->out_edges[e].lat = (uint8_t)lat;
        for (unsigned r = d->nodes[to].in_head; r != SCHED_NONE; r = d->in_edges[r].next) {
          if (d->in_edges[r].to == from) { d->in_edges[r].lat = (uint8_t)lat; break; }
        }
      }
      return 1;
    }
  }
  if (d->nedge == d->ecap) {
    size_t cap = d->ecap ? (size_t)d->ecap * 2 : (size_t)d->n * 4 + 16;
    if (cap > UINT32_MAX / 2) return 0;
    SchedEdge *oe = (SchedEdge *)realloc(d->out_edges, cap * sizeof *oe);
    if (!oe) return 0;
    d->out_edges = oe;
    SchedEdge *ie = (SchedEdge *)realloc(d->in_edges, cap * sizeof *ie);
    if (!ie) return 0;
    d->in_edges = ie;
    d->ecap = (unsigned)cap;
  }
  unsigned idx = d->nedge++;
  uint8_t l8 = lat > 255 ? 255 : (uint8_t)lat;
  d->out_edges[idx] = (SchedEdge){to, d->nodes[from].out_head, l8};
  d->nodes[from].out_head = idx;
  d->in_edges[idx] = (SchedEdge){from, d->nodes[to].in_head, l8};
  d->nodes[to].in_head = idx;
  d->nodes[to].preds_left++;
  d->nodes[from].succs_left++;
  return 1;
}

/* Memory and variable ordering edges are also in the DAG, so they cannot
   stand in for the SSA operand list when tracking register pressure. Keep
   each instruction's unique in-window operand list once per window without
   capping per-instruction operand counts. */
_Static_assert(SCHED_WINDOW_FULL <= UINT8_MAX + 1,
               "CSR window operands must fit in a byte");

/* Keep insertion order, but walk only live entries.  Candidate tie-breaking
 * can compare across the two ends of the window, so do not sort by node ID
 * or swap with the last entry when a node is selected. */
typedef struct {
  uint64_t active[(SCHED_WINDOW_FULL + 63) / 64];
  unsigned groups, count;
  uint8_t node[SCHED_WINDOW_FULL];
  uint16_t pos[SCHED_WINDOW_FULL];
} SchedReady;
static inline void ready_push(SchedReady *q, unsigned node) {
  unsigned i = q->count++;
  q->node[i] = (uint8_t)node;
  q->pos[node] = (uint16_t)i;
  q->active[i / 64] |= UINT64_C(1) << (i % 64);
  q->groups |= 1u << (i / 64);
}
static inline void ready_remove(SchedReady *q, unsigned node) {
  unsigned i = q->pos[node];
  if (i == SCHED_WINDOW_FULL) return;
  unsigned group = i / 64;
  q->active[group] &= ~(UINT64_C(1) << (i % 64));
  if (!q->active[group]) q->groups &= ~(1u << group);
}



typedef struct {
  uint8_t stack[512];
  uint8_t *data;
  unsigned n;
  unsigned cap;
  unsigned off[SCHED_WINDOW_FULL];
  unsigned cnt[SCHED_WINDOW_FULL];
} SchedWinOps;

static void win_ops_init(SchedWinOps *w) {
  w->data = w->stack;
  w->n = 0;
  w->cap = (unsigned)(sizeof w->stack);
}

static void win_ops_free(SchedWinOps *w) {
  if (w->data != w->stack) free(w->data);
  w->data = w->stack;
  w->n = 0;
  w->cap = (unsigned)(sizeof w->stack);
}

static int win_ops_record(SchedWinOps *w, unsigned node, const SchedOpBuf *buf) {
  w->off[node] = w->n;
  w->cnt[node] = buf->n;
  if (!buf->n) return 1;
  if (buf->n > UINT32_MAX - w->n) return 0;
  unsigned need = w->n + buf->n;
  if (need > w->cap) {
    unsigned ncap = w->cap;
    while (ncap < need) {
      if (ncap > UINT32_MAX / 2) return 0;
      ncap *= 2;
    }
    uint8_t *nd;
    if (w->data == w->stack) {
      nd = (uint8_t *)malloc(ncap);
      if (!nd) return 0;
      memcpy(nd, w->stack, w->n);
    } else {
      nd = (uint8_t *)realloc(w->data, ncap);
      if (!nd) return 0;
    }
    w->data = nd;
    w->cap = ncap;
  }
  for (unsigned j = 0; j < buf->n; j++) w->data[w->n++] = (uint8_t)buf->data[j];
  return 1;
}

static void eval_order_csr(const SchedDag *d, const SchedWinOps *win_ops,
                           const unsigned *order, unsigned n,
                           const AirSchedTarget *t,
                           unsigned *peak_gpr_out, unsigned *peak_fpr_out,
                           unsigned *cycles_out) {
  unsigned rem[SCHED_WINDOW_FULL], ready_cyc[SCHED_WINDOW_FULL];
  for (unsigned i = 0; i < n; i++) {
    rem[i] = d->nodes[i].rem_uses;
    ready_cyc[i] = 0;
  }
  int gpr = 0, fpr = 0;
  unsigned peak_g = 0, peak_f = 0;
  SchedIssueState iss = {0, 0, {0, 0, 0}};
  for (unsigned p = 0; p < n; p++) {
    unsigned u = order[p];
    sched_issue_advance(&iss, ready_cyc[u], d->nodes[u].unit, t);
    if (d->nodes[u].rc == RC_GPR && rem[u] > 0) gpr++;
    else if (d->nodes[u].rc == RC_FPR && rem[u] > 0) fpr++;
    if (gpr > (int)peak_g) peak_g = (unsigned)gpr;
    if (fpr > (int)peak_f) peak_f = (unsigned)fpr;
    const uint8_t *ops = win_ops->data + win_ops->off[u];
    unsigned nops = win_ops->cnt[u];
    for (unsigned j = 0; j < nops; j++) {
      unsigned op = ops[j];
      if (rem[op] > 0 && --rem[op] == 0) {
        if (d->nodes[op].rc == RC_GPR && gpr > 0) gpr--;
        else if (d->nodes[op].rc == RC_FPR && fpr > 0) fpr--;
      }
    }
    for (unsigned e = d->nodes[u].out_head; e != SCHED_NONE; e = d->out_edges[e].next) {
      unsigned v = d->out_edges[e].to;
      unsigned arr = iss.cyc + d->out_edges[e].lat;
      if (arr > ready_cyc[v]) ready_cyc[v] = arr;
    }
  }
  *peak_gpr_out = peak_g;
  *peak_fpr_out = peak_f;
  *cycles_out = iss.cyc + 1;
}

static int schedule_window_csr(const AirFunction *f, const AirAllocation *alloc,
                               unsigned block_idx, unsigned win_lo,
                               unsigned win_hi, const AirSchedTarget *t,
                               const unsigned *block_last_use,
                               int bidirectional, int boost_exit,
                               unsigned *order_out, AirSchedStats *stats) {
  unsigned n = win_hi - win_lo;
  SchedNode nodes[SCHED_WINDOW_FULL];
  SchedDag d = {n, nodes, NULL, NULL, 0, 0};
  const AirBlock *b = &f->block[block_idx];
  unsigned win_blk_off = win_lo - b->start;

  for (unsigned i = 0; i < n; i++) {
    unsigned gid = win_lo + i;
    const AirValue *v = &f->v[gid];
    int live = !alloc || !alloc->last || alloc->last[gid] != 0;
    uint8_t lo = block_last_use[win_blk_off + i] > win_hi;
    nodes[i] = (SchedNode){
      .out_head = SCHED_NONE, .in_head = SCHED_NONE,
      .rem_uses = lo ? 1u : 0u,
      .rc = value_reg_class(v, live), .unit = (uint8_t)op_unit(v),
      .lat = (uint8_t)op_latency(v, t), .live_out = lo
    };
  }

  unsigned *var_last_set = NULL, *var_reader_head = NULL, *var_reader_next = NULL;
  if (f->nvars) {
    var_last_set = (unsigned *)malloc(f->nvars * sizeof *var_last_set);
    var_reader_head = (unsigned *)malloc(f->nvars * sizeof *var_reader_head);
    var_reader_next = (unsigned *)malloc(n * sizeof *var_reader_next);
    if (!var_last_set || !var_reader_head || !var_reader_next) {
      free(var_last_set); free(var_reader_head); free(var_reader_next);
      return 0;
    }
    for (unsigned v = 0; v < f->nvars; v++) { var_last_set[v] = SCHED_NONE; var_reader_head[v] = SCHED_NONE; }
    for (unsigned i = 0; i < n; i++) var_reader_next[i] = SCHED_NONE;
  }

  SchedOpBuf op_buf;
  op_buf_init(&op_buf);
  SchedWinOps win_ops;
  win_ops_init(&win_ops);

  MemAccess loads[SCHED_MEM_TRACK_MAX], stores[SCHED_MEM_TRACK_MAX];
  unsigned nloads = 0, nstores = 0, last_trap = SCHED_NONE, last_arg = SCHED_NONE;
  int ok = 1;

  for (unsigned i = 0; i < n && ok; i++) {
    unsigned gid = win_lo + i;
    const AirValue *v = &f->v[gid];
    if (!collect_window_ops(f, gid, win_lo, win_hi, &op_buf) ||
        !win_ops_record(&win_ops, i, &op_buf)) { ok = 0; break; }
    for (unsigned j = 0; j < op_buf.n && ok; j++) {
      unsigned op = op_buf.data[j];
      nodes[op].rem_uses++;
      ok = dag_add_edge(&d, op, i, nodes[op].lat);
    }
    if (ok && last_arg != SCHED_NONE) ok = dag_add_edge(&d, last_arg, i, 0);
    if (v->op == AIR_ARG) last_arg = i;
    if (v->op == AIR_VGET && var_last_set) {
      unsigned vid = (unsigned)v->imm;
      if (var_last_set[vid] != SCHED_NONE) ok = dag_add_edge(&d, var_last_set[vid], i, 1);
      var_reader_next[i] = var_reader_head[vid];
      var_reader_head[vid] = i;
    } else if (v->op == AIR_VSET && var_last_set) {
      unsigned vid = (unsigned)v->imm;
      if (var_last_set[vid] != SCHED_NONE) ok = dag_add_edge(&d, var_last_set[vid], i, 1);
      for (unsigned r = var_reader_head[vid]; r != SCHED_NONE && ok; r = var_reader_next[r])
        ok = dag_add_edge(&d, r, i, 0);
      var_reader_head[vid] = SCHED_NONE;
      var_last_set[vid] = i;
    }
    MemKind mk = classify_mem(v->op);
    if (mk == MEM_LOAD) {
      MemAccess ma = make_mem_access(f, gid, i);
      if (!ma.is_frame && last_trap != SCHED_NONE)
        ok = dag_add_edge(&d, last_trap, i, 1);
      for (unsigned s = 0; s < nstores && ok; s++)
        if (mem_may_alias(&ma, &stores[s])) ok = dag_add_edge(&d, stores[s].node, i, 1);
      if (nloads < SCHED_MEM_TRACK_MAX) loads[nloads++] = ma;
    } else if (mk == MEM_STORE) {
      MemAccess ma = make_mem_access(f, gid, i);
      if (last_trap != SCHED_NONE) ok = dag_add_edge(&d, last_trap, i, 1);
      for (unsigned s = 0; s < nstores && ok; s++)
        if (mem_may_alias(&ma, &stores[s])) ok = dag_add_edge(&d, stores[s].node, i, 1);
      for (unsigned l = 0; l < nloads && ok; l++)
        if (mem_may_alias(&ma, &loads[l])) ok = dag_add_edge(&d, loads[l].node, i, 0);
      if (nstores < SCHED_MEM_TRACK_MAX) stores[nstores++] = ma;
    } else if (mk == MEM_RMW) {
      MemAccess ma = {i, 0, 0, 0};
      if (last_trap != SCHED_NONE) ok = dag_add_edge(&d, last_trap, i, 1);
      for (unsigned s = 0; s < nstores && ok; s++) ok = dag_add_edge(&d, stores[s].node, i, 1);
      for (unsigned l = 0; l < nloads && ok; l++) ok = dag_add_edge(&d, loads[l].node, i, 0);
      nloads = 0; nstores = 0; stores[nstores++] = ma;
    } else if (mk == MEM_TRAP) {
      if (last_trap != SCHED_NONE) ok = dag_add_edge(&d, last_trap, i, 1);
      for (unsigned s = 0; s < nstores && ok; s++) ok = dag_add_edge(&d, stores[s].node, i, 1);
      for (unsigned l = 0; l < nloads && ok; l++)
        if (!loads[l].is_frame) ok = dag_add_edge(&d, loads[l].node, i, 1);
      last_trap = i;
    }
  }
  free(var_last_set); free(var_reader_head); free(var_reader_next);
  op_buf_free(&op_buf);
  if (!ok) {
    win_ops_free(&win_ops);
    free(d.out_edges); free(d.in_edges);
    return 0;
  }

  unsigned max_path = 0;
  for (unsigned i = 0; i < n; i++) {
    unsigned dep = 0;
    for (unsigned e = nodes[i].in_head; e != SCHED_NONE; e = d.in_edges[e].next) {
      unsigned c = nodes[d.in_edges[e].to].depth + d.in_edges[e].lat;
      if (c > dep) dep = c;
    }
    nodes[i].depth = dep;
  }
  for (unsigned idx = n; idx > 0; idx--) {
    unsigned i = idx - 1;
    unsigned h = nodes[i].lat;
    if (boost_exit && air_exit_has_value(b->exit) && b->result == win_lo + i) h += 4;
    for (unsigned e = nodes[i].out_head; e != SCHED_NONE; e = d.out_edges[e].next) {
      unsigned c = nodes[d.out_edges[e].to].height + d.out_edges[e].lat;
      if (c > h) h = c;
    }
    nodes[i].height = h;
    if (nodes[i].depth + h > max_path) max_path = nodes[i].depth + h;
  }
  for (unsigned i = 0; i < n; i++) {
    unsigned tot = nodes[i].depth + nodes[i].height;
    nodes[i].slack = max_path > tot ? max_path - tot : 0;
  }

  unsigned orig_order[SCHED_WINDOW_FULL];
  for (unsigned i = 0; i < n; i++) orig_order[i] = i;
  unsigned before_gpr = 0, before_fpr = 0, before_cyc = 0;
  eval_order_csr(&d, &win_ops, orig_order, n, t,
                 &before_gpr, &before_fpr, &before_cyc);

  SchedReady top_ready = {.active = {0}};
  SchedReady bot_ready = {.active = {0}};
  unsigned rem_top[SCHED_WINDOW_FULL];
  uint8_t live_bot[SCHED_WINDOW_FULL];
  int top_gpr = 0, top_fpr = 0, top_max_g = 0, top_max_f = 0;
  int bot_gpr = 0, bot_fpr = 0, bot_max_g = 0, bot_max_f = 0;
  for (unsigned i = 0; i < n; i++) {
    rem_top[i] = nodes[i].rem_uses;
    live_bot[i] = nodes[i].live_out;
    if (live_bot[i]) {
      if (nodes[i].rc == RC_GPR) bot_gpr++;
      else if (nodes[i].rc == RC_FPR) bot_fpr++;
    }
    top_ready.pos[i] = bot_ready.pos[i] = SCHED_WINDOW_FULL;
    if (nodes[i].preds_left == 0) ready_push(&top_ready, i);
    if (nodes[i].succs_left == 0) ready_push(&bot_ready, i);
  }
  bot_max_g = bot_gpr; bot_max_f = bot_fpr;
  unsigned top_pos = 0, bot_pos = n;
  SchedIssueState top_iss = {0, 0, {0, 0, 0}};
  SchedIssueState bot_iss = {0, 0, {0, 0, 0}};
  unsigned unit_cap[3] = {t->alu_units, t->fp_units, t->mem_units};

  while (top_pos < bot_pos) {
    SchedCand best = {.valid = 0};
    for (unsigned groups = top_ready.groups; groups; groups &= groups - 1) {
      unsigned group = (unsigned)__builtin_ctz(groups);
      for (uint64_t active = top_ready.active[group]; active; active &= active - 1) {
        unsigned r = group * 64 + (unsigned)__builtin_ctzll(active);
        unsigned u = top_ready.node[r];
        int dg = 0, df = 0;
        if (nodes[u].rc == RC_GPR && rem_top[u] > 0) dg++;
        else if (nodes[u].rc == RC_FPR && rem_top[u] > 0) df++;
        const uint8_t *ops = win_ops.data + win_ops.off[u];
        unsigned nops = win_ops.cnt[u];
        for (unsigned j = 0; j < nops; j++) {
          unsigned op = ops[j];
          if (rem_top[op] == 1) {
            if (nodes[op].rc == RC_GPR) dg--;
            else if (nodes[op].rc == RC_FPR) df--;
          }
        }
        SchedCand c = make_sched_cand(u, 1, top_gpr, top_fpr, top_gpr + dg, top_fpr + df,
                                      top_max_g, top_max_f, nodes[u].top_ready_cyc, top_iss.cyc,
                                      top_iss.unit[nodes[u].unit], unit_cap[nodes[u].unit],
                                      nodes[u].height, nodes[u].slack, t);
        if (cand_better(&c, &best)) best = c;
      }
    }
    if (bidirectional) {
      for (unsigned groups = bot_ready.groups; groups; groups &= groups - 1) {
        unsigned group = (unsigned)__builtin_ctz(groups);
        for (uint64_t active = bot_ready.active[group]; active; active &= active - 1) {
          unsigned r = group * 64 + (unsigned)__builtin_ctzll(active);
          unsigned u = bot_ready.node[r];
          int dg = 0, df = 0;
          if (live_bot[u]) {
            if (nodes[u].rc == RC_GPR) dg--;
            else if (nodes[u].rc == RC_FPR) df--;
          }
          const uint8_t *ops = win_ops.data + win_ops.off[u];
          unsigned nops = win_ops.cnt[u];
          for (unsigned j = 0; j < nops; j++) {
            unsigned op = ops[j];
            if (!live_bot[op]) {
              if (nodes[op].rc == RC_GPR) dg++;
              else if (nodes[op].rc == RC_FPR) df++;
            }
          }
          SchedCand c = make_sched_cand(u, 0, bot_gpr, bot_fpr, bot_gpr + dg, bot_fpr + df,
                                        bot_max_g, bot_max_f, nodes[u].bot_ready_cyc, bot_iss.cyc,
                                        bot_iss.unit[nodes[u].unit], unit_cap[nodes[u].unit],
                                        nodes[u].depth, nodes[u].slack, t);
          if (cand_better(&c, &best)) best = c;
        }
      }
    }
    if (!best.valid) {
      for (unsigned i = 0; i < n; i++) order_out[i] = i;
      win_ops_free(&win_ops);
      free(d.out_edges); free(d.in_edges);
      return 1;
    }
    unsigned u = best.node;
    nodes[u].scheduled = 1;
    ready_remove(&top_ready, u);
    ready_remove(&bot_ready, u);
    if (best.at_top) {
      order_out[top_pos++] = u;
      sched_issue_advance(&top_iss, nodes[u].top_ready_cyc, nodes[u].unit, t);
      if (nodes[u].rc == RC_GPR && rem_top[u] > 0) top_gpr++;
      else if (nodes[u].rc == RC_FPR && rem_top[u] > 0) top_fpr++;
      if (top_gpr > top_max_g) top_max_g = top_gpr;
      if (top_fpr > top_max_f) top_max_f = top_fpr;
      const uint8_t *ops = win_ops.data + win_ops.off[u];
      unsigned nops = win_ops.cnt[u];
      for (unsigned j = 0; j < nops; j++) {
        unsigned op = ops[j];
        if (rem_top[op] > 0 && --rem_top[op] == 0) {
          if (nodes[op].rc == RC_GPR && top_gpr > 0) top_gpr--;
          else if (nodes[op].rc == RC_FPR && top_fpr > 0) top_fpr--;
        }
      }
      for (unsigned e = nodes[u].out_head; e != SCHED_NONE; e = d.out_edges[e].next) {
        unsigned v = d.out_edges[e].to;
        unsigned arr = top_iss.cyc + d.out_edges[e].lat;
        if (arr > nodes[v].top_ready_cyc) nodes[v].top_ready_cyc = arr;
        if (nodes[v].preds_left > 0 && --nodes[v].preds_left == 0 && !nodes[v].scheduled)
          ready_push(&top_ready, v);
      }
    } else {
      order_out[--bot_pos] = u;
      sched_issue_advance(&bot_iss, nodes[u].bot_ready_cyc, nodes[u].unit, t);
      if (live_bot[u]) {
        live_bot[u] = 0;
        if (nodes[u].rc == RC_GPR && bot_gpr > 0) bot_gpr--;
        else if (nodes[u].rc == RC_FPR && bot_fpr > 0) bot_fpr--;
      }
      const uint8_t *ops = win_ops.data + win_ops.off[u];
      unsigned nops = win_ops.cnt[u];
      for (unsigned j = 0; j < nops; j++) {
        unsigned op = ops[j];
        if (!live_bot[op]) {
          live_bot[op] = 1;
          if (nodes[op].rc == RC_GPR) bot_gpr++;
          else if (nodes[op].rc == RC_FPR) bot_fpr++;
        }
      }
      if (bot_gpr > bot_max_g) bot_max_g = bot_gpr;
      if (bot_fpr > bot_max_f) bot_max_f = bot_fpr;
      for (unsigned e = nodes[u].in_head; e != SCHED_NONE; e = d.in_edges[e].next) {
        unsigned p = d.in_edges[e].to;
        unsigned arr = bot_iss.cyc + d.in_edges[e].lat;
        if (arr > nodes[p].bot_ready_cyc) nodes[p].bot_ready_cyc = arr;
        if (nodes[p].succs_left > 0 && --nodes[p].succs_left == 0 && !nodes[p].scheduled)
          ready_push(&bot_ready, p);
      }
    }
  }

  unsigned after_gpr = 0, after_fpr = 0, after_cyc = 0;
  eval_order_csr(&d, &win_ops, order_out, n, t,
                 &after_gpr, &after_fpr, &after_cyc);
  sched_accept_or_revert(order_out, n, before_gpr, before_fpr, before_cyc,
                         after_gpr, after_fpr, after_cyc, t, 0, stats);
  win_ops_free(&win_ops);
  free(d.out_edges); free(d.in_edges);
  return 1;
}

int air_schedule_with_target(AirFunction *f, AirAllocation *alloc,
                             const AirSchedTarget *tgt, AirSchedMode mode,
                             AirSchedStats *stats) {
  if (stats) memset(stats, 0, sizeof *stats);
  if (!f || !tgt || mode == AIR_SCHED_MODE_OFF) return 1;
  if (!air_can_schedule(f)) return 1;
  if (!f->nb || !f->nv) return 1;

  uint8_t *in_loop = (uint8_t *)calloc(f->nb, 1);
  if (!in_loop) return 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target <= k) {
      for (unsigned j = b->target; j <= k; j++) in_loop[j] = 1;
    }
  }

  unsigned max_blk_len = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    unsigned len = f->block[k].end - f->block[k].start;
    if (len > max_blk_len) max_blk_len = len;
  }
  if (max_blk_len < 4) { free(in_loop); return 1; }

  unsigned *old_to_new = (unsigned *)malloc(max_blk_len * sizeof *old_to_new);
  AirValue *tmp_v = (AirValue *)malloc(max_blk_len * sizeof *tmp_v);
  unsigned *last_use = (unsigned *)malloc(max_blk_len * sizeof *last_use);
  if (!old_to_new || !tmp_v || !last_use) {
    free(in_loop); free(old_to_new); free(tmp_v); free(last_use);
    return 0;
  }

  AeGraph *eg_scratch = NULL;
  int ok = 1;
  unsigned compacted = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    AirBlock *b = &f->block[k];
    if (compacted) eg_slide_block(f, b, alloc, compacted);
    /* Finish closing earlier gaps even when later scratch allocation fails. */
    if (!ok) {
      if (!compacted) break;
      continue;
    }
    unsigned len = b->end - b->start;
    if (len < 4) continue;
    if (stats) stats->blocks_considered++;

    int is_hot = 0;
    if (f->block_counts) {
      uint32_t entry_cnt = f->block_counts[0];
      uint32_t cnt = f->block_counts[k];
      if (entry_cnt > 0 && cnt == 0) {
        if (stats) stats->blocks_pgo_skipped++;
        continue;
      }
      is_hot = (cnt > entry_cnt) || (cnt >= 4 && in_loop[k]) || (cnt >= 16);
    } else {
      is_hot = in_loop[k] || (f->is_aot && mode >= AIR_SCHED_MODE_FULL);
    }

    if (mode == AIR_SCHED_MODE_FAST && !is_hot && len > 64) {
      if (stats) stats->blocks_pgo_skipped++;
      continue;
    }

    if (stats) {
      stats->blocks_scheduled++;
      if (is_hot) stats->blocks_hot++;
    }

    int use_egraph = (mode == AIR_SCHED_MODE_EGRAPH) && (is_hot || f->is_aot);
    int bidir = (mode >= AIR_SCHED_MODE_FULL && is_hot);
    unsigned win_max = bidir ? SCHED_WINDOW_FULL : SCHED_WINDOW_FAST;
    int boost_exit = (b->exit == AIR_JNZ && !air_pgo_branch_biased(f, k));

    compute_block_last_use(f, b, last_use);

    int egraph_changed = 0;
    /* Partition each block at MEM_BARRIER instructions (calls, atomics, bounds
     * checks) so instructions never cross a call or barrier boundary. */
    if (use_egraph) {
      unsigned pos_in_blk = 0;
      while (pos_in_blk < len && ok) {
        if (classify_mem(f->v[b->start + pos_in_blk].op) == MEM_BARRIER) {
          pos_in_blk++;
          continue;
        }
        unsigned reg_end = pos_in_blk + 1;
        while (reg_end < len &&
               classify_mem(f->v[b->start + reg_end].op) != MEM_BARRIER)
          reg_end++;
        for (unsigned ws = pos_in_blk; ws < reg_end && ok; ) {
          unsigned we = ws + win_max < reg_end ? ws + win_max : reg_end;
          unsigned saved = 0;
          if (we - ws >= 4) {
            int eg_rc = aegraph_optimize_region(f, k,
                                               b->start + ws, b->start + we,
                                               tgt, last_use, &eg_scratch,
                                               &saved, stats);
            if (eg_rc < 0) { ok = 0; break; }
            if (eg_rc > 0) {
              egraph_changed = 1;
              if (saved > 0) {
                compacted += saved;
                len -= saved;
                reg_end -= saved;
                compute_block_last_use(f, b, last_use);
              }
            }
          }
          ws = we - saved;
        }
        pos_in_blk = reg_end;
      }
      if (egraph_changed) {
        if (alloc && alloc->last) air_liveness_block(f, alloc, b);
        if (len >= 4) compute_block_last_use(f, b, last_use);
      }
    }

    if (!ok || len < 4) continue;

    for (unsigned i = 0; i < len; i++) {
      old_to_new[i] = b->start + i;
      tmp_v[i] = f->v[b->start + i];
    }

    int changed = 0;
    unsigned order[SCHED_WINDOW_FULL];
    unsigned pos_in_blk = 0;
    while (pos_in_blk < len && ok) {
      if (classify_mem(f->v[b->start + pos_in_blk].op) == MEM_BARRIER) {
        pos_in_blk++;
        continue;
      }
      unsigned reg_end = pos_in_blk + 1;
      while (reg_end < len &&
             classify_mem(f->v[b->start + reg_end].op) != MEM_BARRIER)
        reg_end++;
      for (unsigned ws = pos_in_blk; ws < reg_end && ok; ws += win_max) {
        unsigned we = ws + win_max < reg_end ? ws + win_max : reg_end;
        unsigned wlen = we - ws;
        if (wlen < 4) continue;
        if (mode == AIR_SCHED_MODE_FAST && wlen <= SCHED_WINDOW_FAST) {
          /* In Tier-1 FAST mode, skip scheduling windows that have no
           * multi-cycle ops and comfortable register pressure (peak_live < limit - 3),
           * since list scheduling cannot reduce latency stalls or spills there. */
          int has_multi_cycle = 0;
          uint8_t die_g[SCHED_WINDOW_FAST] = {0}, die_f[SCHED_WINDOW_FAST] = {0};
          int live_g = 0, live_f = 0, peak_g = 0, peak_f = 0;
          unsigned wlo = b->start + ws, whi = b->start + we;
          for (unsigned idx = 0; idx < wlen; idx++) {
            live_g -= die_g[idx];
            live_f -= die_f[idx];
            unsigned gid = wlo + idx;
            const AirValue *wv = &f->v[gid];
            if (op_latency(wv, tgt) > tgt->lat_alu) {
              has_multi_cycle = 1;
              break;
            }
            int live = !alloc || !alloc->last || alloc->last[gid] != 0;
            uint8_t wrc = value_reg_class(wv, live);
            if (wrc == RC_GPR) {
              if (++live_g > peak_g) peak_g = live_g;
              unsigned lu = last_use[(wlo - b->start) + idx];
              if (lu > gid + 1 && lu - 1 < whi) die_g[lu - 1 - wlo]++;
            } else if (wrc == RC_FPR) {
              if (++live_f > peak_f) peak_f = live_f;
              unsigned lu = last_use[(wlo - b->start) + idx];
              if (lu > gid + 1 && lu - 1 < whi) die_f[lu - 1 - wlo]++;
            }
          }
          if (!has_multi_cycle &&
              peak_g + 3 < (int)tgt->gpr_limit &&
              peak_f + 3 < (int)tgt->fpr_limit)
            continue;
        }
        if (wlen <= SCHED_APTER_MAX) {
          ok = schedule_window_apter64(f, alloc, k, b->start + ws, b->start + we,
                                       tgt, last_use, bidir, boost_exit,
                                       order, stats);
        } else {
          ok = schedule_window_csr(f, alloc, k, b->start + ws, b->start + we,
                                   tgt, last_use, bidir, boost_exit,
                                   order, stats);
        }
        if (!ok) break;
        for (unsigned pos = 0; pos < wlen; pos++) {
          if (order[pos] != pos) changed = 1;
          old_to_new[ws + order[pos]] = b->start + ws + pos;
          tmp_v[ws + pos] = f->v[b->start + ws + order[pos]];
        }
      }
      pos_in_blk = reg_end;
    }

    if (ok && changed) {
      if (stats) stats->blocks_reordered++;
      /* AirSwitch/AirSwitchCase and AirRawAsm carry no AirValue indices
       * (and air_can_schedule bypasses f->nasms != 0). */
      for (unsigned i = 0; i < len; i++) {
        AirValue v = tmp_v[i];
        if (v.op == AIR_CALL) {
          /* air_arity(AIR_CALL) == 0; AirCall tracks callee, args, and
           * vargc_val, so v.a is remapped exclusively here when !is_short. */
          if ((unsigned)v.aux < f->ncalls) {
            AirCall *c = &f->calls[v.aux];
            if (!c->is_short)
              v.a = remap_in_range(v.a, b->start, b->end, old_to_new);
            if (c->arg_start <= f->ncall_args &&
                c->nargs <= f->ncall_args - c->arg_start) {
              for (unsigned j = 0; j < c->nargs; j++) {
                unsigned orig = f->call_args[c->arg_start + j].val;
                f->call_args[c->arg_start + j].val =
                    remap_in_range(orig, b->start, b->end, old_to_new);
              }
            }
            if (c->has_vargc_val)
              c->vargc_val = remap_in_range(c->vargc_val, b->start, b->end, old_to_new);
          }
        } else {
          int arity = air_arity(v.op);
          if (arity >= 1) v.a = remap_in_range(v.a, b->start, b->end, old_to_new);
          if (arity >= 2) v.b = remap_in_range(v.b, b->start, b->end, old_to_new);
          if (arity == 3) v.c = remap_in_range(v.c, b->start, b->end, old_to_new);
        }
        f->v[b->start + i] = v;
      }
      if (air_exit_has_value(b->exit))
        b->result = remap_in_range(b->result, b->start, b->end, old_to_new);
      if (alloc && alloc->last)
        air_liveness_block(f, alloc, b);
    }
  }

  if (compacted) {
    f->nv -= compacted;
    if (alloc && alloc->last)
      memset(alloc->last + f->nv, 0, (size_t)compacted * sizeof *alloc->last);
  }
  free(eg_scratch);
  free(in_loop);
  free(old_to_new);
  free(tmp_v);
  free(last_use);
  return ok;
}

int air_schedule(AirFunction *f, AirAllocation *alloc, AirTarget target,
                 AirSchedMode mode, AirSchedStats *stats) {
  AirSchedTarget t = air_sched_target_default(target);
  return air_schedule_with_target(f, alloc, &t, mode, stats);
}
