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
          if (param_of[arg]) direct_uses |= (uint16_t)(1u
              << (param_of[arg] - 1u));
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
        if (derive) {
          from_home = true;
          continue;
        }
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
        case CIR_PARAM :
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
        case CIR_LOCAL :
        if (!i->id || i->imm > CIR_INLINE_MAX_HOME || i->hi > CIR_INLINE_MAX_HOME)
        return;
        home[i->id] = true;
        local_size[i->id] = (unsigned)i->imm;
        if (i->imm == 1 || i->imm == 2 || i->imm == 4 || i->imm == 8)
        sloc_ok[i->id] = 1;
        nlocals++;
        break;
        case CIR_RETURN :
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
        case CIR_JUMP :
        if (k + 1 != bb->len || !i->yes || i->yes > f->len || i->a || i->b) return;
        succ[b] |= UINT64_C(1) << (i->yes - 1u);
        pred[i->yes - 1u] |= UINT64_C(1) << b;
        break;
        case CIR_BRANCH :
        if (k + 1 != bb->len || !i->yes || i->yes > f->len ||
            !i->no || i->no > f->len || !i->a || i->b)
        return;
        succ[b] |= (UINT64_C(1) << (i->yes - 1u)) | (UINT64_C(1)
            << (i->no - 1u));
        pred[i->yes - 1u] |= UINT64_C(1) << b;
        pred[i->no - 1u] |= UINT64_C(1) << b;
        break;
        case CIR_SWITCH :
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
        case CIR_UNREACHABLE :
        case CIR_SOURCE_UNREACHABLE :
        if (k + 1 != bb->len) return;
        break;
        case CIR_CALL :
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
        case CIR_ATOMIC_OP :
        /* Only loads have one address and no additional value IDs.
         * Clone the atomic operation itself, never a plain load. */
        if (i->imm != C_ATOMIC_LOAD || i->b) return;
        break;
        case CIR_SYMBOL : case CIR_TLS_ADDR : case CIR_LOAD : case CIR_STORE :
        case CIR_COPY : case CIR_CONST : case CIR_FCONST : case CIR_CAST :
        case CIR_ADD : case CIR_SUB : case CIR_MUL : case CIR_DIV : case CIR_MOD :
        case CIR_SHL : case CIR_SHR : case CIR_AND : case CIR_OR : case CIR_XOR :
        case CIR_NEG : case CIR_BNOT : case CIR_EQ : case CIR_NE : case CIR_LT :
        case CIR_LE : case CIR_GT : case CIR_GE : case CIR_PTRADD :
        case CIR_BIT_INTRINSIC : case CIR_X64_CRC32 : case CIR_X64_BMI :
        case CIR_VECTOR_CMP : case CIR_VECTOR_MOVEMASK : case CIR_VECTOR_SHR_BYTES :
        case CIR_VECTOR_BITWISE : case CIR_VECTOR_MOVNTDQ :
        case CIR_VECTOR_LANE : case CIR_VECTOR_SPLAT : case CIR_VECTOR_MEM :
        case CIR_VECTOR_BLENDV : case CIR_SELECT :
        case CIR_PREFETCH : case CIR_X64_PAUSE :
        break;
        default :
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
  has_backedge = ((reach &~acyclic) != 0);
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
      if (nd != dom[b]) {
        dom[b] = nd;
        ch = true;
      }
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
          if ((s & (UINT64_C(1) << t)) && !ext_in[t]) {
            ext_in[t] = true;
            ch = true;
          }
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
      n_sdef_insts += 2u +(unsigned)sloc_loads[id];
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
                            eff_total <= (out->aggregate
      ? CIR_INLINE_LEAF_INSTS : 40));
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
  if (!defd || !home || !homeptr) {
    free(defd);
    free(home);
    free(homeptr);
    return;
  }

  unsigned nlocals = 0, nreturns = 0, ncalls = 0;
  bool has_indirect_call = false;
  bool ok = true;
  for (size_t b = 0; b < f->len && ok; b++) {
    const CirBlock *bb = &f->blocks[b];
    for (size_t k = 0; k < bb->len; k++) {
      const CirInst *i = &bb->inst[k];
      if (i->type.flags & (CIR_VOLATILE | CIR_ATOMIC)) {
        if (i->op != CIR_ATOMIC_OP || i->imm != C_ATOMIC_LOAD ||
            (i->type.flags & (CIR_VOLATILE | CIR_SEG_MASK))) {
          ok = false;
          break;
        }
      }
      if (i->id >= f->next_id || i->a >= f->next_id || i->b >= f->next_id) {
        ok = false;
        break;
      }
      if (i->id) {
        if (defd[i->id]) {
          ok = false;
          break;
        }
        defd[i->id] = 1;
      }
      switch (i->op) {
        case CIR_PARAM :
        if (b || i->imm >= f->nparams || !cir_type_identical(i->type, f->params[i->imm]))
        ok = false;
        break;
        case CIR_LOCAL :
        if (!i->id || i->imm > CIR_INLINE_SINGLE_MAX_HOME ||
            i->hi > CIR_INLINE_SINGLE_MAX_HOME) {
          ok = false;
          break;
        }
        home[i->id] = 1;
        nlocals++;
        break;
        case CIR_RETURN :
        if (k + 1 != bb->len) {
          ok = false;
          break;
        }
        if (f->result.kind == CIR_VOID) {
          if (i->a) ok = false;
        } else {
          if (!i->a) ok = false;
        }
        nreturns++;
        break;
        case CIR_JUMP :
        if (k + 1 != bb->len || !i->yes || i->yes > f->len || i->a || i->b) ok =
            false;
        break;
        case CIR_BRANCH :
        if (k + 1 != bb->len || !i->yes || i->yes > f->len ||
            !i->no || i->no > f->len || !i->a || i->b) ok = false;
        break;
        case CIR_SWITCH :
        if (k + 1 != bb->len || !i->dispatch || !i->dispatch->cases ||
            !i->dispatch->count || !i->a || i->b ||
            !i->dispatch->fallback || i->dispatch->fallback > f->len) {
          ok = false;
          break;
        }
        for (size_t c = 0; c < i->dispatch->count; c++) {
          CirId tgt = i->dispatch->cases[c].target;
          if (!tgt || tgt > f->len) {
            ok = false;
            break;
          }
        }
        break;
        case CIR_UNREACHABLE :
        case CIR_SOURCE_UNREACHABLE :
        if (k + 1 != bb->len) ok = false;
        break;
        case CIR_CALL :
        if (i->b || (i->sym ? i->a != 0 : !i->a || i->call_flags)) {
          ok = false;
          break;
        }
        if (i->call_flags & (CIR_CALL_PRESERVE_NONE | CIR_CALL_MUSTTAIL |
                             CIR_CALL_VARIADIC | CIR_CALL_MS_ABI | CIR_CALL_RETURNS_TWICE)) {
          ok = false;
          break;
        }
        if (i->sym && !strcmp(i->sym, f->name)) {
          ok = false;
          break;
        }
        if (!i->sym) has_indirect_call = true;
        if (i->call) {
          if (i->call->nargs > 16) {
            ok = false;
            break;
          }
          for (unsigned z = 0; z < i->call->nargs; z++)
          if (!i->call->args[z] || i->call->args[z] >= f->next_id) {
            ok = false;
            break;
          }
        }
        ncalls++;
        if (ncalls > CIR_INLINE_SINGLE_MAX_CALLS) ok = false;
        break;
        case CIR_ATOMIC_OP :
        if (i->imm != C_ATOMIC_LOAD || i->b) ok = false;
        break;
        case CIR_SELECT :
        if (!i->yes || i->yes >= f->next_id) ok = false;
        break;
        case CIR_VECTOR_BLENDV :
        if (i->call) {
          for (unsigned z = 0; z < i->call->nargs; z++)
          if (!i->call->args[z] || i->call->args[z] >= f->next_id) {
            ok = false;
            break;
          }
        }
        break;
        case CIR_SYMBOL : case CIR_TLS_ADDR : case CIR_LOAD : case CIR_STORE :
        case CIR_COPY : case CIR_CONST : case CIR_FCONST : case CIR_CAST :
        case CIR_ADD : case CIR_SUB : case CIR_MUL : case CIR_DIV : case CIR_MOD :
        case CIR_SHL : case CIR_SHR : case CIR_AND : case CIR_OR : case CIR_XOR :
        case CIR_NEG : case CIR_BNOT : case CIR_EQ : case CIR_NE : case CIR_LT :
        case CIR_LE : case CIR_GT : case CIR_GE : case CIR_PTRADD :
        case CIR_BIT_INTRINSIC : case CIR_X64_CRC32 : case CIR_X64_BMI :
        case CIR_VECTOR_CMP : case CIR_VECTOR_MOVEMASK : case CIR_VECTOR_SHR_BYTES :
        case CIR_VECTOR_BITWISE : case CIR_VECTOR_MOVNTDQ :
        case CIR_VECTOR_LANE : case CIR_VECTOR_SPLAT : case CIR_VECTOR_MEM :
        case CIR_PREFETCH : case CIR_X64_PAUSE :
        break;
        default :
        ok = false;
        break;
      }
      if (!ok) break;
    }
  }
  if (!ok || !nreturns ||
      (nreturns > 1 && f->result.kind != CIR_VOID &&
       (!f->result.size || f->result.size > CIR_INLINE_MAX_HOME))) {
    free(defd);
    free(home);
    free(homeptr);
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
            (i->op == CIR_SELECT && !defd[i->yes])) {
          ok = false;
          break;
        }
        if ((i->op == CIR_CALL || i->op == CIR_VECTOR_BLENDV) && i->call) {
          for (unsigned z = 0; z < i->call->nargs; z++)
          if (!defd[i->call->args[z]]) {
            ok = false;
            break;
          }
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
  free(defd);
  free(home);
  free(homeptr);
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
