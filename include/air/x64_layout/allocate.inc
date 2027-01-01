static inline int x64_verify_allocation(const AirFunction *f,
                                        const AirAllocation *a,
                                        const X64Layout *L);

static inline int x64_terminal_cmp(const AirFunction *,const AirAllocation *,const AirBlock *);

static int x64_allocate_mode(const AirFunction *f, AirAllocation *a,
                              X64Layout *L, X64ArgScratch *scratch, int classic,
                              const int *assigned, unsigned nassigned, X64Holes *holes) {
  air_allocation_segments_dispose(a);
  struct AirPassState *saved_ps = L->ps;
  memset(L, 0, sizeof *L);
  L->ps = saved_ps;
  L->addr_plans = L->addr_plans_inline;
  L->addr_plans_cap = X64_ADDR_PLAN_INLINE;
  L->holes = holes;
  X64RaBinding *res = holes ? holes->residency : NULL;
  x64_abi_view_init(f, &L->abi);
  if (!AIR_X64_WIN64 && !classic && !assigned && !f->abi_profile && !L->abi.explicit_profile &&
      f->is_aot && (f->x64_opt_flags & AIR_X64_OPT_AGGRESSIVE_AOT) &&
      !f->is_vararg && !f->sysv_ret_abi && !f->ret_f64 && !f->npins && !f->nasms &&
      !f->has_setjmp && !f->x64_gnu_setjmp && !f->x64_cfi && !f->x64_debug && !f->bc_fail_fn) {
    L->void_return = (uint8_t)(air_function_feature_enabled(f,AIR_OPT_FEATURE_VOID_RETURN)
        && f->c_void_result == 1);
    L->narrow_store_load = (uint8_t)air_function_feature_enabled(f,AIR_OPT_FEATURE_NARROW_STORE_LOAD);
  }
  if (classic) {
    /* Only the bounded classic-I64 definition capture calls this mode.
     * Ordinary C/HolyC entry and call lowering stay under the native profile. */
    static const AirX64StackPolicy policy = {
      AIR_X64_WORD_BYTES, AIR_X64_WORD_BYTES, 0, 0, 32760,
      AIR_X64_STACK_CALLEE_FIXED,
    };
    AirX64StackPop pop;
    if (AIR_X64_WIN64 || f->argc > 8 || f->is_vararg || f->ret_f64 ||
        f->param_stack || f->sysv_ret_abi || f->ncalls || f->nasms || f->npins ||
        !air_x64_stack_pop(&policy, (uint64_t)f->argc*AIR_X64_WORD_BYTES, false, &pop))
    return 0;
    for (unsigned i = 0; i < f->argc; ++i)
    if (f->param_f64[i]) return 0;
    L->classic_pop = pop.callee_bytes;
  }
  if (!x64_pick_temps(f, L)) return 0;
  /* Keep labels as local scheduling barriers. Only their function-wide
   * veto of register-only call setup is unnecessary. */
  for (unsigned i = 0; i < f->nasms; i++)
  if (!air_x64_elf_label(&f->asms[i])) {
    L->opaque_asm = 1;
    break;
  }

  /* Only the selected native residency trial requests this experimental
   * shared descriptor. ABI and opaque assembly classification are now final;
   * neither call records nor their argument rows change in this layout. */
  const char *call_mover = res && f->ncalls ? getenv("AIR_X64_CALL_MOVER_PLAN") : NULL;
  if (call_mover && call_mover[0] == '1') {
    if (f->ncalls <= sizeof L->call_mover_inline) L->call_mover = L->call_mover_inline;
    else L->call_mover = calloc(f->ncalls, sizeof *L->call_mover);
  }

  if (f->nvars > a->var_cap) {
    unsigned nc = f->nvars < 64 ? 64 : f->nvars * 2;
    free(a->var_reg);
    free(a->var_slot);
    a->var_reg = (int *)malloc(nc * sizeof *a->var_reg);
    a->var_slot = (int *)malloc(nc * sizeof *a->var_slot);
    if (!a->var_reg || !a->var_slot) {
      a->var_cap = 0;
      return 0;
    }
    a->var_cap = nc;
  }
  a->slots = 0;
  a->var_slots = 0;
  a->saved_gprs = 0;
  a->saved_xmms = 0;

  /* 2. Compute incoming ABI parameter locations. */
  if (f->argc && scratch) {
    if (f->argc>scratch->cap) {
      unsigned cap = f->argc < 16 ? 16 : f->argc;
      if (cap>AIR_MAX_VALUES) return 0;
      int *p = (int *)realloc(scratch->data,(size_t)cap*2*sizeof *p);
      if (!p) return 0;
      scratch->data = p;
      scratch->cap = cap;
    }
    L->arg_is_reg = scratch->data;
    L->arg_loc = scratch->data+scratch->cap;
  } else if (f->argc) {
    L->arg_is_reg = (int *)malloc((size_t)f->argc * sizeof(int));
    L->arg_loc = (int *)malloc((size_t)f->argc * sizeof(int));
    if (!L->arg_is_reg || !L->arg_loc) return 0;
  }
  uint16_t incoming_gpr_mask = 0;
  uint16_t incoming_xmm_mask = 0;
#if AIR_X64_WIN64
  for (unsigned i = 0; i < f->argc; i++) {
    if (f->param_f64[i] ? (i < L->abi.n_fp_args) : (i < L->abi.n_int_args)) {
      L->arg_is_reg[i] = 1;
      L->arg_loc[i] = f->param_f64[i] ? (int)i : L->abi.int_args[i];
      if (f->param_f64[i]) incoming_xmm_mask |= (uint16_t)(1u << i);
      else incoming_gpr_mask |= (uint16_t)(1u << (unsigned)L->abi.int_args[i]);
    } else {
      L->arg_is_reg[i] = 0;
      L->arg_loc[i] = 16 +(int)L->abi.shadow_space +
      (int)(i - L->abi.n_int_args) * 8;
    }
  }
#else
  unsigned gi = 0, xi = 0, st = 0;
  for (unsigned i = 0; i < f->argc; i++) {
    if (classic) {
      L->arg_is_reg[i] = 0;
      L->arg_loc[i] = (2+(int)i)*AIR_X64_WORD_BYTES;
    } else if (f->param_stack && f->param_stack[i].size) {
      AirStackArg m = f->param_stack[i];
      st = air_sysv_arg_slot(st,m.align);
      L->arg_is_reg[i] = 0;
      L->arg_loc[i] = x64_arg_frame_base+(int)st*x64_stack_slot;
      st += (m.size+7) / 8;
    } else if (f->param_f64[i]) {
      if (xi < L->abi.n_fp_args) {
        L->arg_is_reg[i] = 1;
        L->arg_loc[i] = (int)xi;
        if (air_x64_vec_arg_bytes(f->param_f64[i]))L->xmm_arg_home[xi] = 1;
        if (f->param_f64[i]==AIR_ARG_YMM256)L->ymm_arg_mask |= 1u << xi;
        if (f->param_f64[i]==AIR_ARG_ZMM512)L->zmm_arg_mask |= 1u << xi;
        incoming_xmm_mask |= (uint16_t)(1u << xi);
        xi++;
      } else {
        if (air_x64_vec_arg_bytes(f->param_f64[i])>16)return 0;
        bool vec = f->param_f64[i] == AIR_ARG_XMM128;
        if (vec)st = (st+1)&~1u;
        L->arg_is_reg[i] = 0;
        L->arg_loc[i] = x64_arg_frame_base +(int)st * x64_stack_slot;
        st += vec ? 2 : 1;
      }
    } else {
      if (gi < L->abi.n_int_args) {
        L->arg_is_reg[i] = 1;
        L->arg_loc[i] = L->abi.int_args[gi];
        incoming_gpr_mask |= (uint16_t)(1u << (unsigned)L->abi.int_args[gi]);
        gi++;
      } else {
        L->arg_is_reg[i] = 0;
        L->arg_loc[i] = x64_arg_frame_base +(int)st * x64_stack_slot;
        st++;
      }
    }
  }
  L->va_gp = gi;
  L->va_sse = xi;
  L->va_stack = st;
#endif
  uint16_t fn_flags = 0;
  int have_fn_flags = a->block_flags && f->nb <= a->bcap;
  if (have_fn_flags) {
    for (unsigned k = 0; k < f->nb; k++) {
      uint16_t bf = a->block_flags[k];
      if (!(bf & AIR_BLK_VALID)) {
        have_fn_flags = 0;
        break;
      }
      fn_flags |= bf;
    }
  }
  x64_plan_scalar_arg_homes(f, a, L);
  int have_va = 0;
  if (have_fn_flags) have_va = (fn_flags & AIR_BLK_HAS_VA_START) != 0;
  else for (unsigned i=0;i<f->nv;i++)if (f->v[i].op==AIR_SYSV_VA_START) {
    have_va = 1;
    break;
  }
#if AIR_X64_WIN64
  if (have_va)return 0;
#endif

  /* A raw producer may request an actual frame (including an ABI stack
   * probe) without materializing its address. Only reclaim a declared area
   * when the frontend certified its slots as private. Debug metadata follows
   * the resulting layout; enabling it must not change function text. */
  int live_frame_ref = have_fn_flags && (fn_flags & AIR_BLK_HAS_FRAME_ADDR);
  if (!have_fn_flags)
  for (unsigned i = 0; i < f->nv && !live_frame_ref; i++)
  live_frame_ref = a->last[i] && f->v[i].op == AIR_FRAME_ADDR;
  if (live_frame_ref && !assigned && !L->holes && !L->abi.explicit_profile &&
      L->tmp0 == 0 && x64_pair_returns(f)) {
    L->pair_return = 1;
    live_frame_ref = 0;
  }
  int needs_frame_storage = live_frame_ref
      || (f->frame_size > 0 && !f->cir_frame_private && !L->pair_return) ||
  f->neg_span > 0 || f->extra_frame > 0 || f->nasms || f->has_setjmp
      || f->x64_gnu_setjmp;
  for (unsigned c = 0; !needs_frame_storage && c < f->ncalls; c++)
  if (f->calls[c].sysv_ret_abi) needs_frame_storage = 1;
  int eff_frame_size = needs_frame_storage ? f->frame_size : 0;

  /* Use a caller-saved home for small pure switches and bounded SysV leaves.
     General functions keep the existing hottest-first callee-saved assignment. */
  int homes[AIR_COPY_SLOTS];
  unsigned used = UINT32_MAX, leaf_reserved = 0;
  int leaf_vars = !assigned && x64_leaf_var_homes(f, a, L, incoming_gpr_mask, eff_frame_size, homes, &used, &leaf_reserved);
  unsigned assigned_xmm = 0;
  if (assigned) {
    if (L->abi.explicit_profile || nassigned > f->nvars) return 0;
    for (unsigned i = 0; i < nassigned; i++) {
      int r = assigned[i];
      if (r < 0) continue;
      if (r >= 16) return 0;
      if (air_is_xmm_type(f->vars[i].type)) assigned_xmm |= 1u << r;
      else a->saved_gprs |= (uint16_t)(1u << r);
    }
  }
  int avail_cs[AIR_X64_MAX_ABI_GPRS], n_cs = 0;
  /* The view may name more callee-saved registers than the native descriptor
   * (up to AIR_X64_MAX_ABI_GPRS); the array matches the view capacity. */
  for (unsigned i = 0; !res && i < L->abi.n_callee_gprs && n_cs < AIR_X64_MAX_ABI_GPRS; i++) {
    int r = L->abi.callee_gprs[i];
    if (!f->x64_gnu_setjmp && !((L->pinned_mask | a->saved_gprs) & (1u << (unsigned)r)) &&
        (unsigned)r != L->tmp0 && (unsigned)r != L->tmp1 && (unsigned)r != L->tmp2)
    avail_cs[n_cs++] = r;
  }
  for (unsigned v = 0; v < f->nvars; v++) {
    a->var_reg[v] = v < nassigned ? assigned[v] : leaf_vars ? homes[v] : -1;
    a->var_slot[v] = -1;
  }
  air_plan_native_operands(f, a, 1);
  /* Experimental shared local min/max comparator: exact same two already
   * evaluated i32 values feed one costed select and the terminal branch.
   * Keep the original operands live through the edge, never reload a
   * source-level object or remove a compare with another consumer. */
  static int mm_sel_env = -1;
  int mm_env = __atomic_load_n(&mm_sel_env, __ATOMIC_ACQUIRE);
  if (__builtin_expect(mm_env < 0, 0)) {
    mm_env = (getenv("AIR_EXPERIMENTAL_C_LOCAL_MINMAX_SELECT") != NULL
              ? 1 : 0) |
    (getenv("AIR_MINMAX_SHARED_TRACE") != NULL ? 2 : 0);
    __atomic_store_n(&mm_sel_env, mm_env, __ATOMIC_RELEASE);
  }
  if (!AIR_X64_WIN64 && f->is_aot && f->heavy_opt && !f->nasms && !f->x64_debug &&
      !f->has_setjmp && a->uses && (mm_env & 1))
  for (unsigned bi=0; bi<f->nb; bi++) {
    const AirBlock *bb = &f->block[bi];
    unsigned cid = bb->result;
    if (bb->exit!=AIR_JNZ || cid<bb->start || cid>=bb->end ||
          a->uses[cid]!=2 || a->last[cid]!=bb->end+1 || bb->end-cid>64) continue;
    const AirValue *cv = &f->v[cid];
    if (cv->op!=AIR_ICMP || a->spill[cid]!=-1 ||
          (cv->aux!=AIR_CC_SLT&&cv->aux!=AIR_CC_SLE&&cv->aux!=AIR_CC_SGT&&cv->aux!=AIR_CC_SGE&&
           cv->aux!=AIR_CC_ULT&&cv->aux!=AIR_CC_ULE&&cv->aux!=AIR_CC_UGT&&cv->aux!=AIR_CC_UGE) ||
          cv->a<bb->start || cv->a>=cid || cv->b<bb->start || cv->b>=cid ||
          (f->v[cv->a].type!=AIR_I32 && f->v[cv->a].type!=AIR_U32) ||
          (f->v[cv->b].type!=AIR_I32 && f->v[cv->b].type!=AIR_U32)) continue;
    unsigned select = UINT_MAX, gap = 0;
    int valid = 1;
    for (unsigned j=cid+1;j<bb->end;j++) {
      const AirValue *u = &f->v[j];
      if (u->op==AIR_CALL||u->op==AIR_RAW_ASM||u->op==AIR_X64_PAUSE||u->op==AIR_BOUNDS_CHECK) {
        valid = 0;
        break;
      }
      int n = air_arity(u->op);
      if ((n>=1&&u->a==cid)||(n>=2&&u->b==cid)||(n==3&&u->c==cid)) {
        if (select!=UINT_MAX||u->op!=AIR_SELECT||u->aux||u->a!=cid||
              (u->type!=AIR_I32&&u->type!=AIR_U32)||
              !((u->b==cv->a&&u->c==cv->b)||(u->b==cv->b&&u->c==cv->a))) {
          valid = 0;
          break;
        }
        select = j;
      }
      if (a->last[j]&&u->op!=AIR_NOP&&u->op!=AIR_IMM&&++gap>12) {
        valid = 0;
        break;
      }
    }
    if (!valid||select==UINT_MAX||!a->last[select]) continue;
    a->last[cid] = 0;
    a->uses[cid] = 0;
    a->spill[cid] = AIR_CMP_SELECT_FUSED;
    air_mark_use(a,cv->a,bb->end+1);
    air_mark_use(a,cv->b,bb->end+1);
    if (mm_env & 2) fprintf(stderr,"shared minmax select=%u compare=%u block=%u\n",select,cid,bi);
  }
  unsigned frame_weights[X64_FRAME_WORDS] = {0};
  unsigned n_frame_slots = 0;
  uint64_t frame_candidates = 0;
  if (!L->pair_return && (n_cs || holes)) {
    AirFlow *cf = (L->ps && L->ps->f == f) ? air_ps_flow(L->ps) : NULL;
    if (!L->ps || L->ps->f != f || cf)
    frame_candidates = x64_frame_weights_cached(f, a, frame_weights, L->frame_slot_offs,
                                                  &n_frame_slots, cf, NULL);
  }
  L->n_frame_slots = (uint8_t)n_frame_slots;

  /* Build candidate XMM pool for AIR_F64 AirVar promotion:
   * - Win64: callee-saved xmm6..15 (survive calls; saved/restored 16B in frame).
   * - SysV: caller-saved xmm4..13 (excluding incoming arg XMMs & scratch tmps)
   *   strictly in call-free functions without setjmp/inline-asm/varargs/no-SSE. */
  int avail_xmm_vars[10], n_xmm_vars = 0;
  if (!f->has_setjmp && !f->nasms && !f->x64_no_sse && !have_va) {
#if AIR_X64_WIN64
    for (int i = 0; i < x64_abi.n_saved_xmms; i++) {
      int r = x64_abi.saved_xmms[i];
      if ((unsigned)r != x64_xmm_tmp0 && (unsigned)r != x64_xmm_tmp1)
      avail_xmm_vars[n_xmm_vars++] = r;
    }
#else
    int has_any_call = a->has_calls != 0;
    if (!has_any_call) {
      for (unsigned i = 0; i < f->nv; i++) {
        AirOp op = f->v[i].op;
        if (op == AIR_CALL || (op == AIR_BOUNDS_CHECK && f->bc_base && f->bc_fail_fn)) {
          has_any_call = 1;
          break;
        }
      }
    }
    if (!has_any_call) {
      static const int sysv_xmm_vars[10] = {4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
      for (int i = 0; i < 10; i++) {
        int r = sysv_xmm_vars[i];
        if ((unsigned)r != x64_xmm_tmp0 && (unsigned)r != x64_xmm_tmp1 &&
            !((incoming_xmm_mask | assigned_xmm) & (1u << (unsigned)r)))
        avail_xmm_vars[n_xmm_vars++] = r;
      }
    }
#endif
  }

  unsigned n_f64_vars = 0;
  for (unsigned v = 0; v < f->nvars; v++)
  if (air_is_xmm_type(f->vars[v].type)) n_f64_vars++;

  if (res)n_xmm_vars = 0;
  int weighted = !res && !leaf_vars &&
  (frame_candidates || f->nvars > (unsigned)n_cs ||
      (n_xmm_vars && n_f64_vars > 0)) &&
  f->nvars && (n_cs || n_xmm_vars) && !f->nasms &&
  x64_loop_slot_weights_ps(f, a, a->var_slot, L->ps);
  unsigned loop_uses[AIR_COPY_SLOTS] = {0};
  if (leaf_vars)
  for (unsigned k = 0; k < f->nb; k++) {
    uint32_t w = f->block_counts ? f->block_counts[k] : 1u;
    for (unsigned i = f->block[k].start; i < f->block[k].end; i++)
    if (a->last[i] && (f->v[i].op == AIR_VGET || f->v[i].op == AIR_VSET))
    loop_uses[f->v[i].imm] = air_pgo_add_sat(loop_uses[f->v[i].imm], w);
  }
  /* A preserve_none handler pays no prologue cost for saved registers.
   * Keep incoming words in the same position for the next tail transfer. */
  if (f->c_preserve_none == 2 && !assigned && !leaf_vars && !classic && f->nb) {
    const AirBlock *entry = f->block;
    for (unsigned i = entry->start; i < entry->end; ++i) {
      const AirValue *v = f->v + i;
      if (v->op != AIR_VSET || v->imm >= f->nvars || a->var_reg[v->imm] >= 0 ||
          air_is_xmm_type(f->vars[v->imm].type)) continue;
      const AirValue *arg = f->v + v->a;
      if (arg->op != AIR_ARG || arg->imm >= 4) continue;
      for (int c = 0; c < n_cs; ++c) {
        if (avail_cs[c] != x64_pn_args[arg->imm]) continue;
        a->var_reg[v->imm] = avail_cs[c];
        a->saved_gprs |= 1u << (unsigned)avail_cs[c];
        avail_cs[c] = avail_cs[--n_cs];
        break;
      }
    }
  }
  for (int c = 0; c < n_cs; c++) {
    int best = -1;
    unsigned best_uses = 0;
    for (unsigned v = nassigned; v < f->nvars; v++) {
      if (a->var_reg[v] >= 0 || air_is_xmm_type(f->vars[v].type) ||
          (leaf_vars && !(used & (1u << v)))) continue;
      unsigned count = leaf_vars ? loop_uses[v] : weighted ?
      (unsigned)a->var_slot[v] : f->vars[v].uses;
      if (count > best_uses) {
        best_uses = count;
        best = (int)v;
      }
    }
    /* Counterfactual for decision-level PGO reporting: which variable the
     * unweighted ranking would have promoted at this step. */
    int best_unweighted = -1;
    unsigned best_unweighted_uses = 0;
    if (weighted && f->x64_opt_stats) {
      for (unsigned v = nassigned; v < f->nvars; v++) {
        if (a->var_reg[v] >= 0 || air_is_xmm_type(f->vars[v].type)) continue;
        if (f->vars[v].uses > best_unweighted_uses) {
          best_unweighted_uses = f->vars[v].uses;
          best_unweighted = (int)v;
        }
      }
    }
    int best_frame = -1;
    for (uint64_t left = frame_candidates; left; left &= left - 1) {
      unsigned v = (unsigned)__builtin_ctzll(left);
      if (frame_weights[v] > best_uses) {
        best_uses = frame_weights[v];
        best_frame = (int)v;
      }
    }
    if (best_frame >= 0) {
      uint64_t bit = UINT64_C(1) << (unsigned)best_frame;
      frame_candidates &= ~bit;
      L->registered_frame_slots |= bit;
      L->frame_regs[best_frame] = (uint8_t)avail_cs[c];
      if (f->block_counts && f->x64_opt_stats) f->x64_opt_stats->pgo_frame_promoted++;
    } else if (best >= 0) {
      /* Opening a fresh callee-saved GPR emits a push+pop pair (2 stack ops);
       * skip promoting cold 1- or 2-use variables in non-PGO functions. */
      if (f->c_preserve_none != 2 && !leaf_vars && !f->block_counts && best_uses < 3u) break;
      a->var_reg[best] = avail_cs[c];
      if ((weighted || (leaf_vars && f->block_counts)) && f->x64_opt_stats) {
        f->x64_opt_stats->pgo_var_promoted++;
        if (best_unweighted >= 0 && best_unweighted != best)
        f->x64_opt_stats->pgo_var_choice_changed++;
      }
    } else break;
    a->saved_gprs |= (uint16_t)(1u << (unsigned)avail_cs[c]);
  }

  /* This bit lives only until this allocation returns. Allocation changes
   * homes and liveness scratch, not the scheduled values/blocks or markers. */
  int block_entry_labels = 0;
  if (((f->x64_opt_flags & AIR_X64_OPT_VAR_HOME_REUSE) ||
       ((f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC) &&
        (f->nb > 64 || f->nvars > 64))) && !classic && !leaf_vars && !assigned && !res)
  x64vh_reuse_checked(f, a, L, (f->x64_select & AIR_X64_SELECT_LABEL_MASK)
                              ? &block_entry_labels : NULL);
  /* Promote hottest AIR_F64 AirVars to XMM registers (callee-saved xmm6..15 on
   * Win64; caller-saved xmm4..13 in call-free SysV functions). */
  uint16_t xmm_var_mask = (uint16_t)assigned_xmm;
  /* When the ten call-free homes are oversubscribed, share a smaller
   * palette by liveness to leave room for expression temporaries. */
  int color_leaf = !AIR_X64_WIN64 && n_xmm_vars && n_f64_vars > 10 &&
  !leaf_vars && f->is_aot && (f->x64_opt_flags & AIR_X64_OPT_VIRTUAL_SSA) &&
  !assigned && !res && !classic && !L->abi.explicit_profile;
  int colored_xmm = 0;
  /* Reserve only registers actually colored. Keep xmm0..7 available for
   * arguments and block temporaries, xmm14..15 for emitter scratch. */
  if (!AIR_X64_WIN64 && (a->has_calls || color_leaf) && f->is_aot && n_f64_vars &&
      (f->x64_opt_flags & AIR_X64_OPT_VIRTUAL_SSA) && !assigned && !res &&
      !classic && !have_va && !f->nasms && !f->x64_no_sse) {
    unsigned palette = 0x3f00u &~incoming_xmm_mask &
    ~((1u << x64_xmm_tmp0) | (1u << x64_xmm_tmp1));
    if (palette) x64vh_color(f, a, L, NULL, palette);
    for (unsigned v=0; v<f->nvars; ++v)
    if (a->var_reg[v]>=0 && air_is_xmm_type(f->vars[v].type))
    {
      xmm_var_mask |= (uint16_t)(1u << (unsigned)a->var_reg[v]);
      colored_xmm = 1;
    }
  }

  for (int c = 0; (!color_leaf || !colored_xmm) && c < n_xmm_vars; c++) {
    int best = -1;
    unsigned best_uses = 0;
    for (unsigned v = nassigned; v < f->nvars; v++) {
      if (a->var_reg[v] >= 0 || !air_is_xmm_type(f->vars[v].type) ||
          ((AIR_X64_WIN64 || L->abi.explicit_profile) &&
           air_var_vec_bytes(&f->vars[v]) >= 32u) ||
          (leaf_vars && !(used & (1u << v)))) continue;
      unsigned count = weighted ? (unsigned)a->var_slot[v] : f->vars[v].uses;
      if (count > best_uses) {
        best_uses = count;
        best = (int)v;
      }
    }
    if (best < 0) break;
    int r = avail_xmm_vars[c];
    a->var_reg[best] = r;
    xmm_var_mask |= (uint16_t)(1u << (unsigned)r);
    if (AIR_X64_WIN64 || L->abi.explicit_profile)
    a->saved_xmms |= (uint16_t)(1u << (unsigned)r);
  }

  if (!(!res && !leaf_vars && !classic && x64vh_color_slots(f, a, L))) {
    for (unsigned v = 0; v < f->nvars; v++) {
      if (a->var_reg[v] < 0 && (!leaf_vars || (used & (1u << v)))) {
        if (f->vars[v].type == AIR_SVEC) {
          /* Reserve aligned 8-byte slots matching the vector's concrete width (16/32/64B). */
          unsigned nslots = air_var_vec_bytes(&f->vars[v]) >> 3;
          while (a->var_slots & (nslots - 1u)) a->var_slots++;
          a->var_slot[v] = (int)a->var_slots;
          a->var_slots += nslots;
        } else {
          a->var_slot[v] = (int)(a->var_slots++);
        }
      } else {
        a->var_slot[v] = -1;
      }
    }
  }

  /* 3. Build caller-saved GPR & XMM pools for block-local linear scan. */
#if AIR_X64_WIN64
  static const int gpr_cands[6] = {1, 2, 8, 9, 10, 11};
  int n_gpr_cands = 6;
  static const int xmm_cands[4] = {0, 1, 2, 3};
  int n_xmm_cands = 4;
#else
  static const int gpr_cands[8] = {7, 6, 2, 1, 8, 9, 10, 11};
  int n_gpr_cands = 8;
  static const int xmm_cands[14] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13
  };
  int n_xmm_cands = 14;
#endif
  int gpr_pool[16], ngpr = 0;
  for (int i = 0; i < n_gpr_cands; i++) {
    int r = gpr_cands[i];
    if (!((L->pinned_mask | leaf_reserved) & (1u << (unsigned)r)) &&
        (unsigned)r != L->tmp0 && (unsigned)r != L->tmp1 && (unsigned)r != L->tmp2)
    gpr_pool[ngpr++] = r;
  }
  int xmm_pool[16], nxmm = 0;
  for (int i = 0; i < n_xmm_cands; i++) {
    int r = xmm_cands[i];
    if ((unsigned)r != x64_xmm_tmp0 && (unsigned)r != x64_xmm_tmp1 &&
        !(xmm_var_mask & (1u << (unsigned)r)))
    xmm_pool[nxmm++] = r;
  }

  /* Callee-saved GPRs still free after AirVar/frame promotion. A block-local
   * value that has to survive a call can use one instead of spilling at every
   * tier (including Tier 0/1); leaf functions never touch cs_ssa so they pay
   * zero prologue saves. Raw asm can name arbitrary registers, so it keeps
   * the historical spill policy. */
  int cs_ssa[16], n_cs_ssa = 0;
  unsigned cs_until[16] = {0};
  uint16_t cs_ssa_used = 0;
  if (!f->nasms &&
      (f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_CALL_AFFINITY))) {
    for (int ci = 0; ci < n_cs; ci++) {
      int r = avail_cs[ci];
      if (a->saved_gprs & (1u << (unsigned)r)) continue;
      cs_ssa[n_cs_ssa++] = r;
    }
  }

  x64_plan_address_modes(f, a, L);
  x64_plan_masked_branches(f, a, L, classic, block_entry_labels);

  int scalar_fp_mem = air_function_feature_enabled(f, AIR_OPT_FEATURE_X64_SCALAR_FP_MEM);
  int has_v128_val = 0;
  if (have_fn_flags) {
    if (fn_flags & AIR_BLK_HAS_SVEC) {
      has_v128_val = 1;
      L->void_return = L->narrow_store_load = 0;
    }
    if (fn_flags & AIR_BLK_HAS_PIN) scalar_fp_mem = L->void_return =
        L->narrow_store_load = 0;
  } else {
    for (unsigned i = 0; i < f->nv; i++) {
      if (f->v[i].type == AIR_SVEC) {
        has_v128_val = 1;
        L->void_return = L->narrow_store_load = 0;
        break;
      }
      /* Raw physical register observers need not declare a pin slot. */
      if ((scalar_fp_mem||L->void_return||L->narrow_store_load) && (f->v[i].op==AIR_PIN_GET ||
          f->v[i].op==AIR_PIN_SET || f->v[i].op==AIR_PIN_ADDR))
      scalar_fp_mem = L->void_return = L->narrow_store_load = 0;
    }
  }
  for (unsigned v = 0; !has_v128_val && v < f->nvars; v++) {
    if (f->vars[v].type == AIR_SVEC) has_v128_val = 1;
  }
  if ((res || (f->nb == 1 && (f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC))) &&
      !has_v128_val && scalar_fp_mem && !AIR_X64_WIN64 && !classic &&
      !f->abi_profile && !L->abi.explicit_profile && f->is_aot && !f->x64_no_sse && !f->nasms &&
      !f->is_vararg && !f->has_setjmp && !f->x64_gnu_setjmp && !f->x64_cfi &&
      (!f->x64_debug || res) && !f->bc_fail_fn)
  L->scalar_fp_mem = 1;

  int ra_done = 0;
  if (res) {
    if (!res->assign(res->ctx, f, a, L)) return 0;
    ra_done = 1;
  }
  X64ClobberRecord *clobber_records = NULL;
  if (!ra_done) {
    /* Per-value clobbers for the precomputed scan. One buffer sized by the
     longest block keeps the sweep allocation-free. */
    unsigned max_block_values = 0;
    for (unsigned k = 0; k < f->nb; k++) {
      unsigned n = f->block[k].end - f->block[k].start;
      if (n > max_block_values) max_block_values = n;
    }
    if (max_block_values >= 24) {
      clobber_records = (X64ClobberRecord *)calloc(max_block_values, sizeof *clobber_records);
      if (!clobber_records) return 0;
    }

    /* 4. Lean per-block linear scan (for 1-block leaves, -O0, Tier-0 JIT, and
     fallback when x64ra is not active). */
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      unsigned g_until[16] = {0}, x_until[16] = {0};
      unsigned slots = 0;

      /* Only the entry prefix can still depend on uncaptured ABI registers. */
      unsigned last_arg_pos = b->start;
      if (!k) for (unsigned i = b->start; i < b->end; i++) {
        if (f->v[i].op == AIR_ARG && a->last[i] && L->arg_is_reg[f->v[i].imm] &&
          !air_x64_vec_arg_bytes(f->param_f64[f->v[i].imm])) last_arg_pos =
            i + 1;
      }

      /* Long blocks can have many overlapping live ranges. Record which
       fixed-register clobbers follow each value using a single sweep and
       reuse the unassigned register array until the forward scan. */
      int precomputed = b->end - b->start >= 24;
      enum { X64_STABLE_HOME = 8 };
      if (precomputed) {
        /* Only register-backed virtual slots are interesting. Track writes by
       * physical home separately for GPR and XMM register files. */
        unsigned next_write_gpr[16] = {0}, next_write_xmm[16] = {0};
        /* Nearest following clobber of each physical register, per source. The
       * sweep overwrites older entries as it moves left, so each slot always
       * names the closest event to the right of the current value. */
        unsigned next_call_gpr[16], next_call_xmm[16], next_fixed_gpr[16];
        for (unsigned r = 0; r < 16; r++)
        next_call_gpr[r] = next_call_xmm[r] = next_fixed_gpr[r] = b->end;
        unsigned next_opaque = b->end;
        unsigned call_at = b->end, div_at = b->end, shift_at = b->end;
        int call_parallel = 0;
        for (unsigned i = b->end; i-- > b->start;) {
          unsigned end = a->last[i];
          if (end > b->end) end = b->end;
          int clobbers = 0;
          if (call_at < end && !(call_parallel && call_at + 1 == a->last[i])) clobbers =
              1;
          else {
            if (div_at < end) clobbers |= 2;
            if (shift_at < end) clobbers |= 4;
          }
          X64ClobberRecord *rec = &clobber_records[i - b->start];
          *rec = (X64ClobberRecord){0};
          rec->call_at = call_at;
          for (unsigned r = 0; r < 16; r++) {
            if (next_call_gpr[r] < end) rec->gpr_call |= 1u << r;
            if (next_call_xmm[r] < end) rec->fpr_call |= 1u << r;
            if (next_fixed_gpr[r] < end) rec->gpr_fixed |= 1u << r;
          }
          /* A parallel call is exempt only when it is the last use, and then no
           other call-class event can lie in that single-instruction gap. */
          rec->call_barrier = call_at < end &&
          !(call_parallel && call_at + 1 == a->last[i]);
          if (call_at < end && call_parallel && call_at + 1 == a->last[i])
          rec->gpr_call = rec->fpr_call = 0;
          rec->precise_asm_only = next_opaque >= end;
          switch (f->v[i].op) {
            case AIR_VGET : {
              unsigned vid = (unsigned)f->v[i].imm;
              int r = a->var_reg[vid];
              int vf = air_is_xmm_type(f->vars[vid].type);
              if (r >= 0 && vf == air_is_xmm_type(f->v[i].type)) {
                unsigned nw = vf ? next_write_xmm[r] : next_write_gpr[r];
                if (!nw || a->last[i] <= nw)
                rec->stable_home = 1;
              }
              break;
            }
            case AIR_VSET : {
              unsigned vid = (unsigned)f->v[i].imm;
              int r = a->var_reg[vid];
              if (r >= 0) {
                if (air_is_xmm_type(f->vars[vid].type)) next_write_xmm[r] = i;
                else next_write_gpr[r] = i;
              }
              break;
            }
            case AIR_LOAD : {
              int r = x64_promoted_frame_reg(f, L, f->v[i].a);
              if (r >= 0 && (!next_write_gpr[r] || a->last[i] <= next_write_gpr[r]))
              rec->stable_home = 1;
              break;
            }
            case AIR_STORE : {
              int r = x64_promoted_frame_reg(f, L, f->v[i].a);
              if (r >= 0) next_write_gpr[r] = i;
              break;
            }
            case AIR_CALL : {
              call_at = i;
              call_parallel = x64_parallel_call_ok(f, L, &f->calls[f->v[i].aux]);
              uint32_t g = x64_call_clobber_gprs(), x = x64_call_clobber_fprs();
              for (unsigned r = 0; r < 16; r++) {
                if ((g >> r) & 1) next_call_gpr[r] = i;
                if ((x >> r) & 1) next_call_xmm[r] = i;
              }
              break;
            }
            case AIR_RAW_ASM : case AIR_BOUNDS_CHECK : {
              uint32_t g, x;
              if (f->v[i].op == AIR_BOUNDS_CHECK) {
                g = x64_call_clobber_gprs();
                x = x64_call_clobber_fprs();
                next_opaque = i;
              } else {
                x64_raw_asm_clobbers(&f->asms[f->v[i].aux], &g, &x);
                if (!f->asms[f->v[i].aux].contract) next_opaque = i;
              }
              for (unsigned r = 0; r < 16; r++) {
                if ((g >> r) & 1) next_call_gpr[r] = i;
                if ((x >> r) & 1) next_call_xmm[r] = i;
              }
              call_at = i;
              call_parallel = 0;
              break;
            }
            case AIR_UMULHI : case AIR_SDIV : case AIR_UDIV : case AIR_SMOD : case AIR_UMOD :
            div_at = i;
            for (unsigned r = 0; r < 16; r++)
            if ((AIR_X64_WORD_DIV_FIXED_MASK >> r) & 1) next_fixed_gpr[r] = i;
            break;
            case AIR_SHL : case AIR_SHR : case AIR_SAR :
            if (f->v[i].b < f->nv && f->v[f->v[i].b].op != AIR_IMM) {
              shift_at = i;
              next_fixed_gpr[1] = i; /* RCX carries the variable count */
            }
            break;
            default : break;
          }
          /* The summary bits must be exactly the projection of the masks that
         * the forward scan is about to trust. */
          int derived = 0;
          if (rec->call_barrier) derived |= 1;
          else {
            if (rec->gpr_fixed & AIR_X64_WORD_DIV_FIXED_MASK) derived |= 2;
            if (rec->gpr_fixed & (1u << 1)) derived |= 4;
          }
          if (rec->stable_home) {
            derived |= X64_STABLE_HOME;
            clobbers |= X64_STABLE_HOME;
          }
          assert(derived == clobbers);
          a->reg[i] = clobbers;
        }
      }

      int have_blk_bf = a->block_flags && k < a->bcap
          && (a->block_flags[k] & AIR_BLK_VALID);
      uint16_t blk_bf = have_blk_bf ? a->block_flags[k] : 0;
      int blk_has_clobber = !have_blk_bf ||
      (blk_bf &(AIR_BLK_HAS_CALL | AIR_BLK_HAS_BARRIER | AIR_BLK_HAS_DIV
                | AIR_BLK_HAS_VAR_SHIFT)) != 0;
      int blk_has_vset = !have_blk_bf || (blk_bf & AIR_BLK_HAS_VSET) != 0;
      int blk_has_ls = !have_blk_bf || (blk_bf & AIR_BLK_HAS_LOAD_STORE) != 0;

      for (unsigned i = b->start; i < b->end; i++) {
        const AirValue *v = &f->v[i];
        int clobbers = precomputed ? a->reg[i] : 0;
        const X64ClobberRecord *rec = precomputed
            ? &clobber_records[i - b->start] : NULL;
        a->reg[i] = -1;
        /* The branch consumes the comparison directly. With four argument
       * words resident, reserving a third temporary for the unmaterialized
       * boolean can be the only reason for a frame. */
        if (L->pair_return && i == b->result && x64_terminal_cmp(f,a,b) >= 0) continue;
        if (a->spill[i] == AIR_FRAME_FOLDED) continue;
        if (!a->last[i] || v->op == AIR_IMM || v->op == AIR_NOP ||
          v->op == AIR_VSET || v->op == AIR_PIN_SET || v->op == AIR_STORE ||
          v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMSET_SMALL ||
          v->op == AIR_BOUNDS_CHECK || v->op == AIR_RAW_ASM || v->op == AIR_X64_PAUSE ||
          v->op == AIR_PREFETCH || v->op == AIR_X64_V128_MOVNTDQ)
        continue;

        /* A side-effect-only RMW has no result register or spill slot. */
        if (v->op == AIR_ATOMIC_RMW && a->last[i] == i + 1 &&
          air_rmw_op_valid(air_rmw_decode(v->aux).op))
        continue;

        /* Check if value crosses a call, raw_asm, or fixed-reg clobber. The
       * precomputed record answers the call class from its register masks;
       * the summary bit remains the reference until every consumer moves. */
        int crosses_call = rec ? rec->call_barrier != 0 : (clobbers & 1) != 0;
        assert(!rec || crosses_call == !!(clobbers & 1));
        int crosses_div = rec ? !crosses_call &&
        (rec->gpr_fixed & AIR_X64_WORD_DIV_FIXED_MASK) != 0 : (clobbers & 2)
            != 0;
        int crosses_sh = rec ? !crosses_call && (rec->gpr_fixed &(1u << 1)) != 0
        : (clobbers & 4) != 0;
        assert(!rec || (crosses_div == !!(clobbers & 2) && crosses_sh == !!(clobbers & 4)));
        unsigned end_use = a->last[i];
        unsigned call_pos = rec ? rec->call_at : b->end;
        if (!precomputed && blk_has_clobber) {
          for (unsigned u = i + 1; u < b->end && u < end_use; u++) {
            AirOp uop = f->v[u].op;
            if (uop == AIR_CALL || uop == AIR_RAW_ASM || uop == AIR_BOUNDS_CHECK) {
              if (!(uop == AIR_CALL && u + 1 == end_use &&
                  x64_parallel_call_ok(f, L, &f->calls[f->v[u].aux]))) {
                crosses_call = 1;
                call_pos = u;
                break;
              }
            }
            if (uop == AIR_UMULHI || uop == AIR_SDIV || uop == AIR_UDIV ||
              uop == AIR_SMOD || uop == AIR_UMOD)
            crosses_div = 1;
            if ((uop == AIR_SHL || uop == AIR_SHR || uop == AIR_SAR) &&
              f->v[u].b < f->nv && f->v[f->v[u].b].op != AIR_IMM)
            crosses_sh = 1;
          }
        }

        if (v->op == AIR_ARG && L->arg_is_reg[v->imm] && !crosses_call &&
          !air_x64_vec_arg_bytes(f->param_f64[v->imm])) {
          /* Can read incoming arg directly if not clobbered before end_use */
          int ar = L->arg_loc[v->imm];
          int is_f = air_is_xmm_type(v->type);
          int ar_ok = !((L->pinned_mask | leaf_reserved) &(1u << (unsigned)ar));
          if (!ar_ok && !(L->pinned_mask & (1u << (unsigned)ar)) &&
            (leaf_reserved & (1u << (unsigned)ar)) && k == 0) {
            ar_ok = 1;
            for (unsigned u = i + 1; u < b->end && u < end_use; u++) {
              if (f->v[u].op == AIR_VSET && f->v[u].imm < f->nvars &&
                !air_is_xmm_type(f->vars[f->v[u].imm].type) &&
                a->var_reg[f->v[u].imm] == ar && u + 1 < end_use) {
                ar_ok = 0;
                break;
              }
            }
          }
          if (!is_f && !crosses_div && !crosses_sh && ar_ok &&
            ar != (int)L->tmp0 && ar != (int)L->tmp1 && ar != (int)L->tmp2) {
            a->reg[i] = ar;
            for (int j = 0; j < ngpr; j++)
            if (gpr_pool[j] == ar && g_until[j] < end_use) g_until[j] = end_use;
            continue;
          }
          if (is_f) {
            a->reg[i] = ar;
            for (int j = 0; j < nxmm; j++)
            if (xmm_pool[j] == ar && x_until[j] < end_use) x_until[j] = end_use;
            continue;
          }
        }

        /* A stable home can supply uses directly without a copy or spill
       * (across calls only if the home is callee-saved). */
        if (!f->nasms && v->op == AIR_VGET && a->var_reg[v->imm] >= 0 &&
          air_is_xmm_type(v->type) == air_is_xmm_type(f->vars[v->imm].type)) {
          int is_f = air_is_xmm_type(v->type);
          int home = a->var_reg[v->imm];
          int home_callee_saved = is_f
              ? ((a->saved_xmms &(1u << (unsigned)home)) != 0)
          : ((a->saved_gprs &(1u << (unsigned)home)) != 0);
          if (!crosses_call || home_callee_saved) {
            int stable = precomputed
                ? rec->stable_home : (clobbers & X64_STABLE_HOME);
            assert(!precomputed || stable == !!(clobbers & X64_STABLE_HOME));
            if (!precomputed) {
              stable = 1;
              if (blk_has_vset) {
                for (unsigned u = i + 1; u < b->end && u < end_use; u++)
                if (f->v[u].op == AIR_VSET &&
                    air_is_xmm_type(f->vars[f->v[u].imm].type) == is_f &&
                    a->var_reg[f->v[u].imm] == home) {
                  stable = 0;
                  break;
                }
              }
            }
            if (stable) {
              a->reg[i] = home;
              continue;
            }
          }
        }
        if (!f->nasms && v->op == AIR_LOAD && !air_is_xmm_type(v->type)) {
          int home = x64_promoted_frame_reg(f, L, v->a);
          if (home >= 0) {
            int stable = precomputed
                ? rec->stable_home : (clobbers & X64_STABLE_HOME);
            assert(!precomputed || stable == !!(clobbers & X64_STABLE_HOME));
            if (!precomputed) {
              stable = 1;
              if (blk_has_ls) {
                for (unsigned u = i + 1; u < b->end && u < end_use; u++)
                if (f->v[u].op == AIR_STORE &&
                    x64_promoted_frame_reg(f, L, f->v[u].a) == home) {
                  stable = 0;
                  break;
                }
              }
            }
            if (stable) {
              a->reg[i] = home;
              continue;
            }
          }
        }

        /* Contract raw asm names the registers it destroys, so a value can stay
       * in any register the asm leaves alone. Opaque barriers (calls, bounds
       * checks, unchecked asm) keep the full spill; the per-register masks
       * decide GPRs and XMMs separately. */
        int precise_asm = rec && rec->precise_asm_only;
        /* Calls also have precise physical masks in long blocks. A vector
       * live across an ordinary SysV call still has no preserved XMM home;
       * route it to the full-width bridge, just as on the short-block scan. */
        int vector_call = v->type == AIR_SVEC && !AIR_X64_WIN64 && !f->nasms &&
        call_pos < b->end && f->v[call_pos].op == AIR_CALL;
        if (crosses_call && (!precise_asm || vector_call)) {
          /* A value that is still needed after the call can stay in a free
         * callee-saved register: calls preserve it, so no spill/reload is
         * needed at either side. Values that die at the call are not worth
         * a prologue save. */
          /* A typed cross-block snapshot cannot use a saved GPR or the
         * ordinary one-word call spill, even without regional splitting. */
          if (v->type == AIR_SVEC) {
            a->spill[i] = x64_temp_slot(&slots, v);
            continue;
          }
          if ((f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT)) ==
                (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT) &&
            !L->classic_pop && a->spill[i] == -1 &&
            (v->op == AIR_DATA_ADDR || v->op == AIR_FRAME_ADDR) &&
            !f->x64_debug && !f->x64_cfi &&
            x64_global_arg_remat(f, a, L, k, i)) {
            a->spill[i] = X64_REMAT;
            L->remat_values++;
            continue;
          }
          if (!air_is_float_type(v->type) && end_use > call_pos + 1) {
            int pick = -1, spare = -1;
            for (int ci = 0; ci < n_cs_ssa; ci++) {
              int cs = cs_ssa[ci];
              if (cs_until[cs] > i) continue;
              if (cs_ssa_used & (1u << cs)) {
                pick = cs;
                break;
              }
              if (spare < 0) spare = cs;
            }
            if (pick < 0 && (f->nb > 1 || !a->uses || a->uses[i] > 1)) pick =
                spare;
            if (pick >= 0) {
              a->reg[i] = pick;
              cs_until[pick] = end_use;
              cs_ssa_used |= (uint16_t)(1u << pick);
              a->saved_gprs |= (uint16_t)(1u << pick);
              continue;
            }
          }
          if (x64_remat_eligible(f, a, i)) {
            a->spill[i] = X64_REMAT;
            L->remat_values++;
          } else {
            a->spill[i] = (int)(slots++);
          }
          continue;
        }

        if (air_is_xmm_type(v->type)) {
          /* Reuse a dead operand register in-place to eliminate redundant moves. */
          int coalesced = 0;
          if (v->op == AIR_COPY || v->op == AIR_FNEG || v->op == AIR_FABS ||
            v->op == AIR_FSQRT || v->op == AIR_FCONVERT ||
            v->op == AIR_FADD || v->op == AIR_FSUB ||
            v->op == AIR_FMUL || v->op == AIR_FDIV ||
            v->op == AIR_V128_LANE_RR || v->op == AIR_V256_FMADD_RR ||
            (v->op == AIR_V128_SPLAT_RR &&
             air_is_xmm_type(f->v[v->a].type))) {
            unsigned cand = (v->op == AIR_V256_FMADD_RR
                && !v->aux) ? v->c : v->a;
            int r = a->reg[cand];
            if (r >= 0 && a->last[cand] == i + 1 &&
              !(precise_asm && x64_clobber_blocks_reg(rec, (unsigned)r, 1)) &&
              !(i < last_arg_pos && (incoming_xmm_mask & (1u << (unsigned)r)))) {
              for (int j = 0; j < nxmm; j++) {
                if (xmm_pool[j] == r && x_until[j] == i + 1) {
                  a->reg[i] = r;
                  x_until[j] = end_use;
                  coalesced = 1;
                  break;
                }
              }
            }
          }
          for (int j = 0; !coalesced && j < nxmm; j++) {
            int r = xmm_pool[j];
            if (i < last_arg_pos && (incoming_xmm_mask & (1u << (unsigned)r)))
            continue;
            if (precise_asm && x64_clobber_blocks_reg(rec, (unsigned)r, 1)) continue;
            if (x_until[j] <= i) {
              a->reg[i] = r;
              x_until[j] = end_use;
              break;
            }
          }
        } else {
          /* Reuse a dead input register in-place on 1/2-op ALU, extend, and load
         * instructions so x64_generate_mode skips redundant mov dst, lhs. */
          int coalesced = 0;
          int can_lhs = (v->op == AIR_COPY || v->op == AIR_NEG
                         || v->op == AIR_BNOT ||
                         v->op == AIR_SEXT || v->op == AIR_ZEXT
                         || v->op == AIR_ZERO ||
                         v->op == AIR_LOAD || v->op == AIR_ADD
                         || v->op == AIR_SUB ||
                         v->op == AIR_MUL || v->op == AIR_AND || v->op == AIR_OR
                         ||
                         v->op == AIR_XOR || v->op == AIR_SHL
                         || v->op == AIR_SHR ||
                         v->op == AIR_SAR);
          if (can_lhs) {
            int commutes = (v->op == AIR_ADD || v->op == AIR_MUL ||
                            v->op == AIR_AND || v->op == AIR_OR
                            || v->op == AIR_XOR);
            int var_shift = (v->op == AIR_SHL || v->op == AIR_SHR
                || v->op == AIR_SAR) &&
            f->v[v->b].op != AIR_IMM;
            unsigned cands[2] = {v->a, v->b};
            int ncands = commutes ? 2 : 1;
            for (int ci = 0; ci < ncands && !coalesced; ci++) {
              unsigned cand = cands[ci];
              int r = a->reg[cand];
              if (r < 0 || a->last[cand] != i + 1) continue;
              if (var_shift && r == 1) continue;
              if (i < last_arg_pos && (incoming_gpr_mask & (1u << (unsigned)r)))
              continue;
              if (crosses_div && (AIR_X64_WORD_DIV_FIXED_MASK & (1u << (unsigned)r)))
              continue;
              if (crosses_sh && r == 1) continue;
              if (precise_asm && x64_clobber_blocks_reg(rec, (unsigned)r, 0))
              continue;
              for (int j = 0; j < ngpr; j++) {
                if (gpr_pool[j] == r && g_until[j] == i + 1) {
                  a->reg[i] = r;
                  g_until[j] = end_use;
                  coalesced = 1;
                  break;
                }
              }
            }
          }
          int hint = coalesced ? -1 : x64_outgoing_arg_hint(f, a, L, i);
          int pick = -1;
          for (int j = 0; !coalesced && j < ngpr; j++) {
            int r = gpr_pool[j];
            if (i < last_arg_pos && (incoming_gpr_mask & (1u << (unsigned)r)))
            continue;
            if (crosses_div && (AIR_X64_WORD_DIV_FIXED_MASK & (1u << (unsigned)r)))
            continue;
            if (crosses_sh && r == 1) continue;
            if (precise_asm && x64_clobber_blocks_reg(rec, (unsigned)r, 0))
            continue;
            if (g_until[j] <= i) {
              if (pick < 0) pick = j;
              if (hint < 0 || r == hint) {
                pick = j;
                break;
              }
            }
          }
          if (pick >= 0) {
            a->reg[i] = gpr_pool[pick];
            g_until[pick] = end_use;
          } else if (!coalesced && f->nb == 1 && !a->has_calls && !f->nasms &&
                   n_cs_ssa > 0 &&
                   (f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC)) {
            /* In 1-block leaf functions, spill to unused callee-saved GPRs
           * before creating stack temp slots (preferring already-opened CS). */
            int cpick = -1, cspare = -1;
            for (int ci = 0; ci < n_cs_ssa; ci++) {
              int cs = cs_ssa[ci];
              if (cs_until[cs] > i) continue;
              if (i < last_arg_pos && (incoming_gpr_mask & (1u << (unsigned)cs)))
              continue;
              if (crosses_div && (AIR_X64_WORD_DIV_FIXED_MASK & (1u << (unsigned)cs)))
              continue;
              if (crosses_sh && cs == 1) continue;
              if (precise_asm && x64_clobber_blocks_reg(rec, (unsigned)cs, 0))
              continue;
              if (cs_ssa_used & (1u << cs)) {
                cpick = cs;
                break;
              }
              if (cspare < 0) cspare = cs;
            }
            if (cpick < 0) cpick = cspare;
            if (cpick >= 0) {
              a->reg[i] = cpick;
              cs_until[cpick] = end_use;
              cs_ssa_used |= (uint16_t)(1u << cpick);
              a->saved_gprs |= (uint16_t)(1u << cpick);
            }
          }
        }
        if (a->reg[i] < 0) {
          if (x64_remat_eligible(f, a, i)) {
            a->spill[i] = X64_REMAT;
            L->remat_values++;
          } else {
            a->spill[i] = x64_temp_slot(&slots, v);
          }
        }
      }
      if (slots > a->slots) a->slots = slots;
    }
  } /* !ra_done */

  /* Compute terminal AIR_RET integer results directly into RAX (L->tmp0). */
  int resident_ret = res && !AIR_X64_WIN64 && f->is_aot && res->sole_local_read
      &&
  !f->has_setjmp && !f->x64_gnu_setjmp && !f->x64_debug && !f->x64_cfi &&
  air_function_feature_enabled(f, AIR_OPT_FEATURE_X64_ABI_TRANSFER);
  if ((!res || resident_ret) && !f->ret_f64 && !f->sysv_ret_abi && !f->nasms && !f->npins &&
      !L->abi.explicit_profile && L->tmp0==0) {
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      if (b->exit != AIR_RET) continue;
      unsigned id = b->result;
      if (id < b->start || id >= b->end || a->last[id] != b->end + 1) continue;
      if (a->spill[id] < -1) continue;
      if (a->nmoves && a->move_off[id+1] != a->move_off[b->end]) continue;
      const AirValue *v = &f->v[id];
      if (air_is_xmm_type(v->type)) continue;
      int op_ok = 0;
      switch (v->op) {
        case AIR_ADD : case AIR_SUB : case AIR_MUL : case AIR_AND : case AIR_OR : case AIR_XOR :
        case AIR_NEG : case AIR_BNOT : case AIR_ZEXT : case AIR_SEXT : case AIR_COPY : case AIR_ZERO :
        case AIR_SHL : case AIR_SHR : case AIR_SAR :
        case AIR_SDIV : case AIR_UDIV :
        case AIR_ICMP : case AIR_SELECT :
        case AIR_VGET : case AIR_FRAME_ADDR : case AIR_DATA_ADDR :
        case AIR_SHORT_ADDR : case AIR_LADDR :
        case AIR_X64_ROR_IMM : case AIR_X64_CTZ : case AIR_X64_TZCNT :
        case AIR_X64_BSR32 : case AIR_X64_BSR64 : case AIR_X64_BMI : case AIR_X64_CRC32 :
        case AIR_F2I : case AIR_F2U : case AIR_BITCAST_F2I :
        op_ok = 1;
        break;
        case AIR_PIN_GET :
        /* An exact current-frame observer reads reserved RBP, never
           an allocator scratch register. Return it directly in RAX. */
        op_ok = f->nb == 1 && f->nv == 1 && v->aux == 5 &&
        v->type == AIR_U64 &&
        air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN);
        break;
        case AIR_LOAD :
        op_ok = !((v->aux >> 5) & 1);
        break;
        case AIR_CALL :
        op_ok = !L->graph_splits && !f->calls[v->aux].ret_f64
            && !f->calls[v->aux].sysv_ret_abi;
        break;
        default : break;
      }
      if (!op_ok) continue;
      if (res) {
        /* Only redirect the final definition with one exit read. Loads,
         * comparisons and addresses can choose RAX without first copying
         * a destructive input there. Keep all other allocated homes. */
        if ((v->op != AIR_LOAD && v->op != AIR_ICMP && v->op != AIR_ZERO &&
             v->op != AIR_FRAME_ADDR && v->op != AIR_DATA_ADDR) || res->skip[id] ||
            (res->index && res->index[k]) || !res->sole_local_read(res->ctx, id, b->end) ||
            id + 1 != b->end || a->seg_off || a->reg[id] < 0 || a->spill[id] != -1) continue;
      }
      if (a->seg_off) {
        if (a->seg_off[id + 1] - a->seg_off[id] != 1) continue;
        if (a->move_off) {
          unsigned m_lo = a->move_off[id], m_hi = a->move_off[b->end];
          int has_mv = 0;
          for (unsigned mi = m_lo; mi < m_hi; mi++)
          if (a->seg_moves[mi].value == id) {
            has_mv = 1;
            break;
          }
          if (has_mv) continue;
        }
      }
      int tail_clean = 1;
      for (unsigned j = id + 1; j < b->end; j++) {
        if (!a->last[j]) continue;
        AirOp jop = f->v[j].op;
        /* Some negative markers still emit code. Only skip operations
         * known not to touch the unallocated ABI result register. */
        if (jop == AIR_NOP || jop == AIR_IMM) continue;
        tail_clean = 0;
        break;
      }
      if (!tail_clean) continue;
      a->reg[id] = -1;
      a->spill[id] = X64_RET_RAX;
      if (a->seg_off) {
        AirSegment *sg = &a->segments[a->seg_off[id]];
        sg->reg = -1;
        sg->spill = X64_RET_RAX;
      }
    }
  }

  /* 5. Compute outgoing call stack-argument space & final stack frame layout. */
  unsigned max_stack_args = 0;
  L->out_align = L->abi.stack_align < 16 ? 16 : L->abi.stack_align;
  for (unsigned c = 0; c < f->ncalls; c++) {
    const AirCall *call = &f->calls[c];
#if AIR_X64_WIN64
    unsigned sa = call->nargs > x64_abi.n_arg_gprs
        ? call->nargs - x64_abi.n_arg_gprs : 0;
#else
    if (call->x64_ms_abi) {
      unsigned homes = air_x64_win64_profile.stack.home_bytes
          / air_x64_win64_profile.stack.slot_bytes;
      unsigned sa = call->nargs < homes ? homes : call->nargs;
      if (sa>max_stack_args)max_stack_args = sa;
      continue;
    }
    unsigned gi_c = 0, xi_c = 0, sa = 0;
    for (unsigned j = 0; j < call->nargs; j++) {
      const AirCallArg *arg = &f->call_args[call->arg_start+j];
      if (arg->on_stack.size) {
        sa = air_sysv_arg_slot(sa,arg->on_stack.align);
        if (arg->on_stack.align>L->out_align)L->out_align = arg->on_stack.align;
        sa += (arg->on_stack.size+7) / 8;
      } else if (arg->is_f64) {
        if (xi_c < x64_abi.n_arg_xmms) xi_c++;
        else if (air_x64_vec_arg_bytes(arg->is_f64)>16)return 0;
        else if (arg->is_f64==AIR_ARG_XMM128)sa = ((sa+1)&~1u)+2;
        else sa++;
      } else {
        if (gi_c < x64_abi.n_arg_gprs) gi_c++;
        else sa++;
      }
    }
#endif
    if (sa > max_stack_args) max_stack_args = sa;
  }

  /* PIN_SET can update the addressable pin cell. Preserve the ABI's
     original callee-saved values separately in the regular save area. */
  L->n_saved_gprs = 0;
  /* A preserve_none entry owes no RBX/R12-R15 restoration. They remain
   * valid homes *across ordinary SysV calls*, so keep the allocator's
   * normal across-call palette; omit the entry/exit saves only. */
  for (unsigned i = 0; !f->c_preserve_none && i < L->abi.n_callee_gprs; i++) {
    int r = L->abi.callee_gprs[i];
    if (f->x64_gnu_setjmp || ((a->saved_gprs | L->pinned_mask | L->temp_saved_mask) & (1u << (unsigned)r)))
    L->saved_gpr_list[L->n_saved_gprs++] = r;
  }
  if (classic) {
    /* These registers are volatile to the shared SysV allocator but
     * nonvolatile to TempleOS. Keep existing SysV saves too (RBX is extra). */
    static const int preserved[] = {6, 7, 10, 11};
    for (unsigned j = 0; j < sizeof preserved/sizeof *preserved; ++j)
    L->saved_gpr_list[L->n_saved_gprs++] = preserved[j];
  }
  L->saved_gpr_bytes = L->n_saved_gprs * 8;

  L->n_saved_xmms = 0;
