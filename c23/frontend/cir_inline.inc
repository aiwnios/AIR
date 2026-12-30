/* Strictly costed intra-TU CIR CFG inliner, run right before cir_sroa_module()
 * and scoped_mem2reg so inlined callee locals promote directly to SSA registers.
 *
 * Targets small internal (static / static inline / always_inline) helpers that
 * AST expression-inlining skips (e.g. refcount/stackref/freelist fast/slow
 * helpers with guarded slow-path calls, memcpy-based unaligned loads/stores,
 * bitfield/hash helpers, small multi-block/switch helpers) while capping
 * per-caller and whole-TU growth to avoid I-cache bloat. */

enum {
  CIR_INLINE_MAX_INSTS = 352,
  CIR_INLINE_HINT_INSTS = 288,
  CIR_INLINE_LEAF_INSTS = 56,
  CIR_INLINE_MAX_BLOCKS = 64,
  CIR_INLINE_MAX_IDS = 352,
  CIR_INLINE_MAX_HOME = 64,
  CIR_INLINE_MAX_PARAMS = 16,
  CIR_INLINE_MAX_CALLER_GROWTH = 512,
  CIR_INLINE_MAX_CALLER_INSTS = 16384,
  CIR_INLINE_MAX_CALLER_BLOCKS = 1024,
  CIR_INLINE_LEAF_CALLER_INSTS = 32768,
  CIR_INLINE_LEAF_CALLER_BLOCKS = 1024,
  CIR_INLINE_MAX_MULTI_PER_CALLER = 20,
  CIR_INLINE_MAX_TOTAL_PER_CALLER = 64,
  CIR_INLINE_MAX_STRAIGHT_AGG_SITES = 128,
  CIR_INLINE_MAX_LEAF_PER_CALLER = 2048,
  /* A huge dispatch function has many short, disjoint paths. Admit only
   * small private leaves and separately bounded conditional record helpers. */
  CIR_INLINE_DISPATCH_BLOCKS = 16384,
  CIR_INLINE_DISPATCH_INSTS = 163840,
  CIR_INLINE_MAX_CALLER_IDS = 262144,
  CIR_INLINE_DISPATCH_GROWTH = 12288,
  CIR_INLINE_DISPATCH_SITES = 768,
  CIR_INLINE_DISPATCH_BRANCH_SITES = 96,
  CIR_INLINE_DISPATCH_BRANCH_GROWTH = 4096,
  CIR_INLINE_DISPATCH_GUARD_SITES = 320,
  CIR_INLINE_DISPATCH_GUARD_GROWTH = 16384,
  CIR_INLINE_DISPATCH_LOOP_SITES = 16,
  /* Bounded budgets for inline-hinted / hot-loop fast/slow guarded-call
   * helpers and whole-TU growth so giant dispatchers get refcount/freelist
   * helpers inlined without unbounded .text bloat. */
  CIR_INLINE_HINT_NORMAL_BLOCKS = 2048,
  CIR_INLINE_HINT_NORMAL_SITES = 256,
  CIR_INLINE_HINT_NORMAL_GROWTH = 8192,
  CIR_INLINE_HINT_DISPATCH_SITES = 1024,
  CIR_INLINE_HINT_DISPATCH_GROWTH = 49152,
  CIR_INLINE_MAX_TU_GROWTH = 131072,
  CIR_INLINE_MAX_POOL_LOCALS = 8,
  CIR_INLINE_POOL_SLOTS = 16,
  CIR_INLINE_POOL_THRESHOLD = 4,
  /* Single-caller non-escaped static functions inline with zero net TU
   * code-size growth (original definition is DCE'd), subject to bounded
   * caller caps so compile time never regresses. */
  CIR_INLINE_SINGLE_MAX_INSTS = 2048,
  CIR_INLINE_SINGLE_MAX_BLOCKS = 256,
  CIR_INLINE_SINGLE_MAX_IDS = 1600,
  CIR_INLINE_SINGLE_MAX_CALLS = 96,
  CIR_INLINE_SINGLE_MAX_HOME = 256,
  CIR_INLINE_SINGLE_CALLER_BLOCKS = 1024,
  CIR_INLINE_SINGLE_CALLER_INSTS = 8192,
  CIR_INLINE_SINGLE_CALLER_IDS = 32768,
};

_Static_assert(CIR_INLINE_MAX_IDS <= UINT16_MAX && CIR_INLINE_MAX_INSTS <= UINT16_MAX,
               "aggregate copy indices must fit in CirInlineInfo");
_Static_assert(CIR_INLINE_MAX_BLOCKS <= 64,
               "CFG bitmasks in cir_inline_screen use uint64_t");

typedef struct {
  const CirFn *fn;
  unsigned total_insts;
  unsigned eff_insts;
  unsigned nlocals;
  unsigned nreturns;
  unsigned ncalls;
  bool eligible;
  bool single_caller;
  bool non_internal;
  bool single_block_leaf;
  bool tiny_guard_call;
  bool small_loop_hint;
  bool has_backedge;
  bool has_indirect_call;
  bool agg_result, aggregate;
  CirId direct_ret_local;
  uint16_t param_mutated;
  /* Indices fit in uint16_t under the bounded callee screen. */
  uint16_t alias_local[CIR_INLINE_MAX_PARAMS];
  uint16_t alias_copy_pos[CIR_INLINE_MAX_PARAMS];
  /* Read-only scalar/pointer parameter homes (`local = LOCAL; STORE(local, param)`
   * read only via matching `LOAD(local)`): elided during inlining so caller `&x`
   * arguments do not lose `private_bytes` when stored into a dead param home. */
  uint16_t scalar_alias_local[CIR_INLINE_MAX_PARAMS];
  uint16_t scalar_alias_pos[CIR_INLINE_MAX_PARAMS];
  /* Single-store non-escaping scalar temporaries: elided completely to pure
   * SSA values so inlined helpers allocate zero unnecessary CIR_LOCAL slots. */
  uint8_t nsdef;
  uint16_t sdef_local[CIR_INLINE_MAX_PARAMS];
  uint16_t sdef_val[CIR_INLINE_MAX_PARAMS];
  uint16_t sdef_block[CIR_INLINE_MAX_PARAMS];
  uint16_t sdef_pos[CIR_INLINE_MAX_PARAMS];
  /* Multi-store non-escaping scalar locals defined before read in block 0 of a
   * multi-block callee: safe to pool across disjoint same-depth call sites. */
  uint8_t npool_locals;
  uint16_t pool_local[CIR_INLINE_MAX_POOL_LOCALS];
  CirType pool_type[CIR_INLINE_MAX_POOL_LOCALS];
} CirInlineInfo;

typedef struct {
  CirType ty;
  CirId local;
  uint8_t depth;
  bool is_ret;
} CirInlinePoolSlot;

typedef struct {
  CirInlinePoolSlot slots[CIR_INLINE_POOL_SLOTS];
  unsigned count;
  unsigned fresh_ret;
  unsigned fresh_local;
  bool aggressive_pool;
} CirInlinePool;

static bool cir_inline_type_ok(CirType t, bool allow_void) {
  if (t.kind == CIR_VOID) return allow_void;
  if (t.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) return false;
  if (t.abi == CIR_ABI_X87 || t.abi == CIR_ABI_COMPLEX_X87) return false;
  if (t.kind == CIR_FLOAT && t.bits > 64) return false;
  if (t.kind == CIR_AGG) return t.size > 0 && t.size <= CIR_INLINE_MAX_HOME &&
                                t.align <= CIR_INLINE_MAX_HOME;
  return true;
}

static bool cir_inline_scalar_local_type(CirType t, unsigned lsz) {
  if (t.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) return false;
  if (t.abi) return false;
  if (t.kind != CIR_INT && t.kind != CIR_PTR && t.kind != CIR_FLOAT) return false;
  return (lsz == 1 || lsz == 2 || lsz == 4 || lsz == 8) && t.size == lsz;
}

