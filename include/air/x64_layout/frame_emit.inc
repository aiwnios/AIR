static void x64_cfi_emit(const AirFunction *f, const X64Layout *L, size_t off, int reg, int offset) {
  if (!f->x64_cfi)return;
  if (L && L->meta) {
    X64MetaBuf *m = L->meta;
    if (off==SIZE_MAX) {
      m->ncfi = 0;
      return;
    }
    if (m->ncfi==m->cfi_cap) {
      unsigned nc = m->cfi_cap ? 2u*m->cfi_cap : 32u;
      X64CfiEvent *p = (X64CfiEvent *)realloc(m->cfi,(size_t)nc*sizeof *p);
      if (!p) {
        m->failed = 1;
        return;
      }
      m->cfi = p;
      m->cfi_cap = nc;
    }
    m->cfi[m->ncfi++] = (X64CfiEvent){off, reg, offset};
    return;
  }
  f->x64_cfi(f->x64_cfi_context,off,reg,offset);
}
static void x64_debug_emit(const AirFunction *f, const X64Layout *L, size_t off, unsigned id) {
  if (!f->x64_debug)return;
  if (L && L->meta) {
    X64MetaBuf *m = L->meta;
    if (off==SIZE_MAX) {
      m->ndbg = 0;
      return;
    }
    if (m->ndbg && m->dbg[m->ndbg-1].id==id)return;
    if (m->ndbg==m->dbg_cap) {
      unsigned nc = m->dbg_cap ? 2u*m->dbg_cap : 64u;
      X64DebugEvent *p = (X64DebugEvent *)realloc(m->dbg,(size_t)nc*sizeof *p);
      if (!p) {
        m->failed = 1;
        return;
      }
      m->dbg = p;
      m->dbg_cap = nc;
    }
    m->dbg[m->ndbg++] = (X64DebugEvent){off, id};
    return;
  }
  f->x64_debug(f->x64_debug_context,off,id);
}

static bool x64_abi_saved_gpr(const X64Layout *L, int reg) {
  for (unsigned j=0;j<L->abi.n_callee_gprs;j++)
  if (reg==L->abi.callee_gprs[j])return true;
  return false;
}
static void x64_emit_epilogue_body(X64Stream *s, const AirFunction *f, const X64Layout *L) {
  for (int p = 0; p < f->npins; p++) {
    if (!x64_abi_saved_gpr(L, f->pin_regs[p]))
    x64_load_mem(s, (unsigned)f->pin_regs[p], 5 /* rbp */, x64_pin_disp(L, p), 8, 0);
  }
  for (int i = 0; i < L->n_saved_xmms; i++) {
    x64_movdqu_ldst(s, (unsigned)L->saved_xmm_list[i], 5 /* rbp */,
                    L->saved_xmm_base_disp + i * 16, 0 /* load */);
  }
  if (!L->leaf_noframe) {
    if (L->frame_sub > 0 || L->dynamic_stack || f->x64_realign_rsp || L->out_align > 16)
    x64_lea_disp(s, 4 /* rsp */, 5 /* rbp */, -L->saved_gpr_bytes);
    for (int i = L->n_saved_gprs - 1; i >= 0; i--) {
      x64_pop(s, (unsigned)L->saved_gpr_list[i]);
      x64_cfi_emit(f,L,s->len,L->saved_gpr_list[i],0);
    }
    x64_pop(s, 5 /* rbp */);
    x64_cfi_emit(f,L,s->len,5,0);
    x64_cfi_emit(f,L,s->len,-1,0);
  }
}

/* ---------------------------------------------------------------------
 * x64 SELECT branch-vs-cmov cost table.
 *
 * These are static, target-class estimates in cycles for a modern OoO
 * x86-64 core (Intel Skylake through Golden Cove, AMD Zen through Zen 4).
 * They are only compared against each other, never used as a schedule or
 * a promise about a specific machine.
 *
 *   operation            latency  throughput  source
 *   cmov r32/r64            1       1-2/cycle  Intel SDM Vol.4 table,
 *   cmov r16                1       1/cycle    Agner Fog, uops.info
 *   taken/not-taken jcc     1       -          (fused compare+branch)
 *   branch mispredict       -       ~15        Intel/AMD pipeline depth
 *   L1 load                 4-5     -          (same tables)
 *   integer multiply        3       -
 *   integer divide         20       -
 *   call/return             8-10    -
 *
 * A cmov executes both arms and adds a data dependency to the condition;
 * a branch executes one arm but pays misprediction on an unbiased
 * condition. The cost model uses the PGO taken probability (Q16) when
 * present and an unbiased 50% otherwise. */
