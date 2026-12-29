/* Strictly costed intra-TU CIR CFG inliner, run right before cir_sroa_module()
 * and scoped_mem2reg so inlined callee locals promote directly to SSA registers.
 *
 * Targets small internal (static) helpers that AST expression-inlining skips
 * (e.g. memcpy-based unaligned loads/stores, bitfield/hash helpers, small
 * multi-block/switch helpers) while capping caller growth to avoid I-cache bloat. */

enum {
  CIR_INLINE_MAX_INSTS = 144,
  CIR_INLINE_LEAF_INSTS = 56,
  CIR_INLINE_MAX_BLOCKS = 24,
  CIR_INLINE_MAX_IDS = 224,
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
  CIR_INLINE_DISPATCH_BLOCKS = 8192,
  CIR_INLINE_DISPATCH_INSTS = 98304,
  CIR_INLINE_DISPATCH_GROWTH = 12288,
  CIR_INLINE_DISPATCH_SITES = 768,
  CIR_INLINE_DISPATCH_BRANCH_SITES = 96,
  CIR_INLINE_DISPATCH_BRANCH_GROWTH = 4096,
  CIR_INLINE_DISPATCH_GUARD_SITES = 320,
  CIR_INLINE_DISPATCH_GUARD_GROWTH = 16384,
};

_Static_assert(CIR_INLINE_MAX_IDS <= UINT8_MAX && CIR_INLINE_MAX_INSTS <= UINT8_MAX,
               "aggregate copy indices must fit in CirInlineInfo");

typedef struct {
  const CirFn *fn;
  unsigned total_insts;
  unsigned nlocals;
  unsigned nreturns;
  unsigned ncalls;
  bool eligible;
  bool single_block_leaf;
  bool agg_result, aggregate;
  CirId direct_ret_local;
  uint16_t param_mutated;
  /* Both indices fit in a byte under the bounded callee screen. */
  uint8_t alias_local[CIR_INLINE_MAX_PARAMS];
  uint8_t alias_copy_pos[CIR_INLINE_MAX_PARAMS];
  /* Read-only scalar/pointer parameter homes (`local = LOCAL; STORE(local, param)`
   * read only via matching `LOAD(local)`): elided during inlining so caller `&x`
   * arguments do not lose `private_bytes` when stored into a dead param home. */
  uint8_t scalar_alias_local[CIR_INLINE_MAX_PARAMS];
  uint8_t scalar_alias_pos[CIR_INLINE_MAX_PARAMS];
} CirInlineInfo;

static bool cir_inline_type_ok(CirType t, bool allow_void) {
  if (t.kind == CIR_VOID) return allow_void;
  if (t.flags & (CIR_VOLATILE | CIR_ATOMIC | CIR_SEG_MASK)) return false;
  if (t.abi == CIR_ABI_X87 || t.abi == CIR_ABI_COMPLEX_X87) return false;
  if (t.kind == CIR_FLOAT && t.bits > 64) return false;
  if (t.kind == CIR_AGG) return t.size > 0 && t.size <= CIR_INLINE_MAX_HOME &&
                                t.align <= CIR_INLINE_MAX_HOME;
  return true;
}

