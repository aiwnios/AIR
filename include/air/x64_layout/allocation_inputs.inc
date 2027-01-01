/* The low 32 bits of IMUL do not depend on either input's high bits.
 * If the only consumer takes those bits, a 32-bit destination also does
 * the zero extension. Keep the assigned homes and exact evaluation order.
 * last[] excludes later uses, not earlier (including hidden call) uses. */
/* Narrow a 64-bit integer ALU/LEA op to 32-bit operand width when its sole
 * user is a 32-bit AIR_ZEXT in the same block: x86-64 32-bit ops implicitly
 * zero-extend into the full 64-bit destination register, eliding mov r32,r32. */
static int x64_alu_feeds_zext32(const AirFunction *f, const AirAllocation *a,
                                const X64Layout *L, const AirBlock *b,
                                unsigned op_id, unsigned ext) {
  if (f->nasms || op_id < b->start || op_id >= ext || ext >= b->end || ext - op_id > 8 ||
      !a->last[ext] || a->last[op_id] != ext + 1)
  return 0;
  if (a->spill && a->spill[op_id] < -1) return 0;
  const X64RaBinding *ra = (L && L->holes) ? L->holes->residency : NULL;
  if (ra && (ra->skip[op_id] || !ra->sole_local_read ||
             !ra->sole_local_read(ra->ctx, op_id, ext)))
  return 0;
  const AirValue *x = &f->v[op_id], *z = &f->v[ext];
  if ((x->op != AIR_ADD && x->op != AIR_SUB && x->op != AIR_MUL &&
       x->op != AIR_AND && x->op != AIR_OR && x->op != AIR_XOR) ||
      air_int_width(x->type) != 64 ||
      air_int_width(f->v[x->a].type) != 64 || air_int_width(f->v[x->b].type) != 64 ||
      z->op != AIR_ZEXT || z->aux != 4 || z->a != op_id || air_int_width(z->type) != 64)
  return 0;
  for (unsigned j = op_id + 1; j < ext; ++j) {
    if (!a->last[j]) continue;
    const AirValue *u = &f->v[j];
    int n = air_arity(u->op);
    if (n < 0 || u->op == AIR_CALL || u->op == AIR_RAW_ASM ||
        (n >= 1 && u->a == op_id) || (n >= 2 && u->b == op_id) || (n == 3 && u->c == op_id))
    return 0;
  }
  return 1;
}

enum { X64_MASK_BYTE_FRAME = -10 };

static int x64g_label_shape(const AirFunction *, const X64Layout *, int);

static void x64_plan_masked_branches(const AirFunction *f, AirAllocation *a,
                                     const X64Layout *L, int classic, int certified_labels) {
  int allow_label_mask = (f->x64_select & AIR_X64_SELECT_LABEL_MASK) != 0 ||
  ((f->x64_debug || f->x64_cfi) && L->holes && L->holes->residency &&
      (f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC) && f->heavy_opt);
  if (f->nasms && (!allow_label_mask || AIR_X64_WIN64 ||
      classic || L->opaque_asm || L->abi.explicit_profile || f->npins || f->has_setjmp ||
      f->x64_gnu_setjmp || f->bc_fail_fn)) return;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    AirMaskedBranch p;
    if (!air_match_masked_branch_data(f, a, b, &p)) continue;
    if (f->nasms) {
      /* Sink only a literal AND into one register TEST. No reordering or
       * elision of the operand load, no change to physical labels, and no
       * dependence on guessed liveness at an indirect target. Check the
       * verified marker shape once, only after finding a plausible site. */
      if (!p.literal || p.mask > UINT32_MAX) continue;
      if (!certified_labels && !(certified_labels = x64g_label_shape(f,L,0))) return;
      air_select_masked_branch(a, b, p);
      continue;
    }
    const AirValue *load = &f->v[p.a];
    int memory = p.literal && p.mask <= UINT8_MAX && load->op == AIR_LOAD &&
    (load->aux == 1 || load->aux == (1 | 16)) &&
    p.and_id-p.a <= 12 && a->last[p.a] == p.and_id+1 &&
    f->v[load->a].op == AIR_FRAME_ADDR &&
    a->spill[load->a] == AIR_FRAME_FOLDED;
    /* Don't change access width or move the read across real operations.
     * A value still available in a register uses the ordinary TEST path. */
    if (memory) {
      int64_t off = (int64_t)f->v[load->a].imm;
      memory = off < 0 && off >= -(int64_t)f->frame_size &&
      f->frame_size <= 0x100000 && f->extra_frame <= 0x100000;
      for (unsigned j=p.a+1; memory && j<p.and_id; j++)
      if ((a->last[j] && f->v[j].op != AIR_IMM && f->v[j].op != AIR_NOP) ||
            air_has_side_effect(f->v[j].op))
      memory = 0;
    }
    air_select_masked_branch(a, b, p);
    if (memory) {
      a->last[p.a] = 0;
      a->spill[p.a] = X64_MASK_BYTE_FRAME;
    }
  }
}