enum {
  X64_COST_CMOV_LAT = 1, /* cmov latency, all integer widths */
  X64_COST_CMOV_DEP = 1, /* wait for the condition + flags */
  X64_COST_BRANCH = 1, /* fused test/jcc or cmp/jcc */
  X64_COST_MISPREDICT = 15, /* average pipeline flush */
  X64_COST_ARM_BASE = 1, X64_COST_ARM_MUL = 3, X64_COST_ARM_LOAD = 5, /* never speculated; used only when comparing */
  X64_COST_ARM_DIV = 20, X64_COST_ARM_CALL = 10
};

static unsigned x64_arm_cycles(const AirFunction *f, unsigned id) {
  switch (f->v[id].op) {
    case AIR_MUL : return X64_COST_ARM_MUL;
    case AIR_SDIV : case AIR_UDIV : case AIR_SMOD : case AIR_UMOD : case AIR_UMULHI :
    return X64_COST_ARM_DIV;
    case AIR_LOAD : case AIR_X64_ATOMIC_LOAD : case AIR_X64_SEG_LOAD :
    return X64_COST_ARM_LOAD;
    case AIR_CALL : return X64_COST_ARM_CALL;
    default : return X64_COST_ARM_BASE;
  }
}

/* An arm whose materialization has a side effect or can fault must not run
 * unconditionally behind a cmov. At AIR level both arms are already values,
 * but the emitter still declines to turn a skipped call or memory read into
 * an eagerly executed one. */
static int x64_select_arm_speculative(const AirFunction *f, unsigned id) {
  switch (f->v[id].op) {
    case AIR_LOAD :
    case AIR_CALL :
    case AIR_SDIV : case AIR_UDIV : case AIR_SMOD : case AIR_UMOD : case AIR_UMULHI :
    case AIR_BOUNDS_CHECK :
    case AIR_RAW_ASM :
    case AIR_STACK_ALLOC :
    case AIR_WASM_TRY : case AIR_WASM_LONGJMP :
    case AIR_X64_ATOMIC_LOAD : case AIR_X64_ATOMIC_EXCHANGE :
    case AIR_ATOMIC_CAS : case AIR_ATOMIC_RMW :
    case AIR_X64_SEG_LOAD : case AIR_SEG_LOAD :
    return 1;
    default :
    return 0;
  }
}

/* Choose a branch when its expected cycles are below the cmov's. Costs are
 * kept in Q16 cycles so the PGO probability participates exactly. */
static int x64_select_use_branch(const AirFunction *f, unsigned block,
                                 const AirValue *v) {
  if (x64_select_arm_speculative(f, v->b) || x64_select_arm_speculative(f, v->c))
  return 1;
  unsigned p = f->branch_prob && block < f->nb ? f->branch_prob[block] : 32768u;
  if (p > 65535u) p = 65535u;
  unsigned other = 65535u - p;
  unsigned mispredict = p < other ? p : other;
  unsigned arm_t = x64_arm_cycles(f, v->b), arm_f = x64_arm_cycles(f, v->c);
  uint64_t branch = ((uint64_t)X64_COST_BRANCH << 16) +
  (uint64_t)mispredict * X64_COST_MISPREDICT +
  (uint64_t)arm_t * p +(uint64_t)arm_f * other;
  uint64_t cmov = ((uint64_t)(X64_COST_CMOV_LAT + X64_COST_CMOV_DEP) << 16) +
  ((uint64_t)(arm_t + arm_f) << 16);
  return branch < cmov;
}

static void x64_emit_epilogue(X64Stream *s, const AirFunction *f, const X64Layout *L) {
  x64_emit_epilogue_body(s, f, L);
  if (L->classic_pop) x64_ret_imm16(s,L->classic_pop);
  else x64_ret(s);
}

