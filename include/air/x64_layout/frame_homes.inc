/* AIR_ARG names an incoming parameter, not the current contents of its ABI
 * register. Keep the zero-copy entry-argument fast path; protect later
 * reads even across calls, fixed-register ops, and backedges. */
static void x64_plan_scalar_arg_homes(const AirFunction *f, const AirAllocation *a,
                                      X64Layout *l) {
  if (!f->argc || !f->nb) return;
  unsigned direct_end = f->block[0].end;
  int jmpi_cannot_hit_entry = 0;
  if (f->is_aot && !l->opaque_asm && f->nasms &&
      air_closed_elf_labels_after_valid(f, NULL)) {
    jmpi_cannot_hit_entry = 1;
    for (unsigned i = f->block[0].start; i < f->block[0].end; i++)
    if (f->v[i].op == AIR_RAW_ASM) {
      jmpi_cannot_hit_entry = 0;
      break;
    }
    for (unsigned i = 0; jmpi_cannot_hit_entry && i < f->nv; i++)
    if (f->v[i].op == AIR_LADDR && (unsigned)f->v[i].aux == 0u)
    jmpi_cannot_hit_entry = 0;
  }
  for (unsigned k = 0; k < f->nb && direct_end; k++) {
    const AirBlock *b = &f->block[k];
    if ((b->exit == AIR_JMPI && !jmpi_cannot_hit_entry) ||
        air_block_targets_entry(b, k))
    direct_end = 0;
    if (b->exit == AIR_SWITCH) {
      const AirSwitch *sw = &f->switches[b->target];
      if (!sw->default_block) direct_end = 0;
      for (unsigned j = 0; j < sw->count && direct_end; j++)
      if (!f->switch_cases[sw->start+j].block) direct_end = 0;
    }
  }
  for (unsigned i = 0; i < f->nv; i++) {
    if (!a->last[i]) continue;
    const AirValue *v = &f->v[i];
    if (v->op != AIR_ARG) {
      /* Entry prologue parameter-to-frame stores (AIR_FRAME_ADDR + AIR_STORE
       * into a constant frame slot from an arg/imm) emit a direct [rbp+disp]
       * store without clobbering any incoming ABI argument register. */
      int entry_frame_store =
          v->op == AIR_FRAME_ADDR ||
      (v->op == AIR_STORE && v->a < f->nv &&
          f->v[v->a].op == AIR_FRAME_ADDR && v->b < f->nv &&
          (f->v[v->b].op == AIR_ARG || f->v[v->b].op == AIR_IMM));
      if (i < direct_end && v->op != AIR_IMM && v->op != AIR_NOP &&
          v->op != AIR_VSET && !entry_frame_store)
      direct_end = i;
      continue;
    }
    unsigned arg = (unsigned)v->imm;
    if (!l->arg_is_reg[arg] || air_x64_vec_arg_bytes(f->param_f64[arg])) continue;
    unsigned reg = (unsigned)l->arg_loc[arg];
    if (i < direct_end && (f->param_f64[arg] ||
        (reg != l->tmp0 && reg != l->tmp1 && reg != l->tmp2))) continue;
    unsigned bit = reg +(f->param_f64[arg] ? 16u : 0u);
    l->scalar_home_mask |= 1u << bit;
    l->arg_is_reg[arg] = 0;
    l->arg_loc[arg] = ~(int)bit; /* filled with its frame displacement below */
  }
}

static int x64_scalar_home_disp(const X64Layout *l, unsigned bit) {
  return l->scalar_home_base + 8 * __builtin_popcount(l->scalar_home_mask & ((1u << bit)-1));
}

/* Pick three scratch GPRs that no pin reserves. Prefer the caller-saved set;
 * when pins exhaust it, fall back to callee-saved r12..r15 and record them in
 * temp_saved_mask so the prologue/epilogue preserves the ABI value. Returns
 * 0 when fewer than three GPRs remain free. */