static void cir_inline_screen(const CirFn *f, CirInlineInfo *out, bool guarded,
                              bool allow_non_internal) {
  *out = (CirInlineInfo){.fn = f};
  if (!f || (!f->internal && !allow_non_internal) || f->noipa || f->noinline ||
      f->weak || f->section || f->variadic || f->has_alloca || f->ms_abi ||
      f->gnu_setjmp || (f->source_heat == FE_HEAT_COLD && !f->always_inline))
    return;
  if (!f->internal && (f->preserve_none || f->has_musttail)) return;
  bool hinted = f->internal && (f->inline_hint || f->always_inline);
  size_t max_blocks = !f->internal ? 24u
                    : f->always_inline ? 56u
                    : f->inline_hint ? 32u
                    : (guarded ? 16u : 8u);
  if (!f->len || f->len > max_blocks ||
      !f->next_id || f->next_id > CIR_INLINE_MAX_IDS ||
      !cir_inline_type_ok(f->result, true))
    return;
  bool any_agg_param = false;
  for (size_t p = 0; p < f->nparams; p++) {
    if (!cir_inline_type_ok(f->params[p], false)) return;
    if (f->params[p].kind == CIR_AGG) any_agg_param = true;
  }
  if (any_agg_param && f->nparams > CIR_INLINE_MAX_PARAMS) return;
  /* Aggregate helpers have
   * extra entry copies and field-address instructions removed by SROA. */
  out->aggregate = any_agg_param || f->result.kind == CIR_AGG;
  if (!f->internal && f->next_id > 192) return;
  if (f->internal && !out->aggregate && !hinted && f->next_id > 128) return;

  unsigned total = 0, nlocals = 0, nreturns = 0, ncalls = 0;
  for (size_t b = 0; b < f->len; b++) {
    if (!f->blocks[b].len) return;
    total += (unsigned)f->blocks[b].len;
  }
  unsigned max_insts = !f->internal ? 176u
                     : f->always_inline ? (unsigned)CIR_INLINE_MAX_INSTS
                     : f->inline_hint ? (unsigned)CIR_INLINE_HINT_INSTS
                     : out->aggregate ? 112u
                     : guarded ? 96u : 56u;
  if (!total || total > max_insts) return;

  bool seen[CIR_INLINE_MAX_IDS + 1] = {false};
  bool home[CIR_INLINE_MAX_IDS + 1] = {false};
  bool homeptr[CIR_INLINE_MAX_IDS + 1] = {false};
  bool home_used[CIR_INLINE_MAX_IDS + 1] = {false};
  bool fresh_vec[CIR_INLINE_MAX_IDS + 1] = {false};
  unsigned local_size[CIR_INLINE_MAX_IDS + 1] = {0};
  uint8_t param_of[CIR_INLINE_MAX_IDS + 1] = {0};
  bool param_direct[CIR_INLINE_MAX_IDS + 1] = {false};
  uint8_t alias_of[CIR_INLINE_MAX_IDS + 1] = {0};
  CirId alias_root[CIR_INLINE_MAX_IDS + 1] = {0};
  uint16_t alias_pos[CIR_INLINE_MAX_IDS + 1] = {0};
  uint8_t scalar_param_of[CIR_INLINE_MAX_IDS + 1] = {0};
  uint8_t salias_of[CIR_INLINE_MAX_IDS + 1] = {0};
  uint16_t salias_pos[CIR_INLINE_MAX_IDS + 1] = {0};
  /* Per-local scalar-only tracking for single-store SSA elision & pooling. */
  uint8_t sloc_ok[CIR_INLINE_MAX_IDS + 1] = {0};
  uint8_t sloc_stores[CIR_INLINE_MAX_IDS + 1] = {0};
  uint8_t sloc_loads[CIR_INLINE_MAX_IDS + 1] = {0};
  uint8_t sloc_def_b[CIR_INLINE_MAX_IDS + 1] = {0};
  uint16_t sloc_def_k[CIR_INLINE_MAX_IDS + 1] = {0};
  CirId sloc_def_v[CIR_INLINE_MAX_IDS + 1] = {0};
  uint8_t sloc_b0_state[CIR_INLINE_MAX_IDS + 1] = {0}; /* 1=stored first in b0, 2=read before store */
  CirType sloc_ty[CIR_INLINE_MAX_IDS + 1];
  memset(sloc_ty, 0, sizeof sloc_ty);

  uint64_t succ[CIR_INLINE_MAX_BLOCKS] = {0};
  uint64_t pred[CIR_INLINE_MAX_BLOCKS] = {0};
  bool block_ext_write[CIR_INLINE_MAX_BLOCKS] = {false};
  uint16_t param_mutated = 0, direct_uses = 0;
  bool has_ext_write = false, has_backedge = false;
  bool has_entry_call = false, has_indirect_call = false, has_switch = false;
  CirId single_ret_a = 0;

  for (size_t b = 0; b < f->len; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->type.flags & (CIR_VOLATILE | CIR_ATOMIC)) {
        if (i->op != CIR_ATOMIC_OP || i->imm != C_ATOMIC_LOAD ||
            (i->type.flags & (CIR_VOLATILE | CIR_SEG_MASK))) return;
      }
      if (i->id >= f->next_id || i->a >= f->next_id || i->b >= f->next_id)
        return;
      if ((i->a && !seen[i->a]) || (i->b && !seen[i->b]) || (i->id && seen[i->id]))
        return;
      /* Ensure no callee CIR_LOCAL (or derived pointer) escapes the callee.
       * By-value CIR_AGG call arguments copy the object and do not escape it. */
      if (i->op == CIR_CALL && i->call) {
        has_ext_write = true;
        block_ext_write[b] = true;
        for (unsigned z = 0; z < i->call->nargs; z++) {
          CirId arg = i->call->args[z];
          if (!arg || arg >= f->next_id || !seen[arg]) return;
          salias_of[arg] = 0;
          sloc_ok[arg] = 0;
          if (param_of[arg]) direct_uses |= (uint16_t)(1u << (param_of[arg] - 1u));
          bool by_val_agg = i->call->arg_types &&
                            i->call->arg_types[z].kind == CIR_AGG;
          if ((home[arg] || homeptr[arg]) && !by_val_agg) return;
        }
      }
      if (i->op == CIR_VECTOR_BLENDV && i->call) {
        for (unsigned z = 0; z < i->call->nargs; z++) {
          CirId arg = i->call->args[z];
          if (!arg || arg >= f->next_id || !seen[arg]) return;
          salias_of[arg] = 0;
          sloc_ok[arg] = 0;
        }
      }
      if (i->op == CIR_SELECT && i->yes && i->yes < f->next_id) {
        salias_of[i->yes] = 0;
        sloc_ok[i->yes] = 0;
      }
      bool derive = (i->op == CIR_PTRADD || i->op == CIR_CAST);
      bool from_home = false;
      uint8_t derived_param = 0;
      CirId derived_alias = 0;
      for (int o = 0; o < 2; o++) {
        CirId v = o ? i->b : i->a;
        if (!v) continue;
        if (param_of[v]) {
          if (!(o && i->op == CIR_COPY && home[i->a]))
            direct_uses |= (uint16_t)(1u << (param_of[v] - 1u));
          if (derive && !o) derived_param = param_of[v];
          if (!o && (i->op == CIR_STORE || i->op == CIR_COPY ||
                     (i->op == CIR_VECTOR_MEM && i->b)))
            param_mutated |= (uint16_t)(1u << (param_of[v] - 1u));
        }
        if (alias_root[v]) {
          if (derive && !o) derived_alias = alias_root[v];
          if (!o && (i->op == CIR_STORE || i->op == CIR_COPY ||
                     (i->op == CIR_VECTOR_MEM && i->b)))
            alias_of[alias_root[v]] = 0;
        }
        if (!(home[v] || homeptr[v])) continue;
        if (!o && (i->op == CIR_LOAD || i->op == CIR_STORE)) continue;
        if (i->op == CIR_COPY) continue;
        if (i->op == CIR_RETURN && (home[v] || fresh_vec[v]) &&
            f->result.kind == CIR_AGG) continue;
        if (i->op == CIR_VECTOR_CMP || i->op == CIR_VECTOR_MOVEMASK ||
            i->op == CIR_VECTOR_SHR_BYTES || i->op == CIR_VECTOR_BITWISE ||
            i->op == CIR_VECTOR_MOVNTDQ || i->op == CIR_VECTOR_LANE ||
            i->op == CIR_VECTOR_MEM || i->op == CIR_VECTOR_BLENDV) continue;
        if (derive) { from_home = true; continue; }
        return;
      }
      if (i->op == CIR_STORE && (home[i->b] || homeptr[i->b])) return;
      if (i->op == CIR_RETURN && homeptr[i->a] && !fresh_vec[i->a]) return;
      if (i->op == CIR_RETURN && home[i->a] && f->result.kind != CIR_AGG) return;
      if ((i->op == CIR_STORE || i->op == CIR_COPY ||
           (i->op == CIR_VECTOR_MEM && i->b)) &&
          !(home[i->a] || homeptr[i->a])) {
        has_ext_write = true;
        block_ext_write[b] = true;
      }
      if (i->op == CIR_VECTOR_MOVNTDQ) {
        has_ext_write = true;
        block_ext_write[b] = true;
      }
      /* A vector/aggregate return literal is an identity cast of its own
       * complete local (including the CIR_CAST emitted when a CIR_AGG-returning
       * sub-helper was inlined into this function). Keep field addresses and
       * borrowed parameter homes ineligible. */
      bool literal = i->op == CIR_CAST && home[i->a] && !alias_root[i->a] &&
          local_size[i->a] == i->type.size &&
          (i->type.abi == AIR_ABI_AVX256 || i->type.abi == AIR_ABI_SSE128 ||
           (f->result.kind == CIR_AGG && cir_type_identical(i->type, f->result)));
      if (i->id && (i->op == CIR_VECTOR_LANE || i->op == CIR_VECTOR_SPLAT ||
                    i->op == CIR_VECTOR_BLENDV ||
                    (i->op == CIR_VECTOR_MEM && !i->b) ||
                    (i->op == CIR_CAST && i->type.kind == CIR_AGG &&
                     i->type.size == f->result.size &&
                     (fresh_vec[i->a] || literal))))
        fresh_vec[i->id] = true;

      /* Track pure direct scalar load/store usage on each CIR_LOCAL. */
      if (i->b && sloc_ok[i->b]) sloc_ok[i->b] = 0;
      if (i->a && sloc_ok[i->a]) {
        if (i->op == CIR_STORE && cir_inline_scalar_local_type(i->type, local_size[i->a])) {
          if (sloc_ty[i->a].kind && !cir_type_identical(sloc_ty[i->a], i->type)) {
            sloc_ok[i->a] = 0;
          } else {
            sloc_ty[i->a] = i->type;
            if (sloc_stores[i->a] < 255) sloc_stores[i->a]++;
            if (sloc_stores[i->a] == 1) {
              sloc_def_b[i->a] = (uint8_t)b;
              sloc_def_k[i->a] = (uint16_t)k;
              sloc_def_v[i->a] = i->b;
            }
            if (b == 0 && !sloc_b0_state[i->a]) sloc_b0_state[i->a] = 1;
          }
        } else if (i->op == CIR_LOAD && !i->b &&
                   cir_inline_scalar_local_type(i->type, local_size[i->a])) {
          if (sloc_ty[i->a].kind && !cir_type_identical(sloc_ty[i->a], i->type)) {
            sloc_ok[i->a] = 0;
          } else {
            sloc_ty[i->a] = i->type;
            if (sloc_loads[i->a] < 255) sloc_loads[i->a]++;
            if (b == 0 && !sloc_b0_state[i->a]) sloc_b0_state[i->a] = 2;
          }
        } else {
          sloc_ok[i->a] = 0;
        }
      }

      /* Recognize entry read-only aggregate param copy:
       * local = CIR_LOCAL(sz); CIR_COPY(local, param, sz). */
      if (b == 0 && i->op == CIR_COPY && home[i->a] && !home_used[i->a] &&
          param_direct[i->b] && i->type.kind == CIR_AGG &&
          i->type.size == f->params[param_of[i->b] - 1u].size &&
          local_size[i->a] == i->type.size) {
        alias_of[i->a] = param_of[i->b];
        alias_root[i->a] = i->a;
        alias_pos[i->a] = (uint16_t)k;
      }
      /* Recognize entry read-only scalar/pointer param home:
       * local = CIR_LOCAL(sz); CIR_STORE(local, param); only direct matching CIR_LOAD(local). */
      if (i->a && salias_of[i->a]) {
        unsigned sp = salias_of[i->a] - 1u;
        if (i->op != CIR_LOAD || i->b ||
            !cir_type_identical(i->type, f->params[sp]))
          salias_of[i->a] = 0;
      }
      if (i->b && salias_of[i->b]) salias_of[i->b] = 0;
      if (b == 0 && k < CIR_INLINE_MAX_INSTS && i->op == CIR_STORE &&
          home[i->a] && !home_used[i->a] && scalar_param_of[i->b] &&
          cir_type_identical(i->type, f->params[scalar_param_of[i->b] - 1u]) &&
          local_size[i->a] == i->type.size) {
        salias_of[i->a] = scalar_param_of[i->b];
        salias_pos[i->a] = (uint16_t)k;
      }
      if (i->a && home[i->a]) home_used[i->a] = true;
      if (i->b && home[i->b]) home_used[i->b] = true;
      if (from_home && i->id) homeptr[i->id] = true;
      if (derived_param && i->id) param_of[i->id] = derived_param;
      if (derived_alias && i->id) alias_root[i->id] = derived_alias;

      switch (i->op) {
      case CIR_PARAM:
        if (b || i->imm >= f->nparams || !cir_type_identical(i->type, f->params[i->imm]))
          return;
        if (i->type.kind == CIR_AGG && i->id) {
          param_of[i->id] = (uint8_t)(i->imm + 1u);
          param_direct[i->id] = true;
        } else if (i->type.kind != CIR_AGG && i->id && i->imm < CIR_INLINE_MAX_PARAMS &&
                   !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC))) {
          scalar_param_of[i->id] = (uint8_t)(i->imm + 1u);
        }
        break;
      case CIR_LOCAL:
        if (!i->id || i->imm > CIR_INLINE_MAX_HOME || i->hi > CIR_INLINE_MAX_HOME)
          return;
        home[i->id] = true;
        local_size[i->id] = (unsigned)i->imm;
        if (i->imm == 1 || i->imm == 2 || i->imm == 4 || i->imm == 8)
          sloc_ok[i->id] = 1;
        nlocals++;
        break;
      case CIR_RETURN:
        if (k + 1 != bb->len) return;
        if (f->result.kind == CIR_VOID) {
          if (i->a) return;
        } else {
          if (!i->a) return;
          if (f->result.kind == CIR_AGG && alias_root[i->a])
            alias_of[alias_root[i->a]] = 0;
          single_ret_a = i->a;
        }
        nreturns++;
        break;
      case CIR_JUMP:
        if (k + 1 != bb->len || !i->yes || i->yes > f->len || i->a || i->b) return;
        succ[b] |= UINT64_C(1) << (i->yes - 1u);
        pred[i->yes - 1u] |= UINT64_C(1) << b;
        break;
      case CIR_BRANCH:
        if (k + 1 != bb->len || !i->yes || i->yes > f->len ||
            !i->no || i->no > f->len || !i->a || i->b)
          return;
        succ[b] |= (UINT64_C(1) << (i->yes - 1u)) | (UINT64_C(1) << (i->no - 1u));
        pred[i->yes - 1u] |= UINT64_C(1) << b;
        pred[i->no - 1u] |= UINT64_C(1) << b;
        break;
      case CIR_SWITCH:
        if (k + 1 != bb->len || !i->dispatch || !i->dispatch->cases ||
            !i->dispatch->count || !i->a || i->b ||
            !i->dispatch->fallback || i->dispatch->fallback > f->len)
          return;
        if (f->len > (f->always_inline ? 56u : hinted ? 24u : guarded ? 16u : 8u)) return;
        has_switch = true;
        succ[b] |= UINT64_C(1) << (i->dispatch->fallback - 1u);
        pred[i->dispatch->fallback - 1u] |= UINT64_C(1) << b;
        for (size_t c = 0; c < i->dispatch->count; c++) {
          CirId tgt = i->dispatch->cases[c].target;
          if (!tgt || tgt > f->len) return;
          succ[b] |= UINT64_C(1) << (tgt - 1u);
          pred[tgt - 1u] |= UINT64_C(1) << b;
        }
        break;
      case CIR_UNREACHABLE:
      case CIR_SOURCE_UNREACHABLE:
        if (k + 1 != bb->len) return;
        break;
      case CIR_CALL:
        /* Direct or indirect call (e.g. cold slow-path _Py_Dealloc or
         * destructor callback inside PyStackRef_CLOSE_SPECIALIZED). */
        if (i->b || (i->sym ? i->a != 0 : !i->a || i->call_flags)) return;
        if (i->call_flags & (CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL)) return;
        if (i->call_flags & (CIR_CALL_VARIADIC | CIR_CALL_MS_ABI | CIR_CALL_RETURNS_TWICE))
          return;
        if (i->sym && !strcmp(i->sym, f->name)) return;
        if (!i->sym) has_indirect_call = true;
        if (b == 0) has_entry_call = true;
        has_ext_write = true;
        block_ext_write[b] = true;
        if (i->call) {
          if (i->call->nargs > 8) return;
          for (unsigned z = 0; z < i->call->nargs; z++)
            if (i->call->args[z] >= f->next_id || !seen[i->call->args[z]]) return;
        }
        ncalls++;
        if (ncalls > (hinted ? 12u : out->aggregate ? 8u : guarded ? 4u : 2u))
          return;
        break;
      case CIR_ATOMIC_OP:
        /* Only loads have one address and no additional value IDs.
         * Clone the atomic operation itself, never a plain load. */
        if (i->imm != C_ATOMIC_LOAD || i->b) return;
        break;
      case CIR_SYMBOL: case CIR_TLS_ADDR: case CIR_LOAD: case CIR_STORE:
      case CIR_COPY: case CIR_CONST: case CIR_FCONST: case CIR_CAST:
      case CIR_ADD: case CIR_SUB: case CIR_MUL: case CIR_DIV: case CIR_MOD:
      case CIR_SHL: case CIR_SHR: case CIR_AND: case CIR_OR: case CIR_XOR:
      case CIR_NEG: case CIR_BNOT: case CIR_EQ: case CIR_NE: case CIR_LT:
      case CIR_LE: case CIR_GT: case CIR_GE: case CIR_PTRADD:
      case CIR_BIT_INTRINSIC: case CIR_X64_CRC32: case CIR_X64_BMI:
      case CIR_VECTOR_CMP: case CIR_VECTOR_MOVEMASK: case CIR_VECTOR_SHR_BYTES:
      case CIR_VECTOR_BITWISE: case CIR_VECTOR_MOVNTDQ:
      case CIR_VECTOR_LANE: case CIR_VECTOR_SPLAT: case CIR_VECTOR_MEM:
      case CIR_VECTOR_BLENDV: case CIR_SELECT:
      case CIR_PREFETCH: case CIR_X64_PAUSE:
        break;
      default:
        return;
      }
      if (i->id) seen[i->id] = true;
    }
  }
  if (!nreturns) return;
  /* Do not blindly duplicate large (>=9-block) multi-exit (3+ return) pure
   * decision/switch trees at dynamic call sites when not in guarded mode. */
  if (!guarded && !ncalls && nreturns >= 3 && f->len > 8) return;
  if (nreturns > 1 && f->result.kind != CIR_VOID &&
      (!f->result.size || f->result.size > CIR_INLINE_MAX_HOME))
    return;

  /* Exact <=64-block reachability, acyclicity (C23 emits if/else merge blocks
   * out of index order, so target <= b+1 is not a loop), dominators, and
   * external-write dataflow. */
  uint64_t reach = UINT64_C(1);
  for (;;) {
    uint64_t prev = reach;
    for (size_t b = 0; b < f->len; b++)
      if (reach & (UINT64_C(1) << b)) reach |= succ[b];
    if (reach == prev) break;
  }
  uint64_t acyclic = 0;
  for (;;) {
    uint64_t prev = acyclic;
    for (size_t b = 0; b < f->len; b++) {
      if (!(reach & (UINT64_C(1) << b)) || (acyclic & (UINT64_C(1) << b))) continue;
      if ((succ[b] & ~acyclic) == 0) acyclic |= UINT64_C(1) << b;
    }
    if (acyclic == prev) break;
  }
  has_backedge = ((reach & ~acyclic) != 0);
  uint64_t dom[CIR_INLINE_MAX_BLOCKS] = {0};
  dom[0] = UINT64_C(1);
  for (size_t b = 1; b < f->len; b++) dom[b] = reach;
  for (bool ch = true; ch;) {
    ch = false;
    for (size_t b = 1; b < f->len; b++) {
      if (!(reach & (UINT64_C(1) << b))) continue;
      uint64_t p = pred[b] & reach;
      uint64_t inter = p ? reach : 0u;
      for (size_t q = 0; q < f->len; q++)
        if (p & (UINT64_C(1) << q)) inter &= dom[q];
      uint64_t nd = inter | (UINT64_C(1) << b);
      if (nd != dom[b]) { dom[b] = nd; ch = true; }
    }
  }
  /* ext_in[b]: true iff some reachable path from entry to start of block b
   * executes an external store/call before entering block b. */
  bool ext_in[CIR_INLINE_MAX_BLOCKS] = {false};
  if (has_ext_write) {
    for (bool ch = true; ch;) {
      ch = false;
      for (size_t b = 0; b < f->len; b++) {
        if (!(reach & (UINT64_C(1) << b))) continue;
        if (!ext_in[b] && !block_ext_write[b]) continue;
        uint64_t s = succ[b];
        for (size_t t = 0; t < f->len; t++) {
          if ((s & (UINT64_C(1) << t)) && !ext_in[t]) { ext_in[t] = true; ch = true; }
        }
      }
    }
  }

  /* Refine external-write conflict for aggregate params & alias_locals:
   * if a read-only aggregate param is ONLY read on paths before any external
   * write/call (e.g. PyStackRef_CLOSE_SPECIALIZED reading ref.bits before
   * decrementing refcnt or calling dealloc), no copy local is needed! */
  uint16_t param_read_after_ext = 0;
  bool alias_read_after_ext[CIR_INLINE_MAX_IDS + 1] = {false};
  if (has_ext_write && out->aggregate) {
    for (size_t b = 0; b < f->len; b++) {
      const CirBlock *bb = &f->blocks[b];
      bool seen_ext = ext_in[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        bool is_ext = (i->op == CIR_CALL) || (i->op == CIR_VECTOR_MOVNTDQ) ||
                      ((i->op == CIR_STORE || i->op == CIR_COPY ||
                        (i->op == CIR_VECTOR_MEM && i->b)) &&
                       !(home[i->a] || homeptr[i->a]));
        bool active_ext = seen_ext || is_ext;
        if (active_ext) {
          if (i->op == CIR_CALL && i->call) {
            for (unsigned z = 0; z < i->call->nargs; z++) {
              CirId arg = i->call->args[z];
              if (param_of[arg])
                param_read_after_ext |= (uint16_t)(1u << (param_of[arg] - 1u));
              if (alias_root[arg])
                alias_read_after_ext[alias_root[arg]] = true;
            }
          }
          for (int o = 0; o < 2; o++) {
            CirId v = o ? i->b : i->a;
            if (!v) continue;
            if (param_of[v] && !(o && i->op == CIR_COPY && home[i->a]))
              param_read_after_ext |= (uint16_t)(1u << (param_of[v] - 1u));
            if (alias_root[v])
              alias_read_after_ext[alias_root[v]] = true;
          }
        }
        if (is_ext) seen_ext = true;
      }
    }
  }

  unsigned n_alias = 0;
  for (CirId id = 1; id < f->next_id; id++) {
    if (!alias_of[id]) continue;
    if (has_ext_write && alias_read_after_ext[id]) continue;
    unsigned p = alias_of[id] - 1u;
    if (p < CIR_INLINE_MAX_PARAMS && !out->alias_local[p]) {
      out->alias_local[p] = id;
      out->alias_copy_pos[p] = alias_pos[id];
      sloc_ok[id] = 0;
      n_alias++;
    }
  }

  unsigned n_salias = 0;
  for (CirId id = 1; id < f->next_id; id++) {
    if (!salias_of[id]) continue;
    unsigned p = salias_of[id] - 1u;
    if (p < CIR_INLINE_MAX_PARAMS && !out->scalar_alias_local[p]) {
      out->scalar_alias_local[p] = id;
      out->scalar_alias_pos[p] = salias_pos[id];
      sloc_ok[id] = 0;
      n_salias++;
    }
  }

  /* Validate single-store scalar locals (SSA elision) and multi-store entry-def
   * scalar locals (cross-site slot pooling). */
  bool sdef_cand[CIR_INLINE_MAX_IDS + 1] = {false};
  for (CirId id = 1; id < f->next_id; id++) {
    if (!sloc_ok[id]) continue;
    if (sloc_stores[id] == 1 && (!has_backedge || sloc_def_b[id] == 0) &&
        (reach & (UINT64_C(1) << sloc_def_b[id])) && sloc_def_k[id] < CIR_INLINE_MAX_INSTS &&
        sloc_def_v[id] && sloc_def_v[id] < f->next_id)
      sdef_cand[id] = true;
  }
  for (size_t b = 0; b < f->len; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_LOAD && i->a < f->next_id && sdef_cand[i->a]) {
        uint8_t db = sloc_def_b[i->a];
        uint16_t dk = sloc_def_k[i->a];
        /* Require CFG dominance AND block-index order so re-screening the
         * caller after bottom-up inlining always sees def before use. */
        if (!(reach & (UINT64_C(1) << b)) || !(dom[b] & (UINT64_C(1) << db)) ||
            db > b || (b == db && k <= dk))
          sdef_cand[i->a] = false;
      }
    }
  }
  unsigned n_sdef_insts = 0;
  for (CirId id = 1; id < f->next_id; id++) {
    if (sdef_cand[id] && out->nsdef < CIR_INLINE_MAX_PARAMS) {
      unsigned slot = out->nsdef++;
      out->sdef_local[slot] = (uint16_t)id;
      out->sdef_val[slot] = (uint16_t)sloc_def_v[id];
      out->sdef_block[slot] = sloc_def_b[id];
      out->sdef_pos[slot] = sloc_def_k[id];
      n_sdef_insts += 2u + (unsigned)sloc_loads[id];
    } else if (sloc_ok[id] && !has_backedge && f->len > 1 && sloc_stores[id] >= 1 &&
               sloc_loads[id] >= 1 && sloc_b0_state[id] == 1 &&
               out->npool_locals < CIR_INLINE_MAX_POOL_LOCALS) {
      unsigned slot = out->npool_locals++;
      out->pool_local[slot] = (uint16_t)id;
      out->pool_type[slot] = sloc_ty[id];
    }
  }

  unsigned saved = n_salias * 3u + n_alias * 2u + n_sdef_insts;
  unsigned eff_total = total > saved ? total - saved : 1u;
  unsigned elided_locals = n_salias + n_alias + out->nsdef;

  out->total_insts = total;
  out->eff_insts = eff_total;
  out->nlocals = nlocals > elided_locals ? nlocals - elided_locals : 0;
  out->nreturns = nreturns;
  out->ncalls = ncalls;
  out->has_backedge = has_backedge;
  out->has_indirect_call = has_indirect_call;
  out->agg_result = (f->result.kind == CIR_AGG);
  /* -fconserve-stack can bind an aggregate directly to CIR_PARAM. Only copy
   * when the parameter is mutated or read after an external write/call. */
  out->param_mutated = param_mutated | param_read_after_ext;
  if (out->agg_result && nreturns == 1 && single_ret_a &&
      ((home[single_ret_a] && local_size[single_ret_a] >= f->result.size) ||
       fresh_vec[single_ret_a])) {
    bool is_alias = false;
    for (unsigned p = 0; p < CIR_INLINE_MAX_PARAMS; p++)
      if (out->alias_local[p] == single_ret_a) is_alias = true;
    if (!is_alias) out->direct_ret_local = single_ret_a;
  }
  out->eligible = true;
  out->non_internal = !f->internal;
  out->single_block_leaf = (f->len == 1 && nreturns == 1 && ncalls == 0 &&
                            eff_total <= (out->aggregate ? CIR_INLINE_LEAF_INSTS : 40));
  /* Small acyclic fast/slow helpers (refcount, stackref, freelist alloc/free)
   * whose calls live strictly on guarded non-entry branches. */
  out->tiny_guard_call = (!has_backedge && !has_entry_call && !has_switch &&
                          f->len <= 10 && ncalls <= 2 && out->nlocals <= 4 &&
                          eff_total <= (hinted ? 96u : 48u));
  /* Small loop-containing hinted helpers (e.g. _PyFrame_Initialize,
   * _PyFrame_PushUnchecked, _PyFrame_ClearLocals) suitable for bounded
   * inlining into hot callers and dispatchers. */
  out->small_loop_hint = (has_backedge && !has_switch &&
                          f->len <= (f->internal ? 14u : 22u) &&
                          ncalls <= 3 && out->nlocals <= 8 &&
                          eff_total <= (hinted ? 192u : 160u) &&
                          (hinted || !f->internal));
}