static void x64_emit_prologue(X64Stream *s, const AirFunction *f, const X64Layout *L) {
  if (!L->leaf_noframe) {
    x64_push(s, 5 /* rbp */);
    x64_cfi_emit(f,L,s->len,-2,0);
    x64_cfi_emit(f,L,s->len,5,-16);
    /* Use the canonical register-to-r/m MOV encoding for the ABI frame.
       Linux objtool recognizes this opcode as the CFA transition; its
       decoder treats the opposite MOV opcode only as a memory load. */
    x64_put(s, 0xe58948u, 3); /* mov %rsp, %rbp */
    x64_cfi_emit(f,L,s->len,-3,0);
    for (int i = 0; i < L->n_saved_gprs; i++) {
      x64_push(s, (unsigned)L->saved_gpr_list[i]);
      x64_cfi_emit(f,L,s->len,L->saved_gpr_list[i],-24-i*8);
    }
    if (L->frame_sub > 0) {
#if AIR_X64_WIN64
      if (L->frame_sub >= 4096) {
        int32_t rem = L->frame_sub - 8;
        int32_t rax_disp = -((L->n_saved_gprs + 1) * 8);
        x64_push(s, 0 /* rax */);
        if (rem >= 4096) {
          x64_put(s, 0xb8, 1);
          x64_put(s, (uint32_t)rem, 4); /* mov eax, rem */
          x64_put(s, 0xec8148u, 3);
          x64_put(s, 4096u, 4); /* sub rsp, 4096 */
          x64_put(s, 0x240485u, 3); /* test [rsp], eax */
          x64_put(s, 0x2d, 1);
          x64_put(s, 4096u, 4); /* sub eax, 4096 */
          x64_put(s, 0x3d, 1);
          x64_put(s, 4096u, 4); /* cmp eax, 4096 */
          x64_put(s, 0xea73u, 2); /* jae -22 */
          x64_put(s, 0xc42948u, 3); /* sub rsp, rax */
          x64_put(s, 0x240485u, 3); /* test [rsp], eax */
        } else {
          x64_alu_imm32(s, 5 /* sub */, 4 /* rsp */, rem);
          x64_put(s, 0x240485u, 3); /* test [rsp], eax */
        }
        x64_load_mem(s, 0 /* rax */, 5 /* rbp */, rax_disp, 8, 0);
      } else {
        x64_alu_imm32(s, 5 /* sub */, 4 /* rsp */, L->frame_sub);
      }
#else
      x64_alu_imm32(s, 5 /* sub */, 4 /* rsp */, L->frame_sub);
#endif
    }
  }
}

/* Shrink-wrapping planner (x86-64 SysV): identify a frameless entry prefix
 * (block 0 + fast early-return blocks) that touches zero callee-saved GPRs,
 * zero stack/frame/spill slots, and zero calls, funneling all slow-path
 * execution into a single slow entry block `slow_entry_out` that has no
 * predecessors outside the prefix. Returns 1 when shrink wrapping activates. */