static void cir_inline_screen(const CirFn *f, CirInlineInfo *out, bool guarded) {
  *out = (CirInlineInfo){.fn = f};
  size_t max_blocks = (f && f->inline_hint && guarded) ? CIR_INLINE_MAX_BLOCKS
                                                       : (guarded ? 16 : 8);
  if (!f || !f->internal || f->noipa || f->noinline || f->weak || f->section ||
      f->variadic || f->has_alloca || f->ms_abi || f->gnu_setjmp ||
      !f->len || f->len > max_blocks ||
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
  if (!out->aggregate && !f->inline_hint && f->next_id > 128) return;

  unsigned total = 0, nlocals = 0, nreturns = 0, ncalls = 0;
  for (size_t b = 0; b < f->len; b++) {
    if (!f->blocks[b].len) return;
    total += (unsigned)f->blocks[b].len;
  }
  unsigned max_insts = out->aggregate ? 112u
                     : (f->inline_hint && guarded) ? (unsigned)CIR_INLINE_MAX_INSTS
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
  uint8_t alias_pos[CIR_INLINE_MAX_IDS + 1] = {0};
  uint8_t scalar_param_of[CIR_INLINE_MAX_IDS + 1] = {0};
  uint8_t salias_of[CIR_INLINE_MAX_IDS + 1] = {0};
  uint8_t salias_pos[CIR_INLINE_MAX_IDS + 1] = {0};
  uint16_t param_mutated = 0, direct_uses = 0;
  bool has_ext_write = false;
  CirId single_ret_a = 0;

  for (size_t b = 0; b < f->len; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->type.flags & (CIR_VOLATILE | CIR_ATOMIC)) {
        if (!guarded || i->op != CIR_ATOMIC_OP || i->imm != C_ATOMIC_LOAD ||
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
        for (unsigned z = 0; z < i->call->nargs; z++) {
          CirId arg = i->call->args[z];
          if (!arg || arg >= f->next_id || !seen[arg]) return;
          salias_of[arg] = 0;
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
        }
      }
      if (i->op == CIR_SELECT && i->yes && i->yes < f->next_id)
        salias_of[i->yes] = 0;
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
          !(home[i->a] || homeptr[i->a]))
        has_ext_write = true;
      if (i->op == CIR_VECTOR_MOVNTDQ) has_ext_write = true;
      /* A vector literal is an identity cast of its own complete local.
       * Keep field addresses and borrowed parameter homes ineligible. */
      bool literal = i->op == CIR_CAST && home[i->a] && !alias_root[i->a] &&
          local_size[i->a] == i->type.size &&
          (i->type.abi == AIR_ABI_AVX256 || i->type.abi == AIR_ABI_SSE128);
      if (i->id && (i->op == CIR_VECTOR_LANE || i->op == CIR_VECTOR_SPLAT ||
                    i->op == CIR_VECTOR_BLENDV ||
                    (i->op == CIR_VECTOR_MEM && !i->b) ||
                    (i->op == CIR_CAST && i->type.kind == CIR_AGG &&
                     i->type.size == f->result.size &&
                     (fresh_vec[i->a] || literal))))
        fresh_vec[i->id] = true;

      /* Recognize entry read-only aggregate param copy:
       * local = CIR_LOCAL(sz); CIR_COPY(local, param, sz). */
      if (b == 0 && i->op == CIR_COPY && home[i->a] && !home_used[i->a] &&
          param_direct[i->b] && i->type.kind == CIR_AGG &&
          i->type.size == f->params[param_of[i->b] - 1u].size &&
          local_size[i->a] == i->type.size) {
        alias_of[i->a] = param_of[i->b];
        alias_root[i->a] = i->a;
        alias_pos[i->a] = (uint8_t)k;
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
        salias_pos[i->a] = (uint8_t)k;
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
        break;
      case CIR_BRANCH:
        if (k + 1 != bb->len || !i->yes || i->yes > f->len ||
            !i->no || i->no > f->len || !i->a || i->b)
          return;
        break;
      case CIR_SWITCH:
        if (k + 1 != bb->len || !i->dispatch || !i->dispatch->cases ||
            !i->dispatch->count || !i->a || i->b ||
            !i->dispatch->fallback || i->dispatch->fallback > f->len)
          return;
        for (size_t c = 0; c < i->dispatch->count; c++)
          if (!i->dispatch->cases[c].target || i->dispatch->cases[c].target > f->len)
            return;
        break;
      case CIR_UNREACHABLE:
      case CIR_SOURCE_UNREACHABLE:
        if (k + 1 != bb->len) return;
        break;
      case CIR_CALL:
        /* The target is an ordinary SSA input to the cloned call. Keep
         * its original type and convention, including the argument list. */
        if (i->b || (i->sym ? i->a != 0 : !guarded || !i->a || i->call_flags)) return;
        if (i->call_flags & (CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL)) return;
        if (i->call_flags & (CIR_CALL_VARIADIC | CIR_CALL_MS_ABI | CIR_CALL_RETURNS_TWICE))
          return;
        if (i->sym && !strcmp(i->sym, f->name)) return;
        if (i->call) {
          if (i->call->nargs > 8) return;
          for (unsigned z = 0; z < i->call->nargs; z++)
            if (i->call->args[z] >= f->next_id || !seen[i->call->args[z]]) return;
        }
        ncalls++;
        if (ncalls > (out->aggregate ? 8u : guarded ? 4u : 2u)) return;
        break;
      case CIR_ATOMIC_OP:
        /* Only loads have one address and no additional value IDs.
         * Clone the atomic operation itself, never a plain load. */
        if (!guarded || i->imm != C_ATOMIC_LOAD || i->b) return;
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
  if (nreturns > 1 && f->result.kind != CIR_VOID &&
      (!f->result.size || f->result.size > CIR_INLINE_MAX_HOME))
    return;

  if (!has_ext_write) {
    for (CirId id = 1; id < f->next_id; id++) {
      if (!alias_of[id]) continue;
      unsigned p = alias_of[id] - 1u;
      if (p < CIR_INLINE_MAX_PARAMS && !out->alias_local[p]) {
        out->alias_local[p] = id;
        out->alias_copy_pos[p] = alias_pos[id];
      }
    }
  }

  unsigned n_salias = 0;
  for (CirId id = 1; id < f->next_id; id++) {
    if (!salias_of[id]) continue;
    unsigned p = salias_of[id] - 1u;
    if (p < CIR_INLINE_MAX_PARAMS && !out->scalar_alias_local[p]) {
      out->scalar_alias_local[p] = id;
      out->scalar_alias_pos[p] = salias_pos[id];
      n_salias++;
    }
  }
  unsigned eff_total = total > n_salias * 3u ? total - n_salias * 3u : total;

  out->total_insts = total;
  out->nlocals = nlocals > n_salias ? nlocals - n_salias : 0;
  out->nreturns = nreturns;
  out->ncalls = ncalls;
  out->agg_result = (f->result.kind == CIR_AGG);
  /* -fconserve-stack can bind an aggregate directly to CIR_PARAM. An
   * external store or call may overwrite the caller's original argument
   * before the callee reads it, even when the parameter is never assigned. */
  out->param_mutated = param_mutated | (has_ext_write ? direct_uses : 0);
  if (out->agg_result && nreturns == 1 && single_ret_a &&
      ((home[single_ret_a] && local_size[single_ret_a] >= f->result.size) ||
       fresh_vec[single_ret_a])) {
    bool is_alias = false;
    for (unsigned p = 0; p < CIR_INLINE_MAX_PARAMS; p++)
      if (out->alias_local[p] == single_ret_a) is_alias = true;
    if (!is_alias) out->direct_ret_local = single_ret_a;
  }
  out->eligible = true;
  out->single_block_leaf = (f->len == 1 && nreturns == 1 && ncalls == 0 &&
                            eff_total <= (out->aggregate ? CIR_INLINE_LEAF_INSTS : 40));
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
  if (!cir_private_direct_call(site)) return false;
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
    CirCall *nc = cir_call_alloc(i.call->nargs, i.call->nfixed,
                                 i.call->arg_types != NULL);
    if (!nc) return false;
    nc->nargs = i.call->nargs;
    nc->nfixed = i.call->nfixed;
    nc->source_cold = i.call->source_cold;
    nc->native_ieee_fma = i.call->native_ieee_fma;
    nc->contracted_expression = i.call->contracted_expression;
    nc->llvm_shape_index = i.call->llvm_shape_index;
    for (unsigned z = 0; z < i.call->nargs; z++) {
      nc->args[z] = ids[i.call->args[z]];
      if (i.call->arg_types) nc->arg_types[z] = i.call->arg_types[z];
    }
    i.call = nc;
  }
  i.a = ids[i.a];
  i.b = ids[i.b];
  if (i.op == CIR_SELECT) i.yes = ids[i.yes];
  if (i.id) i.id = ids[i.id];
  *dst = i;
  return true;
}

/* Splice a callee into caller `to` at block `bidx`, instruction `pos`.
 * For single-block leaves, splices directly in-place with no block split;
 * for multi-block callees, splits the block and appends the callee CFG +
 * continuation block. Callee CIR_LOCALs are hoisted to caller entry block. */
static bool cir_inline_one(CirFn *to, size_t bidx, size_t pos,
                           const CirInlineInfo *ci, size_t *next_pos_out) {
  const CirFn *from = ci->fn;
  if (!to || bidx >= to->len || pos >= to->blocks[bidx].len) return false;
  if (to->next_id > UINT_MAX - CIR_INLINE_MAX_IDS - CIR_INLINE_MAX_PARAMS - 2) return false;

  const CirInst call = to->blocks[bidx].inst[pos];
  CirId ids[CIR_INLINE_MAX_IDS + 1] = {0};
  CirInst hoisted[CIR_INLINE_MAX_IDS + CIR_INLINE_MAX_PARAMS + 2];
  CirInst param_copies[CIR_INLINE_MAX_PARAMS];
  size_t nhoisted = 0, nparam_copies = 0;
  bool skip_b0[CIR_INLINE_MAX_INSTS + 1] = {false};
  CirType ptr_ty = {.kind = CIR_PTR, .bits = 64, .size = 8, .align = 8};

  CirId salias_arg[CIR_INLINE_MAX_IDS + 1] = {0};
  for (unsigned p = 0; p < CIR_INLINE_MAX_PARAMS; p++) {
    if (ci->alias_local[p]) {
      ids[ci->alias_local[p]] = cir_arg(&call, p);
      if (ci->alias_copy_pos[p] < CIR_INLINE_MAX_INSTS)
        skip_b0[ci->alias_copy_pos[p]] = true;
    }
    if (ci->scalar_alias_local[p]) {
      salias_arg[ci->scalar_alias_local[p]] = cir_arg(&call, p);
      ids[ci->scalar_alias_local[p]] = cir_arg(&call, p);
      if (ci->scalar_alias_pos[p] < CIR_INLINE_MAX_INSTS)
        skip_b0[ci->scalar_alias_pos[p]] = true;
    }
  }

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
      if (i->op == CIR_LOAD && i->a < CIR_INLINE_MAX_IDS && salias_arg[i->a]) {
        if (i->id) ids[i->id] = salias_arg[i->a];
        continue;
      }
      if (i->id) {
        if (ids[i->id]) continue;
        ids[i->id] = to->next_id++;
        if (i->op == CIR_LOCAL) {
          CirInst loc = *i;
          loc.id = ids[i->id];
          loc.loc = call.loc;
          if (ci->direct_ret_local && i->id == ci->direct_ret_local &&
              call.type.align > loc.hi)
            loc.hi = call.type.align;
          hoisted[nhoisted++] = loc;
        }
      }
    }
  }

  const bool is_void = (from->result.kind == CIR_VOID);
  const bool need_agg_ret_home = (ci->agg_result && !ci->direct_ret_local);

  /* Any cost-approved straight-line body can keep its caller block intact. */
  if (from->len == 1 && ci->nreturns == 1) {
    CirId ret_home = 0;
    if (need_agg_ret_home) {
      ret_home = to->next_id++;
      hoisted[nhoisted++] = (CirInst){
          .op = CIR_LOCAL, .id = ret_home, .type = ptr_ty,
          .imm = call.type.size,
          .hi = call.type.align ? call.type.align : 1,
          .loc = call.loc,
      };
    }
    const CirBlock *src = &from->blocks[0];
    CirInst body[CIR_INLINE_MAX_INSTS + CIR_INLINE_MAX_PARAMS + 4];
    size_t nb = 0;
    for (size_t c = 0; c < nparam_copies; c++) body[nb++] = param_copies[c];
    for (size_t n = 0; n < src->len; n++) {
      const CirInst *i = &src->inst[n];
      if (i->op == CIR_PARAM || i->op == CIR_LOCAL) continue;
      if (i->op == CIR_LOAD && i->a < CIR_INLINE_MAX_IDS && salias_arg[i->a]) continue;
      if (n < CIR_INLINE_MAX_INSTS && skip_b0[n]) continue;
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
        return false;
    }
    if (nhoisted && !cir_inline_prepend_locals(to, hoisted, nhoisted))
      return false;
    if (bidx == 0) pos += nhoisted;
    CirBlock *b = &to->blocks[bidx];
    size_t tail = b->len - pos - 1;
    size_t need = pos + nb + tail;
    if (need > b->cap) {
      size_t ncap = b->cap ? b->cap : 16;
      while (ncap < need) {
        if (ncap > SIZE_MAX / 2) return false;
        ncap *= 2;
      }
      if (ncap > SIZE_MAX / sizeof *b->inst) return false;
      CirInst *p = realloc(b->inst, ncap * sizeof *b->inst);
      if (!p) return false;
      b->inst = p;
      b->cap = ncap;
    }
    if (tail)
      memmove(b->inst + pos + nb, b->inst + pos + 1, tail * sizeof *b->inst);
    if (nb)
      memcpy(b->inst + pos, body, nb * sizeof *b->inst);
    b->len = need;
    if (next_pos_out) *next_pos_out = pos + nb;
    return true;
  }

  /* General multi-block CFG splice. */
  const size_t old_blocks = to->len;
  const size_t ncallee = from->len;
  const size_t suffix = old_blocks + ncallee;
  /* The caller-specific growth limit was checked before assigning IDs. */
  if (old_blocks + ncallee + 1 > CIR_INLINE_DISPATCH_BLOCKS) return false;
  if (old_blocks + ncallee + 1 > to->cap) {
    size_t ncap = to->cap ? to->cap : 8;
    while (ncap < old_blocks + ncallee + 1) {
      if (ncap > SIZE_MAX / 2 / sizeof *to->blocks) return false;
      ncap *= 2;
    }
    CirBlock *grown = realloc(to->blocks, ncap * sizeof *grown);
    if (!grown) return false;
    to->blocks = grown;
    to->cap = ncap;
  }

  const bool need_ret_slot = (!is_void && (ci->nreturns > 1 || need_agg_ret_home));
  CirId ret_slot = 0;
  if (need_ret_slot) {
    ret_slot = to->next_id++;
    hoisted[nhoisted++] = (CirInst){
        .op = CIR_LOCAL,
        .id = ret_slot,
        .type = ptr_ty,
        .imm = call.type.size,
        .hi = call.type.align ? call.type.align : call.type.size,
        .loc = call.loc,
    };
  }
  if (nhoisted && !cir_inline_prepend_locals(to, hoisted, nhoisted))
    return false;
  if (bidx == 0) pos += nhoisted;

  memset(to->blocks + old_blocks, 0, (ncallee + 1) * sizeof *to->blocks);
  to->len = old_blocks + ncallee + 1;

  CirBlock *b = &to->blocks[bidx];
  CirBlock *cont = &to->blocks[suffix];
  size_t tail = b->len - pos - 1;
  size_t cont_cap = tail + (need_ret_slot ? 1 : 0) + 1;
  cont->inst = calloc(cont_cap, sizeof *cont->inst);
  if (!cont->inst) return false;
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

  b->inst[pos] = (CirInst){
      .op = CIR_JUMP, .yes = (CirId)(old_blocks + 1), .loc = call.loc,
  };
  b->len = pos + 1;

  for (size_t j = 0; j < ncallee; j++) {
    const CirBlock *src = &from->blocks[j];
    CirBlock *dst = &to->blocks[old_blocks + j];
    size_t dcap = src->len + (j == 0 ? nparam_copies : 0) + 2;
    dst->inst = calloc(dcap, sizeof *dst->inst);
    if (!dst->inst) return false;
    size_t used = 0;
    if (j == 0) {
      for (size_t c = 0; c < nparam_copies; c++) dst->inst[used++] = param_copies[c];
    }
    for (size_t n = 0; n < src->len; n++) {
      const CirInst *i = &src->inst[n];
      if (i->op == CIR_PARAM || i->op == CIR_LOCAL) continue;
      if (i->op == CIR_LOAD && i->a < CIR_INLINE_MAX_IDS && salias_arg[i->a]) continue;
      if (j == 0 && n < CIR_INLINE_MAX_INSTS && skip_b0[n]) continue;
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
        return false;
    }
    dst->len = used;
    dst->cap = dcap;
  }
  if (next_pos_out) *next_pos_out = pos + 1;
  return true;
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