/* The safe parallel move path uses dedicated scratch registers. Only
 * register-only integer calls qualify; Win64 variadics stay on their
 * existing path, and SysV variadics keep their register count protocol. */
static inline int x64_parallel_call_prove(const AirFunction *f, const X64Layout *L,
                                       const AirCall *c) {
  if (f->npins || L->opaque_asm || (c->is_vararg && (AIR_X64_WIN64 || c->x64_ms_abi || c->x64_tls_gd)) ||
      c->nargs > x64_abi.n_arg_gprs)
  return 0;
  /* Input parallel moves do not depend on the result being scalar. For
   * an ordinary SysV two-lane result, use the same mover and then run
   * the common ABI result delivery (spill normally, or forward). */
  if (c->sysv_ret_abi && (AIR_X64_WIN64 || air_x87_result_slots(c->sysv_ret_abi) ||
      c->sysv_ret_abi>=16 || !(c->sysv_ret_abi>>2) ||
      c->is_vararg || c->x64_ms_abi || c->x64_tls_gd || c->x64_preserve_none ||
      c->musttail || c->is_sibling_tail || L->abi.explicit_profile ||
      !air_function_feature_enabled(f,AIR_OPT_FEATURE_X64_ABI_TRANSFER)))return 0;
  for (unsigned j = 0; j < c->nargs; j++)
  if (f->call_args[c->arg_start + j].is_f64 || f->call_args[c->arg_start+j].on_stack.size) return 0;
  return 1;
}

/* All call sites pass a record from f->calls. The selected function and ABI
 * remain immutable from allocation admission through emission. A missing
 * optional plan (including allocation failure) uses the identical proof. */
static inline int x64_parallel_call_ok(const AirFunction *f, const X64Layout *L,
                                       const AirCall *c) {
  if (!L->call_mover) return x64_parallel_call_prove(f, L, c);
  unsigned id = (unsigned)(c - f->calls);
  uint8_t state = L->call_mover[id];
  if (!state) {
    state = (uint8_t)(1 + !!x64_parallel_call_prove(f, L, c));
    L->call_mover[id] = state;
  }
  return state == 2;
}

/* This is the ordinary call mover, after special ABI/TLS dispatch. A
 * legal register-only argument pack is not proof this mover is selected.
 * The Win64 backend has no foreign-MS arm: retain its original behavior. */
static inline int x64_ordinary_call_pack(const AirCall *c,int tail) {
  return !tail && !c->x64_preserve_none && !c->x64_tls_gd && (AIR_X64_WIN64
      || !c->x64_ms_abi);
}

/* Soft preference only. The half-open last-use index identifies at most one
 * call to inspect; confirm the SSA id is really its argument (not the callee).
 * Use only the scalar SysV path whose parallel mover skips identity moves.
 * A repeated argument can eliminate one move, so prefer its first position. */
static inline int x64_outgoing_arg_reg(const AirFunction *f, const AirAllocation *a,
                                        const X64Layout *L, unsigned id) {
  unsigned end = a->last[id];
  if (AIR_X64_WIN64 ||
      L->abi.explicit_profile || L->classic_pop || !end || end > f->nv ||
      f->v[end - 1].op != AIR_CALL)
  return -1;
  const AirCall *c = &f->calls[f->v[end - 1].aux];
  if (c->x64_ms_abi || c->x64_tls_gd || c->is_vararg || c->is_sibling_tail ||
      c->nargs > L->abi.n_int_args || !x64_parallel_call_ok(f, L, c))
  return -1;
  for (unsigned j = 0; j < c->nargs; j++)
  if (f->call_args[c->arg_start + j].val == id) return L->abi.int_args[j];
  /* Indirect callee: avoid stealing arg0 (%rdi) from the call's arguments. */
  if (!c->is_short && f->v[end - 1].a == id)
  return c->nargs < L->abi.n_int_args
      ? L->abi.int_args[L->abi.n_int_args - 1] : 10;
  return -1;
}

static inline int x64_outgoing_arg_hint(const AirFunction *f, const AirAllocation *a,
                                        const X64Layout *L, unsigned id) {
  return (f->x64_opt_flags & AIR_X64_OPT_CALL_AFFINITY)
      ? x64_outgoing_arg_reg(f, a, L, id) : -1;
}

#include "../x64_region_freq.h"
#include "../pass_state.h"

/* Compute per-block loop nesting depth using CFG/dominance natural-loop
 * analysis so innermost hot loops outweigh outer loops (1 / 8 / 64 / 512 /
 * 4096) without inflating acyclic backward block indices. When PGO block
 * counts are attached, those take precedence. Only ranks already-valid
 * AirVar candidates. */