static int x64_block_frameless_ok(const AirFunction *f, const AirAllocation *a,
                                  const X64Layout *L, unsigned k,
                                  unsigned saved_mask) {
  const AirBlock *b = &f->block[k];
  if (b->exit != AIR_NEXT && b->exit != AIR_JMP &&
      b->exit != AIR_JNZ && b->exit != AIR_RET)
  return 0;
  for (unsigned i = b->start; i < b->end; i++) {
    const AirValue *v = &f->v[i];
    switch (v->op) {
      case AIR_CALL : case AIR_BOUNDS_CHECK : case AIR_RAW_ASM :
      case AIR_FRAME_ADDR : case AIR_LADDR : case AIR_PIN_GET : case AIR_PIN_SET :
      case AIR_PIN_ADDR : case AIR_STACK_SAVE : case AIR_STACK_RESTORE :
      case AIR_STACK_ALLOC : case AIR_SYSV_VA_START : case AIR_MEMCPY_SMALL :
      case AIR_MEMSET_SMALL : case AIR_MEMCMP_SMALL : case AIR_MEMCHR : case AIR_STRLEN :
      case AIR_BYTE_XLAT : case AIR_BYTE_SCAN_LUT : case AIR_GF2P8AFFINE :
      case AIR_CLMUL : case AIR_CUSE : case AIR_STRCPY : case AIR_BLIT_KEY8 :
      case AIR_ATOMIC_RMW : case AIR_ATOMIC_CAS : case AIR_X64_ATOMIC_EXCHANGE :
      case AIR_BITOP : case AIR_V128_BIN_MEM : case AIR_V128_LANE_MEM :
      case AIR_V256_LANE_MEM : case AIR_V128_FMA_ACCUM_MEM :
      case AIR_X64_V128_CMP : case AIR_X64_V128_MOVEMASK : case AIR_X64_V128_SHR_BYTES :
      case AIR_X64_V128_MOVNTDQ : case AIR_X64_V256_CMP : case AIR_X64_V256_MOVEMASK :
      return 0;
      default :
      if (air_is_f80_semantic(v->op) || air_is_i128_semantic(v->op)) return 0;
      break;
    }
    if (v->op == AIR_VGET || v->op == AIR_VSET) {
      if (v->imm >= f->nvars) return 0;
      if (a->var_slot && a->var_slot[v->imm] >= 0) return 0;
      if (a->var_reg) {
        int vr = a->var_reg[v->imm];
        if (vr < 0) return 0;
        if (!air_is_xmm_type(f->vars[v->imm].type) && (saved_mask & (1u << (unsigned)vr)))
        return 0;
      }
    }
    if (a->spill[i] >= 0 || a->spill[i] == X64_REMAT || a->spill[i] == AIR_FRAME_FOLDED)
    return 0;
    if (a->reg[i] >= 0 && !air_is_xmm_type(v->type) &&
        (saved_mask & (1u << (unsigned)a->reg[i])))
    return 0;
    if (a->seg_off && a->segments) {
      for (unsigned j = a->seg_off[i]; j < a->seg_off[i + 1u]; j++) {
        if (a->segments[j].spill >= 0 || a->segments[j].spill == X64_REMAT) return 0;
        if (a->segments[j].reg >= 0 && !air_is_xmm_type(v->type) &&
            (saved_mask & (1u << (unsigned)a->segments[j].reg)))
        return 0;
      }
    }
    if (a->move_off && a->seg_moves) {
      if (a->move_off[i + 1u] > a->move_off[i]) return 0;
    }
    if (L->n_addr_plans) {
      const X64AddrPlan *ap = x64_addr_plan_at(L, i, 0);
      if (ap && ap->base == X64_ADDR_FRAME_BASE) return 0;
    }
  }
  return 1;
}