/* Screen a non-recursive, non-address-taken single-caller static function that
 * exceeds multi-caller caps or contains loops / address-taken locals. Inlining
 * it at its sole call site and DCE'ing the original yields zero net code growth. */
static void cir_inline_screen_single(const CirFn *f, CirInlineInfo *out) {
  *out = (CirInlineInfo){.fn = f};
  if (!f || !f->internal || f->noipa || f->noinline || f->weak || f->retain ||
      f->section || f->variadic || f->has_alloca || f->ms_abi || f->gnu_setjmp ||
      f->preserve_none || f->has_musttail ||
      (f->name && strstr(f->name, "__air_spec_")) ||
      (f->source_heat == FE_HEAT_COLD && !f->always_inline))
    return;
  if (!f->len || f->len > CIR_INLINE_SINGLE_MAX_BLOCKS ||
      !f->next_id || f->next_id > CIR_INLINE_SINGLE_MAX_IDS ||
      !cir_inline_type_ok(f->result, true))
    return;
  bool any_agg_param = false;
  uint16_t agg_params = 0;
  for (size_t p = 0; p < f->nparams; p++) {
    if (!cir_inline_type_ok(f->params[p], false)) return;
    if (f->params[p].kind == CIR_AGG) {
      if (p >= CIR_INLINE_MAX_PARAMS) return;
      any_agg_param = true;
      agg_params |= (uint16_t)(1u << p);
    }
  }
  unsigned total = 0;
  for (size_t b = 0; b < f->len; b++) {
    if (!f->blocks[b].len) return;
    total += (unsigned)f->blocks[b].len;
    if (total > CIR_INLINE_SINGLE_MAX_INSTS) return;
  }
  if (!total) return;

  size_t nids = (size_t)f->next_id + 1u;
  uint8_t *defd = calloc(nids, 1);
  uint8_t *home = calloc(nids, 1);
  uint8_t *homeptr = calloc(nids, 1);
  if (!defd || !home || !homeptr) { free(defd); free(home); free(homeptr); return; }

  unsigned nlocals = 0, nreturns = 0, ncalls = 0;
  bool has_indirect_call = false;
  bool ok = true;
  for (size_t b = 0; b < f->len && ok; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->type.flags & (CIR_VOLATILE | CIR_ATOMIC)) {
        if (i->op != CIR_ATOMIC_OP || i->imm != C_ATOMIC_LOAD ||
            (i->type.flags & (CIR_VOLATILE | CIR_SEG_MASK))) { ok = false; break; }
      }
      if (i->id >= f->next_id || i->a >= f->next_id || i->b >= f->next_id) {
        ok = false; break;
      }
      if (i->id) {
        if (defd[i->id]) { ok = false; break; }
        defd[i->id] = 1;
      }
      switch (i->op) {
      case CIR_PARAM:
        if (b || i->imm >= f->nparams || !cir_type_identical(i->type, f->params[i->imm]))
          ok = false;
        break;
      case CIR_LOCAL:
        if (!i->id || i->imm > CIR_INLINE_SINGLE_MAX_HOME ||
            i->hi > CIR_INLINE_SINGLE_MAX_HOME) { ok = false; break; }
        home[i->id] = 1;
        nlocals++;
        break;
      case CIR_RETURN:
        if (k + 1 != bb->len) { ok = false; break; }
        if (f->result.kind == CIR_VOID) {
          if (i->a) ok = false;
        } else {
          if (!i->a) ok = false;
        }
        nreturns++;
        break;
      case CIR_JUMP:
        if (k + 1 != bb->len || !i->yes || i->yes > f->len || i->a || i->b) ok = false;
        break;
      case CIR_BRANCH:
        if (k + 1 != bb->len || !i->yes || i->yes > f->len ||
            !i->no || i->no > f->len || !i->a || i->b) ok = false;
        break;
      case CIR_SWITCH:
        if (k + 1 != bb->len || !i->dispatch || !i->dispatch->cases ||
            !i->dispatch->count || !i->a || i->b ||
            !i->dispatch->fallback || i->dispatch->fallback > f->len) {
          ok = false; break;
        }
        for (size_t c = 0; c < i->dispatch->count; c++) {
          CirId tgt = i->dispatch->cases[c].target;
          if (!tgt || tgt > f->len) { ok = false; break; }
        }
        break;
      case CIR_UNREACHABLE:
      case CIR_SOURCE_UNREACHABLE:
        if (k + 1 != bb->len) ok = false;
        break;
      case CIR_CALL:
        if (i->b || (i->sym ? i->a != 0 : !i->a || i->call_flags)) { ok = false; break; }
        if (i->call_flags & (CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL |
                             CIR_CALL_VARIADIC | CIR_CALL_MS_ABI | CIR_CALL_RETURNS_TWICE)) {
          ok = false; break;
        }
        if (i->sym && !strcmp(i->sym, f->name)) { ok = false; break; }
        if (!i->sym) has_indirect_call = true;
        if (i->call) {
          if (i->call->nargs > 16) { ok = false; break; }
          for (unsigned z = 0; z < i->call->nargs; z++)
            if (!i->call->args[z] || i->call->args[z] >= f->next_id) { ok = false; break; }
        }
        ncalls++;
        if (ncalls > CIR_INLINE_SINGLE_MAX_CALLS) ok = false;
        break;
      case CIR_ATOMIC_OP:
        if (i->imm != C_ATOMIC_LOAD || i->b) ok = false;
        break;
      case CIR_SELECT:
        if (!i->yes || i->yes >= f->next_id) ok = false;
        break;
      case CIR_VECTOR_BLENDV:
        if (i->call) {
          for (unsigned z = 0; z < i->call->nargs; z++)
            if (!i->call->args[z] || i->call->args[z] >= f->next_id) { ok = false; break; }
        }
        break;
      case CIR_SYMBOL: case CIR_TLS_ADDR: case CIR_LOAD: case CIR_STORE:
      case CIR_COPY: case CIR_CONST: case CIR_FCONST: case CIR_CAST:
      case CIR_ADD: case CIR_SUB: case CIR_MUL: case CIR_DIV: case CIR_MOD:
      case CIR_SHL: case CIR_SHR: case CIR_AND: case CIR_OR: case CIR_XOR:
      case CIR_NEG: case CIR_BNOT: case CIR_EQ: case CIR_NE: case CIR_LT:
      case CIR_LE: case CIR_GT: case CIR_GE: case CIR_PTRADD:
      case CIR_BIT_INTRINSIC: case CIR_X64_CRC32: case CIR_X64_BMI:
      case CIR_VECTOR_CMP: case CIR_VECTOR_MOVEMASK: case CIR_VECTOR_SHR_BYTES:
      case CIR_VECTOR_BITWISE: case CIR_VECTOR_MOVNTDQ:
      case CIR_VECTOR_LANE: case CIR_VECTOR_SPLAT: case CIR_VECTOR_MEM:
      case CIR_PREFETCH: case CIR_X64_PAUSE:
        break;
      default:
        ok = false;
        break;
      }
      if (!ok) break;
    }
  }
  if (!ok || !nreturns ||
      (nreturns > 1 && f->result.kind != CIR_VOID &&
       (!f->result.size || f->result.size > CIR_INLINE_MAX_HOME))) {
    free(defd); free(home); free(homeptr);
    return;
  }
  /* Verify all referenced operand IDs are defined and never return a pointer
   * to a callee local (fixpoint handles out-of-order loop blocks). */
  for (unsigned step = 0; step < 3; step++) {
    bool ch = false;
    for (size_t b = 0; b < f->len && ok; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if ((i->a && !defd[i->a]) || (i->b && !defd[i->b]) ||
            (i->op == CIR_SELECT && !defd[i->yes])) { ok = false; break; }
        if ((i->op == CIR_CALL || i->op == CIR_VECTOR_BLENDV) && i->call) {
          for (unsigned z = 0; z < i->call->nargs; z++)
            if (!defd[i->call->args[z]]) { ok = false; break; }
        }
        if (i->id && (i->op == CIR_PTRADD || i->op == CIR_CAST) &&
            (home[i->a] || homeptr[i->a]) && !homeptr[i->id]) {
          homeptr[i->id] = 1;
          ch = true;
        }
      }
    }
    if (!ok || !ch) break;
  }
  for (size_t b = 0; b < f->len && ok; b++) {
    const CirBlock *bb = &f->blocks[b];
    const CirInst *t = &bb->inst[bb->len - 1u];
    if (t->op == CIR_RETURN && t->a) {
      if (homeptr[t->a]) ok = false;
      if (home[t->a] && f->result.kind != CIR_AGG) ok = false;
    }
  }
  free(defd); free(home); free(homeptr);
  if (!ok) return;

  out->total_insts = total;
  out->eff_insts = total;
  out->nlocals = nlocals;
  out->nreturns = nreturns;
  out->ncalls = ncalls;
  out->has_indirect_call = has_indirect_call;
  out->agg_result = (f->result.kind == CIR_AGG);
  out->aggregate = any_agg_param || out->agg_result;
  /* Conservatively copy any aggregate parameter into a callee-scoped local. */
  out->param_mutated = agg_params;
  out->single_caller = true;
  out->eligible = true;
}

/* A single test on a register-sized record is common in dispatch handlers.
 * Permit either two returns or one guarded arm joining the other return.
 * No backedges, nested control flow or foreign calling conventions. */
static bool cir_inline_dispatch_branch(const CirInlineInfo *ci) {
  const CirFn *f = ci->fn;
  if (!ci->eligible || !ci->aggregate || f->len != 3 || ci->total_insts > 64 ||
      ci->nlocals > 5 || ci->ncalls > 1 || f->nparams > 4 ||
      !c23_dispatch_ordinary_abi(f)) return false;
  if (ci->agg_result && !dispatch_integer_aggregate(f->result)) return false;
  for (size_t p = 0; p < f->nparams; p++)
    if (f->params[p].kind == CIR_AGG && !dispatch_integer_aggregate(f->params[p]))
      return false;
  const CirBlock *b = f->blocks;
  const CirInst *test = &b[0].inst[b[0].len - 1];
  if (test->op != CIR_BRANCH || !((test->yes == 2 && test->no == 3) ||
                                  (test->yes == 3 && test->no == 2))) return false;
  const CirInst *left = &b[1].inst[b[1].len - 1];
  const CirInst *right = &b[2].inst[b[2].len - 1];
  return (left->op == CIR_RETURN && right->op == CIR_RETURN) ||
         (left->op == CIR_JUMP && left->yes == 3 && right->op == CIR_RETURN) ||
         (right->op == CIR_JUMP && right->yes == 2 && left->op == CIR_RETURN);
}

/* Small predicates and guarded side effects left after expanding leaf
 * helpers. Keep these separate from the record-return splice budget.
 * A dispatcher can have hundreds of sites but executes few per path. */
static bool cir_inline_dispatch_guard(const CirInlineInfo *ci) {
  const CirFn *f = ci->fn;
  if (!ci->eligible || ci->agg_result || f->len > 10 || ci->total_insts > 96 ||
      ci->ncalls > 2 || f->nparams > 4 || !c23_dispatch_ordinary_abi(f)) return false;
  for (size_t p = 0; p < f->nparams; ++p)
    if (f->params[p].kind == CIR_AGG && !dispatch_integer_aggregate(f->params[p]))
      return false;
  for (size_t b = 0; b < f->len; ++b) {
    const CirBlock *bb = f->blocks + b;
    const CirInst *t = &bb->inst[bb->len - 1];
    if (t->op == CIR_SWITCH || (t->op == CIR_JUMP && t->yes <= b + 1) ||
        (t->op == CIR_BRANCH && (t->yes <= b + 1 || t->no <= b + 1))) return false;
  }
  return true;
}

static bool cir_inline_site_ok(const CirFn *caller, const CirInst *site,
                               const CirInlineInfo *ci) {
  if (!ci->eligible || ci->fn == caller) return false;
  if (caller->x64_isa != ci->fn->x64_isa) return false;
  if (ci->non_internal) {
    if (site->op != CIR_CALL || !site->sym || site->a || site->b ||
        (site->call_flags & (CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL)))
      return false;
  } else if (!cir_private_direct_call(site)) {
    return false;
  }
  if (site->call_flags & (CIR_CALL_VARIADIC | CIR_CALL_MS_ABI | CIR_CALL_RETURNS_TWICE))
    return false;
  if (!cir_type_identical(ci->fn->result, site->type)) return false;
  if (ci->fn->result.kind != CIR_VOID && !site->id) return false;
  if (ci->fn->nparams != cir_nargs(site)) return false;
  const CirType *at = cir_arg_types(site);
  for (size_t p = 0; p < ci->fn->nparams; p++)
    if (!at || !cir_type_identical(ci->fn->params[p], at[p])) return false;
  return true;
}

static bool cir_inline_prepend_locals(CirFn *to, const CirInst *locals, size_t nloc) {
  if (!nloc) return true;
  CirBlock *eb = &to->blocks[0];
  size_t need = eb->len + nloc;
  if (need < eb->len) return false;
  if (need > eb->cap) {
    size_t ncap = eb->cap ? eb->cap : 16;
    while (ncap < need) {
      if (ncap > SIZE_MAX / 2) return false;
      ncap *= 2;
    }
    if (ncap > SIZE_MAX / sizeof *eb->inst) return false;
    CirInst *p = realloc(eb->inst, ncap * sizeof *eb->inst);
    if (!p) return false;
    eb->inst = p;
    eb->cap = ncap;
  }
  memmove(eb->inst + nloc, eb->inst, eb->len * sizeof *eb->inst);
  memcpy(eb->inst, locals, nloc * sizeof *eb->inst);
  eb->len += nloc;
  return true;
}

static bool cir_inline_clone_inst(CirInst *dst, const CirInst *src,
                                  const CirId *ids, size_t block_base,
                                  SrcLoc call_loc) {
  CirInst i = *src;
  i.loc = call_loc;
  if (i.op == CIR_JUMP) {
    i.yes = (CirId)(block_base + i.yes);
  } else if (i.op == CIR_BRANCH) {
    i.yes = (CirId)(block_base + i.yes);
    i.no = (CirId)(block_base + i.no);
  } else if (i.op == CIR_SWITCH && i.dispatch) {
    CirSwitch *sw = fe_alloc(sizeof *sw);
    CirSwitchCase *cs = fe_alloc(i.dispatch->count * sizeof *cs);
    sw->fallback = (CirId)(block_base + i.dispatch->fallback);
    sw->count = i.dispatch->count;
    for (size_t c = 0; c < i.dispatch->count; c++) {
      cs[c] = i.dispatch->cases[c];
      cs[c].target = (CirId)(block_base + cs[c].target);
    }
    sw->cases = cs;
    i.dispatch = sw;
  } else if ((i.op == CIR_CALL || i.op == CIR_VECTOR_BLENDV) && i.call && i.call->nargs) {
    /* A source-only annotation can leave a zero-argument call descriptor.
       It is immutable and carries no value IDs. Borrow it rather than
       treating cir_call_alloc(0)'s canonical NULL as a failed clone after
       committing the caller's block splice. */
    CirCall *nc = cir_call_remap_args(i.call, ids);
    if (!nc) return false;
    nc->native_ieee_fma = i.call->native_ieee_fma;
    nc->contracted_expression = i.call->contracted_expression;
    nc->llvm_shape_index = i.call->llvm_shape_index;
    i.call = nc;
  }
  i.a = ids[i.a];
  i.b = ids[i.b];
  if (i.op == CIR_SELECT) i.yes = ids[i.yes];
  if (i.id) i.id = ids[i.id];
  *dst = i;
  return true;
}