static int x64_loop_slot_weights_ps(const AirFunction *f, const AirAllocation *a,
                                    int *weights, AirPassState *ps) {
  uint8_t *depth = NULL;
  const AirLoopInfo *li = NULL;
  if (!f->block_counts) {
    if (ps && ps->f == f) {
      li = air_ps_loops(ps);
      if (!li) return 0;
      if (!li->nloops && !li->has_irreducible) return 0;
    } else {
      depth = air_loop_depths_for_fn(f, 6u);
      if (!depth) return 0;
      unsigned k = 0;
      while (k < f->nb && !depth[k]) ++k;
      if (k == f->nb) {
        free(depth);
        return 0;
      }
    }
  }
  if (f->block_counts && f->x64_opt_stats) f->x64_opt_stats->pgo_loop_weighted =
      1;
  memset(weights, 0, (size_t)f->nvars * sizeof *weights);
  for (unsigned k = 0; k < f->nb; k++) {
    uint32_t pw;
    if (f->block_counts) pw = f->block_counts[k];
    else {
      unsigned d = li ? air_ps_loop_depth(li, k, 6u) : (depth ? depth[k] : 0u);
      pw = 1u << (3u *(d > 4u ? 4u : d));
    }
    int weight = pw > (uint32_t)INT_MAX ? INT_MAX : (int)pw;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (a->last[i] && (v->op == AIR_VGET || v->op == AIR_VSET))
      weights[v->imm] = weights[v->imm] > INT_MAX - weight
          ? INT_MAX : weights[v->imm] + weight;
    }
  }
  free(depth);
  return 1;
}

static inline int x64_loop_slot_weights(const AirFunction *f, const AirAllocation *a,
                                        int *weights) {
  return x64_loop_slot_weights_ps(f, a, weights, NULL);
}

static int x64_promoted_frame_reg(const AirFunction *f, const X64Layout *L,
                                  unsigned id) {
  if (!L->registered_frame_slots || f->v[id].op != AIR_FRAME_ADDR) return -1;
  int64_t off = (int64_t)f->v[id].imm;
  int slot = L->n_frame_slots
      ? x64_frame_slot_sparse(L->frame_slot_offs, L->n_frame_slots, off)
  : x64_frame_slot(f, off);
  return slot >= 0 && (L->registered_frame_slots &(UINT64_C(1)
      << (unsigned)slot))
      ? L->frame_regs[slot] : -1;
}

/* Cost in emitted instructions to recompute value i at a use, or zero when it
 * is not a rematerialization candidate. Keep this to one flag-preserving
 * instruction: a spill costs one store plus one load per use, so a single-use
 * leaf is already profitable while a two-instruction chain is not. */
static unsigned x64_remat_cost(const AirFunction *f, unsigned i) {
  const AirValue *v = &f->v[i];
  if (air_is_float_type(v->type)) return 0;
  switch (v->op) {
    case AIR_FRAME_ADDR :
    case AIR_DATA_ADDR :
    case AIR_SHORT_ADDR :
    case AIR_LADDR :
    case AIR_X64_ABS_ADDR32 :
    return v->symbol_kind == AIR_SYMBOL_NONE ? 1u : 0u;
    case AIR_PIN_ADDR :
    /* PIN_SET updates the pin's home cell; an old snapshot cannot be
       reconstructed from the current register. */
    for (unsigned j = 0; j < f->nv; j++)
    if (f->v[j].op == AIR_PIN_SET) return 0;
    return 1;
    default :
    return 0;
  }
}

/* Uses whose emission path reads a->spill directly, or emits the value twice,
 * so a recomputation marker would be mis-handled there. */
static int x64_remat_blocked(const AirFunction *f, unsigned i) {
  for (unsigned k = 0; k < f->nb; k++)
  if (f->block[k].exit == AIR_SWITCH && f->block[k].result == i)
  return 1; /* switch terminators are emitted once for layout and again for fixups */
  for (unsigned j = 0; j < f->nv; j++)
  if (f->v[j].op == AIR_CALL && f->v[j].a == i)
  return 1; /* indirect call staging inspects the spill slot directly */
  return 0;
}

static int x64_remat_eligible(const AirFunction *f, const AirAllocation *a,
                              unsigned i) {
  return (f->x64_opt_flags & AIR_X64_OPT_REMAT) && a->spill[i] == -1 &&
  x64_remat_cost(f, i) && !x64_remat_blocked(f, i);
}

/* Safe rematerialization of provably unchanged scalar AIR_LOADs.
 * Admits frame-base loads ([rbp+disp]) and stable register-resident AirVar-base
 * loads ([var_reg+disp]) whose loaded memory and address register are provably
 * unmodified throughout [i, a->last[i]). Preserves EFLAGS on re-emission.
 * When disp_out is NULL (planning before frame finalization), frame_base_disp
 * is not read; at emission time disp_out receives the final displacement. */