static int x64_plan_shrink_wrap(const AirFunction *f, const AirAllocation *a,
                                const X64Layout *L, uint8_t *prefix_out,
                                unsigned *slow_entry_out) {
#if AIR_X64_WIN64
  (void)f;
  (void)a;
  (void)L;
  (void)prefix_out;
  (void)slow_entry_out;
  return 0;
#else
  if (!f || !a || !L || !prefix_out || !slow_entry_out) return 0;
  if (L->holes && L->holes->residency && L->holes->residency->has_fp_gpr) return 0;
  if (L->leaf_noframe || (L->n_saved_gprs == 0 && L->frame_sub <= 0)) return 0;
  if (air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN)||
      f->x64_cfi || (f->x64_debug && !(L->holes && L->holes->residency)) || f->extra_frame || f->has_setjmp ||
      f->x64_gnu_setjmp || f->nasms || f->npins || f->is_vararg ||
      f->x64_realign_rsp || f->param_stack || f->nb < 3 || f->nb > 512)
  return 0;
  if (L->dynamic_stack || L->va_base_disp || L->scalar_home_mask ||
      L->n_saved_xmms || L->out_align > 16 || L->classic_pop ||
      L->abi.explicit_profile || L->fma_lit_disp)
  return 0;
  for (unsigned j = 0; j < f->argc; j++)
  if (!L->arg_is_reg[j]) return 0;
  for (unsigned j = 0; j < 8; j++)
  if (L->xmm_arg_home[j]) return 0;

  unsigned saved_mask = 0;
  for (int i = 0; i < L->n_saved_gprs; i++)
  saved_mask |= 1u << (unsigned)L->saved_gpr_list[i];

  /* Build predecessor counts and check block 0 is frameless and not a loop target. */
  uint16_t preds[512] = {0};
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_NEXT) {
      if (k + 1u < f->nb) preds[k + 1u]++;
    } else if (b->exit == AIR_JMP) {
      if (b->target < f->nb) preds[b->target]++;
    } else if (b->exit == AIR_JNZ) {
      unsigned ft = air_jnz_false(b, k);
      if (ft < f->nb) preds[ft]++;
      if (b->target < f->nb) preds[b->target]++;
    } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
      const AirSwitch *sw = &f->switches[b->target];
      if (sw->default_block < f->nb) preds[sw->default_block]++;
      for (unsigned ci = 0; ci < sw->count; ci++) {
        unsigned tb = f->switch_cases[sw->start + ci].block;
        if (tb < f->nb) preds[tb]++;
      }
    } else if (b->exit == AIR_JMPI) {
      return 0;
    }
  }
  if (preds[0] != 0) return 0;
  if (!x64_block_frameless_ok(f, a, L, 0, saved_mask)) return 0;

  /* Grow an acyclic frameless prefix starting at block 0, following guard
   * branches where one side returns early and the other continues toward a
   * single slow entry block. */
  memset(prefix_out, 0, f->nb);
  uint16_t pref_preds[512] = {0};
  prefix_out[0] = 1;
  unsigned fast_rets = 0;
  unsigned cur = 0;
  unsigned slow_entry = UINT32_MAX;
  for (unsigned step = 0; step < 8; step++) {
    const AirBlock *b = &f->block[cur];
    if (b->exit == AIR_RET) {
      fast_rets++;
      break;
    }
    if (b->exit == AIR_NEXT || b->exit == AIR_JMP) {
      unsigned nxt = (b->exit == AIR_NEXT) ? cur + 1u : b->target;
      if (nxt >= f->nb || prefix_out[nxt]) return 0;
      pref_preds[nxt]++;
      if (preds[nxt] == pref_preds[nxt] &&
          x64_block_frameless_ok(f, a, L, nxt, saved_mask)) {
        prefix_out[nxt] = 1;
        cur = nxt;
        continue;
      }
      slow_entry = nxt;
      break;
    }
    if (b->exit == AIR_JNZ) {
      unsigned s0 = air_jnz_false(b, cur), s1 = b->target;
      if (s0 >= f->nb || s1 >= f->nb || s0 == s1 || prefix_out[s0] || prefix_out[s1])
      return 0;
      pref_preds[s0]++;
      pref_preds[s1]++;
      int ok0 = (preds[s0] == pref_preds[s0]) && x64_block_frameless_ok(f, a, L, s0, saved_mask);
      int ok1 = (preds[s1] == pref_preds[s1]) && x64_block_frameless_ok(f, a, L, s1, saved_mask);
      int ret0 = ok0 && f->block[s0].exit == AIR_RET;
      int ret1 = ok1 && f->block[s1].exit == AIR_RET;
      if (ret0 && !ret1) {
        prefix_out[s0] = 1;
        fast_rets++;
        if (ok1) {
          prefix_out[s1] = 1;
          cur = s1;
          continue;
        }
        slow_entry = s1;
        break;
      }
      if (ret1 && !ret0) {
        prefix_out[s1] = 1;
        fast_rets++;
        if (ok0) {
          prefix_out[s0] = 1;
          cur = s0;
          continue;
        }
        slow_entry = s0;
        break;
      }
      return 0;
    }
    return 0;
  }
  if (!fast_rets || slow_entry == UINT32_MAX || slow_entry >= f->nb) return 0;
  /* Require all predecessors of slow_entry to lie in the prefix so the prologue
   * emitted at slow_entry executes exactly once on every slow-path entry. */
  if (preds[slow_entry] != pref_preds[slow_entry]) return 0;
  *slow_entry_out = slow_entry;
  return 1;
#endif
}

/* A return is cold when PGO says the block never ran, or without a profile
 * when it sits outside every lexical loop interval. Only cold exits pay for
 * an extra jump to a shared epilogue. */
static int x64_cold_return(const AirFunction *f, unsigned k) {
  /* Without block frequency there is no proof an exit is cold, and adding a
     jump to a hot return costs more than the saved epilogue bytes. */
  return f->block_counts && f->block_counts[k] == 0;
}