static CirId cir_inline_pool_find(CirInlinePool *pool, CirType ty, uint8_t depth,
                                  bool is_ret, uint32_t *used_mask) {
  if (!pool) return 0;
  for (unsigned k = 0; k < pool->count; k++) {
    if ((*used_mask) & (1u << k)) continue;
    CirInlinePoolSlot *s = &pool->slots[k];
    if (s->is_ret != is_ret) continue;
    if (!is_ret && s->depth != depth) continue;
    if (cir_type_identical(s->ty, ty)) {
      *used_mask |= (1u << k);
      return s->local;
    }
  }
  return 0;
}

static void cir_inline_pool_add(CirInlinePool *pool, CirType ty, CirId local,
                                uint8_t depth, bool is_ret, uint32_t *used_mask) {
  if (!pool || pool->count >= CIR_INLINE_POOL_SLOTS) return;
  unsigned idx = pool->count++;
  pool->slots[idx] = (CirInlinePoolSlot){
      .ty = ty, .local = local, .depth = depth, .is_ret = is_ret,
  };
  *used_mask |= (1u << idx);
}

/* Splice a callee into caller `to` at block `bidx`, instruction `pos`.
 * For single-block leaves, splices directly in-place with no block split;
 * for multi-block callees, splits the block and appends the callee CFG +
 * continuation block. Callee CIR_LOCALs are hoisted to caller entry block
 * (or elided / pooled into reusable scalar slots). */
static bool cir_inline_one_ex(CirFn *to, size_t bidx, size_t pos,
                              const CirInlineInfo *ci, size_t *next_pos_out,
                              CirInlinePool *pool, uint8_t call_depth,
                              unsigned ptr_bits) {
  const CirFn *from = ci->fn;
  if (!to || bidx >= to->len || pos >= to->blocks[bidx].len) return false;
  if (to->next_id > UINT_MAX - from->next_id - CIR_INLINE_MAX_PARAMS - 4) return false;

  const CirInst call = to->blocks[bidx].inst[pos];
  const bool big_callee = ci->single_caller || from->next_id > CIR_SPEC_MAX_CLONE_IDS;
  CirId ids_stack[CIR_SPEC_MAX_CLONE_IDS + 1];
  CirId *ids = ids_stack;
  if (from->next_id > CIR_SPEC_MAX_CLONE_IDS) {
    ids = calloc((size_t)from->next_id + 1u, sizeof *ids);
    if (!ids) return false;
  } else {
    memset(ids_stack, 0, ((size_t)from->next_id + 1u) * sizeof *ids_stack);
  }
  CirInst hoisted_stack[CIR_INLINE_MAX_IDS + CIR_INLINE_MAX_PARAMS + 2];
  CirInst *hoisted = hoisted_stack;
  size_t hoisted_cap = sizeof hoisted_stack / sizeof hoisted_stack[0];
  if (ci->nlocals + CIR_INLINE_MAX_PARAMS + 2 > hoisted_cap) {
    hoisted_cap = (size_t)ci->nlocals + CIR_INLINE_MAX_PARAMS + 4;
    hoisted = malloc(hoisted_cap * sizeof *hoisted);
    if (!hoisted) { if (ids != ids_stack) free(ids); return false; }
  }
  bool ok = false;
  CirInst param_copies[CIR_INLINE_MAX_PARAMS];
  size_t nhoisted = 0, nparam_copies = 0;
  bool skip_b0[CIR_INLINE_MAX_INSTS + 1] = {false};
  CirType ptr_ty = {.kind = CIR_PTR, .bits = ptr_bits,
                    .size = ptr_bits / 8u, .align = ptr_bits / 8u};

  CirId salias_arg[CIR_INLINE_MAX_IDS + 1] = {0};
  uint16_t sdef_src[CIR_INLINE_MAX_IDS + 1] = {0};
  uint16_t sdef_blk[CIR_INLINE_MAX_IDS + 1] = {0};
  uint16_t sdef_k[CIR_INLINE_MAX_IDS + 1] = {0};
  int8_t pool_idx[CIR_INLINE_MAX_IDS + 1];
  if (!big_callee) {
    memset(pool_idx, -1, sizeof pool_idx);
    for (unsigned p = 0; p < CIR_INLINE_MAX_PARAMS; p++) {
      if (ci->alias_local[p] && ci->alias_local[p] < CIR_INLINE_MAX_IDS) {
        ids[ci->alias_local[p]] = cir_arg(&call, p);
        if (ci->alias_copy_pos[p] < CIR_INLINE_MAX_INSTS)
          skip_b0[ci->alias_copy_pos[p]] = true;
      }
      if (ci->scalar_alias_local[p] && ci->scalar_alias_local[p] < CIR_INLINE_MAX_IDS) {
        salias_arg[ci->scalar_alias_local[p]] = cir_arg(&call, p);
        ids[ci->scalar_alias_local[p]] = cir_arg(&call, p);
        if (ci->scalar_alias_pos[p] < CIR_INLINE_MAX_INSTS)
          skip_b0[ci->scalar_alias_pos[p]] = true;
      }
    }
    for (unsigned s = 0; s < ci->nsdef; s++) {
      uint16_t lid = ci->sdef_local[s];
      if (lid < CIR_INLINE_MAX_IDS) {
        sdef_src[lid] = ci->sdef_val[s];
        sdef_blk[lid] = ci->sdef_block[s];
        sdef_k[lid] = ci->sdef_pos[s];
      }
    }
    for (unsigned s = 0; s < ci->npool_locals; s++) {
      if (ci->pool_local[s] < CIR_INLINE_MAX_IDS)
        pool_idx[ci->pool_local[s]] = (int8_t)s;
    }
  }

  /* Save next_id in case defensive checks fail before mutating caller. */
  CirId saved_next_id = to->next_id;
  uint32_t used_pool_mask = 0;

  const bool caller_scope_exact =
      !to->blocks[bidx].scope_mixed &&
      to->blocks[bidx].scope != UINT32_MAX &&
      to->blocks[bidx].scope <= to->nscopes;
  const uint32_t caller_scope = caller_scope_exact ? to->blocks[bidx].scope : 0u;
  const uint32_t inl_scope = caller_scope_exact ? cir_push_scope(to, caller_scope) : 0u;

  /* Pass A: allocate new IDs for params and all non-elided callee defs. */
  for (size_t j = 0; j < from->len; j++) {
    const CirBlock *bb = &from->blocks[j];
    for (size_t n = 0; n < bb->len; n++) {
      const CirInst *i = &bb->inst[n];
      if (i->op == CIR_PARAM) {
        size_t p = (size_t)i->imm;
        if (p < CIR_INLINE_MAX_PARAMS && (ci->param_mutated & (1u << p))) {
          CirId copy_id = to->next_id++;
          CirType pt = from->params[p];
          hoisted[nhoisted++] = (CirInst){
              .op = CIR_LOCAL, .id = copy_id, .type = ptr_ty,
              .imm = pt.size, .hi = pt.align ? pt.align : 1, .loc = call.loc,
          };
          if (inl_scope) cir_set_local_scope(to, copy_id, inl_scope);
          param_copies[nparam_copies++] = (CirInst){
              .op = CIR_COPY, .a = copy_id, .b = cir_arg(&call, p),
              .type = pt, .loc = call.loc,
          };
          ids[i->id] = copy_id;
        } else {
          ids[i->id] = cir_arg(&call, p);
        }
        continue;
      }
      if (i->op == CIR_RETURN) continue;
      if (!big_callee && i->op == CIR_LOCAL && i->id < CIR_INLINE_MAX_IDS && sdef_src[i->id])
        continue;
      if (!big_callee && i->op == CIR_LOAD && i->a < CIR_INLINE_MAX_IDS &&
          (salias_arg[i->a] || sdef_src[i->a]))
        continue;
      if (i->id) {
        if (ids[i->id]) continue;
        if (!big_callee && i->op == CIR_LOCAL && i->id < CIR_INLINE_MAX_IDS &&
            pool_idx[i->id] >= 0 && pool &&
            (pool->aggressive_pool || pool->fresh_local >= CIR_INLINE_POOL_THRESHOLD)) {
          CirType pty = ci->pool_type[pool_idx[i->id]];
          CirId reused = cir_inline_pool_find(pool, pty, call_depth, false, &used_pool_mask);
          if (reused) {
            ids[i->id] = reused;
            continue;
          }
          CirId lid = to->next_id++;
          ids[i->id] = lid;
          CirInst loc = *i;
          loc.id = lid;
          loc.loc = call.loc;
          loc.subop = (uint8_t)((loc.subop & ~CIR_LOCAL_ADDR_TAKEN) |
                                CIR_LOCAL_NO_ESCAPE | CIR_LOCAL_SCALAR);
          hoisted[nhoisted++] = loc;
          cir_inline_pool_add(pool, pty, lid, call_depth, false, &used_pool_mask);
          continue;
        }
        ids[i->id] = to->next_id++;
        if (i->op == CIR_LOCAL) {
          CirInst loc = *i;
          loc.id = ids[i->id];
          loc.loc = call.loc;
          bool is_ret_local = (ci->direct_ret_local && i->id == ci->direct_ret_local);
          if (is_ret_local && call.type.align > loc.hi)
            loc.hi = call.type.align;
          if (!big_callee && i->id < CIR_INLINE_MAX_IDS && pool_idx[i->id] >= 0 && pool) {
            loc.subop = (uint8_t)((loc.subop & ~CIR_LOCAL_ADDR_TAKEN) |
                                  CIR_LOCAL_NO_ESCAPE | CIR_LOCAL_SCALAR);
            pool->fresh_local++;
          }
          hoisted[nhoisted++] = loc;
          uint32_t lscope = is_ret_local ? caller_scope : inl_scope;
          if (lscope) cir_set_local_scope(to, loc.id, lscope);
        }
      }
    }
  }

  /* Pass B: resolve elided salias and single-store scalar local loads. */
  if (!big_callee) {
    for (unsigned step = 0; step < 8; step++) {
      bool unresolved = false, progress = false;
      for (size_t j = 0; j < from->len; j++) {
        const CirBlock *bb = &from->blocks[j];
        for (size_t n = 0; n < bb->len; n++) {
          const CirInst *i = &bb->inst[n];
          if (i->op != CIR_LOAD || !i->id || i->a >= CIR_INLINE_MAX_IDS) continue;
          if (ids[i->id]) continue;
          if (salias_arg[i->a]) {
            ids[i->id] = salias_arg[i->a];
            progress = true;
          } else if (sdef_src[i->a]) {
            CirId v = ids[sdef_src[i->a]];
            if (v) { ids[i->id] = v; progress = true; }
            else unresolved = true;
          }
        }
      }
      if (!unresolved || !progress) break;
    }
    for (size_t j = 0; j < from->len; j++) {
      const CirBlock *bb = &from->blocks[j];
      for (size_t n = 0; n < bb->len; n++) {
        const CirInst *i = &bb->inst[n];
        if (i->op == CIR_LOAD && i->id && i->a < CIR_INLINE_MAX_IDS &&
            (salias_arg[i->a] || sdef_src[i->a]) && !ids[i->id]) {
          to->next_id = saved_next_id;
          goto out;
        }
      }
    }
  }

  const bool is_void = (from->result.kind == CIR_VOID);
  const bool need_agg_ret_home = (ci->agg_result && !ci->direct_ret_local);

  /* Any cost-approved straight-line body can keep its caller block intact. */
  if (from->len == 1 && ci->nreturns == 1 &&
      from->blocks[0].len <= CIR_INLINE_MAX_INSTS) {
    CirId ret_home = 0;
    if (need_agg_ret_home) {
      ret_home = to->next_id++;
      hoisted[nhoisted++] = (CirInst){
          .op = CIR_LOCAL, .id = ret_home, .type = ptr_ty,
          .imm = call.type.size,
          .hi = call.type.align ? call.type.align : 1,
          .loc = call.loc,
      };
      if (caller_scope) cir_set_local_scope(to, ret_home, caller_scope);
    }
    const CirBlock *src = &from->blocks[0];
    CirInst body[CIR_INLINE_MAX_INSTS + CIR_INLINE_MAX_PARAMS + 4];
    size_t nb = 0;
    for (size_t c = 0; c < nparam_copies; c++) body[nb++] = param_copies[c];
    for (size_t n = 0; n < src->len; n++) {
      const CirInst *i = &src->inst[n];
      if (i->op == CIR_PARAM || i->op == CIR_LOCAL) continue;
      if (!big_callee && i->op == CIR_LOAD && i->a < CIR_INLINE_MAX_IDS &&
          (salias_arg[i->a] || sdef_src[i->a])) continue;
      if (!big_callee && i->op == CIR_STORE && i->a < CIR_INLINE_MAX_IDS &&
          sdef_src[i->a] && sdef_blk[i->a] == 0 && sdef_k[i->a] == n) continue;
      if (!big_callee && n < CIR_INLINE_MAX_INSTS && skip_b0[n]) continue;
      if (i->op == CIR_RETURN) {
        if (!is_void) {
          if (need_agg_ret_home) {
            body[nb++] = (CirInst){
                .op = CIR_COPY, .a = ret_home, .b = ids[i->a],
                .type = call.type, .loc = call.loc,
            };
            body[nb++] = (CirInst){
                .op = CIR_CAST, .id = call.id, .type = call.type,
                .a = ret_home, .loc = call.loc,
            };
          } else {
            body[nb++] = (CirInst){
                .op = CIR_CAST, .id = call.id, .type = call.type,
                .a = ids[i->a], .loc = call.loc,
            };
          }
        }
        continue;
      }
      if (!cir_inline_clone_inst(&body[nb++], i, ids, 0, call.loc))
        goto out;
    }
    if (nhoisted && !cir_inline_prepend_locals(to, hoisted, nhoisted))
      goto out;
    if (bidx == 0) pos += nhoisted;
    CirBlock *b = &to->blocks[bidx];
    size_t tail = b->len - pos - 1;
    size_t need = pos + nb + tail;
    if (need > b->cap) {
      size_t ncap = b->cap ? b->cap : 16;
      while (ncap < need) {
        if (ncap > SIZE_MAX / 2) goto out;
        ncap *= 2;
      }
      if (ncap > SIZE_MAX / sizeof *b->inst) goto out;
      CirInst *p = realloc(b->inst, ncap * sizeof *b->inst);
      if (!p) goto out;
      b->inst = p;
      b->cap = ncap;
    }
    if (tail)
      memmove(b->inst + pos + nb, b->inst + pos + 1, tail * sizeof *b->inst);
    if (nb)
      memcpy(b->inst + pos, body, nb * sizeof *b->inst);
    b->len = need;
    if (next_pos_out) *next_pos_out = pos + nb;
    ok = true;
    goto out;
  }

  /* General multi-block CFG splice. */
  const size_t old_blocks = to->len;
  const size_t ncallee = from->len;
  const size_t suffix = old_blocks + ncallee;
  /* The caller-specific growth limit was checked before assigning IDs. */
  if (old_blocks + ncallee + 1 > CIR_INLINE_DISPATCH_BLOCKS) {
    to->next_id = saved_next_id;
    goto out;
  }
  if (old_blocks + ncallee + 1 > to->cap) {
    size_t ncap = to->cap ? to->cap : 8;
    while (ncap < old_blocks + ncallee + 1) {
      if (ncap > SIZE_MAX / 2 / sizeof *to->blocks) goto out;
      ncap *= 2;
    }
    CirBlock *grown = realloc(to->blocks, ncap * sizeof *grown);
    if (!grown) goto out;
    to->blocks = grown;
    to->cap = ncap;
  }

  const bool need_ret_slot = (!is_void && (ci->nreturns > 1 || need_agg_ret_home));
  CirId ret_slot = 0;
  if (need_ret_slot) {
    bool scalar_ret = !ci->agg_result &&
                      (call.type.kind == CIR_INT || call.type.kind == CIR_PTR ||
                       call.type.kind == CIR_FLOAT) &&
                      call.type.size <= 8 && !call.type.abi;
    if (!ci->single_caller && scalar_ret && pool &&
        (pool->aggressive_pool || pool->fresh_ret >= CIR_INLINE_POOL_THRESHOLD)) {
      ret_slot = cir_inline_pool_find(pool, call.type, call_depth, true, &used_pool_mask);
    }
    if (!ret_slot) {
      ret_slot = to->next_id++;
      hoisted[nhoisted++] = (CirInst){
          .op = CIR_LOCAL,
          .id = ret_slot,
          .type = ptr_ty,
          .subop = scalar_ret ? (uint8_t)(CIR_LOCAL_NO_ESCAPE | CIR_LOCAL_SCALAR) : 0,
          .imm = call.type.size,
          .hi = call.type.align ? call.type.align : call.type.size,
          .loc = call.loc,
      };
      /* Pooled return slots are reused by later inline sites in other lexical
       * scopes, so they stay in the function root scope (0) for coloring. */
      bool pooled = false;
      if (!ci->single_caller && scalar_ret && pool) {
        if (pool->aggressive_pool || pool->fresh_ret >= CIR_INLINE_POOL_THRESHOLD) {
          cir_inline_pool_add(pool, call.type, ret_slot, call_depth, true, &used_pool_mask);
          pooled = true;
        } else {
          pool->fresh_ret++;
        }
      }
      if (!pooled && caller_scope) cir_set_local_scope(to, ret_slot, caller_scope);
    }
  }
  if (nhoisted && !cir_inline_prepend_locals(to, hoisted, nhoisted))
    goto out;
  if (bidx == 0) pos += nhoisted;

  memset(to->blocks + old_blocks, 0, (ncallee + 1) * sizeof *to->blocks);
  to->len = old_blocks + ncallee + 1;

  CirBlock *b = &to->blocks[bidx];
  CirBlock *cont = &to->blocks[suffix];
  size_t tail = b->len - pos - 1;
  size_t cont_cap = tail + (need_ret_slot ? 1 : 0) + 1;
  cont->inst = calloc(cont_cap, sizeof *cont->inst);
  if (!cont->inst) goto out;
  size_t cused = 0;
  if (need_ret_slot) {
    if (ci->agg_result) {
      cont->inst[cused++] = (CirInst){
          .op = CIR_CAST, .id = call.id, .type = call.type,
          .a = ret_slot, .loc = call.loc,
      };
    } else {
      cont->inst[cused++] = (CirInst){
          .op = CIR_LOAD, .id = call.id, .type = call.type,
          .a = ret_slot, .loc = call.loc,
      };
    }
  }
  if (tail)
    memcpy(cont->inst + cused, b->inst + pos + 1, tail * sizeof *cont->inst);
  cont->len = cused + tail;
  cont->cap = cont_cap;
  cont->scope = b->scope;
  cont->scope_mixed = b->scope_mixed;

  b->inst[pos] = (CirInst){
      .op = CIR_JUMP, .yes = (CirId)(old_blocks + 1), .loc = call.loc,
  };
  b->len = pos + 1;

  for (size_t j = 0; j < ncallee; j++) {
    const CirBlock *src = &from->blocks[j];
    CirBlock *dst = &to->blocks[old_blocks + j];
    size_t dcap = src->len + (j == 0 ? nparam_copies : 0) + 2;
    dst->inst = calloc(dcap, sizeof *dst->inst);
    if (!dst->inst) goto out;
    dst->scope = inl_scope ? inl_scope : caller_scope;
    dst->scope_mixed = inl_scope ? 0u : 1u;
    size_t used = 0;
    if (j == 0) {
      for (size_t c = 0; c < nparam_copies; c++) dst->inst[used++] = param_copies[c];
    }
    for (size_t n = 0; n < src->len; n++) {
      const CirInst *i = &src->inst[n];
      if (i->op == CIR_PARAM || i->op == CIR_LOCAL) continue;
      if (!big_callee && i->op == CIR_LOAD && i->a < CIR_INLINE_MAX_IDS &&
          (salias_arg[i->a] || sdef_src[i->a])) continue;
      if (!big_callee && i->op == CIR_STORE && i->a < CIR_INLINE_MAX_IDS &&
          sdef_src[i->a] && sdef_blk[i->a] == j && sdef_k[i->a] == n) continue;
      if (!big_callee && j == 0 && n < CIR_INLINE_MAX_INSTS && skip_b0[n]) continue;
      if (i->op == CIR_RETURN) {
        if (!is_void) {
          if (need_ret_slot) {
            dst->inst[used++] = (CirInst){
                .op = ci->agg_result ? CIR_COPY : CIR_STORE,
                .a = ret_slot, .b = ids[i->a],
                .type = call.type, .loc = call.loc,
            };
          } else {
            dst->inst[used++] = (CirInst){
                .op = CIR_CAST, .id = call.id, .a = ids[i->a],
                .type = call.type, .loc = call.loc,
            };
          }
        }
        dst->inst[used++] = (CirInst){
            .op = CIR_JUMP, .yes = (CirId)(suffix + 1), .loc = call.loc,
        };
        continue;
      }
      if (!cir_inline_clone_inst(&dst->inst[used++], i, ids, old_blocks, call.loc))
        goto out;
    }
    dst->len = used;
    dst->cap = dcap;
  }
  if (next_pos_out) *next_pos_out = pos + 1;
  ok = true;
out:
  if (hoisted != hoisted_stack) free(hoisted);
  if (ids != ids_stack) free(ids);
  return ok;
}