static int x64_pick_temps(const AirFunction *f, X64Layout *L) {
  L->pinned_mask = 0;
  L->temp_saved_mask = 0;
  for (int i = 0; i < f->npins; i++)
  if (f->pin_regs[i] >= 0 && f->pin_regs[i] < 16)
  L->pinned_mask |= (uint16_t)(1u << (unsigned)f->pin_regs[i]);
  static const unsigned pref[10] = {0, 11, 10, 1, 2, 9, 8, 6, 7, 3};
  static const unsigned fallback[4] = {12, 13, 14, 15};
  unsigned picked[3] = {0, 0, 0};
  int np = 0;
  unsigned avoid = 0;
  if (L->abi.explicit_profile) {
    /* A client profile may move arguments or results into the incumbent
     * scratch registers. Keep the scratch set disjoint from it; the native
     * default path is untouched. */
    for (unsigned i = 0; i < L->abi.n_int_args; i++)
    avoid |= 1u << (unsigned)L->abi.int_args[i];
    for (unsigned i = 0; i < L->abi.n_ret_gprs; i++)
    avoid |= 1u << (unsigned)L->abi.ret_gprs[i];
    for (int i = 0; i < 10 && np < 3; i++) {
      unsigned r = pref[i];
      if (!(L->pinned_mask & (1u << r)) && !(avoid & (1u << r)))
      picked[np++] = r;
    }
    for (int i = 0; i < 10 && np < 3; i++) {
      unsigned r = pref[i];
      int dup = 0;
      for (int j = 0; j < np; j++) if (picked[j] == r) dup = 1;
      if (!dup && !(L->pinned_mask & (1u << r))) picked[np++] = r;
    }
  } else {
    for (int i = 0; i < 10 && np < 3; i++) {
      if (!(L->pinned_mask & (1u << pref[i])))
      picked[np++] = pref[i];
    }
  }
  for (int i = 0; i < 4 && np < 3; i++) {
    unsigned reg = fallback[i];
    if (L->pinned_mask & (1u << reg)) continue;
    picked[np++] = reg;
    L->temp_saved_mask |= (uint16_t)(1u << reg);
  }
  if (np < 3) return 0;
  L->tmp0 = picked[0];
  L->tmp1 = picked[1];
  L->tmp2 = picked[2];
  return 1;
}

/* Pick a non-pinned volatile GPR outside busy_mask for staging an indirect
   call target, or -1 if every volatile GPR is pinned or holds a call input. */
static inline int x64_pick_call_reg(const X64Layout *L, unsigned busy_mask) {
  static const unsigned cands[9] = {11, 10, 0, 1, 2, 9, 8, 6, 7};
  unsigned forbidden = busy_mask | L->pinned_mask;
  for (unsigned i = 0; i < 9; i++) {
    if (!(forbidden & (1u << cands[i]))) return (int)cands[i];
  }
  return -1;
}

static void x64_frame_address(X64Stream *s, unsigned dst, int64_t disp) {
  if (disp >= INT32_MIN && disp <= INT32_MAX) {
    x64_lea_disp(s, dst, 5 /* rbp */, (int32_t)disp);
  } else {
    x64_imm(s, dst, (uint64_t)disp);
    x64_rr(s, 0x03, dst, 5 /* rbp */);
  }
}

/* Optional caller-owned parameter scratch; no allocation after the
 * largest signature seen so far fits. x64_allocate retains legacy ownership. */
typedef struct {
  int *data;
  unsigned cap;
} X64ArgScratch;

static inline void x64_arg_scratch_dispose(X64ArgScratch *s) {
  free(s->data);
  *s = (X64ArgScratch){0};
}

/* A private SysV return home is redundant when every return block does
 * nothing except assemble the result from scalar homes or literals. Check
 * the final AIR after all optimizations. No address may be used elsewhere,
 * even in a non-return block. Keep the ordinary path for other layouts. */
static int x64_pair_returns(const AirFunction *f) {
  if (AIR_X64_WIN64 || f->frame_size != 16 ||
      !air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_PAIR_RETURN) ||
      f->sysv_ret_abi != (AIR_ABI_INTEGER | (AIR_ABI_INTEGER << 2)) ||
      f->abi_profile || f->param_stack || f->is_vararg || f->ncalls ||
      f->nasms || f->npins || f->has_setjmp || f->x64_gnu_setjmp ||
      f->extra_frame || f->neg_span || f->x64_cfi || f->x64_debug ||
      f->nb > 48 || f->nv > 512 || f->bc_fail_fn) return 0;
  unsigned returns = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = f->block + k;
    unsigned stores = 0;
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = f->v + i;
      if (b->exit != AIR_RET) {
        if (v->op == AIR_FRAME_ADDR) return 0;
        continue;
      }
      switch (v->op) {
        case AIR_NOP : case AIR_FRAME_ADDR : case AIR_IMM : case AIR_VGET : break;
        case AIR_STORE : {
          const AirValue *x = f->v + v->b, *addr = f->v + v->a;
          if (stores >= 2 || v->aux != 8 || v->imm ||
            addr->op != AIR_FRAME_ADDR || addr->imm != (uint64_t)-16 + 8*stores ||
            (!stores && b->result != v->a) || x->type != AIR_U64 ||
            (x->op != AIR_VGET && (x->op != AIR_IMM || x->symbol_kind))) return 0;
          stores++;
          break;
        }
        default : return 0;
      }
    }
    if (b->exit == AIR_RET) {
      if (stores != 2) return 0;
      returns++;
    }
  }
  return returns != 0;
}