static int x64_remat_load_plan(const AirFunction *f, const AirAllocation *a,
                               const X64Layout *L, unsigned i,
                               unsigned *base_reg_out, int32_t *disp_out) {
  if (!f || !a || !L || i >= f->nv || !a->last || !a->var_reg) return 0;
  const AirValue *v = &f->v[i];
  if (v->op != AIR_LOAD || v->type == AIR_SVEC ||
      air_mem_is_volatile(v) || air_mem_has_unknown_mode(v))
  return 0;
  unsigned width = (unsigned)v->aux & 0xfu;
  int is_fp = (v->aux >> 5) & 1;
  if (is_fp) {
    if (!air_is_float_type(v->type) || width != (v->type == AIR_F32 ? 4u : 8u))
    return 0;
  } else {
    if (air_is_float_type(v->type) ||
        (width != 1u && width != 2u && width != 4u && width != 8u))
    return 0;
  }
  if (x64_promoted_frame_reg(f, L, v->a) >= 0) return 0;

  unsigned end = a->last[i];
  if (end <= i + 1u || end - i > 256u) return 0;
  /* Locate owning block via binary search so checks stay strictly block-local. */
  unsigned lo = 0, hi = f->nb;
  while (lo + 1u < hi) {
    unsigned mid = (lo + hi) / 2u;
    if (f->block[mid].start <= i) lo = mid;
    else hi = mid;
  }
  const AirBlock *b = &f->block[lo];
  if (i < b->start || i >= b->end || end > b->end + 1u) return 0;
  unsigned scan_end = end < b->end ? end : b->end;

  /* Determine stable base register and displacement. */
  unsigned base_reg = 0;
  unsigned base_id = 0;
  unsigned var_idx = 0;
  int32_t disp = 0;
  int is_frame = 0;
  int64_t frame_off = 0;
  const X64AddrPlan *ap = L->n_addr_plans ? x64_addr_plan_at(L, i, 0) : NULL;
  if (ap && !ap->is_lea) {
    if (ap->index != X64_ADDR_NONE) return 0;
    if (ap->base == X64_ADDR_FRAME_BASE) {
      is_frame = 1;
      frame_off = (int64_t)ap->disp;
      base_reg = 5; /* rbp */
    } else if (ap->base >= b->start && ap->base < i) {
      base_id = ap->base;
      const AirValue *bv = &f->v[base_id];
      if (bv->op != AIR_VGET || bv->aux || bv->imm >= f->nvars ||
          air_is_xmm_type(f->vars[bv->imm].type) || a->var_reg[bv->imm] < 0)
      return 0;
      var_idx = (unsigned)bv->imm;
      base_reg = (unsigned)a->var_reg[var_idx];
      disp = ap->disp;
    } else {
      return 0;
    }
  } else if (v->a < f->nv && f->v[v->a].op == AIR_FRAME_ADDR) {
    is_frame = 1;
    frame_off = (int64_t)f->v[v->a].imm;
    base_reg = 5; /* rbp */
  } else if (v->a < f->nv && a->spill[v->a] == X64_DISP_ADDRESS) {
    if (!x64_displaced_address(f, v->a, &base_id, &disp) ||
        base_id < b->start || base_id >= i)
    return 0;
    const AirValue *bv = &f->v[base_id];
    if (bv->op != AIR_VGET || bv->aux || bv->imm >= f->nvars ||
        air_is_xmm_type(f->vars[bv->imm].type) || a->var_reg[bv->imm] < 0)
    return 0;
    var_idx = (unsigned)bv->imm;
    base_reg = (unsigned)a->var_reg[var_idx];
  } else if (v->a >= b->start && v->a < i) {
    base_id = v->a;
    const AirValue *bv = &f->v[base_id];
    if (bv->op != AIR_VGET || bv->aux || bv->imm >= f->nvars ||
        air_is_xmm_type(f->vars[bv->imm].type) || a->var_reg[bv->imm] < 0)
    return 0;
    var_idx = (unsigned)bv->imm;
    base_reg = (unsigned)a->var_reg[var_idx];
    disp = 0;
  } else {
    return 0;
  }

  if (is_frame) {
    if (frame_off < -(int64_t)f->frame_size || frame_off > 0 || frame_off < -0x40000000LL)
    return 0;
    if (disp_out) {
      int64_t fd = (int64_t)L->frame_base_disp + frame_off;
      if (fd < INT32_MIN || fd > INT32_MAX) return 0;
      disp = (int32_t)fd;
    }
  } else {
    if (base_reg >= 16 || base_reg == 4 || base_reg == 5 ||
        base_reg == L->tmp0 || base_reg == L->tmp1 || base_reg == L->tmp2)
    return 0;
    /* Verify base_reg is unmodified across (base_id, scan_end).
     * Never skip !a->last[j]: AIR_VSET, AIR_CALL, AIR_STORE have last[j]==0. */
    for (unsigned j = base_id + 1u; j < scan_end; ++j) {
      const AirValue *u = &f->v[j];
      switch (u->op) {
        case AIR_VSET :
        if (u->imm == var_idx ||
            (u->imm < f->nvars && !air_is_xmm_type(f->vars[u->imm].type) &&
             a->var_reg[u->imm] == (int)base_reg))
        return 0;
        break;
        case AIR_PIN_SET :
        if ((unsigned)u->aux == base_reg) return 0;
        break;
        case AIR_SDIV : case AIR_UDIV : case AIR_SMOD : case AIR_UMOD : case AIR_UMULHI :
        if (AIR_X64_WORD_DIV_FIXED_MASK & (1u << base_reg)) return 0;
        break;
        case AIR_SHL : case AIR_SHR : case AIR_SAR :
        if (base_reg == 1 && (u->b >= f->nv || f->v[u->b].op != AIR_IMM))
        return 0;
        break;
        case AIR_CALL : case AIR_BOUNDS_CHECK : case AIR_RAW_ASM :
        case AIR_MEMCPY_SMALL : case AIR_MEMSET_SMALL : case AIR_MEMCMP_SMALL :
        case AIR_MEMCHR : case AIR_STRLEN :
        case AIR_BYTE_XLAT : case AIR_BYTE_SCAN_LUT : case AIR_CUSE : case AIR_STRCPY : case AIR_BLIT_KEY8 :
        return 0;
        default :
        break;
      }
    }
  }

  /* Strict allowlist: verify no intervening store, call, atomic, or barrier in
   * (i, scan_end). Never skip !a->last[j]: stores/calls/vsets have last[j]==0. */
  for (unsigned j = i + 1u; j < scan_end; ++j) {
    const AirValue *u = &f->v[j];
    switch (u->op) {
      case AIR_NOP : case AIR_ARG : case AIR_IMM : case AIR_COPY : case AIR_VGET :
      case AIR_FRAME_ADDR : case AIR_PIN_GET : case AIR_PIN_ADDR :
      case AIR_DATA_ADDR : case AIR_SHORT_ADDR : case AIR_LADDR : case AIR_X64_ABS_ADDR32 :
      case AIR_ZERO : case AIR_NEG : case AIR_BNOT : case AIR_SEXT : case AIR_ZEXT :
      case AIR_ADD : case AIR_SUB : case AIR_MUL : case AIR_UMULHI :
      case AIR_SDIV : case AIR_UDIV : case AIR_SMOD : case AIR_UMOD :
      case AIR_AND : case AIR_OR : case AIR_XOR : case AIR_SHL : case AIR_SHR : case AIR_SAR :
      case AIR_ICMP : case AIR_SELECT :
      case AIR_FADD : case AIR_FSUB : case AIR_FMUL : case AIR_FDIV :
      case AIR_FNEG : case AIR_FABS : case AIR_FSQRT : case AIR_FCMP :
      case AIR_I2F : case AIR_U2F : case AIR_F2I : case AIR_F2U :
      case AIR_BITCAST_I2F : case AIR_BITCAST_F2I : case AIR_FCONVERT : case AIR_FMA :
      case AIR_X64_CTZ : case AIR_X64_BSR32 : case AIR_X64_BSR64 : case AIR_X64_TZCNT :
      case AIR_X64_BMI : case AIR_X64_CRC32 : case AIR_X64_ROR_IMM :
      case AIR_V128_LOAD : case AIR_V128_BIN_RR : case AIR_V128_LANE_RR :
      case AIR_V128_SPLAT_RR : case AIR_V256_FMADD_RR : case AIR_VEC_CMP_MASK :
      case AIR_PREFETCH : case AIR_VSET :
      break;
      case AIR_LOAD :
      if (air_mem_is_volatile(u)) return 0;
      break;
      case AIR_STORE :
      if (is_frame && f->cir_frame_private && !f->has_setjmp &&
          !f->nasms && !f->npins && !air_mem_is_volatile(u) &&
          u->a < f->nv && f->v[u->a].op == AIR_FRAME_ADDR) {
        int64_t so = (int64_t)f->v[u->a].imm;
        unsigned sw = (unsigned)u->aux & 0xfu;
        if (sw && (so + (int64_t)sw <= frame_off || frame_off + (int64_t)width <= so))
        break; /* provably disjoint private frame store */
      }
      return 0;
      default :
      return 0;
    }
  }
  if (base_reg_out) *base_reg_out = base_reg;
  if (disp_out) *disp_out = disp;
  return 1;
}