static bool cir_inline_one(CirFn *to, size_t bidx, size_t pos,
                           const CirInlineInfo *ci, size_t *next_pos_out) {
  return cir_inline_one_ex(to, bidx, pos, ci, next_pos_out, NULL, 0, 64);
}

/* Devirtualize indirect calls exposed by inlining (e.g. PyStackRef_CLOSE_SPECIALIZED
 * calling a destructor function-pointer argument such as _PyFloat_ExactDealloc,
 * or _PyFreeList_Free calling PyObject_Free) whenever the callee pointer resolves
 * to a known non-weak ordinary SysV function symbol. */
static bool cir_inline_devirt_fn(const CirModule *m, CirFn *f,
                                 const int *all_htab, size_t all_hcap) {
  if (!f || !f->len || !f->next_id || f->next_id > CIR_INLINE_MAX_CALLER_IDS) return false;
  size_t n = (size_t)f->next_id + 1u;
  const char **sym_of = calloc(n, sizeof *sym_of);
  uint8_t *func_sym = calloc(n, 1);
  if (!sym_of || !func_sym) { free(sym_of); free(func_sym); return false; }

  bool changed = false;
  for (size_t b = 0; b < f->len; b++) {
    CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      CirInst *i = &bb->inst[k];
      if (i->op == CIR_SYMBOL && i->id && i->id < n && i->sym && !i->sym_imm) {
        sym_of[i->id] = i->sym;
        func_sym[i->id] = (i->subop & CIR_SYM_FUNC) != 0;
      } else if (i->op == CIR_CAST && i->id && i->id < n &&
                 i->type.kind == CIR_PTR && i->a < n && sym_of[i->a]) {
        sym_of[i->id] = sym_of[i->a];
        func_sym[i->id] = func_sym[i->a];
      } else if (i->op == CIR_CALL && !i->sym && i->a && i->a < n && !i->b &&
                 sym_of[i->a] &&
                 !(i->call_flags & (CIR_CALL_VARIADIC | CIR_CALL_MS_ABI |
                                    CIR_CALL_RETURNS_TWICE | CIR_CALL_PRESERVE_NONE |
                                    CIR_CALL_MUSTTAIL))) {
        int idx = cir_name_index_lookup(m, all_htab, all_hcap, sym_of[i->a]);
        if (idx >= 0) {
          const CirFn *target = m->fns[idx];
          if (!target || target->variadic || target->ms_abi || target->preserve_none)
            continue;
          if (!cir_type_identical(target->result, i->type)) continue;
          if (target->nparams != cir_nargs(i)) continue;
          const CirType *at = cir_arg_types(i);
          bool match = true;
          for (size_t p = 0; p < target->nparams; p++) {
            if (!at || !cir_type_identical(target->params[p], at[p])) {
              match = false;
              break;
            }
          }
          if (!match) continue;
          i->sym = target->name;
          i->a = 0;
          if (target->internal && !target->noipa && !target->weak && !target->section)
            i->call_flags |= CIR_CALL_PRIVATE_DIRECT;
          changed = true;
        } else if (func_sym[i->a]) {
          const CirVisibility *vis = cir_symbol_visibility(m, sym_of[i->a]);
          if (vis && vis->weak_undefined) continue;
          i->sym = sym_of[i->a];
          i->a = 0;
          changed = true;
        }
      }
    }
  }
  free(func_sym);
  free(sym_of);
  return changed;
}

/* Post-inline CIR branch threading for small/medium functions (<=512 blocks):
 * 1. Threads constant scalar return-slot stores into pure branch join blocks
 *    (e.g. `if (!_PyFreeList_Push(...)) dofree(obj);` -> direct jump/tailcall).
 * 2. Threads correlated zero/null-check branches (`if (p) { ... } if (p) { ... }`)
 *    across direct edges and unique-predecessor blocks without modifying `p`.
 * 3. Removes write-only non-escaping scalar locals orphaned by threading. */
typedef struct {
  CirId key;
  CirId nz_tgt;
  CirId z_tgt;
  CirId pre_store_loc; /* optional single CIR_STORE(pre_store_loc, key) at start of block */
  CirInst pre_store_inst;
  bool valid;
  bool is_loc;
} CirZeroBranch;

static bool cir_thread_extract_zero_test(const CirBlock *bb, const uint8_t *is_const,
                                         const uint64_t *cval, const uint8_t *loc_ok,
                                         size_t nids, bool require_pure,
                                         const uint8_t *outside_use,
                                         CirZeroBranch *out) {
  *out = (CirZeroBranch){0};
  if (!bb->len) return false;
  const CirInst *term = &bb->inst[bb->len - 1u];
  if (term->op != CIR_BRANCH || !term->a || term->a >= nids || !term->yes || !term->no)
    return false;
  CirId pre_loc = 0, pre_val = 0;
  CirInst pre_st = {0};
  if (require_pure) {
    if (bb->len > 10) return false;
    for (size_t k = 0; k + 1u < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->id && i->id < nids && outside_use[i->id]) return false;
      if (i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) return false;
      switch (i->op) {
      case CIR_CONST:
        break;
      case CIR_STORE:
        if (k != 0 || pre_loc || !i->a || i->a >= nids || !loc_ok[i->a] ||
            !i->b || i->b >= nids)
          return false;
        pre_loc = i->a;
        pre_val = i->b;
        pre_st = *i;
        break;
      case CIR_LOAD:
        if (!i->a || i->a >= nids || !loc_ok[i->a] || i->b) return false;
        break;
      case CIR_CAST:
        if (i->type.kind != CIR_INT && i->type.kind != CIR_PTR) return false;
        break;
      case CIR_EQ:
      case CIR_NE:
        break;
      default:
        return false;
      }
    }
  }
  CirId cur = term->a;
  bool invert = false;
  for (unsigned hop = 0; hop < 6; hop++) {
    /* Locate definition of `cur` inside `bb` (if any). */
    const CirInst *def = NULL;
    size_t def_pos = 0;
    for (size_t k = 0; k + 1u < bb->len; k++) {
      if (bb->inst[k].id == cur) { def = &bb->inst[k]; def_pos = k; break; }
    }
    if (!def) {
      if (pre_loc && cur != pre_val) return false;
      out->valid = true;
      out->key = cur;
      out->is_loc = false;
      out->pre_store_loc = pre_loc;
      out->pre_store_inst = pre_st;
      out->nz_tgt = invert ? term->no : term->yes;
      out->z_tgt = invert ? term->yes : term->no;
      return true;
    }
    if (def->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) return false;
    if (def->op == CIR_EQ || def->op == CIR_NE) {
      CirId other = 0;
      if (def->b < nids && is_const[def->b] && cval[def->b] == 0) other = def->a;
      else if (def->a < nids && is_const[def->a] && cval[def->a] == 0) other = def->b;
      else return false;
      if (def->op == CIR_EQ) invert = !invert;
      cur = other;
      continue;
    }
    if (def->op == CIR_CAST &&
        (def->type.kind == CIR_INT || def->type.kind == CIR_PTR) &&
        def->a && def->a < nids) {
      /* Preserve zero/non-zero equivalence: only allow same-width/widening or
       * bool-conversion casts (never narrowing integer truncations). */
      bool is_bool = (def->type.flags & CIR_BOOL) != 0;
      if (!is_bool && def->type.size < 8) {
        const CirInst *src = NULL;
        for (size_t k = 0; k < def_pos; k++)
          if (bb->inst[k].id == def->a) { src = &bb->inst[k]; break; }
        if (!src || src->type.size > def->type.size) return false;
      }
      cur = def->a;
      continue;
    }
    if (def->op == CIR_LOAD && def->a && def->a < nids && loc_ok[def->a] && !def->b) {
      bool written_after = false;
      for (size_t k = def_pos + 1u; k + 1u < bb->len; k++) {
        if (bb->inst[k].op == CIR_STORE && bb->inst[k].a == def->a) {
          written_after = true;
          break;
        }
      }
      if (written_after) return false;
      if (pre_loc) {
        if (def->a != pre_loc) return false;
        out->valid = true;
        out->key = pre_val;
        out->is_loc = false;
        out->pre_store_loc = pre_loc;
        out->pre_store_inst = pre_st;
        out->nz_tgt = invert ? term->no : term->yes;
        out->z_tgt = invert ? term->yes : term->no;
        return true;
      }
      out->valid = true;
      out->key = def->a;
      out->is_loc = true;
      out->nz_tgt = invert ? term->no : term->yes;
      out->z_tgt = invert ? term->yes : term->no;
      return true;
    }
    if (!require_pure) {
      out->valid = true;
      out->key = cur;
      out->is_loc = false;
      out->nz_tgt = invert ? term->no : term->yes;
      out->z_tgt = invert ? term->yes : term->no;
      return true;
    }
    return false;
  }
  return false;
}

/* True if block `tb` unconditionally overwrites `loc` before any read of `loc`. */
static bool cir_thread_block_kills_loc(const CirBlock *tb, CirId loc) {
  for (size_t k = 0; k < tb->len; k++) {
    const CirInst *i = &tb->inst[k];
    if (i->op == CIR_STORE && i->a == loc) return true;
    if (i->op == CIR_LOAD && i->a == loc) return false;
  }
  return false;
}

/* Append `st` right before the terminator of block `bb`. */
static bool cir_thread_insert_before_term(CirBlock *bb, CirInst st) {
  if (!bb->len) return false;
  if (bb->len + 1u > bb->cap) {
    size_t ncap = bb->cap ? bb->cap * 2u : 8u;
    if (ncap < bb->len + 1u) ncap = bb->len + 1u;
    CirInst *p = realloc(bb->inst, ncap * sizeof *p);
    if (!p) return false;
    bb->inst = p;
    bb->cap = ncap;
  }
  bb->inst[bb->len] = bb->inst[bb->len - 1u];
  bb->inst[bb->len - 1u] = st;
  bb->len++;
  return true;
}