#if AIR_X64_WIN64
  for (int i = 0; i < x64_abi.n_saved_xmms; i++) {
    int r = x64_abi.saved_xmms[i];
    if (a->saved_xmms & (1u << (unsigned)r))
    L->saved_xmm_list[L->n_saved_xmms++] = r;
  }
#endif

  int off = L->saved_gpr_bytes;
  off += f->npins * 8;
  L->pin_base_disp = -off;
  if (L->n_saved_xmms > 0) {
    off = (off + 15) &~15;
    off += L->n_saved_xmms * 16;
    L->saved_xmm_base_disp = -off;
  }
  off += (int)a->var_slots * 8;
  L->var_base_disp = -off;
  if (!res)off += (int)a->slots * 8; /* one physical spill bank in residency mode */
  L->spill_base_disp = -off;
  if (!have_fn_flags || (fn_flags & AIR_BLK_HAS_FMA)) {
    for (unsigned i = 0; i < f->nv; ++i) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_FMA && a->reg[v->c] < 0 && f->v[v->c].op == AIR_IMM) {
        off += 8;
        L->fma_lit_disp = -off;
        break;
      }
    }
  }
  if (L->pinned_mask && a->has_calls) {
    off += 8;
    L->call_tmp_disp = -off;
  }
  /* Stack alignment is a minimum: 16 is required by the internal 128-bit
   * XMM save areas even when a client profile asks for less. */
  const unsigned frame_align = L->abi.stack_align < 16
      ? 16 : L->abi.stack_align;
  const int align_mask = (int)frame_align - 1;
  int ef = (f->extra_frame + align_mask) &~align_mask;
  off += ef;
  L->extra_base_disp = -off;
  int have_xmm_home = 0;
  for (unsigned j=0;j<x64_abi.n_arg_xmms;j++)if (L->xmm_arg_home[j]) {
    have_xmm_home = 1;
    off = (off+15)&~15;
    /* A YMM argument home can escape directly under -fconserve-stack.
     * Reserve 64 bytes (32 + 31 rounded to 16) so a runtime round-up to
     * 32 stays inside the slot while keeping `off` 16-byte aligned for
     * va_base_disp, frame_base_disp, and scalar_home_base. */
    off += (L->zmm_arg_mask&(1u << j)) ? 128 : (L->ymm_arg_mask&(1u << j))
        ? 64 : 16;
    L->xmm_arg_home[j] = -off;
  }
  if (have_va) {
    off = (off+15)&~15;
    off += 176;
    L->va_base_disp = -off;
  }
  /* HolyC frame: [frame_base - frame_size .. frame_base + neg_span + 16].
   * Omit dead frame padding when no live AIR_FRAME_ADDR / neg_span / extra_frame exists. */
  int h_neg = needs_frame_storage
      ? ((f->neg_span + 16 + align_mask) &~align_mask) : 0;
  int h_pos = needs_frame_storage
      ? ((eff_frame_size + align_mask) &~align_mask) : 0;
  off += h_neg;
  L->frame_base_disp = -off;
  off += h_pos;

  if (L->scalar_home_mask) {
    off += 8 * __builtin_popcount(L->scalar_home_mask);
    L->scalar_home_base = -off;
    for (unsigned j = 0; j < f->argc; j++)
    if (L->arg_loc[j] < 0)
    L->arg_loc[j] = x64_scalar_home_disp(L, (unsigned)~L->arg_loc[j]);
  }

  int out_bytes = (int)max_stack_args * 8;
  if (a->has_calls) out_bytes += (int)L->abi.shadow_space;
  int out_mask = (int)L->out_align - 1;
  L->out_arg_bytes = (out_bytes + out_mask) &~out_mask;
  off += L->out_arg_bytes;

  /* Ensure (saved_gpr_bytes + frame_sub) is aligned to the requested stack
   * alignment (push rbp leaves rsp 16-byte aligned on entry). */
  int total_below_rbp = (off + align_mask) &~align_mask;
  L->frame_sub = total_below_rbp - L->saved_gpr_bytes;

  int uses_stack_arg = 0;
  for (unsigned i = 0; i < f->argc; i++)
  if (!L->arg_is_reg[i]) uses_stack_arg = 1;
  int dynamic_stack = 0;
  if (have_fn_flags) dynamic_stack = (fn_flags & AIR_BLK_HAS_DYN_STACK) != 0;
  else for (unsigned i=0;i<f->nv;i++)if (f->v[i].op==AIR_STACK_ALLOC||f->v[i].op==AIR_STACK_RESTORE) {
    dynamic_stack = 1;
    break;
  }
  L->dynamic_stack = dynamic_stack;
  L->leaf_noframe = !air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN)
      &&
  !f->x64_realign_rsp && L->abi.stack_align <= 16 &&
  !dynamic_stack && !live_frame_ref && !have_va && !have_xmm_home
      && !a->has_calls && !uses_stack_arg &&
  L->n_saved_gprs == 0 && L->n_saved_xmms == 0 &&
  f->npins == 0 && a->var_slots == 0 && a->slots == 0 &&
  f->extra_frame == 0 && eff_frame_size == 0 && f->neg_span == 0 &&
  f->nasms == 0 && !L->fma_lit_disp;
  {
    static int alloc_census = -1;
    if (alloc_census < 0) alloc_census = getenv("AIR_ALLOC_CENSUS") != NULL;
    if (alloc_census)
    fprintf(stderr, "ALLOC_CENSUS kind=%s nv=%u nb=%u slots=%u remats=%u moves=%u\n",
              ra_done ? "x64ra" : "local",
              f->nv, f->nb, a->slots, L->remat_values, a->nmoves);
  }

  free(clobber_records);
  {
    static int alloc_verify_on = -1;
    if (alloc_verify_on < 0)
    alloc_verify_on = getenv("AIR_ALLOC_VERIFY") != NULL;
    if (alloc_verify_on && !x64_verify_allocation(f, a, L))
    return 0;
  }
  return 1;
}