/* A snapshot live through a call needs the same full-width storage as
 * a pressure spill. Slot indices are in eight-byte units. */
static inline unsigned x64_spill_words(const AirValue *v) {
  return v->type == AIR_SVEC ? air_val_vec_bytes(v) / 8u : 1u;
}

/* Exact register clobber bitmask at call instruction `call_pos` (0..15).
 * When IPRA metadata is attached for a TU-internal SysV callee, returns the
 * union of the callee's physical clobbers and the call site's own outgoing
 * ABI argument/return registers; otherwise returns full conservative ABI
 * clobbers (~cs_mask for GPR, 0xffffu for XMM). */
static inline unsigned x64_call_clob_mask(const AirFunction *f, unsigned call_pos,
                                          int is_fpr, unsigned cs_mask) {
#if AIR_X64_WIN64
  (void)f;
  (void)call_pos;
  return is_fpr ? 0xffffu : (~cs_mask & 0xffffu);
#else
  if (!f || call_pos >= f->nv || f->v[call_pos].op != AIR_CALL || !f->calls ||
      (unsigned)f->v[call_pos].aux >= f->ncalls)
  return is_fpr ? 0xffffu : (~cs_mask & 0xffffu);
  const AirCall *c = &f->calls[(unsigned)f->v[call_pos].aux];
  if (!c->ipra_valid || c->x64_tls_gd || c->x64_ms_abi || c->x64_preserve_none || c->is_vararg ||
      f->v[call_pos].type == AIR_SVEC)
  return is_fpr ? 0xffffu : (~cs_mask & 0xffffu);
  static const uint8_t sysv_int_args[6] = {7, 6, 2, 1, 8, 9};
  unsigned mask = is_fpr
      ? (unsigned)c->ipra_clob_xmm : (unsigned)c->ipra_clob_gpr;
  unsigned gi = 0, xi = 0;
  for (unsigned q = 0; q < c->nargs; q++) {
    unsigned av = f->call_args[c->arg_start + q].val;
    if (av >= f->nv) return is_fpr ? 0xffffu : (~cs_mask & 0xffffu);
    AirType at = f->v[av].type;
    if (at == AIR_SVEC) return is_fpr ? 0xffffu : (~cs_mask & 0xffffu);
    if (air_is_xmm_type(at)) {
      if (xi < 8u && is_fpr) mask |= 1u << xi;
      xi++;
    } else {
      if (gi < 6u && !is_fpr) mask |= 1u << sysv_int_args[gi];
      gi++;
    }
  }
  if (!is_fpr) {
    mask |= 1u << 0; /* rax return */
    if (c->sysv_ret_abi) mask |= 1u << 2; /* rdx second eightbyte */
    mask &= ~cs_mask;
  } else {
    if (c->ret_f64 || c->sysv_ret_abi) mask |= (1u << 0) | (1u << 1);
  }
  return mask & 0xffffu;
#endif
}