static bool cir_inline_thread_branches(CirFn *f) {
  if (!f || f->len < 3 || f->len > 512 || !f->next_id || f->next_id > 8192 ||
      f->has_alloca || f->gnu_setjmp)
    return false;
  for (size_t b = 0; b < f->len; b++) {
    const CirBlock *bb = &f->blocks[b];
    if (!bb->len) return false;
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->op == CIR_LABEL_MARK || i->op == CIR_LABEL_ADDR ||
          i->op == CIR_INDIRECT_JUMP || i->op == CIR_FRAME_ADDRESS ||
          cir_returns_twice(i))
        return false;
    }
  }

  size_t nids = (size_t)f->next_id + 1u;
  uint8_t *is_const = calloc(nids, 1);
  uint64_t *cval = calloc(nids, sizeof *cval);
  uint8_t *loc_ok = calloc(nids, 1);
  uint32_t *loc_loads = calloc(nids, sizeof *loc_loads);
  uint32_t *def_blk = calloc(nids, sizeof *def_blk);
  uint8_t *outside_use = calloc(nids, 1);
  CirZeroBranch *pure_zb = calloc(512, sizeof *pure_zb);
  CirZeroBranch *any_zb = calloc(512, sizeof *any_zb);
  uint16_t *pred_cnt = calloc(512, sizeof *pred_cnt);
  uint16_t *uniq_pred = calloc(512, sizeof *uniq_pred);
  if (!is_const || !cval || !loc_ok || !loc_loads || !def_blk || !outside_use ||
      !pure_zb || !any_zb || !pred_cnt || !uniq_pred) {
    free(is_const); free(cval); free(loc_ok); free(loc_loads); free(def_blk);
    free(outside_use); free(pure_zb); free(any_zb); free(pred_cnt); free(uniq_pred);
    return false;
  }

  bool any_changed = false;

  /* 0. Copy-propagate identity / ptr-to-ptr CIR_CASTs (commonly emitted by
   *    1-return inlining) so correlated branch keys match across inlined layers. */
  {
    CirId *rep = calloc(nids, sizeof *rep);
    CirType *ty = calloc(nids, sizeof *ty);
    if (rep && ty) {
      for (size_t b = 0; b < f->len; b++) {
        const CirBlock *bb = &f->blocks[b];
        for (size_t k = 0; k < bb->len; k++) {
          const CirInst *i = &bb->inst[k];
          if (i->id && i->id < nids) ty[i->id] = i->type;
        }
      }
      bool any_rep = false;
      for (size_t b = 0; b < f->len; b++) {
        const CirBlock *bb = &f->blocks[b];
        for (size_t k = 0; k < bb->len; k++) {
          const CirInst *i = &bb->inst[k];
          if (i->op == CIR_CAST && i->id && i->id < nids && i->a && i->a < nids &&
              !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
              !(ty[i->a].flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK))) {
            bool ident = (i->type.kind == CIR_PTR && ty[i->a].kind == CIR_PTR &&
                          i->type.size == ty[i->a].size) ||
                         ((i->type.kind == CIR_INT || i->type.kind == CIR_FLOAT) &&
                          cir_type_identical(i->type, ty[i->a]));
            if (ident) {
              CirId root = i->a;
              while (root < nids && rep[root]) root = rep[root];
              if (root != i->id) {
                rep[i->id] = root;
                any_rep = true;
              }
            }
          }
        }
      }
      if (any_rep) {
        for (size_t b = 0; b < f->len; b++) {
          CirBlock *bb = &f->blocks[b];
          size_t w = 0;
          for (size_t k = 0; k < bb->len; k++) {
            CirInst *i = &bb->inst[k];
            if (i->id && i->id < nids && rep[i->id]) continue;
            if (i->a && i->a < nids && rep[i->a]) i->a = rep[i->a];
            if (i->b && i->b < nids && rep[i->b]) i->b = rep[i->b];
            if (i->op == CIR_SELECT && i->yes && i->yes < nids && rep[i->yes])
              i->yes = rep[i->yes];
            if ((i->op == CIR_CALL || i->op == CIR_VECTOR_BLENDV || i->op == CIR_OVERFLOW) &&
                i->call && i->call->nargs) {
              bool need_clone = false;
              for (unsigned z = 0; z < i->call->nargs; z++)
                if (i->call->args[z] < nids && rep[i->call->args[z]]) {
                  need_clone = true;
                  break;
                }
              if (need_clone) {
                CirCall *nc = fe_alloc(sizeof *nc);
                *nc = *i->call;
                CirId *na = fe_alloc(nc->nargs * sizeof *na);
                for (unsigned z = 0; z < nc->nargs; z++) {
                  CirId a = i->call->args[z];
                  na[z] = (a < nids && rep[a]) ? rep[a] : a;
                }
                nc->args = na;
                i->call = nc;
              }
            }
            if (i->op == CIR_ASM && i->asm_data) {
              CirAsm *ca = i->asm_data;
              for (size_t z = 0; z < ca->nops; z++) {
                if (ca->ops[z].address && ca->ops[z].address < nids && rep[ca->ops[z].address])
                  ca->ops[z].address = rep[ca->ops[z].address];
                if (ca->ops[z].value && ca->ops[z].value < nids && rep[ca->ops[z].value])
                  ca->ops[z].value = rep[ca->ops[z].value];
              }
            }
            if (w != k) bb->inst[w] = bb->inst[k];
            w++;
          }
          bb->len = w;
        }
        any_changed = true;
      }
    }
    free(rep);
    free(ty);
  }

  for (unsigned iter = 0; iter < 5; iter++) {
    size_t nb = f->len;
    if (nb < 3 || nb > 512) break;
    memset(is_const, 0, nids);
    memset(loc_ok, 0, nids);
    memset(loc_loads, 0, nids * sizeof *loc_loads);
    memset(def_blk, 0, nids * sizeof *def_blk);
    memset(outside_use, 0, nids);
    memset(pure_zb, 0, nb * sizeof *pure_zb);
    memset(any_zb, 0, nb * sizeof *any_zb);
    memset(pred_cnt, 0, nb * sizeof *pred_cnt);
    memset(uniq_pred, 0, nb * sizeof *uniq_pred);

    for (size_t b = 0; b < nb; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->id && i->id < nids) def_blk[i->id] = (uint32_t)(b + 1u);
        if (i->op == CIR_CONST && i->id && i->id < nids &&
            (i->type.kind == CIR_INT || i->type.kind == CIR_PTR) &&
            !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
            i->type.size <= 8) {
          is_const[i->id] = 1;
          cval[i->id] = i->type.kind == CIR_INT ? cir_spec_norm(i->imm, i->type) : i->imm;
        } else if (i->op == CIR_CAST && i->id && i->id < nids && i->a && i->a < nids &&
                   is_const[i->a] &&
                   (i->type.kind == CIR_INT || i->type.kind == CIR_PTR) &&
                   !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
                   i->type.size <= 8) {
          is_const[i->id] = 1;
          cval[i->id] = i->type.kind == CIR_INT ? cir_spec_norm(cval[i->a], i->type) : cval[i->a];
        } else if (i->op == CIR_LOCAL && i->id && i->id < nids &&
                   !(i->subop & CIR_LOCAL_ADDR_TAKEN) &&
                   (i->imm == 1 || i->imm == 2 || i->imm == 4 || i->imm == 8)) {
          loc_ok[i->id] = 1;
        }
      }
    }
    for (size_t b = 0; b < nb; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->a && i->a < nids) {
          if (def_blk[i->a] && def_blk[i->a] != (uint32_t)(b + 1u)) outside_use[i->a] = 1;
          if (loc_ok[i->a]) {
            if ((i->op == CIR_LOAD || i->op == CIR_STORE) &&
                !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) &&
                (i->type.kind == CIR_INT || i->type.kind == CIR_PTR) &&
                i->type.size <= 8) {
              if (i->op == CIR_LOAD) loc_loads[i->a]++;
            } else {
              loc_ok[i->a] = 0;
            }
          }
        }
        if (i->b && i->b < nids) {
          if (def_blk[i->b] && def_blk[i->b] != (uint32_t)(b + 1u)) outside_use[i->b] = 1;
          loc_ok[i->b] = 0;
        }
        if (i->op == CIR_SELECT && i->yes && i->yes < nids) {
          if (def_blk[i->yes] && def_blk[i->yes] != (uint32_t)(b + 1u)) outside_use[i->yes] = 1;
          loc_ok[i->yes] = 0;
        }
        for (size_t a = 0; a < cir_nargs(i); a++) {
          CirId arg = cir_arg(i, a);
          if (arg && arg < nids) {
            if (def_blk[arg] && def_blk[arg] != (uint32_t)(b + 1u)) outside_use[arg] = 1;
            loc_ok[arg] = 0;
          }
        }
        const CirAsm *ca = cir_assembly(i);
        if (ca) for (size_t a = 0; a < ca->nops; a++) {
          if (ca->ops[a].address && ca->ops[a].address < nids) {
            outside_use[ca->ops[a].address] = 1;
            loc_ok[ca->ops[a].address] = 0;
          }
          if (ca->ops[a].value && ca->ops[a].value < nids) {
            outside_use[ca->ops[a].value] = 1;
            loc_ok[ca->ops[a].value] = 0;
          }
        }
      }
      const CirInst *t = &bb->inst[bb->len - 1u];
      if (t->op == CIR_JUMP && t->yes >= 1 && t->yes <= nb) {
        pred_cnt[t->yes - 1u]++;
        uniq_pred[t->yes - 1u] = (uint16_t)b;
      } else if (t->op == CIR_BRANCH) {
        if (t->yes >= 1 && t->yes <= nb) {
          pred_cnt[t->yes - 1u]++;
          uniq_pred[t->yes - 1u] = (uint16_t)b;
        }
        if (t->no >= 1 && t->no <= nb) {
          pred_cnt[t->no - 1u]++;
          uniq_pred[t->no - 1u] = (uint16_t)b;
        }
      } else if (t->op == CIR_SWITCH && t->dispatch) {
        if (t->dispatch->fallback >= 1 && t->dispatch->fallback <= nb)
          pred_cnt[t->dispatch->fallback - 1u] += 2;
        for (size_t c = 0; c < t->dispatch->count; c++) {
          CirId ct = t->dispatch->cases[c].target;
          if (ct >= 1 && ct <= nb) pred_cnt[ct - 1u] += 2;
        }
      }
    }

    for (size_t b = 0; b < nb; b++) {
      cir_thread_extract_zero_test(&f->blocks[b], is_const, cval, loc_ok, nids,
                                   true, outside_use, &pure_zb[b]);
      cir_thread_extract_zero_test(&f->blocks[b], is_const, cval, loc_ok, nids,
                                   false, outside_use, &any_zb[b]);
    }

    bool iter_changed = false;

    /* 1. Thread constant scalar store -> pure zero-test block (e.g. ret_slot). */
    for (size_t b = 0; b < nb; b++) {
      CirBlock *bb = &f->blocks[b];
      CirInst *t = &bb->inst[bb->len - 1u];
      if (t->op != CIR_JUMP || t->yes <= 1 || t->yes > nb) continue;
      const CirZeroBranch *zb = &pure_zb[t->yes - 1u];
      if (!zb->valid || !zb->is_loc || zb->pre_store_loc) continue;
      /* Find the last CIR_STORE to zb->key in bb (with no later store to zb->key). */
      for (size_t k = bb->len - 1u; k-- > 0;) {
        const CirInst *si = &bb->inst[k];
        if (si->op == CIR_STORE && si->a == zb->key) {
          if (si->b && si->b < nids && is_const[si->b]) {
            CirId nt = cval[si->b] ? zb->nz_tgt : zb->z_tgt;
            if (nt != t->yes) {
              t->yes = nt;
              iter_changed = true;
            }
          }
          break;
        }
      }
    }

    /* 2. Thread direct correlated branch -> pure zero-test block. */
    for (size_t b = 0; b < nb; b++) {
      if (!any_zb[b].valid) continue;
      CirBlock *bb = &f->blocks[b];
      CirInst *t = &bb->inst[bb->len - 1u];
      if (t->op != CIR_BRANCH) continue;
      const CirZeroBranch *p = &any_zb[b];
      if (p->nz_tgt > 1 && p->nz_tgt <= nb) {
        const CirZeroBranch *q = &pure_zb[p->nz_tgt - 1u];
        if (q->valid && q->key == p->key && q->is_loc == p->is_loc &&
            q->nz_tgt != p->nz_tgt && q->nz_tgt >= 1 && q->nz_tgt <= nb &&
            (!q->pre_store_loc ||
             cir_thread_block_kills_loc(&f->blocks[q->nz_tgt - 1u], q->pre_store_loc))) {
          if (t->yes == p->nz_tgt) t->yes = q->nz_tgt;
          else if (t->no == p->nz_tgt) t->no = q->nz_tgt;
          iter_changed = true;
        }
      }
      if (p->z_tgt > 1 && p->z_tgt <= nb) {
        const CirZeroBranch *q = &pure_zb[p->z_tgt - 1u];
        if (q->valid && q->key == p->key && q->is_loc == p->is_loc &&
            q->z_tgt != p->z_tgt && q->z_tgt >= 1 && q->z_tgt <= nb &&
            (!q->pre_store_loc ||
             cir_thread_block_kills_loc(&f->blocks[q->z_tgt - 1u], q->pre_store_loc))) {
          if (t->yes == p->z_tgt) t->yes = q->z_tgt;
          else if (t->no == p->z_tgt) t->no = q->z_tgt;
          iter_changed = true;
        }
      }
    }

    /* 3. Thread unique-pred block -> pure zero-test block when key unchanged in b. */
    for (size_t b = 1; b < nb; b++) {
      if (pred_cnt[b] != 1) continue;
      CirBlock *bb = &f->blocks[b];
      CirInst *t = &bb->inst[bb->len - 1u];
      if (t->op != CIR_JUMP || t->yes <= 1 || t->yes > nb) continue;
      const CirZeroBranch *q = &pure_zb[t->yes - 1u];
      if (!q->valid) continue;
      unsigned p = uniq_pred[b];
      if (p >= nb || !any_zb[p].valid) continue;
      const CirZeroBranch *pz = &any_zb[p];
      if (pz->key != q->key || pz->is_loc != q->is_loc || pz->nz_tgt == pz->z_tgt)
        continue;
      bool know_nz = (pz->nz_tgt == (CirId)(b + 1u));
      bool know_z = (pz->z_tgt == (CirId)(b + 1u));
      if (!know_nz && !know_z) continue;
      if (q->is_loc) {
        bool mutated = false;
        for (size_t k = 0; k + 1u < bb->len; k++)
          if (bb->inst[k].op == CIR_STORE && bb->inst[k].a == q->key) {
            mutated = true;
            break;
          }
        if (mutated) continue;
      }
      CirId nt = know_nz ? q->nz_tgt : q->z_tgt;
      if (nt != t->yes && nt >= 1 && nt <= nb) {
        if (q->pre_store_loc &&
            !cir_thread_block_kills_loc(&f->blocks[nt - 1u], q->pre_store_loc)) {
          if (!cir_thread_insert_before_term(bb, q->pre_store_inst)) continue;
          t = &bb->inst[bb->len - 1u];
        }
        t->yes = nt;
        iter_changed = true;
      }
    }

    if (!iter_changed) break;
    any_changed = true;
    cir_spec_prune_cfg(f);
  }

  /* 3b. Thread jumps to bare void-return blocks (`CIR_JUMP(ret_blk)` -> `CIR_RETURN`)
   *     so cold tail-position void calls (e.g. `PyObject_Free(obj); return;`)
   *     expose sibling tail calls directly to `c23_sibling_calls`. */
  if (f->result.kind == CIR_VOID) {
    bool void_threaded = false;
    for (size_t b = 0; b < f->len; b++) {
      CirBlock *bb = &f->blocks[b];
      if (bb->len < 2) continue;
      CirInst *t = &bb->inst[bb->len - 1u];
      if (t->op != CIR_JUMP || t->yes <= 1 || t->yes > f->len) continue;
      const CirBlock *tb = &f->blocks[t->yes - 1u];
      if (tb->len == 1 && tb->inst[0].op == CIR_RETURN && !tb->inst[0].a) {
        *t = (CirInst){.op = CIR_RETURN, .type = f->result, .loc = t->loc};
        void_threaded = true;
      }
    }
    if (void_threaded) {
      any_changed = true;
      cir_spec_prune_cfg(f);
    }
  }

  /* 4. Remove write-only non-escaping scalar CIR_LOCALs orphaned by threading. */
  if (any_changed) {
    memset(loc_ok, 0, nids);
    memset(loc_loads, 0, nids * sizeof *loc_loads);
    for (size_t b = 0; b < f->len; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->op == CIR_LOCAL && i->id && i->id < nids &&
            !(i->subop & CIR_LOCAL_ADDR_TAKEN) &&
            (i->imm == 1 || i->imm == 2 || i->imm == 4 || i->imm == 8))
          loc_ok[i->id] = 1;
      }
    }
    for (size_t b = 0; b < f->len; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->a && i->a < nids && loc_ok[i->a]) {
          if (i->op == CIR_STORE && !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)))
            ;
          else if (i->op == CIR_LOAD)
            loc_loads[i->a]++;
          else
            loc_ok[i->a] = 0;
        }
        if (i->b && i->b < nids) loc_ok[i->b] = 0;
        if (i->op == CIR_SELECT && i->yes && i->yes < nids) loc_ok[i->yes] = 0;
        for (size_t a = 0; a < cir_nargs(i); a++) {
          CirId arg = cir_arg(i, a);
          if (arg && arg < nids) loc_ok[arg] = 0;
        }
        const CirAsm *ca = cir_assembly(i);
        if (ca) for (size_t a = 0; a < ca->nops; a++) {
          if (ca->ops[a].address && ca->ops[a].address < nids) loc_ok[ca->ops[a].address] = 0;
          if (ca->ops[a].value && ca->ops[a].value < nids) loc_ok[ca->ops[a].value] = 0;
        }
      }
    }
    for (size_t b = 0; b < f->len; b++) {
      CirBlock *bb = &f->blocks[b];
      size_t w = 0;
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->op == CIR_STORE && i->a && i->a < nids && loc_ok[i->a] && !loc_loads[i->a])
          continue;
        if (i->op == CIR_LOCAL && i->id && i->id < nids && loc_ok[i->id] && !loc_loads[i->id])
          continue;
        if (w != k) bb->inst[w] = bb->inst[k];
        w++;
      }
      bb->len = w;
    }
  }

  free(is_const); free(cval); free(loc_ok); free(loc_loads); free(def_blk);
  free(outside_use); free(pure_zb); free(any_zb); free(pred_cnt); free(uniq_pred);
  return any_changed;
}

/* Remove dead CIR_SYMBOL (and pure CIR_CAST of CIR_SYMBOL) instructions left
 * behind when inlining/devirtualizing a callback helper like
 * PyStackRef_CLOSE_SPECIALIZED(ref, _PyFloat_ExactDealloc). */
static void cir_inline_dce_symbols(CirFn *f) {
  if (!f || !f->len || !f->next_id || f->next_id > CIR_INLINE_MAX_CALLER_IDS) return;
  size_t n = (size_t)f->next_id + 1u;
  uint8_t *used = calloc(n, 1);
  if (!used) return;
  for (unsigned pass = 0; pass < 2; pass++) {
    memset(used, 0, n);
    for (size_t b = 0; b < f->len; b++) {
      const CirBlock *bb = &f->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->a && i->a < n) used[i->a] = 1;
        if (i->b && i->b < n) used[i->b] = 1;
        if (i->op == CIR_SELECT && i->yes && i->yes < n) used[i->yes] = 1;
        for (size_t a = 0; a < cir_nargs(i); a++) {
          CirId arg = cir_arg(i, a);
          if (arg && arg < n) used[arg] = 1;
        }
        const CirAsm *ca = cir_assembly(i);
        if (ca) for (size_t a = 0; a < ca->nops; a++) {
          if (ca->ops[a].address && ca->ops[a].address < n) used[ca->ops[a].address] = 1;
          if (ca->ops[a].value && ca->ops[a].value < n) used[ca->ops[a].value] = 1;
        }
      }
    }
    bool removed = false;
    for (size_t b = 0; b < f->len; b++) {
      CirBlock *bb = &f->blocks[b];
      size_t w = 0;
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->id && i->id < n && !used[i->id] &&
            (i->op == CIR_SYMBOL ||
             (i->op == CIR_CAST && i->type.kind == CIR_PTR &&
              !(i->type.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK))))) {
          removed = true;
          continue;
        }
        if (w != k) bb->inst[w] = bb->inst[k];
        w++;
      }
      bb->len = w;
    }
    if (!removed) break;
  }
  free(used);
}

/* Coalesce forward jump chains after inlining. A block with a label,
   its address taken, or another incoming edge must remain an entry. */