/* Check whether a->seg_moves explicitly reloads value `v` after `call_pos`
 * (covering merged pre-call/post-call segments that share the same volatile reg
 * across a save/reload bridge). */
static inline int x64_seg_bridged_after_call(const AirFunction *f,
                                             const AirAllocation *a,
                                             unsigned v, unsigned call_pos,
                                             unsigned seg_end) {
  if (!a->nmoves || !a->move_off || !a->seg_moves) return 0;
  unsigned lim = seg_end < f->nv ? seg_end : f->nv;
  for (unsigned pos = call_pos + 1u; pos < lim; pos++) {
    for (unsigned j = a->move_off[pos]; j < a->move_off[pos + 1u]; j++) {
      if (a->seg_moves[j].value == v && a->seg_moves[j].load) return 1;
    }
  }
  return 0;
}

/* CompCert Allocation.v-style post-RA validator (opt-in via AIR_ALLOC_VERIFY=1
 * or direct unit test calls; zero overhead in normal compiles). Verifies:
 *  - Every live value has a valid register (outside rsp/rbp/scratch/pinned) or
 *    in-bounds spill slot (or valid segment entries).
 *  - No two simultaneously live values (excluding same-var stable-home VGETs)
 *    overlap in the same physical register.
 *  - No non-bridged value live strictly across an AIR_CALL resides in a
 *    caller-saved register.
 *  - No value live across DIV/MOD/UMULHI occupies RAX/RDX, nor RCX across var shift. */