/* Compute exact conservative physical clobber bitmasks for a compiled SysV
 * function so TU callers can perform interprocedural register allocation. */
static inline void x64_compute_clobbers(AirFunction *f, const AirAllocation *a,
                                        const X64Layout *L) {
  f->x64_clob_valid = 0;
  f->x64_clob_gpr = 0xffffu;
  f->x64_clob_xmm = 0xffffu;
#if AIR_X64_WIN64
  (void)a;
  (void)L;
  return;
#else
  if (!f || !a || !L) return;
  if (f->nasms || f->npins || f->has_setjmp || f->x64_gnu_setjmp ||
      f->is_vararg || f->bc_fail_fn || L->abi.explicit_profile ||
      L->dynamic_stack || L->va_base_disp)
  return;
  unsigned gpr = (1u << L->tmp0) | (1u << L->tmp1) | (1u << L->tmp2)
      | (1u << 0);
  unsigned xmm = 0;
  if (f->sysv_ret_abi) {
    gpr |= 1u << 2;
    xmm |= (1u << 0) | (1u << 1);
  }
  if (f->ret_f64) xmm |= 1u << 0;
  int touches_fp = f->ret_f64 || f->sysv_ret_abi != 0;
  int touches_ymm = 0;
  for (unsigned j = 0; j < f->argc; j++) {
    if (f->param_f64 && f->param_f64[j]) touches_fp = 1;
  }
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (air_is_xmm_type(v->type) || air_is_float_type(v->type)) touches_fp = 1;
    if (v->type == AIR_SVEC && air_val_vec_bytes(v) >= 32u) touches_ymm = 1;
    switch (v->op) {
      case AIR_CALL : {
        if (!f->calls || (unsigned)v->aux >= f->ncalls) return;
        const AirCall *c = &f->calls[(unsigned)v->aux];
        if (!c->ipra_valid || c->x64_tls_gd || c->x64_ms_abi || c->is_vararg)
        return;
        gpr |= x64_call_clob_mask(f, i, 0, 0);
        xmm |= x64_call_clob_mask(f, i, 1, 0);
        break;
      }
      case AIR_BOUNDS_CHECK : case AIR_RAW_ASM :
      case AIR_MEMCPY_SMALL : case AIR_MEMSET_SMALL : case AIR_MEMCMP_SMALL :
      case AIR_MEMCHR : case AIR_STRLEN : case AIR_SYSV_VA_START :
      case AIR_BYTE_XLAT : case AIR_BYTE_SCAN_LUT : case AIR_GF2P8AFFINE :
      case AIR_CLMUL : case AIR_CUSE : case AIR_STRCPY : case AIR_BLIT_KEY8 :
      case AIR_STACK_SAVE : case AIR_STACK_RESTORE : case AIR_STACK_ALLOC :
      return;
      case AIR_SDIV : case AIR_UDIV : case AIR_SMOD : case AIR_UMOD : case AIR_UMULHI :
      gpr |= AIR_X64_WORD_DIV_FIXED_MASK;
      break;
      case AIR_SHL : case AIR_SHR : case AIR_SAR :
      if (v->b < f->nv && f->v[v->b].op != AIR_IMM) gpr |= 1u << 1;
      break;
      case AIR_FCMP : case AIR_I2F : case AIR_U2F : case AIR_F2I : case AIR_F2U :
      case AIR_BITCAST_I2F : case AIR_BITCAST_F2I : case AIR_FCONVERT : case AIR_FMA :
      case AIR_V128_LOAD : case AIR_V128_STORE : case AIR_V128_BIN_RR :
      case AIR_V128_LANE_RR : case AIR_V128_SPLAT_RR : case AIR_V256_FMADD_RR :
      case AIR_VEC_CMP_MASK : case AIR_V128_BIN_MEM : case AIR_V128_LANE_MEM :
      case AIR_V256_LANE_MEM : case AIR_V128_FMA_ACCUM_MEM :
      case AIR_X64_V128_CMP : case AIR_X64_V128_MOVEMASK : case AIR_X64_V128_SHR_BYTES :
      case AIR_X64_V128_MOVNTDQ : case AIR_X64_V256_CMP : case AIR_X64_V256_MOVEMASK :
      touches_fp = 1;
      break;
      case AIR_STORE :
      if ((v->aux >> 5) & 1) touches_fp = 1;
      break;
      default :
      if (air_is_f80_semantic(v->op) || air_is_i128_semantic(v->op)) return;
      break;
    }
    if (a->reg && a->reg[i] >= 0 && a->reg[i] < 16) {
      if (air_is_xmm_type(v->type)) xmm |= 1u << (unsigned)a->reg[i];
      else gpr |= 1u << (unsigned)a->reg[i];
    }
    if (a->seg_off && a->segments) {
      for (unsigned si = a->seg_off[i]; si < a->seg_off[i + 1u]; si++) {
        int sr = a->segments[si].reg;
        if (sr >= 0 && sr < 16) {
          if (air_is_xmm_type(v->type)) xmm |= 1u << (unsigned)sr;
          else gpr |= 1u << (unsigned)sr;
        }
      }
    }
    if (a->move_off && a->seg_moves) {
      for (unsigned mi = a->move_off[i]; mi < a->move_off[i + 1u]; mi++) {
        int mr = a->seg_moves[mi].reg;
        if (mr >= 0 && mr < 16) {
          if (air_is_xmm_type(f->v[a->seg_moves[mi].value].type)) xmm |= 1u
              << (unsigned)mr;
          else gpr |= 1u << (unsigned)mr;
        }
      }
    }
  }
  for (unsigned v = 0; v < f->nvars && a->var_reg; v++) {
    int vr = a->var_reg[v];
    if (vr >= 0 && vr < 16) {
      if (air_is_xmm_type(f->vars[v].type)) {
        xmm |= 1u << (unsigned)vr;
        touches_fp = 1;
      }
      else gpr |= 1u << (unsigned)vr;
    }
    if (air_var_vec_bytes(&f->vars[v]) >= 32u) touches_ymm = 1;
  }
  for (unsigned slot = 0; slot < X64_FRAME_WORDS; slot++) {
    if (L->registered_frame_slots & (UINT64_C(1) << slot))
    gpr |= 1u << L->frame_regs[slot];
  }
  if (L->holes && L->holes->residency) {
    const X64RaBinding *r = L->holes->residency;
    for (unsigned j = 0; j < r->used; j++) {
      X64RaPlace d = r->steps[j].dst;
      if (d.kind == X64_RA_GPR && d.id < 16) gpr |= 1u << (unsigned)d.id;
      else if (d.kind == X64_RA_XMM && d.id < 16) {
        xmm |= 1u << (unsigned)d.id;
        touches_fp = 1;
        if (d.width >= 32u) touches_ymm = 1;
      }
    }
  }
  if (touches_fp) xmm |= (1u << x64_xmm_tmp0) | (1u << x64_xmm_tmp1);
  if (touches_ymm) xmm = 0xffffu;
  /* Subtract registers genuinely saved and restored by prologue/epilogue. */
  for (int i = 0; i < L->n_saved_gprs; i++)
  gpr &= ~(1u << (unsigned)L->saved_gpr_list[i]);
  for (int i = 0; i < L->n_saved_xmms; i++)
  xmm &= ~(1u << (unsigned)L->saved_xmm_list[i]);
  gpr &= ~((1u << 4) | (1u << 5)); /* rsp/rbp always preserved */
  /* Defensive invariant: no SysV callee-saved GPR may appear clobbered. */
  if (gpr & ((1u << 3) | (1u << 12) | (1u << 13) | (1u << 14) | (1u << 15)))
  return;
  f->x64_clob_gpr = (uint16_t)(gpr & 0xffffu);
  f->x64_clob_xmm = (uint16_t)(xmm & 0xffffu);
  f->x64_clob_valid = 1;