static void cir_join_forward(CirFn *f, unsigned *order) {
  if (f->has_alloca) return;
  unsigned *pred = calloc(f->len + 1, sizeof *pred);
  if (!pred) return;
  for (size_t j = 0; j < f->len; j++) {
    const CirBlock *b = &f->blocks[j];
    for (size_t k = 0; k < b->len; k++) {
      const CirInst *i = b->inst + k;
      if (i->op == CIR_LABEL_MARK) pred[j + 1] += 2;
      if (i->op == CIR_LABEL_ADDR) pred[i->yes] += 2;
      if (cir_returns_twice(i)) { free(pred); return; }
    }
    const CirInst *t = &b->inst[b->len - 1];
    if (t->op == CIR_JUMP || t->op == CIR_BRANCH) pred[t->yes]++;
    if (t->op == CIR_BRANCH) pred[t->no]++;
    if (t->op == CIR_SWITCH) {
      pred[t->dispatch->fallback]++;
      for (size_t c = 0; c < t->dispatch->count; c++) pred[t->dispatch->cases[c].target]++;
    }
  }
  bool changed = false;
  for (size_t j = 0; j < f->len; j++) {
    CirBlock *b = &f->blocks[j];
    while (b->len && b->inst[b->len - 1].op == CIR_JUMP) {
      CirId dest = b->inst[b->len - 1].yes;
      if (dest <= j + 1 || pred[dest] != 1) break;
      CirBlock *next = &f->blocks[dest - 1];
      if (!next->len || b->len + next->len > CIR_INLINE_MAX_CALLER_INSTS) break;
      size_t need = b->len - 1 + next->len;
      if (need > b->cap) {
        CirInst *buf = realloc(b->inst, 2 * need * sizeof *buf);
        if (!buf) break;
        b->inst = buf;
        b->cap = 2 * need;
      }
      memcpy(b->inst + b->len - 1, next->inst, next->len * sizeof *b->inst);
      b->len = need;
      if (b->scope != next->scope || next->scope_mixed) {
        b->scope = (b->scope_mixed || next->scope_mixed)
                       ? 0u : cir_scope_lca(f, b->scope, next->scope);
        b->scope_mixed = 1u;
      }
      free(next->inst);
      *next = (CirBlock){0};
      changed = true;
    }
  }
  if (changed || order) {
    /* Only surviving blocks have incoming references. Reuse the counts
       as a one-based renumbering map and copy immutable switch tables. */
    size_t n = 0;
    CirBlock *sorted = order ? malloc(f->len * sizeof *sorted) : NULL;
    CirBlock *dest = sorted ? sorted : f->blocks;
    for (size_t j = 0; j < f->len; j = sorted ? order[j] : j + 1) {
      if (!f->blocks[j].len) continue;
      dest[n++] = f->blocks[j];
      pred[j + 1] = (CirId)n;
    }
    if (sorted) {
      memcpy(f->blocks, sorted, n * sizeof *sorted);
      free(sorted);
    }
    memset(f->blocks + n, 0, (f->len - n) * sizeof *f->blocks);
    f->len = n;
    for (size_t j = 0; j < n; j++) {
      CirBlock *b = &f->blocks[j];
      for (size_t k = 0; k < b->len; k++) {
        CirInst *i = &b->inst[k];
        if (i->op == CIR_LABEL_ADDR || i->op == CIR_JUMP || i->op == CIR_BRANCH)
          i->yes = pred[i->yes];
        if (i->op == CIR_BRANCH) i->no = pred[i->no];
        if (i->op == CIR_SWITCH) {
          CirSwitch *sw = fe_alloc(sizeof *sw);
          *sw = *i->dispatch;
          CirSwitchCase *cs = fe_alloc(sw->count * sizeof *cs);
          sw->fallback = pred[sw->fallback];
          for (size_t c = 0; c < sw->count; c++) {
            cs[c] = sw->cases[c];
            cs[c].target = pred[cs[c].target];
          }
          sw->cases = cs;
          i->dispatch = sw;
        }
      }
    }
  }
  free(pred);
}

#include "cir_inline_pieces.inc"

/* Single O(N) pass over module `m` to count direct call sites and detect
 * address-taken / recursive / inline-asm references per internal function. */
static void cir_inline_count_refs(const CirModule *m, const int *all_htab, size_t hcap,
                                  uint32_t *call_sites, uint32_t *global_sites,
                                  uint8_t *addr_taken, uint8_t *self_rec,
                                  uint8_t *has_asm_or_label, uint8_t *has_tiny_wrapper) {
  if (m->file_asm.len) {
    memset(addr_taken, 1, m->len);
    return;
  }
  for (size_t d = 0; d < m->ndata; d++) {
    for (size_t r = 0; r < m->data[d].nrelocs; r++) {
      int idx = cir_name_index_lookup(m, all_htab, hcap, m->data[d].relocs[r].symbol);
      if (idx >= 0) addr_taken[idx] = 1;
      idx = cir_name_index_lookup(m, all_htab, hcap, m->data[d].relocs[r].subtract);
      if (idx >= 0) addr_taken[idx] = 1;
    }
  }
  for (size_t l = 0; l < m->nlinks; l++) {
    int idx = cir_name_index_lookup(m, all_htab, hcap, m->links[l].name);
    if (idx >= 0) addr_taken[idx] = 1;
    idx = cir_name_index_lookup(m, all_htab, hcap, m->links[l].target);
    if (idx >= 0) addr_taken[idx] = 1;
  }
  bool any_nonempty_asm = false;
  for (size_t fi = 0; fi < m->len; fi++) {
    const CirFn *fn = m->fns[fi];
    if (!fn) continue;
    if (!fn->internal || fn->weak || fn->retain || fn->section ||
        fn->noipa || fn->noinline)
      addr_taken[fi] = 1;
    bool caller_is_tiny_wrap = (fn->len == 1 && fn->blocks[0].len <= 16);
    for (size_t b = 0; b < fn->len; b++) {
      const CirBlock *bb = &fn->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        if (i->op == CIR_LABEL_MARK) {
          has_asm_or_label[fi] = 1;
        } else if ((i->op == CIR_SYMBOL || i->op == CIR_TLS_ADDR) && i->sym) {
          int idx = cir_name_index_lookup(m, all_htab, hcap, i->sym);
          if (idx >= 0) addr_taken[idx] = 1;
        } else if (i->op == CIR_ASM && i->asm_data) {
          if (i->asm_data->text && *i->asm_data->text) {
            has_asm_or_label[fi] = 1;
            any_nonempty_asm = true;
          }
          for (size_t op = 0; op < i->asm_data->nops; op++) {
            int idx = cir_name_index_lookup(m, all_htab, hcap, i->asm_data->ops[op].symbol);
            if (idx >= 0) addr_taken[idx] = 1;
          }
        } else if (i->op == CIR_CALL && i->sym) {
          int idx = cir_name_index_lookup(m, all_htab, hcap, i->sym);
          if (idx < 0) continue;
          if ((size_t)idx == fi) {
            self_rec[idx] = 1;
            addr_taken[idx] = 1;
            continue;
          }
          const CirFn *callee = m->fns[idx];
          bool sig_ok = cir_private_direct_call(i) && !i->a && !i->b &&
                        !(i->call_flags & (CIR_CALL_VARIADIC | CIR_CALL_MS_ABI |
                                           CIR_CALL_RETURNS_TWICE |
                                           CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL)) &&
                        cir_type_identical(callee->result, i->type) &&
                        (callee->result.kind == CIR_VOID || i->id) &&
                        callee->nparams == cir_nargs(i);
          if (sig_ok && callee->nparams) {
            const CirType *at = cir_arg_types(i);
            for (size_t p = 0; p < callee->nparams; p++)
              if (!at || !cir_type_identical(callee->params[p], at[p])) {
                sig_ok = false;
                break;
              }
          }
          if (sig_ok) {
            call_sites[idx]++;
            if (caller_is_tiny_wrap) has_tiny_wrapper[idx] = 1;
          } else {
            addr_taken[idx] = 1;
            if (!callee->internal && !i->a && !i->b &&
                !(i->call_flags & (CIR_CALL_VARIADIC | CIR_CALL_MS_ABI |
                                   CIR_CALL_RETURNS_TWICE |
                                   CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL)))
              global_sites[idx]++;
          }
        }
      }
    }
  }
  if (any_nonempty_asm) {
    /* Conservatively mark any static symbol spelled inside non-empty inline asm. */
    for (size_t fi = 0; fi < m->len; fi++) {
      const CirFn *fn = m->fns[fi];
      if (!fn || !has_asm_or_label[fi]) continue;
      for (size_t b = 0; b < fn->len; b++) {
        const CirBlock *bb = &fn->blocks[b];
        for (size_t k = 0; k < bb->len; k++) {
          const CirInst *i = &bb->inst[k];
          if (i->op != CIR_ASM || !i->asm_data || !i->asm_data->text || !*i->asm_data->text)
            continue;
          const char *txt = i->asm_data->text;
          for (size_t t = 0; t < m->len; t++) {
            if (!addr_taken[t] && m->fns[t] && m->fns[t]->name &&
                strstr(txt, m->fns[t]->name))
              addr_taken[t] = 1;
          }
        }
      }
    }
  }
}

/* Remove internal functions that were inlined at least once and now have zero
 * remaining references from any live root (external/non-inlined/asm/data/link). */
static unsigned cir_inline_dce_dead_statics(CirModule *m, bool *touched,
                                            const int *all_htab, size_t hcap,
                                            const uint8_t *was_inlined,
                                            const uint8_t *has_asm_or_label) {
  if (!m || !m->len || m->file_asm.len) return 0;
  bool any_cand = false;
  for (size_t fi = 0; fi < m->len; fi++) {
    const CirFn *f = m->fns[fi];
    if (was_inlined[fi] && f && f->internal && !f->weak && !f->retain &&
        !f->section && !f->noipa && !f->noinline && !has_asm_or_label[fi]) {
      any_cand = true;
      break;
    }
  }
  if (!any_cand) return 0;

  uint8_t *keep = calloc(m->len, 1);
  size_t *q = malloc(m->len * sizeof *q);
  if (!keep || !q) { free(keep); free(q); return 0; }
  size_t qh = 0, qt = 0;

  for (size_t fi = 0; fi < m->len; fi++) {
    const CirFn *f = m->fns[fi];
    if (!was_inlined[fi] || !f || !f->internal || f->weak || f->retain ||
        f->section || f->noipa || f->noinline || has_asm_or_label[fi] ||
        (f->name && strstr(f->name, "__air_spec_"))) {
      keep[fi] = 1;
      q[qt++] = fi;
    }
  }
  for (size_t d = 0; d < m->ndata; d++) {
    for (size_t r = 0; r < m->data[d].nrelocs; r++) {
      int idx = cir_name_index_lookup(m, all_htab, hcap, m->data[d].relocs[r].symbol);
      if (idx >= 0 && !keep[idx]) { keep[idx] = 1; q[qt++] = (size_t)idx; }
      idx = cir_name_index_lookup(m, all_htab, hcap, m->data[d].relocs[r].subtract);
      if (idx >= 0 && !keep[idx]) { keep[idx] = 1; q[qt++] = (size_t)idx; }
    }
  }
  for (size_t l = 0; l < m->nlinks; l++) {
    int idx = cir_name_index_lookup(m, all_htab, hcap, m->links[l].name);
    if (idx >= 0 && !keep[idx]) { keep[idx] = 1; q[qt++] = (size_t)idx; }
    idx = cir_name_index_lookup(m, all_htab, hcap, m->links[l].target);
    if (idx >= 0 && !keep[idx]) { keep[idx] = 1; q[qt++] = (size_t)idx; }
  }

  while (qh < qt) {
    const CirFn *fn = m->fns[q[qh++]];
    if (!fn) continue;
    for (size_t b = 0; b < fn->len; b++) {
      const CirBlock *bb = &fn->blocks[b];
      for (size_t k = 0; k < bb->len; k++) {
        const CirInst *i = &bb->inst[k];
        const char *sym = cir_symbol(i);
        if (sym) {
          int idx = cir_name_index_lookup(m, all_htab, hcap, sym);
          if (idx >= 0 && !keep[idx]) { keep[idx] = 1; q[qt++] = (size_t)idx; }
        }
        if (i->op == CIR_ASM && i->asm_data) {
          for (size_t op = 0; op < i->asm_data->nops; op++) {
            int idx = cir_name_index_lookup(m, all_htab, hcap, i->asm_data->ops[op].symbol);
            if (idx >= 0 && !keep[idx]) { keep[idx] = 1; q[qt++] = (size_t)idx; }
          }
          if (i->asm_data->text && *i->asm_data->text) {
            for (size_t t = 0; t < m->len; t++) {
              if (!keep[t] && m->fns[t] && m->fns[t]->name &&
                  strstr(i->asm_data->text, m->fns[t]->name)) {
                keep[t] = 1;
                q[qt++] = t;
              }
            }
          }
        }
      }
    }
  }

  unsigned dropped = 0;
  size_t out = 0;
  for (size_t fi = 0; fi < m->len; fi++) {
    if (!keep[fi]) { dropped++; continue; }
    if (out != fi) {
      m->fns[out] = m->fns[fi];
      if (touched) touched[out] = touched[fi];
    }
    out++;
  }
  m->len = out;
  free(keep);
  free(q);
  return dropped;
}