static inline int x64_verify_allocation(const AirFunction *f,
                                        const AirAllocation *a,
                                        const X64Layout *L) {
  if (!f || !a || !L || !f->v || !f->block) return 0;
  uint16_t forbidden_gpr = (uint16_t)((1u << 4) | (1u << 5) |
      (1u << L->tmp0) | (1u << L->tmp1) | (L->tmp2_used
      ? 0u : (1u << L->tmp2)) | L->pinned_mask);
  uint16_t forbidden_xmm = (uint16_t)((1u << x64_xmm_tmp0)
      | (1u << x64_xmm_tmp1));
  uint16_t cs_gpr_mask = a->saved_gprs;
  uint16_t cs_xmm_mask = a->saved_xmms;
  /* Persistent var_reg/frame_reg homes may be legitimately aliased by multiple
   * simultaneous AIR_VGETs or promoted AIR_LOADs of the same stable home. */
  uint16_t home_gpr_mask = 0, home_xmm_mask = 0;
  for (unsigned vi = 0; vi < f->nvars && a->var_reg; vi++) {
    int vr = a->var_reg[vi];
    if (vr >= 0 && vr < 16) {
      if (air_is_xmm_type(f->vars[vi].type)) home_xmm_mask |= (uint16_t)(1u
          << (unsigned)vr);
      else home_gpr_mask |= (uint16_t)(1u << (unsigned)vr);
    }
  }
  for (unsigned s = 0; s < X64_FRAME_WORDS; s++) {
    if (L->registered_frame_slots & (UINT64_C(1) << s))
    home_gpr_mask |= (uint16_t)(1u << L->frame_regs[s]);
  }

  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    unsigned arg_last_gpr[16] = {0}, arg_last_xmm[16] = {0};
    if (k == 0 && L->arg_is_reg && L->arg_loc) {
      for (unsigned i = b->start; i < b->end; i++) {
        const AirValue *av = &f->v[i];
        if (av->op == AIR_ARG && a->last[i] && av->imm < f->argc &&
            L->arg_is_reg[av->imm] && !air_x64_vec_arg_bytes(f->param_f64[av->imm])) {
          int ar = L->arg_loc[av->imm];
          if (ar >= 0 && ar < 16) {
            if (air_is_xmm_type(av->type)) arg_last_xmm[ar] = i + 1u;
            else arg_last_gpr[ar] = i + 1u;
          }
        }
      }
    }
    unsigned call_pos[64], div_pos[64], sh_pos[64];
    unsigned ncalls = 0, ndivs = 0, nsh = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      AirOp op = f->v[i].op;
      if (op == AIR_CALL || op == AIR_BOUNDS_CHECK) {
        if (ncalls < 64) call_pos[ncalls++] = i;
      } else if (op == AIR_SDIV || op == AIR_UDIV || op == AIR_SMOD ||
                 op == AIR_UMOD || op == AIR_UMULHI) {
        if (ndivs < 64) div_pos[ndivs++] = i;
      } else if ((op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) &&
                 f->v[i].b < f->nv && f->v[f->v[i].b].op != AIR_IMM) {
        if (nsh < 64) sh_pos[nsh++] = i;
      }
    }

    int gpr_own[16], xmm_own[16];
    unsigned gpr_end[16], xmm_end[16];
    for (int r = 0; r < 16; r++) {
      gpr_own[r] = xmm_own[r] = -1;
      gpr_end[r] = xmm_end[r] = 0;
    }

    for (unsigned i = b->start; i < b->end; i++) {
      for (int r = 0; r < 16; r++) {
        if (gpr_own[r] >= 0 && gpr_end[r] <= i) gpr_own[r] = -1;
        if (xmm_own[r] >= 0 && xmm_end[r] <= i) xmm_own[r] = -1;
      }
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      if (v->op == AIR_NOP || v->op == AIR_IMM ||
          v->op == AIR_STORE || v->op == AIR_VSET || v->op == AIR_PIN_SET ||
          v->op == AIR_RAW_ASM || v->op == AIR_X64_PAUSE || v->op == AIR_PREFETCH ||
          v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMSET_SMALL ||
          v->op == AIR_V128_STORE || v->op == AIR_V128_BIN_MEM ||
          v->op == AIR_V128_LANE_MEM || v->op == AIR_V256_LANE_MEM ||
          v->op == AIR_V128_FMA_ACCUM_MEM || v->op == AIR_X64_V128_MOVNTDQ)
      continue;
      int sp = a->spill[i];
      if (sp < -1) continue; /* Folded/remat/fused sentinel. */

      int is_xmm = air_is_xmm_type(v->type);
      if (is_xmm && a->reg[i] < 0 && sp < 0 && L->holes && L->holes->residency &&
          L->holes->residency->has_fp_gpr && L->holes->residency->loc_at) {
        int lr = -1, lsp = -1;
        if (L->holes->residency->loc_at(L->holes->residency->ctx, i, i, 2, &lr, &lsp) > 0 &&
            lr < 0 && x64_spill_is_fp_gpr(lsp)) {
          unsigned gr = x64_spill_fp_gpr(lsp);
          uint16_t gbit = (uint16_t)(1u << gr);
          if (gr >= 16 || (forbidden_gpr & gbit) || !(cs_gpr_mask & gbit)) {
            fprintf(stderr, "AIR_ALLOC_VERIFY fail: invalid fp_gpr=%u v=%u\n", gr, i);
            return 0;
          }
          continue;
        }
      }
      unsigned words = x64_spill_words(v);
      /* On Win64 even XMM6..15 preserve only the low 128 bits. */
      uint16_t preserved = is_xmm ? (words > 2 ? 0 : cs_xmm_mask) : cs_gpr_mask;
      if (sp >= 0 && ((unsigned)sp >= a->slots || !words ||
          words > a->slots - (unsigned)sp || (unsigned)sp % words)) {
        fprintf(stderr, "AIR_ALLOC_VERIFY fail: spill=%d words=%u slots=%u v=%u\n",
                sp, words, a->slots, i);
        return 0;
      }
      if (a->seg_off && a->seg_off[i] < a->seg_off[i + 1]) {
        for (unsigned si = a->seg_off[i]; si < a->seg_off[i + 1]; si++) {
          const AirSegment *sg = &a->segments[si];
          if (sg->end <= sg->start) {
            fprintf(stderr, "AIR_ALLOC_VERIFY fail: empty seg v=%u\n", i);
            return 0;
          }
          if (sg->reg >= 0) {
            if (sg->reg >= 16)
            return 0;
            uint16_t bit = (uint16_t)(1u << (unsigned)sg->reg);
            if ((is_xmm ? forbidden_xmm : forbidden_gpr) & bit) {
              fprintf(stderr, "AIR_ALLOC_VERIFY fail: forbidden seg reg=%d v=%u\n", sg->reg, i);
              return 0;
            }
            if (k == 0) {
              unsigned lim = is_xmm
                  ? arg_last_xmm[sg->reg] : arg_last_gpr[sg->reg];
              int self_arg = sg->start == i && v->op == AIR_ARG
                  && v->imm < f->argc &&
              L->arg_is_reg && L->arg_is_reg[v->imm]
                  && L->arg_loc[v->imm] == sg->reg;
              int stable_vget = sg->start == i && v->op == AIR_VGET
                  && a->var_reg &&
              v->imm < f->nvars && a->var_reg[v->imm] == sg->reg;
              if (sg->start < lim && !self_arg && !stable_vget) {
                fprintf(stderr, "AIR_ALLOC_VERIFY fail: seg reg=%d clobbers incoming arg v=%u\n",
                        sg->reg, i);
                return 0;
              }
            }
            {
              for (unsigned ci = 0; ci < ncalls; ci++) {
                if (sg->start < call_pos[ci] && sg->end > call_pos[ci] + 1u &&
                    !(preserved & bit) &&
                    (words > 2 || (x64_call_clob_mask(f, call_pos[ci], is_xmm, cs_gpr_mask) & bit)) &&
                    !x64_seg_bridged_after_call(f, a, i, call_pos[ci], sg->end)) {
                  fprintf(stderr, "AIR_ALLOC_VERIFY fail: seg reg=%d crosses call=%u v=%u\n", sg->reg, call_pos[ci], i);
                  return 0;
                }
              }
            }
            if (!is_xmm) {
              for (unsigned di = 0; di < ndivs; di++)
              if (sg->start < div_pos[di] && sg->end > div_pos[di] + 1u &&
                    (AIR_X64_WORD_DIV_FIXED_MASK & bit)) {
                fprintf(stderr, "AIR_ALLOC_VERIFY fail: seg reg=%d crosses div=%u v=%u\n", sg->reg, div_pos[di], i);
                return 0;
              }
              for (unsigned hi = 0; hi < nsh; hi++)
              if (sg->start < sh_pos[hi] && sg->end > sh_pos[hi] + 1u &&
                    sg->reg == 1) {
                fprintf(stderr, "AIR_ALLOC_VERIFY fail: seg rcx crosses shift=%u v=%u\n", sh_pos[hi], i);
                return 0;
              }
            }
          } else if (sg->spill >= 0 &&
                     ((unsigned)sg->spill >= a->slots || words > a->slots - (unsigned)sg->spill ||
                      ((unsigned)sg->spill % words))) {
            fprintf(stderr, "AIR_ALLOC_VERIFY fail: seg spill=%d >= slots=%u v=%u\n", sg->spill, a->slots, i);
            return 0;
          }
        }
        continue;
      }

      int r = a->reg[i];
      unsigned end = a->last[i];
      if (r >= 0) {
        if (r >= 16) return 0;
        uint16_t bit = (uint16_t)(1u << (unsigned)r);
        if ((is_xmm ? forbidden_xmm : forbidden_gpr) & bit) {
          fprintf(stderr, "AIR_ALLOC_VERIFY fail: forbidden reg=%d v=%u op=%d\n", r, i, (int)v->op);
          return 0;
        }
        if (k == 0) {
          unsigned lim = is_xmm ? arg_last_xmm[r] : arg_last_gpr[r];
          int self_arg = v->op == AIR_ARG && v->imm < f->argc &&
          L->arg_is_reg && L->arg_is_reg[v->imm] && L->arg_loc[v->imm] == r;
          int stable_vget = v->op == AIR_VGET && a->var_reg &&
          v->imm < f->nvars && a->var_reg[v->imm] == r;
          if (i < lim && !self_arg && !stable_vget) {
            fprintf(stderr, "AIR_ALLOC_VERIFY fail: reg=%d clobbers incoming arg v=%u op=%d\n",
                    r, i, (int)v->op);
            return 0;
          }
        }
        int is_home_alias = ((is_xmm
            ? home_xmm_mask : home_gpr_mask) & bit) != 0;
        if (!is_home_alias) {
          int *own = is_xmm ? xmm_own : gpr_own;
          unsigned *oend = is_xmm ? xmm_end : gpr_end;
          int same_arg = own[r] >= 0 && f->v[own[r]].op == AIR_ARG &&
          v->op == AIR_ARG && f->v[own[r]].imm == v->imm;
          int same_ra_obj = own[r] >= 0 && L->holes && L->holes->residency &&
          L->holes->residency->ids &&
          L->holes->residency->ids[own[r]] != 0 &&
          L->holes->residency->ids[own[r]] == L->holes->residency->ids[i];
          if (!same_arg && !same_ra_obj && own[r] >= 0 && oend[r] > i + 1u) {
            fprintf(stderr, "AIR_ALLOC_VERIFY fail: reg=%d overlap v1=%d(end=%u) v2=%u\n",
                    r, own[r], oend[r], i);
            return 0;
          }
          own[r] = (int)i;
          oend[r] = (same_arg && oend[r] > end) ? oend[r] : end;
        }
        {
          for (unsigned ci = 0; ci < ncalls; ci++) {
            if (i < call_pos[ci] && end > call_pos[ci] + 1u && !(preserved & bit) &&
                (words > 2 || (x64_call_clob_mask(f, call_pos[ci], is_xmm, cs_gpr_mask) & bit)) &&
                !(L->graph_splits && sp >= 0 && f->v[call_pos[ci]].op == AIR_CALL &&
                  L->holes && L->holes->residency &&
                  x64ra_bridge_recorded(L->holes->residency, call_pos[ci], is_xmm, (unsigned)r, sp))) {
              fprintf(stderr, "AIR_ALLOC_VERIFY fail: reg=%d crosses call=%u v=%u end=%u\n",
                      r, call_pos[ci], i, end);
              return 0;
            }
          }
        }
        if (!is_xmm) {
          for (unsigned di = 0; di < ndivs; di++)
          if (i < div_pos[di] && end > div_pos[di] + 1u &&
                (AIR_X64_WORD_DIV_FIXED_MASK & bit)) {
            fprintf(stderr, "AIR_ALLOC_VERIFY fail: reg=%d crosses div=%u v=%u\n", r, div_pos[di], i);
            return 0;
          }
          for (unsigned hi = 0; hi < nsh; hi++)
          if (i < sh_pos[hi] && end > sh_pos[hi] + 1u && r == 1) {
            fprintf(stderr, "AIR_ALLOC_VERIFY fail: rcx crosses shift=%u v=%u\n", sh_pos[hi], i);
            return 0;
          }
        }
      }
    }
  }
  return 1;
}

static inline int x64_allocate_with_args(const AirFunction *f, AirAllocation *a,
                                         X64Layout *L, X64ArgScratch *scratch) {
  L->ps = NULL;
  return x64_allocate_mode(f,a,L,scratch,0,NULL,0,NULL);
}

static inline int x64_allocate(const AirFunction *f, AirAllocation *a, X64Layout *L) {
  return x64_allocate_with_args(f,a,L,NULL);
}