#endif
}
static int x64_temp_slot(unsigned *slots, const AirValue *v) {
  unsigned n = x64_spill_words(v);
  *slots = (*slots + n - 1) &~(n - 1);
  int slot = (int)*slots;
  *slots += n;
  return slot;
}

static inline unsigned x64g_lower_bound(const unsigned *v, unsigned n, unsigned key) {
  unsigned lo = 0, hi = n;
  while (lo < hi) {
    unsigned mid = lo +((hi - lo) >> 1);
    if (v[mid] < key) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

static inline int x64g_skip_value(const AirFunction *f, const AirAllocation *a, unsigned i) {
  const AirValue *v = &f->v[i];
  if (a->spill[i] < -1) return 1; /* folded frame address or fused comparison */
  if (!a->last[i]) return 1;
  switch (v->op) {
    case AIR_IMM : case AIR_NOP : case AIR_VSET : case AIR_PIN_SET : case AIR_STORE :
    case AIR_V128_STORE : case AIR_MEMCPY_SMALL : case AIR_MEMSET_SMALL : case AIR_BOUNDS_CHECK :
    case AIR_RAW_ASM : case AIR_PREFETCH : case AIR_X64_PAUSE : case AIR_X64_V128_MOVNTDQ :
    return 1;
    case AIR_ATOMIC_RMW :
    return a->last[i] == i + 1 && air_rmw_op_valid(air_rmw_decode(v->aux).op);
    default :
    return 0;
  }
}

static int x64g_label_records_after_valid(const AirFunction *f, const X64Layout *L,
                                          int require_graph_mark) {
  if (!f->nasms || !f->asms || L->opaque_asm) return 0;
  for (unsigned j = 0; j < f->nasms; j++) {
    const AirRawAsm *m = &f->asms[j];
    if (!air_x64_elf_label(m) || m->reloc_start != j || m->contract ||
        m->memory || m->flags_read || m->flags_written || m->gpr_inputs ||
        m->gpr_outputs || m->gpr_clobbers || m->fpr_clobbers ||
        m->gpr_pinned || m->fpr_pinned) return 0;
  }
  unsigned labels = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (f->v[i].op == AIR_RAW_ASM) {
        if (i != b->start || (require_graph_mark && f->v[i].imm != AIR_X64_GRAPH_LABEL_MARK &&
                              f->v[i].imm != AIR_X64_CLOSED_GRAPH_LABEL_MARK)) return 0;
        labels++;
      }
    }
  }
  return labels == f->nasms;
}