/* Keep the scope narrow: compiler-owned integer slots in a short pure
 * leaf. Registers reserved here are unavailable to every block's SSA
 * allocator and to fixed-register instructions in this function. */
static int x64_leaf_var_homes(const AirFunction *f, const AirAllocation *a,
                             const X64Layout *l, unsigned incoming,
                             int eff_frame_size,
                             int *homes, unsigned *used_out, unsigned *reserved_out) {
  int small_switch = air_small_switch_leaf(f);
  int loop = 0;
  if (!small_switch) {
    const int small = f->nb <= AIR_COPY_BLOCKS && f->nv <= AIR_COPY_VALUES;
    /* In bounded SysV leaves (including switches, single-return diamonds, and
       small loops), keep eligible slots in caller-owned registers so call-free
       leaves stay frameless without callee-save traffic. */
    const int sysv_leaf = !AIR_X64_WIN64 && !f->has_setjmp && !f->x64_gnu_setjmp
        &&
    f->nb <= 48 && f->nv <= 512;
    if ((!small && !sysv_leaf) || f->nvars > AIR_COPY_SLOTS ||
        f->ncalls || f->nasms || f->npins || f->bc_fail_fn || f->is_vararg ||
        (!sysv_leaf && f->nswitches))
    return 0;
    unsigned returns = 0;
    for (unsigned k = 0; k < f->nb; k++) {
      const AirBlock *b = &f->block[k];
      loop |= air_block_has_backedge(b, k);
      returns += b->exit == AIR_RET;
    }
    if (!sysv_leaf && loop && !small) return 0;
    if ((f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC) && !loop &&
        !f->nswitches && returns < 2 && f->nb >= 4 && f->nb <= 16) {
      int has_mem = 0;
      for (unsigned i = 0; i < f->nv; i++) {
        AirOp op = f->v[i].op;
        if (op == AIR_LOAD || op == AIR_STORE || op == AIR_DATA_ADDR || op == AIR_SHORT_ADDR) {
          has_mem = 1;
          break;
        }
      }
      if (!has_mem) return 0;
    }
  }
  const unsigned max_leaf_argc = !AIR_X64_WIN64 ? 6u : 4u;
  if (!f->nvars || f->ret_f64 || f->argc > max_leaf_argc ||
      eff_frame_size || f->extra_frame || f->neg_span) return 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_JMPI || air_block_targets_entry(b, k))
    return 0; /* Incoming registers must not be reread on an entry backedge. */
    if (b->exit == AIR_SWITCH) {
      const AirSwitch *sw = &f->switches[b->target];
      if (!sw->default_block || sw->count > 64) return 0;
      for (unsigned j = 0; j < sw->count; j++)
      if (!f->switch_cases[sw->start + j].block) return 0;
    }
  }
  int first_set[AIR_COPY_SLOTS];
  uint8_t seen_get0[AIR_COPY_SLOTS] = {0}, set_count0[AIR_COPY_SLOTS] = {0};
  unsigned arg_last_def[6] = {0}, arg_last_use[6] = {0};
  for (unsigned k = 0; k < f->nvars; k++) first_set[k] = homes[k] = -1;
  unsigned used = 0, fixed = 0;
  for (unsigned i = 0; i < f->nv; i++) {
    if (!a->last[i]) continue;
    const AirValue *v = &f->v[i];
    if (air_is_xmm_type(v->type)) return 0;
    switch (v->op) {
      case AIR_ARG :
      if (i >= f->block[0].end || !l->arg_is_reg[v->imm] || f->param_f64[v->imm])
      return 0;
      if (v->imm < 6) {
        arg_last_def[v->imm] = i;
        if (a->last[i] > arg_last_use[v->imm]) arg_last_use[v->imm] =
            a->last[i];
      }
      break;
      case AIR_FRAME_ADDR :
      if (!l->pair_return) return 0;
      break;
      case AIR_VGET :
      used |= 1u << v->imm;
      if (i < f->block[0].end && v->imm < AIR_COPY_SLOTS) seen_get0[v->imm] = 1;
      break;
      case AIR_VSET :
      used |= 1u << v->imm;
      if (i < f->block[0].end && v->imm < AIR_COPY_SLOTS) {
        if (first_set[v->imm] == -1 && !seen_get0[v->imm]) first_set[v->imm] =
            (int)i;
        if (set_count0[v->imm] < 255) set_count0[v->imm]++;
      }
      break;
      case AIR_SHL : case AIR_SHR : case AIR_SAR :
      if (f->v[v->b].op != AIR_IMM) fixed |= 1u << 1; /* CL */
      break;
      case AIR_UMULHI : case AIR_SDIV : case AIR_UDIV : case AIR_SMOD : case AIR_UMOD :
      /* The sealed quotient packet supplies the RAX/RDX staging pair. */
      fixed |= AIR_X64_WORD_DIV_FIXED_MASK;
      break;
      case AIR_LOAD : case AIR_STORE :
      case AIR_DATA_ADDR : case AIR_SHORT_ADDR : case AIR_PREFETCH :
      case AIR_NOP : case AIR_IMM : case AIR_COPY :
      case AIR_ADD : case AIR_SUB : case AIR_MUL : case AIR_AND : case AIR_OR : case AIR_XOR :
      case AIR_NEG : case AIR_BNOT : case AIR_X64_ROR_IMM : case AIR_X64_CTZ :
      case AIR_X64_TZCNT : case AIR_X64_BMI : case AIR_X64_CRC32 :
      case AIR_X64_BSR32 : case AIR_X64_BSR64 : case AIR_SEXT : case AIR_ZEXT :
      case AIR_ICMP : case AIR_SELECT : case AIR_ZERO :
      break;
      default : return 0;
    }
  }
  unsigned scratch = (1u << l->tmp0) | (1u << l->tmp1) | (1u << l->tmp2);
  unsigned profile_forbid = 0;
  if (l->abi.explicit_profile) {
    /* A client profile may declare registers callee-saved (or results) that
     * the native leaf pool treats as caller-owned scratch. Never hand them
     * out as leaf homes without the matching save. */
    for (unsigned i = 0; i < l->abi.n_callee_gprs; i++)
    profile_forbid |= 1u << (unsigned)l->abi.callee_gprs[i];
    for (unsigned i = 0; i < l->abi.n_ret_gprs; i++)
    profile_forbid |= 1u << (unsigned)l->abi.ret_gprs[i];
  }
  unsigned reserved = 0;
  for (unsigned k = 0; k < f->nvars; k++) {
    int pos = first_set[k];
    if (pos < 0) continue;
    unsigned src_id = f->v[pos].a;
    const AirValue *src = &f->v[src_id];
    if (src->type != f->vars[k].type) continue;
    unsigned arg_id = src_id;
    int modifies_bits = 0;
    if (src->op != AIR_ARG) {
      if ((src->op != AIR_ZEXT && src->op != AIR_SEXT && src->op != AIR_COPY) ||
          src->a >= src_id || f->v[src->a].op != AIR_ARG ||
          a->last[src->a] > src_id + 1)
      continue;
      arg_id = src->a;
      modifies_bits = (src->op == AIR_ZEXT || src->op == AIR_SEXT);
    }
    unsigned arg_idx = (unsigned)f->v[arg_id].imm;
    if (arg_idx >= 6) continue;
    /* A pure AIR_ARG/COPY write leaves the incoming register untouched, so
     * later reads of AIR_ARG(arg_idx) in block 0 remain valid as long as var k
     * is not overwritten again in block 0. ZEXT/SEXT mutates upper bits, so it
     * requires no later read of raw AIR_ARG(arg_idx). */
    if (modifies_bits || set_count0[k] > 1) {
      if (arg_last_def[arg_idx] != arg_id || arg_last_use[arg_idx] > (unsigned)pos + 1)
      continue;
    }
    unsigned reg = (unsigned)l->arg_loc[arg_idx];
    if ((fixed | scratch | profile_forbid | reserved) & (1u << reg)) continue;
    homes[k] = (int)reg;
    reserved |= 1u << reg;
  }