static bool cir_inline_module(CirModule *m, bool *touched, bool dispatch_leaves,
                              bool join_splices, unsigned ptr_bits,
                              bool allow_local_global) {
  if (!m || m->len < 2) return false;
  CirInlineInfo *info = calloc(m->len, sizeof *info);
  if (!info) return false;

  /* Open-addressed hash tables:
   * - htab: eligible internal (and non-interposable local global) callees
   * - all_htab: all functions defined in m (for refcount, devirt, and DCE) */
  size_t hcap = 16;
  while (hcap < m->len * 2) hcap *= 2;
  int *htab = malloc(hcap * sizeof *htab);
  int *all_htab = malloc(hcap * sizeof *all_htab);
  uint32_t *call_sites = calloc(m->len, sizeof *call_sites);
  uint32_t *global_sites = calloc(m->len, sizeof *global_sites);
  uint32_t *rem_sites = calloc(m->len, sizeof *rem_sites);
  uint8_t *addr_taken = calloc(m->len, 1);
  uint8_t *self_rec = calloc(m->len, 1);
  uint8_t *has_asm_or_label = calloc(m->len, 1);
  uint8_t *has_tiny_wrapper = calloc(m->len, 1);
  uint8_t *local_global_ok = calloc(m->len, 1);
  uint8_t *was_inlined = calloc(m->len, 1);
  uint8_t *dead_callee = calloc(m->len, 1);
  if (!htab || !all_htab || !call_sites || !global_sites || !rem_sites ||
      !addr_taken || !self_rec || !has_asm_or_label || !has_tiny_wrapper ||
      !local_global_ok || !was_inlined || !dead_callee) {
    free(htab); free(all_htab); free(info); free(call_sites); free(global_sites);
    free(rem_sites); free(addr_taken); free(self_rec); free(has_asm_or_label);
    free(has_tiny_wrapper); free(local_global_ok); free(was_inlined); free(dead_callee);
    return false;
  }
  for (size_t i = 0; i < hcap; i++) htab[i] = all_htab[i] = -1;
  for (size_t f = 0; f < m->len; f++) {
    if (m->fns[f] && m->fns[f]->name)
      cir_name_index_insert(all_htab, hcap, m->fns[f]->name, (int)f);
  }
  cir_inline_count_refs(m, all_htab, hcap, call_sites, global_sites, addr_taken,
                        self_rec, has_asm_or_label, has_tiny_wrapper);
  memcpy(rem_sites, call_sites, m->len * sizeof *rem_sites);
  if (allow_local_global && !m->file_asm.len) {
    for (size_t f = 0; f < m->len; f++) {
      const CirFn *fn = m->fns[f];
      if (!fn || fn->internal || !fn->name || fn->weak || fn->noipa ||
          fn->noinline || fn->section || fn->variadic || fn->ms_abi ||
          fn->gnu_setjmp || fn->has_alloca || fn->preserve_none || fn->has_musttail ||
          self_rec[f] || !global_sites[f] || global_sites[f] > 2u)
        continue;
      const CirVisibility *vis = cir_symbol_visibility(m, fn->name);
      if (vis && vis->weak_undefined) continue;
      bool linked = false;
      for (size_t l = 0; l < m->nlinks; l++) {
        if ((m->links[l].name && !strcmp(m->links[l].name, fn->name)) ||
            (m->links[l].target && !strcmp(m->links[l].target, fn->name))) {
          linked = true;
          break;
        }
      }
      if (!linked) local_global_ok[f] = 1;
    }
  }

  const bool guarded = dispatch_leaves && join_splices;
  unsigned neligible = 0;
  bool any_hinted_callee = false;
  for (size_t f = 0; f < m->len; f++) {
    cir_inline_screen(m->fns[f], &info[f], guarded, local_global_ok[f] != 0);
    if (!info[f].eligible && !addr_taken[f] && !self_rec[f] &&
        (call_sites[f] == 1 ||
         (call_sites[f] == 2 &&
          (has_tiny_wrapper[f] ||
           (m->fns[f]->len <= 48 && m->fns[f]->next_id <= 256))))) {
      cir_inline_screen_single(m->fns[f], &info[f]);
      if (info[f].eligible && call_sites[f] == 2 && !has_tiny_wrapper[f] &&
          info[f].total_insts > 256)
        info[f].eligible = info[f].single_caller = false;
    }
    if (!info[f].eligible) continue;
    neligible++;
    if (!info[f].single_caller && !info[f].non_internal &&
        (m->fns[f]->inline_hint || m->fns[f]->always_inline))
      any_hinted_callee = true;
    cir_name_index_insert(htab, hcap, m->fns[f]->name, (int)f);
  }
  if (!neligible) {
    free(all_htab); free(htab); free(info); free(call_sites); free(global_sites);
    free(rem_sites); free(addr_taken); free(self_rec); free(has_asm_or_label);
    free(has_tiny_wrapper); free(local_global_ok); free(was_inlined); free(dead_callee);
    return false;
  }

  bool any = false;
  unsigned total_inlined = 0, leaf_inlined = 0, multi_inlined = 0, single_inlined = 0;
  size_t tu_added_insts = 0;

  /* Three-phase bottom-up schedule:
   *   phase 0 (2 rounds): small multi-caller helpers first so composed helpers
   *     stay compact and ready before callers run.
   *   phase 1 (2 rounds): round 0 processes normal callers first so single/low-
   *     fanout static callees inline before expanding; round 1 processes any
   *     surviving non-dead single-caller statics whose caller skipped them.
   *   phase 2: oversized / giant callers (>1024 blocks or >32768 insts). */
  for (unsigned phase = 0; phase < 3; phase++) {
    unsigned max_rounds = (phase == 0 || phase == 1) ? 2u : 1u;
    for (unsigned round = 0; round < max_rounds; round++) {
      bool round_changed = false;
      for (size_t fi = 0; fi < m->len; fi++) {
        CirFn *caller = m->fns[fi];
        if (!caller || !caller->len || dead_callee[fi] ||
            caller->len > CIR_INLINE_DISPATCH_BLOCKS ||
            caller->noipa || caller->ms_abi || caller->variadic ||
            caller->gnu_setjmp || caller->next_id > CIR_INLINE_MAX_CALLER_IDS)
          continue;
        /* Keep callers that start <= 65536 IDs under 65536 so scoped_mem2reg
         * and SROA remain active; allow already-giant (>65536) callers up to
         * CIR_INLINE_MAX_CALLER_IDS so huge evaluators still inline helpers. */
        const unsigned id_limit = caller->next_id <= 65536u ? 65536u
                                                            : (unsigned)CIR_INLINE_MAX_CALLER_IDS;

        size_t caller_insts = 0;
        for (size_t b = 0; b < caller->len; b++) caller_insts += caller->blocks[b].len;
        bool oversized = caller->len > CIR_INLINE_LEAF_CALLER_BLOCKS ||
                         caller_insts > CIR_INLINE_LEAF_CALLER_INSTS;
        bool small_helper = info[fi].eligible && !info[fi].single_caller;
        if (phase == 0) {
          if (!small_helper || oversized) continue;
        } else if (phase == 1) {
          if (small_helper || oversized) continue;
          if (round == 0 && info[fi].single_caller) continue;
          if (round == 1 && !info[fi].single_caller) continue;
        } else {
          if (!oversized) continue;
        }

        bool is_dispatcher = false, is_large_dispatch = false;
        for (size_t b = 0; b < caller->len && !is_large_dispatch; b++) {
          const CirBlock *q = &caller->blocks[b];
          const CirInst *t = &q->inst[q->len - 1];
          if (t->op == CIR_INDIRECT_JUMP) {
            is_dispatcher = is_large_dispatch = true;
          } else if (t->op == CIR_SWITCH && t->dispatch) {
            if (t->dispatch->count >= 32) is_dispatcher = true;
            if (t->dispatch->count >= 64) is_large_dispatch = true;
          }
        }
        if (oversized) {
          if (caller_insts > CIR_INLINE_DISPATCH_INSTS) continue;
          if (!is_large_dispatch && !any_hinted_callee) continue;
          if (!dispatch_leaves && !any_hinted_callee) continue;
        }

        const unsigned block_limit = (oversized || is_dispatcher)
            ? (unsigned)CIR_INLINE_DISPATCH_BLOCKS
            : (unsigned)CIR_INLINE_HINT_NORMAL_BLOCKS;
        bool allow_multi = (caller->len <= CIR_INLINE_MAX_CALLER_BLOCKS &&
                            caller_insts <= CIR_INLINE_MAX_CALLER_INSTS);

        uint8_t *depths = calloc(block_limit, 1);
        uint8_t *bdepth = calloc(block_limit, 1);
        if (depths && caller->len <= block_limit)
          cir_spec_block_depths(caller, depths);

        CirInlinePool pool = {.aggressive_pool = oversized || is_dispatcher};
        unsigned growth = 0, nmulti = 0, nleaf = 0;
        unsigned branch_growth = 0, nguards = 0, guard_growth = 0;
        unsigned nhint_sites = 0, hint_growth = 0, nloop_sites = 0;
        unsigned *order = NULL;
        bool fn_changed = false, spliced = false, had_indirect = false;
        bool cold_caller = (caller->source_heat == FE_HEAT_COLD);

        /* Pass 0 inlines direct calls; devirtualization runs between passes so
         * pass 1 can inline exposed tiny/guarded helpers (e.g. _PyFloat_ExactDealloc
         * exposed by PyStackRef_CLOSE_SPECIALIZED) up to bounded depth 2. */
        for (unsigned pass = 0; pass < 2; pass++) {
          if (pass == 1 && had_indirect) {
            if (cir_inline_devirt_fn(m, caller, all_htab, hcap)) {
              fn_changed = true;
              had_indirect = false;
            }
          }
          bool pass_changed = false;
          for (size_t b = 0; b < caller->len && nleaf < CIR_INLINE_MAX_LEAF_PER_CALLER; b++) {
            uint8_t cur_depth = (bdepth && b < block_limit) ? bdepth[b] : 0;
            if (cur_depth >= 2) continue;
            bool in_loop = (depths && b < block_limit && depths[b] > 0) ||
                           caller->source_heat == FE_HEAT_HOT;
            size_t pos = 0;
            while (pos < caller->blocks[b].len && nleaf < CIR_INLINE_MAX_LEAF_PER_CALLER) {
              const CirInst *inst = &caller->blocks[b].inst[pos];
              if (inst->op != CIR_CALL || !inst->sym || inst->a || inst->b) {
                pos++;
                continue;
              }
              int idx = cir_name_index_lookup(m, htab, hcap, inst->sym);
              if (idx < 0 || (size_t)idx == fi || dead_callee[idx]) { pos++; continue; }
              const CirInlineInfo *ci = &info[idx];
              if (!ci->non_internal && !cir_private_direct_call(inst)) { pos++; continue; }
              bool callee_hinted = !ci->non_internal &&
                                   (ci->fn->inline_hint || ci->fn->always_inline);
              if (pass && !(ci->single_block_leaf || ci->tiny_guard_call || ci->fn->always_inline)) {
                pos++;
                continue;
              }
              if (cold_caller && !ci->fn->always_inline && !ci->single_block_leaf) {
                pos++;
                continue;
              }
              /* Whole-TU growth cap (exempt tiny always_inline and zero-growth single-caller). */
              bool exempt_tu = ci->single_caller || (ci->fn->always_inline && ci->eff_insts <= 32);
              if (!exempt_tu && tu_added_insts + ci->eff_insts > CIR_INLINE_MAX_TU_GROWTH) {
                pos++;
                continue;
              }
              if (!cir_inline_site_ok(caller, inst, ci)) { pos++; continue; }

              bool guard = false, used_hint_budget = false, used_loop_budget = false;
              if (ci->single_caller) {
                if (oversized || caller->preserve_none || caller->has_musttail ||
                    (!in_loop && !callee_hinted && caller->name && !strcmp(caller->name, "main")) ||
                    (inst->call_flags & (CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL)) ||
                    caller->len + ci->fn->len + 1 > CIR_INLINE_SINGLE_CALLER_BLOCKS ||
                    caller_insts + ci->total_insts > CIR_INLINE_SINGLE_CALLER_INSTS ||
                    caller->next_id + ci->fn->next_id + CIR_INLINE_MAX_PARAMS + 4 >
                        CIR_INLINE_SINGLE_CALLER_IDS) {
                  pos++;
                  continue;
                }
              } else if (oversized) {
                if (ci->non_internal ||
                    caller->next_id > id_limit - (CIR_INLINE_MAX_IDS + CIR_INLINE_MAX_PARAMS + 2) ||
                    caller_insts + ci->eff_insts > CIR_INLINE_DISPATCH_INSTS) {
                  pos++;
                  continue;
                }
                bool loop_ok = ci->small_loop_hint && nloop_sites < CIR_INLINE_DISPATCH_LOOP_SITES;
                if (callee_hinted &&
                    (ci->single_block_leaf || ci->tiny_guard_call || loop_ok ||
                     (ci->fn->always_inline && ci->fn->len <= 12 && ci->eff_insts <= 64))) {
                  if (!ci->single_block_leaf) {
                    if (caller->len + ci->fn->len + 1 > CIR_INLINE_DISPATCH_BLOCKS ||
                        caller->preserve_none || caller->has_musttail ||
                        (inst->call_flags & (CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL))) {
                      pos++;
                      continue;
                    }
                    if (!exempt_tu &&
                        (nhint_sites >= CIR_INLINE_HINT_DISPATCH_SITES ||
                         hint_growth + ci->eff_insts > CIR_INLINE_HINT_DISPATCH_GROWTH)) {
                      pos++;
                      continue;
                    }
                    used_hint_budget = true;
                    used_loop_budget = loop_ok && !ci->tiny_guard_call;
                  }
                } else {
                  /* Plain static (non-inline) helpers in oversized dispatchers keep
                   * the exact bounded dispatch_leaves / guarded caps. */
                  if (!dispatch_leaves || !is_large_dispatch) { pos++; continue; }
                  if (ci->single_block_leaf) {
                    if (ci->total_insts > 32 || ci->nlocals > 3 ||
                        nleaf >= CIR_INLINE_DISPATCH_SITES ||
                        growth + ci->total_insts > CIR_INLINE_DISPATCH_GROWTH) {
                      pos++;
                      continue;
                    }
                  } else if (caller->len + ci->fn->len + 1 > CIR_INLINE_DISPATCH_BLOCKS ||
                             caller->preserve_none || caller->has_musttail ||
                             (inst->call_flags & (CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL))) {
                    pos++;
                    continue;
                  } else if (cir_inline_dispatch_branch(ci)) {
                    if (nmulti - nguards >= CIR_INLINE_DISPATCH_BRANCH_SITES ||
                        branch_growth + ci->total_insts > CIR_INLINE_DISPATCH_BRANCH_GROWTH) {
                      pos++;
                      continue;
                    }
                  } else {
                    if (!guarded || nguards >= CIR_INLINE_DISPATCH_GUARD_SITES ||
                        guard_growth + ci->total_insts > CIR_INLINE_DISPATCH_GUARD_GROWTH ||
                        !cir_inline_dispatch_guard(ci)) {
                      pos++;
                      continue;
                    }
                    guard = true;
                  }
                }
              } else {
                /* Non-oversized caller. */
                bool fast_helper = ci->fn->always_inline ||
                                   ((callee_hinted || in_loop || ci->non_internal) &&
                                    (ci->single_block_leaf || ci->tiny_guard_call ||
                                     ci->small_loop_hint));
                if (fast_helper) {
                  unsigned max_sites = is_dispatcher ? (unsigned)CIR_INLINE_HINT_DISPATCH_SITES
                                                     : (unsigned)CIR_INLINE_HINT_NORMAL_SITES;
                  unsigned max_hgrowth = is_dispatcher ? (unsigned)CIR_INLINE_HINT_DISPATCH_GROWTH
                                                       : (unsigned)CIR_INLINE_HINT_NORMAL_GROWTH;
                  unsigned max_cinsts = is_dispatcher ? (unsigned)CIR_INLINE_DISPATCH_INSTS
                                                      : (unsigned)CIR_INLINE_LEAF_CALLER_INSTS;
                  if (caller->next_id > id_limit - (CIR_INLINE_MAX_IDS + CIR_INLINE_MAX_PARAMS + 2) ||
                      caller_insts + ci->total_insts > max_cinsts ||
                      (!ci->single_block_leaf &&
                       (caller->len + ci->fn->len + 1 > block_limit ||
                        (!exempt_tu && (nhint_sites >= max_sites ||
                                        hint_growth + ci->total_insts > max_hgrowth))))) {
                    pos++;
                    continue;
                  }
                  if (!ci->single_block_leaf) used_hint_budget = true;
                } else {
                  bool tiny_leaf = ci->single_block_leaf ||
                                   (!ci->ncalls && !ci->nlocals && ci->fn->len <= 4 && ci->total_insts <= 24);
                  unsigned max_growth = callee_hinted ? 1024u : (unsigned)CIR_INLINE_MAX_CALLER_GROWTH;
                  unsigned max_multi = callee_hinted ? 28u : 16u;
                  if (!ci->aggregate && (
                      caller_insts > 16384 || caller->next_id > 32768 ||
                      (!tiny_leaf && (nmulti + nleaf >= CIR_INLINE_MAX_TOTAL_PER_CALLER ||
                                      nmulti >= max_multi || growth + ci->total_insts > max_growth)))) {
                    pos++;
                    continue;
                  }
                  if (!ci->single_block_leaf) {
                    unsigned sites = (ci->aggregate && ci->fn->len == 1) || tiny_leaf
                        ? CIR_INLINE_MAX_STRAIGHT_AGG_SITES : CIR_INLINE_MAX_TOTAL_PER_CALLER;
                    unsigned multi_cap = tiny_leaf ? 64u : callee_hinted ? 28u
                                                   : (unsigned)CIR_INLINE_MAX_MULTI_PER_CALLER;
                    if (!allow_multi ||
                        nmulti >= multi_cap ||
                        nmulti + nleaf >= sites ||
                        (!tiny_leaf && growth + ci->total_insts > max_growth) ||
                        caller_insts + ci->total_insts > CIR_INLINE_MAX_CALLER_INSTS ||
                        caller->len + ci->fn->len + 1 > CIR_INLINE_MAX_CALLER_BLOCKS) {
                      pos++;
                      continue;
                    }
                  } else if (caller_insts + ci->total_insts > CIR_INLINE_LEAF_CALLER_INSTS) {
                    pos++;
                    continue;
                  }
                }
              }

              size_t old_len = caller->len;
              size_t next_pos = pos + 1;
              if (!cir_inline_one_ex(caller, b, pos, ci, &next_pos, &pool, cur_depth, ptr_bits)) {
                pos++;
                continue;
              }
              /* Keep indices stable during the scan. Link the appended callee
               * and continuation right after their call site, then apply that
               * order during the final compaction. */
              if (caller->len > old_len && caller->len <= block_limit) {
                if (depths) {
                  uint8_t d = b < block_limit ? depths[b] : 0;
                  for (size_t j = old_len; j < caller->len; ++j) depths[j] = d;
                }
                if (bdepth) {
                  for (size_t j = old_len; j + 1 < caller->len; ++j)
                    bdepth[j] = (uint8_t)(cur_depth + 1u);
                  bdepth[caller->len - 1] = cur_depth;
                }
                if (!order) {
                  order = malloc(block_limit * sizeof *order);
                  if (order) {
                    for (unsigned j = 0; j < old_len; ++j) order[j] = j + 1;
                    order[old_len - 1] = UINT_MAX;
                  }
                }
                if (order) {
                  for (size_t j = old_len; j < caller->len; ++j) order[j] = (unsigned)j + 1;
                  order[caller->len - 1] = order[b];
                  order[b] = (unsigned)old_len;
                }
              }
              was_inlined[idx] = 1;
              spliced |= ci->fn->len > 1;
              had_indirect |= ci->has_indirect_call;
              caller_insts += ci->eff_insts;
              if (ci->single_caller) {
                if (rem_sites[idx] > 0) rem_sites[idx]--;
                if (rem_sites[idx] == 0) dead_callee[idx] = 1;
                single_inlined++;
              } else {
                tu_added_insts += ci->eff_insts;
                if (used_loop_budget) nloop_sites++;
                if (used_hint_budget) {
                  nhint_sites++;
                  hint_growth += ci->eff_insts;
                  if (ci->single_block_leaf) leaf_inlined++;
                  else multi_inlined++;
                } else if (!ci->single_block_leaf) {
                  if (guard) { ++nguards; guard_growth += ci->total_insts; }
                  else if (oversized) branch_growth += ci->total_insts;
                  else growth += ci->total_insts;
                  nmulti++;
                  multi_inlined++;
                } else {
                  nleaf++;
                  if (oversized) growth += ci->total_insts;
                  leaf_inlined++;
                }
              }
              total_inlined++;
              fn_changed = true;
              pass_changed = true;
              /* On multi-block split, block b ended at pos; advance to next block. */
              if (ci->fn->len != 1 || ci->nreturns != 1 ||
                  ci->fn->blocks[0].len > CIR_INLINE_MAX_INSTS) break;
              pos = next_pos;
            }
          }
          if (!pass_changed && !had_indirect) break;
        }
        if (had_indirect && cir_inline_devirt_fn(m, caller, all_htab, hcap))
          fn_changed = true;
        if (!oversized) fn_changed |= cir_inline_packed_pair(caller);
        if (fn_changed) {
          if (spliced || (caller->has_musttail && (oversized || join_splices)))
            cir_join_forward(caller, order);
          if (!oversized && spliced)
            cir_inline_thread_branches(caller);
          cir_inline_dce_symbols(caller);
          free(order);
          free(depths);
          free(bdepth);
          bool was_elig = info[fi].eligible;
          cir_inline_screen(caller, &info[fi], guarded, local_global_ok[fi] != 0);
          if (!info[fi].eligible && !addr_taken[fi] && !self_rec[fi] && call_sites[fi] == 1)
            cir_inline_screen_single(caller, &info[fi]);
          if (!was_elig && info[fi].eligible) {
            cir_name_index_insert(htab, hcap, caller->name, (int)fi);
            if (!info[fi].single_caller && !info[fi].non_internal &&
                (caller->inline_hint || caller->always_inline))
              any_hinted_callee = true;
          }
          if (touched) touched[fi] = true;
          any = true;
          round_changed = true;
        } else {
          free(order);
          free(depths);
          free(bdepth);
        }
      }
      if (phase == 0 && !round_changed) break;
    }
  }

  unsigned dced = any ? cir_inline_dce_dead_statics(m, touched, all_htab, hcap,
                                                    was_inlined, has_asm_or_label)
                      : 0u;

  free(all_htab);
  free(htab);
  free(info);
  free(call_sites);
  free(global_sites);
  free(rem_sites);
  free(addr_taken);
  free(self_rec);
  free(has_asm_or_label);
  free(has_tiny_wrapper);
  free(local_global_ok);
  free(was_inlined);
  free(dead_callee);
  static int inline_trace = -1;
  if (inline_trace < 0) inline_trace = getenv("AIR_INLINE_TRACE") != NULL;
  if (any && inline_trace)
    fprintf(stderr, "AIR_INLINE_TRACE total=%u leaf=%u multi=%u single=%u dced=%u\n",
            total_inlined, leaf_inlined, multi_inlined, single_inlined, dced);
  return any;
}