static int x64g_label_shape(const AirFunction *f, const X64Layout *L,
                            int require_graph_mark) {
  return f->nasms && f->asms && !L->opaque_asm && air_valid(f) &&
  x64g_label_records_after_valid(f, L, require_graph_mark);
}

/* Address plans replace the corresponding input (both inputs for LEA).
 * Count the base and index where the machine consumes them. */
static inline unsigned x64_machine_inputs(const AirValue *v, const X64Layout *L,
                                          unsigned i, unsigned ids[5]) {
  int n = air_arity(v->op);
  unsigned count = 0;
  const X64AddrPlan *p = L && L->n_addr_plans ? x64_addr_plan_at(L, i, 0) : NULL;
  if (p) {
    ids[count++] = p->base;
    ids[count++] = p->index;
    if (p->is_lea) return count;
  } else if (n >= 1) ids[count++] = v->a;
  if (n >= 2) {
    p = v->op == AIR_MEMCPY_SMALL && L && L->n_addr_plans ? x64_addr_plan_at(L, i, 1) : NULL;
    if (p) {
      ids[count++] = p->base;
      ids[count++] = p->index;
    } else ids[count++] = v->b;
  }
  if (n == 3) ids[count++] = v->c;
  return count;
}

static inline int x64_global_arg_remat(const AirFunction *f, const AirAllocation *a,
                                         const X64Layout *L, unsigned blk, unsigned id) {
  unsigned end = a->last[id];
  if (!end || end > f->block[blk].end || f->v[end - 1].op != AIR_CALL ||
      !a->block_flags || blk >= a->bcap || !(a->block_flags[blk] & AIR_BLK_VALID) ||
      !a->uses || a->uses[id] != 1) return 0;
  const AirValue *v = &f->v[end - 1];
  const AirCall *c = &f->calls[v->aux];
  if (c->x64_ms_abi || c->x64_tls_gd || c->sysv_ret_abi || c->is_sibling_tail ||
      c->has_vargc_val || (!c->is_short && v->a == id) ||
      c->nargs > AIR_X64_MAX_GPR_ARGS + AIR_X64_MAX_XMM_ARGS)
  return 0;
  unsigned gpr = 0;
  int found = 0;
  for (unsigned j = 0; j < c->nargs; j++) {
    const AirCallArg *arg = &f->call_args[c->arg_start + j];
    if (arg->on_stack.size || arg->is_f64 == AIR_ARG_XMM128) return 0;
    if (arg->val == id) {
      if (arg->is_f64 || gpr >= L->abi.n_int_args) return 0;
      found = 1;
    }
    if (!arg->is_f64) gpr++;
  }
  return found;
}

#include "../x64_var_homes.h"