static bool cir_inline_module(CirModule *m, bool *touched, bool dispatch_leaves,
                              bool join_splices) {
  if (!m || m->len < 2) return false;
  CirInlineInfo *info = calloc(m->len, sizeof *info);
  if (!info) return false;

  /* Open-addressed hash table from internal function name -> index in info[]. */
  size_t hcap = 16;
  while (hcap < m->len * 2) hcap *= 2;
  int *htab = malloc(hcap * sizeof *htab);
  if (!htab) { free(info); return false; }
  for (size_t i = 0; i < hcap; i++) htab[i] = -1;

  const bool guarded = dispatch_leaves && join_splices;
  unsigned neligible = 0;
  for (size_t f = 0; f < m->len; f++) {
    cir_inline_screen(m->fns[f], &info[f], guarded);
    if (!info[f].eligible) continue;
    neligible++;
    cir_name_index_insert(htab,hcap,m->fns[f]->name,(int)f);
  }
  if (!neligible) { free(htab); free(info); return false; }

  bool any = false;
  unsigned total_inlined = 0, leaf_inlined = 0, multi_inlined = 0;

  /* Process large dispatchers after their helpers have been inlined and
   * re-screened. Charge the expanded body, independent of definition order. */
  for (unsigned late = 0; late <= (unsigned)dispatch_leaves; late++)
  for (size_t fi = 0; fi < m->len; fi++) {
    CirFn *caller = m->fns[fi];
    if (!caller || !caller->len ||
        caller->len > (dispatch_leaves ? CIR_INLINE_DISPATCH_BLOCKS : CIR_INLINE_LEAF_CALLER_BLOCKS) ||
        caller->noipa || caller->ms_abi || caller->variadic ||
        caller->gnu_setjmp || caller->next_id > 65536)
      continue;
    if ((caller->len > CIR_INLINE_LEAF_CALLER_BLOCKS) != late) continue;
    size_t caller_insts = 0;
    for (size_t b = 0; b < caller->len; b++) caller_insts += caller->blocks[b].len;
    bool oversized = caller->len > CIR_INLINE_LEAF_CALLER_BLOCKS ||
                     caller_insts > CIR_INLINE_LEAF_CALLER_INSTS;
    if (oversized) {
      if (!dispatch_leaves || caller_insts > CIR_INLINE_DISPATCH_INSTS) continue;
      bool dispatched = false;
      for (size_t b = 0; b < caller->len && !dispatched; b++) {
        const CirBlock *q = &caller->blocks[b];
        const CirInst *t = &q->inst[q->len - 1];
        dispatched = t->op == CIR_INDIRECT_JUMP ||
                     (t->op == CIR_SWITCH && t->dispatch && t->dispatch->count >= 64);
      }
      if (!dispatched) continue;
    }
    bool allow_multi = (caller->len <= CIR_INLINE_MAX_CALLER_BLOCKS &&
                        caller_insts <= CIR_INLINE_MAX_CALLER_INSTS);

    unsigned growth = 0, nmulti = 0, nleaf = 0;
    unsigned branch_growth = 0, nguards = 0, guard_growth = 0;
    unsigned *order = NULL;
    bool fn_changed = false, spliced = false;
    /* A leaf contains no calls. One follow-up pass suffices for leaves
     * exposed by the first pass's CFG splices. */
    for (unsigned pass = 0; pass < 2; pass++) {
      bool pass_changed = false;
      for (size_t b = 0; b < caller->len && nleaf < CIR_INLINE_MAX_LEAF_PER_CALLER; b++) {
        size_t pos = 0;
        while (pos < caller->blocks[b].len && nleaf < CIR_INLINE_MAX_LEAF_PER_CALLER) {
          const CirInst *inst = &caller->blocks[b].inst[pos];
          if (inst->op != CIR_CALL || !inst->sym || inst->a || inst->b ||
              !cir_private_direct_call(inst)) {
            pos++;
            continue;
          }
          int idx = cir_name_index_lookup(m,htab,hcap,inst->sym);
          if (idx < 0 || (size_t)idx == fi) { pos++; continue; }
          const CirInlineInfo *ci = &info[idx];
          if (pass && !ci->single_block_leaf) { pos++; continue; }
          bool guard = false;
          if (oversized) {
            if (caller->next_id > 65536 - (CIR_INLINE_MAX_IDS + CIR_INLINE_MAX_PARAMS + 2) ||
                caller_insts + ci->total_insts > CIR_INLINE_DISPATCH_INSTS) {
              pos++;
              continue;
            }
            if (ci->single_block_leaf) {
              if (ci->total_insts > 32 || ci->nlocals > 3 ||
                  nleaf >= CIR_INLINE_DISPATCH_SITES ||
                  growth + ci->total_insts > CIR_INLINE_DISPATCH_GROWTH) {
                pos++;
                continue;
              }
            } else if (!late ||
                       caller->len + ci->fn->len + 1 > CIR_INLINE_DISPATCH_BLOCKS ||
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
          bool tiny_leaf = ci->single_block_leaf ||
                           (!ci->ncalls && !ci->nlocals && ci->fn->len <= 4 && ci->total_insts <= 24);
          unsigned max_growth = ci->fn->inline_hint ? 1024u : (unsigned)CIR_INLINE_MAX_CALLER_GROWTH;
          unsigned max_multi = ci->fn->inline_hint ? 28u : 16u;
          if (!ci->aggregate && !oversized && (
              caller_insts > 16384 || caller->next_id > 32768 ||
              (!tiny_leaf && (nmulti + nleaf >= CIR_INLINE_MAX_TOTAL_PER_CALLER ||
                              nmulti >= max_multi || growth + ci->total_insts > max_growth)))) {
            pos++;
            continue;
          }
          if (!cir_inline_site_ok(caller, inst, ci)) { pos++; continue; }
          if (!oversized && !ci->single_block_leaf) {
            /* Leaf expansions count toward the site limit. Give aggregate
             * splices that add no CFG edges more room after those leaves.
             * Keep the instruction, growth and non-leaf limits unchanged. */
            unsigned sites = (ci->aggregate && ci->fn->len == 1) || tiny_leaf
                ? CIR_INLINE_MAX_STRAIGHT_AGG_SITES : CIR_INLINE_MAX_TOTAL_PER_CALLER;
            unsigned multi_cap = tiny_leaf ? 64u : ci->fn->inline_hint ? 28u : (unsigned)CIR_INLINE_MAX_MULTI_PER_CALLER;
            if (!allow_multi ||
                nmulti >= multi_cap ||
                nmulti + nleaf >= sites ||
                (!tiny_leaf && growth + ci->total_insts > max_growth) ||
                caller_insts + ci->total_insts > CIR_INLINE_MAX_CALLER_INSTS ||
                caller->len + ci->fn->len + 1 > CIR_INLINE_MAX_CALLER_BLOCKS) {
              pos++;
              continue;
            }
          } else if (!oversized && caller_insts + ci->total_insts > CIR_INLINE_LEAF_CALLER_INSTS) {
            pos++;
            continue;
          }
          size_t old_len = caller->len;
          size_t next_pos = pos + 1;
          if (!cir_inline_one(caller, b, pos, ci, &next_pos)) {
            pos++;
            continue;
          }
          /* Keep indices stable during the scan. Link the appended
           * callee and continuation right after their call site, then
           * apply that order during the existing final compaction. */
          if (guarded && caller->len > old_len) {
            if (!order) {
              unsigned limit = oversized ? CIR_INLINE_DISPATCH_BLOCKS : CIR_INLINE_MAX_CALLER_BLOCKS;
              order = malloc(limit * sizeof *order);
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
          spliced |= ci->fn->len > 1;
          caller_insts += ci->total_insts;
          if (!ci->single_block_leaf) {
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
          total_inlined++;
          fn_changed = true;
          pass_changed = true;
          /* On multi-block split, block b ended at pos; advance to next block. */
          if (ci->fn->len != 1 || ci->nreturns != 1) break;
          pos = next_pos;
        }
      }
      if (!pass_changed || !nmulti) break;
    }
    if (!oversized) fn_changed |= cir_inline_packed_pair(caller);
    if (fn_changed) {
      if ((spliced || caller->has_musttail) && (oversized || join_splices))
        cir_join_forward(caller, order);
      free(order);
      bool was_elig = info[fi].eligible;
      cir_inline_screen(caller, &info[fi], guarded);
      if (!was_elig && info[fi].eligible) {
        cir_name_index_insert(htab,hcap,caller->name,(int)fi);
      }
      if (touched) touched[fi] = true;
      any = true;
    }
  }

  free(htab);
  free(info);
  static int inline_trace = -1;
  if (inline_trace < 0) inline_trace = getenv("AIR_INLINE_TRACE") != NULL;
  if (any && inline_trace)
    fprintf(stderr, "AIR_INLINE_TRACE total=%u leaf=%u multi=%u\n",
            total_inlined, leaf_inlined, multi_inlined);
  return any;
}