#if AIR_X64_WIN64
  static const uint8_t spare_order[6] = {8, 9, 10, 11, 2, 1};
  unsigned spare = (1u << 1) | (1u << 2) | (1u << 8) | (1u << 9) | (1u << 10)
      | (1u << 11);
#else
  static const uint8_t spare_order[8] = {8, 9, 10, 11, 2, 1, 6, 7};
  unsigned spare = (1u << 1) | (1u << 2) | (1u << 6) | (1u << 7) |
  (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11);
#endif
  spare &= ~(fixed | scratch | incoming | profile_forbid | reserved);
  /* Leave registers for block-local computations. Incoming arg regs stay in
     gpr_pool after block 0, so acyclic leaves only need 1-2 extra spare regs,
     and loop leaves can use spare regs down to 2 free pool regs when doing so
     keeps all live slots caller-saved (frameless). */
  unsigned available = (unsigned)__builtin_popcount(spare);
  unsigned rem_vars = 0;
  for (unsigned k = 0; k < f->nvars; k++)
  if ((used & (1u << k)) && homes[k] < 0) rem_vars++;
  /* Rank remaining variables by loop-weighted use frequency so hot inner-loop
   * state gets caller-owned homes ahead of cold entry/exit temporaries. */
  uint64_t var_score[AIR_COPY_SLOTS] = {0};
  unsigned max_local_pres = 0;
  if (loop && rem_vars > 0) {
    uint8_t bdepth[48] = {0};
    for (unsigned kb = 0; kb < f->nb && kb < 48; kb++) {
      const AirBlock *bb = &f->block[kb];
      if ((bb->exit == AIR_JMP || bb->exit == AIR_JNZ) && bb->target <= kb) {
        for (unsigned m = bb->target; m <= kb && m < 48; m++)
        if (bdepth[m] < 3) bdepth[m]++;
      }
      if (bb->exit == AIR_JNZ) {
        unsigned ft = air_jnz_false(bb, kb);
        if (ft <= kb && ft != bb->target) {
          for (unsigned m = ft; m <= kb && m < 48; m++)
          if (bdepth[m] < 3) bdepth[m]++;
        }
      }
    }
    for (unsigned kb = 0; kb < f->nb && kb < 48; kb++) {
      const AirBlock *bb = &f->block[kb];
      uint64_t w = f->block_counts ? (uint64_t)f->block_counts[kb]
      : (UINT64_C(1) << (bdepth[kb] * 2u));
      if (!w) w = 1;
      for (unsigned i = bb->start; i < bb->end; i++) {
        if (!a->last[i]) continue;
        const AirValue *v = &f->v[i];
        if ((v->op == AIR_VGET || v->op == AIR_VSET) && v->imm < f->nvars)
        var_score[v->imm] += w;
        if (v->op == AIR_NOP || v->op == AIR_IMM || v->op == AIR_VSET ||
            v->op == AIR_STORE || v->op == AIR_PREFETCH || v->op == AIR_FRAME_ADDR ||
            v->op == AIR_VGET)
        continue;
        unsigned live = 0;
        for (unsigned j = bb->start; j <= i; j++) {
          if (a->last[j] <= i) continue;
          AirOp jo = f->v[j].op;
          if (jo == AIR_NOP || jo == AIR_IMM || jo == AIR_VSET || jo == AIR_STORE ||
              jo == AIR_PREFETCH || jo == AIR_FRAME_ADDR || jo == AIR_VGET)
          continue;
          live++;
        }
        if (bdepth[kb] > 0 && live > max_local_pres) max_local_pres = live;
      }
    }
  }
  unsigned keep = small_switch ? 0u
  : (loop ? (((rem_vars > 0 && rem_vars <= available
               && available - rem_vars >= 2u) ||
              (rem_vars > 0 && max_local_pres <= 2u)) ? 2u : 3u)
      : (f->argc >= 2 ? 1u : 2u));
  unsigned oi = 0;
  while (spare && available > keep) {
    int best = -1;
    for (unsigned k = 0; k < f->nvars; k++) {
      if (!(used & (1u << k)) || homes[k] >= 0) continue;
      if (best < 0 || var_score[k] > var_score[best]) best = (int)k;
    }
    if (best < 0) break;
    while (oi < sizeof(spare_order) && !(spare & (1u << spare_order[oi]))) oi++;
    if (oi >= sizeof(spare_order)) break;
    unsigned reg = spare_order[oi++];
    homes[best] = (int)reg;
    reserved |= 1u << reg;
    spare &= ~(1u << reg);
    available--;
  }
  *used_out = used;
  *reserved_out = reserved;
  return 1;
}
