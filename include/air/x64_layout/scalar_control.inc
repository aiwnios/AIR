static inline int x64_fcmp_swapped(AirCc cc) {
  /* LT/LE already use GT/GE on reversed inputs to reject unordered. */
  return cc == AIR_CC_SLT || cc == AIR_CC_SLE;
}

static void x64_fcmp_result(X64Stream *s, AirCc cc, unsigned dst, unsigned tmp) {
  /* UCOMIS sets ZF=1,PF=1,CF=1 on NaN. */
  if (cc == AIR_CC_SLT || cc == AIR_CC_SLE || cc == AIR_CC_SGT || cc == AIR_CC_SGE) {
    x64_setcc(s, cc == AIR_CC_SLT || cc == AIR_CC_SGT ? 0x7u /* seta */ : 0x3u /* setae */, dst);
  } else if (cc == AIR_CC_EQ) {
    x64_setcc(s, 0x4u /* sete */, dst);
    x64_setcc(s, 0xbu /* setnp */, tmp);
    x64_rr(s, 0x23, dst, tmp); /* and dst, tmp */
  } else { /* AIR_CC_NE */
    x64_setcc(s, 0x5u /* setne */, dst);
    x64_setcc(s, 0xau /* setp */, tmp);
    x64_rr(s, 0x0b, dst, tmp); /* or dst, tmp */
  }
}

/* Saturating f64 -> i64 / u64 conversion matching Cranelift & MIR semantics. */
static void x64_emit_f2i_sat(X64Stream *s, unsigned dst, unsigned src_xmm,
                             unsigned tmp_gpr, unsigned tmp_xmm, int is_unsigned,
                             int use_avx) {
  unsigned fast_done = 0;
  if (!is_unsigned) {
    /* Normal inputs with unbiased exponent below 63 fit in signed i64.
     * Classify from the exponent bits so the usual case avoids three FP
     * comparisons. Keep zero/subnormals and all exceptional values on the
     * original path, including its floating-point exception behavior. */
    x64_movq_f2i(s, tmp_gpr, src_xmm, use_avx);
    x64_shift_imm(s, 5 /* shr */, tmp_gpr, 52);
    x64_alu_imm32(s, 4 /* and */, tmp_gpr, 0x7ff);
    x64_alu_imm32(s, 5 /* sub */, tmp_gpr, 1);
    x64_alu_imm32(s, 7 /* cmp */, tmp_gpr, 1023 + 63 - 1);
    unsigned slow = x64_jcc_rel32(s, 0x3u /* jae */);
    x64_cvttsd2si(s, dst, src_xmm);
    fast_done = x64_jmp_rel32(s);
    x64_patch_rel32(s, slow, (int32_t)(s->len - (slow + 4)));
  }
  /* Check NaN: ucomisd src, src; jp nan */
  x64_ucomisd(s, src_xmm, src_xmm);
  unsigned jp_nan = x64_jcc_rel32(s, 0xau);

  if (!is_unsigned) {
    /* >= 2^63 -> INT64_MAX; <= -2^63 -> INT64_MIN */
    x64_imm(s, tmp_gpr, 0x43E0000000000000ULL);
    x64_movq_i2f(s, tmp_xmm, tmp_gpr, use_avx);
    x64_ucomisd(s, src_xmm, tmp_xmm);
    unsigned jae_hi = x64_jcc_rel32(s, 0x3u);

    x64_imm(s, tmp_gpr, 0xC3E0000000000000ULL);
    x64_movq_i2f(s, tmp_xmm, tmp_gpr, use_avx);
    x64_ucomisd(s, src_xmm, tmp_xmm);
    unsigned jbe_lo = x64_jcc_rel32(s, 0x6u);

    x64_cvttsd2si(s, dst, src_xmm);
    unsigned jmp_end1 = x64_jmp_rel32(s);

    unsigned hi_pc = s->len;
    x64_patch_rel32(s, jae_hi, (int32_t)(hi_pc - (jae_hi + 4)));
    x64_imm(s, dst, (uint64_t)INT64_MAX);
    unsigned jmp_end2 = x64_jmp_rel32(s);

    unsigned lo_pc = s->len;
    x64_patch_rel32(s, jbe_lo, (int32_t)(lo_pc - (jbe_lo + 4)));
    x64_imm(s, dst, (uint64_t)INT64_MIN);
    unsigned jmp_end3 = x64_jmp_rel32(s);

    unsigned nan_pc = s->len;
    x64_patch_rel32(s, jp_nan, (int32_t)(nan_pc - (jp_nan + 4)));
    x64_zero(s, dst);

    unsigned end_pc = s->len;
    x64_patch_rel32(s, jmp_end1, (int32_t)(end_pc - (jmp_end1 + 4)));
    x64_patch_rel32(s, jmp_end2, (int32_t)(end_pc - (jmp_end2 + 4)));
    x64_patch_rel32(s, jmp_end3, (int32_t)(end_pc - (jmp_end3 + 4)));
    x64_patch_rel32(s, fast_done, (int32_t)(end_pc - (fast_done + 4)));
  } else {
    /* < 0.0 -> 0; >= 2^64 -> UINT64_MAX; >= 2^63 -> cvttsd2si(src - 2^63) + INT64_MIN */
    x64_pd_op(s, 0x57, tmp_xmm, tmp_xmm); /* xorpd tmp, tmp (0.0) */
    x64_ucomisd(s, src_xmm, tmp_xmm);
    unsigned jb_zero = x64_jcc_rel32(s, 0x2u);

    x64_imm(s, tmp_gpr, 0x43F0000000000000ULL); /* 2^64 */
    x64_movq_i2f(s, tmp_xmm, tmp_gpr, use_avx);
    x64_ucomisd(s, src_xmm, tmp_xmm);
    unsigned jae_max = x64_jcc_rel32(s, 0x3u);

    x64_imm(s, tmp_gpr, 0x43E0000000000000ULL); /* 2^63 */
    x64_movq_i2f(s, tmp_xmm, tmp_gpr, use_avx);
    x64_ucomisd(s, src_xmm, tmp_xmm);
    unsigned jae_big = x64_jcc_rel32(s, 0x3u);

    x64_cvttsd2si(s, dst, src_xmm);
    unsigned jmp_end1 = x64_jmp_rel32(s);

    unsigned big_pc = s->len;
    x64_patch_rel32(s, jae_big, (int32_t)(big_pc - (jae_big + 4)));
    {
      unsigned other_xmm = (tmp_xmm == x64_xmm_tmp0)
          ? x64_xmm_tmp1 : x64_xmm_tmp0;
      x64_movapd(s, other_xmm, src_xmm);
      x64_sd_op(s, 0x5c, other_xmm, tmp_xmm); /* subsd other_xmm, 2^63 */
      x64_cvttsd2si(s, dst, other_xmm);
      x64_imm(s, tmp_gpr, (uint64_t)INT64_MIN);
      x64_rr(s, 0x03, dst, tmp_gpr);
    }
    unsigned jmp_end2 = x64_jmp_rel32(s);

    unsigned max_pc = s->len;
    x64_patch_rel32(s, jae_max, (int32_t)(max_pc - (jae_max + 4)));
    x64_imm(s, dst, UINT64_MAX);
    unsigned jmp_end3 = x64_jmp_rel32(s);

    unsigned zero_pc = s->len;
    x64_patch_rel32(s, jp_nan, (int32_t)(zero_pc - (jp_nan + 4)));
    x64_patch_rel32(s, jb_zero, (int32_t)(zero_pc - (jb_zero + 4)));
    x64_zero(s, dst);

    unsigned end_pc = s->len;
    x64_patch_rel32(s, jmp_end1, (int32_t)(end_pc - (jmp_end1 + 4)));
    x64_patch_rel32(s, jmp_end2, (int32_t)(end_pc - (jmp_end2 + 4)));
    x64_patch_rel32(s, jmp_end3, (int32_t)(end_pc - (jmp_end3 + 4)));
  }
}

/* Switch fixups may point beyond the current emission cursor in pass two. */
static inline int x64_switch_rel32(X64Stream *s, unsigned site, unsigned target) {
  return x64_patch_rel32(s, site, (int32_t)((int64_t)target - site - 4));
}

static void x64_switch_cmp(X64Stream *s, unsigned sel, unsigned tmp, uint64_t imm) {
  if (!imm)
  x64_test_rr(s, sel, sel);
  else if (imm <= INT32_MAX || imm >= UINT64_MAX - INT32_MAX)
  x64_alu_imm32(s, 7, sel, (int32_t)imm);
  else {
    x64_imm(s, tmp, imm);
    x64_cmp_rr(s, sel, tmp);
  }
}

static void x64_switch_index(X64Stream *s, unsigned index, unsigned sel,
                             unsigned tmp, uint64_t first);

/* Emit a balanced comparison tree for x86-64 switch dispatch. Single-key
 * pivots reuse the equality flag from the ordering compare before branching
 * left, and the leftmost leaf elides the trailing jump when falling through. */
static int x64_switch_tree(X64Stream *s, unsigned sel, unsigned tmp, unsigned idx,
                           const AirSwitchCase *c, unsigned n, unsigned dft,
                           unsigned next, const unsigned *offs) {
  if (!x64_ensure(s, 160)) return 0;
  if (n <= 3) {
    for (unsigned j = 0; j < n; j++) {
      unsigned cc = 4;
      if (c[j].span) {
        x64_switch_index(s, idx, sel, tmp, c[j].key);
        x64_switch_cmp(s, idx, tmp, c[j].span);
        cc = 6; /* unsigned <= */
      } else {
        x64_switch_cmp(s, sel, tmp, c[j].key);
      }
      unsigned site = x64_jcc_rel32(s, cc);
      if (offs && !x64_switch_rel32(s, site, offs[c[j].block])) return 0;
    }
    if (dft == next) return !s->failed;
    unsigned site = x64_jmp_rel32(s);
    return !offs || x64_switch_rel32(s, site, offs[dft]);
  }
  unsigned mid = n / 2;
  x64_switch_cmp(s, sel, tmp, c[mid].key);
  if (!c[mid].span) {
    /* Neither je nor jl alters EFLAGS, so one compare resolves ==, <, and >. */
    unsigned eq = x64_jcc_rel32(s, 4);
    if (offs && !x64_switch_rel32(s, eq, offs[c[mid].block])) return 0;
  }
  unsigned left = x64_jcc_rel32(s, 12); /* signed lt */
  const AirSwitchCase *rc = c[mid].span ? c + mid : c + mid + 1;
  unsigned rn = c[mid].span ? n - mid : n - mid - 1;
  if (!x64_switch_tree(s, sel, tmp, idx, rc, rn, dft, UINT32_MAX, offs) ||
      !x64_switch_rel32(s, left, s->len)) return 0;
  return x64_switch_tree(s, sel, tmp, idx, c, mid, dft, next, offs);
}

static void x64_switch_index(X64Stream *s, unsigned index, unsigned sel,
                             unsigned tmp, uint64_t first) {
  x64_mov(s, index, sel);
  if (!first) return;
  if (first <= INT32_MAX || first >= UINT64_MAX - INT32_MAX)
  x64_alu_imm32(s, 5, index, (int32_t)first);
  else {
    x64_imm(s, tmp, first);
    x64_rr(s, 0x2b, index, tmp);
  }
}

static int x64_switch_compact(X64Stream *s, const X64Layout *l, unsigned x,
                              AirSwitchKind kind, const AirSwitchCompact *p,
                              unsigned dft, unsigned next, const unsigned *offs) {
  const AirSwitchRun *r = p->runs;
  if (kind == AIR_SWITCH_BITS) {
    unsigned idx = l->tmp2, mask = l->tmp1;
    x64_switch_index(s, idx, x, mask, r->first);
    x64_imm(s, mask, p->mask);
    if (p->guarded) {
      /* Register BT wraps its index, so zero the mask for an out-of-range
       * selector. This combines the guard and membership in one branch. */
      x64_zero(s, l->tmp0);
      x64_alu_imm32(s, 7, idx, (int32_t)(r->last - r->first));
      x64_cmovcc(s, 7, mask, l->tmp0); /* unsigned above */
    }
    x64_put(s, x64_rex(idx, mask), 1);
    x64_put(s, 0xa30f, 2); /* bt mask, idx */
    x64_put(s, x64_modrm(idx, mask), 1);
    unsigned dst = r->target;
    int fall_into_hit = dst == next;
    unsigned site = x64_jcc_rel32(s, fall_into_hit ? 3 : 2);
    if (fall_into_hit) dst = dft;
    if (offs && !x64_switch_rel32(s, site, offs[dst])) return 0;
    if (fall_into_hit) return !s->failed;
  } else if (!p->guarded) {
    dft = r->target;
  } else for (unsigned j = 0; j < p->nruns; j++, r++) {
    unsigned cc = 4;
    if (r->first == r->last) {
      x64_switch_cmp(s, x, l->tmp1, r->first);
    } else {
      x64_switch_index(s, l->tmp2, x, l->tmp1, r->first);
      x64_switch_cmp(s, l->tmp2, l->tmp1, r->last - r->first);
      cc = 6; /* unsigned below or equal */
    }
    unsigned site = x64_jcc_rel32(s, cc);
    if (offs && !x64_switch_rel32(s, site, offs[r->target])) return 0;
  }
  if (dft == next) return !s->failed;
  unsigned site = x64_jmp_rel32(s);
  return !offs || x64_switch_rel32(s, site, offs[dft]);
}

static int x64_emit_switch_table(X64Stream *s, unsigned index, unsigned base, unsigned target,
                                 const AirSwitchCase *c, unsigned count, AirSwitchPlan p,
                                 unsigned dft, const unsigned *offs) {
  unsigned address = x64_lea_rip(s, base);
  x64_put(s, x64_rex_w(1, target, index, base), 1);
  x64_put(s, 0x63, 1); /* movsxd target, [base + index*4] */
  x64_put(s, ((base & 7) == 5 ? 0x44 : 0x04) | ((target & 7) << 3), 1);
  x64_put(s, 0x80 | ((index & 7) << 3) | (base & 7), 1);
  if ((base & 7) == 5) x64_put(s, 0, 1);
  x64_rr(s, 0x03, target, base);
  x64_jmp_reg(s, target);
  unsigned table = s->len;
  if (!x64_switch_rel32(s, address, table)) return 0;
  for (unsigned i = 0, j = 0; i < p.span; i++) {
    unsigned dst = air_switch_table_target(c, count, &j, p.first + i, dft);
    x64_put(s, offs ? (uint32_t)((int64_t)offs[dst] - table) : 0, 4);
  }
  return !s->failed;
}

static int x64_emit_switch(X64Stream *s, const AirFunction *f, const AirBlock *b,
                           const AirAllocation *a, const X64Layout *l,
                           unsigned next, const unsigned *offs) {
  const AirSwitch *sw = &f->switches[b->target];
  unsigned dft = air_switch_case_body_protected(f, sw->default_block, NULL);
  const AirSwitchCase *c = sw->count ? f->switch_cases + sw->start : NULL;
  AirSwitchCompact compact;
  AirSwitchKind kind = air_switch_compact_protected(f, b, &compact, NULL);
  AirSwitchPlan p = kind == AIR_SWITCH_GENERAL ? air_switch_plan(f, b) : (AirSwitchPlan){0};
  AirSwitchCluster cluster = {0};
  if (kind == AIR_SWITCH_GENERAL && !p.span) cluster = air_switch_cluster_plan(f, b);
  if (!x64_ensure(s, 160 + (p.span ? p.span : cluster.table.span) * 4)) return 0;
  unsigned x = x64_read_gpr(s, f, a, l, b->result, l->tmp0);
  if (air_int_width(f->v[b->result].type) == 32) {
    if (air_int_signed(f->v[b->result].type))
    x64_sext(s, l->tmp0, x, 4);
    else
    x64_zext(s, l->tmp0, x, 4);
    x = l->tmp0;
  }
  unsigned base = l->tmp1, tmp = l->tmp2;
  if (kind != AIR_SWITCH_GENERAL)
  return x64_switch_compact(s, l, x, kind, &compact, dft, next, offs);
  /* Small switches run faster as direct compare-branch trees on x86-64:
   * each conditional branch gets an independent BPU entry instead of funneling
   * cyclic VM/parser cases through one indirect jump-table branch (plus a
   * .text data load). Keep jump tables for larger switches (> 16 cases). */
  enum { X64_SWITCH_TREE_MAX_CASES = 16 };
  if (sw->count <= X64_SWITCH_TREE_MAX_CASES)
  return x64_switch_tree(s, x, base, tmp, c, sw->count, dft, next, offs);
  if (cluster.count) {
    /* Guard using a separate index to preserve the selector when the
     * allocator loaded a spill into tmp0. In-table misses go to default;
     * out-of-table selectors still get the peeled tests. */
    x64_switch_index(s, tmp, x, base, cluster.table.first);
    x64_alu_imm32(s, 7, tmp, (int32_t)cluster.table.span);
    unsigned fringe = x64_jcc_rel32(s, 3); /* unsigned >= */
    if (!x64_emit_switch_table(s, tmp, base, l->tmp0, c + cluster.first,
                               cluster.count, cluster.table, dft, offs) ||
        !x64_switch_rel32(s, fringe, s->len)) return 0;
    AirSwitchCase outside[AIR_SWITCH_CLUSTER_OUTLIERS];
    unsigned n = 0;
    for (unsigned j = 0; j < cluster.first; j++) outside[n++] = c[j];
    for (unsigned j = cluster.first + cluster.count; j < sw->count; j++) outside[n++] =
        c[j];
    return x64_switch_tree(s, x, base, tmp, outside, n, dft, next, offs);
  }
  if (!p.span) return x64_switch_tree(s, x, base, tmp, c, sw->count, dft, next, offs);
  if (p.first) {
    x64_switch_index(s, l->tmp0, x, base, p.first);
    x = l->tmp0;
  }
  if (p.guarded) {
    x64_alu_imm32(s, 7, x, (int32_t)p.span);
    unsigned site = x64_jcc_rel32(s, 3); /* unsigned >= */
    if (offs && !x64_switch_rel32(s, site, offs[dft])) return 0;
  }
  return x64_emit_switch_table(s, x, base, tmp, c, sw->count, p, dft, offs);
}

#if !AIR_X64_WIN64
static inline int x64_sysv_varg_uses_rax(const AirFunction *f, const AirCall *c,
                                        unsigned nxmm) {
  return c->is_vararg && !(f->x64_no_sse && c->x64_skip_rax_setup && !nxmm &&
                           !c->has_vargc_val && !c->vargc_imm);
}

/* %al is the SysV count of XMM argument registers. The established HolyC
 * convention also mirrors the low byte of its count into %ah; the actual
 * hidden argc and argv arguments keep their ordinary ABI locations. */
static void x64_sysv_varg_rax(X64Stream *s, const AirFunction *f,
                             const AirAllocation *a, const X64Layout *l,
                             const AirCall *c, unsigned nxmm) {
  int8_t argc_reg = AIR_ABI_REG_AH; /* native default */
  const AirAbiProfile *ap = f->abi_profile;
  if (!ap && air_abi_profile_depth()) ap = air_abi_current_profile();
  if (ap) argc_reg = ap->argc_reg;
  if (argc_reg != AIR_ABI_REG_AH) {
    /* No %ah mirror requested: %al still carries the XMM count. */
    x64_imm(s, 0, (uint64_t)nxmm);
    return;
  }
  if (c->has_vargc_val) {
    unsigned src = x64_read_gpr(s, f, a, l, c->vargc_val, 0);
    x64_mov(s, 0, src);
    x64_alu_imm32(s, 4 /* and */, 0, 0xff);
    x64_shift_imm(s, 4 /* shl */, 0, 8);
    if (nxmm) x64_alu_imm32(s, 1 /* or */, 0, (int32_t)nxmm);
  } else {
    x64_imm(s, 0, ((uint64_t)(c->vargc_imm & 0xff) << 8) | nxmm);
  }
}
#endif

/* Topologically emit register moves; each cycle needs only one reserved
 * scratch register. Immediates and spills are loaded after the moves. */
static void x64_parallel_gprs(X64Stream *s, const X64Layout *l, int *source,
                               const int *dst_regs, unsigned nargs, unsigned pending) {
  while (pending) {
    unsigned needed = 0;
    for (unsigned j = 0; j < nargs; j++)
    if (pending & (1u << j)) needed |= 1u << source[j];
    unsigned before = pending;
    for (unsigned j = 0; j < nargs; j++) {
      unsigned dst = (unsigned)dst_regs[j];
      if ((pending & (1u << j)) && !(needed & (1u << dst))) {
        x64_mov(s, dst, (unsigned)source[j]);
        pending &= ~(1u << j);
      }
    }
    if (pending == before) {
      unsigned dst = (unsigned)dst_regs[(unsigned)__builtin_ctz(pending)];
      x64_mov(s, l->tmp2, dst);
      for (unsigned j = 0; j < nargs; j++)
      if ((pending & (1u << j)) && source[j] == (int)dst) source[j] =
          (int)l->tmp2;
    }
  }
}

static void x64_parallel_int_args(X64Stream *s, const AirFunction *f,
                                   const AirAllocation *a, const X64Layout *l,
                                   const AirCall *c, const int *arg_idx, unsigned nargs,const int *dst_regs) {
  int source[X64_INLINE_GPR_ARGS];
  unsigned pending = 0;
  for (unsigned j = 0; j < nargs; j++) {
    unsigned id = f->call_args[c->arg_start +(arg_idx
        ? (unsigned)arg_idx[j] : j)].val;
    source[j] = x64_reg_at(a,id,s->value_pos);
    if (source[j] >= 0 && source[j] != dst_regs[j]) pending |= 1u << j;
  }
  x64_parallel_gprs(s, l, source, dst_regs, nargs, pending);
  for (unsigned j = 0; j < nargs; j++) {
    if (source[j] >= 0) continue;
    unsigned id = f->call_args[c->arg_start +(arg_idx
        ? (unsigned)arg_idx[j] : j)].val;
    unsigned dst = (unsigned)dst_regs[j], src = x64_read_gpr(s, f, a, l, id, dst);
    if (src != dst) x64_mov(s, dst, src);
  }
}

/* A native preserve_none handler normally shuffles through SysV before
 * moving each incoming argument to its allocated home. Fuse the two copies
 * only when all live arguments form a single parallel assignment at entry.
 * Otherwise retain the SysV shuffle, including before entry snapshots. */
static int x64_pn_entry(X64Stream *s, const AirFunction *f,
                        const AirAllocation *a, const X64Layout *l) {
  int src[6], dst[6];
  unsigned n = 0, pending = 0, used = 0, regs = 0;
  if (l->scalar_home_mask || f->npins || f->nasms || !f->nb ||
      l->abi.explicit_profile || l->classic_pop) return 0;
  const AirBlock *entry = f->block;
  for (unsigned i = 0; i < f->nv; ++i) {
    const AirValue *v = f->v+i;
    if (!a->last[i] || v->op != AIR_ARG) continue;
    if (i >= entry->end || i < entry->start || v->imm >= f->argc ||
        (used & (1u << v->imm)) || !l->arg_is_reg[v->imm] ||
        f->param_f64[v->imm] || a->reg[i] < 0 ||
        (regs & (1u << a->reg[i])) || a->reg[i] == (int)l->tmp2) return 0;
    for (unsigned j = entry->start; j <= i; ++j)
    if ((a->last[j] && f->v[j].op != AIR_ARG && f->v[j].op != AIR_NOP) ||
          (a->nmoves && a->move_off[j] != a->move_off[j+1])) return 0;
    used |= 1u << v->imm;
    regs |= 1u << a->reg[i];
    src[n] = x64_pn_args[v->imm];
    dst[n] = a->reg[i];
    if (src[n] != dst[n]) pending |= 1u << n;
    ++n;
  }
  x64_parallel_gprs(s, l, src, dst, n, pending);
  return 1;
}

#if AIR_X64_WIN64
/* Microsoft varargs duplicate every floating register argument in the
 * integer register for the same position.  Stage all register arguments
 * before populating either bank: the old contents may be arguments or the
 * indirect callee.  Stack args have already been placed by the caller. */
static int x64_win64_fp_vararg(X64Stream *s, const AirFunction *f,
                               const AirAllocation *a, const X64Layout *l,
                               const AirValue *v, const AirCall *c,
                               unsigned nreg, AirOffsets *off) {
  unsigned busy = 0;
  unsigned tmp_space = l->abi.shadow_space < nreg * 8
      ? (nreg * 8 + 15) &~15u : 0;
  if (tmp_space) x64_alu_imm32(s, 5, 4, (int)tmp_space);
  for (unsigned j = 0; j < nreg; ++j) {
    const AirCallArg *arg = f->call_args + c->arg_start + j;
    busy |= 1u << (unsigned)l->abi.int_args[j];
    if (arg->is_f64) {
      unsigned src = x64_read_xmm(s, f, a, l, arg->val, x64_xmm_tmp0);
      x64_movsd_store(s, 4, (int)j * 8, src);
    } else {
      unsigned src = x64_read_gpr(s, f, a, l, arg->val, l->tmp0);
      x64_store_mem(s, 4, (int)j * 8, src, 8);
    }
  }
  int target = -1;
  if (!c->is_short) {
    unsigned temps[] = {l->tmp0, l->tmp1, l->tmp2};
    for (unsigned k = 0; k < 3; ++k)
    if (!(busy & (1u << temps[k]))) {
      target = (int)temps[k];
      break;
    }
    unsigned src = x64_read_gpr(s, f, a, l, v->a, target < 0 ? l->tmp0 : (unsigned)target);
    if (target >= 0) x64_mov(s, (unsigned)target, src);
    else if (l->call_tmp_disp) x64_store_mem(s, 5, l->call_tmp_disp, src, 8);
    else return 0;
  }
  for (unsigned j = 0; j < nreg; ++j) {
    unsigned gpr = (unsigned)l->abi.int_args[j];
    x64_load_mem(s, gpr, 4, (int)j * 8, 8, 0);
    if (f->call_args[c->arg_start + j].is_f64)
    x64_movq_i2f(s, j, gpr, f->use_avx);
  }
  if (tmp_space) x64_alu_imm32(s, 0, 4, (int)tmp_space);
  if (c->is_short) {
    unsigned site = x64_call_rel32(s);
    return x64_record_blob_ref(off, site, c->short_data_idx, 0, 2);
  }
  if (target >= 0) x64_call_reg(s, (unsigned)target);
  else x64_call_mem(s, 5, l->call_tmp_disp);
  return 1;
}
#endif

/* Protect the indirect callee and the count before changing argument regs. */
static int x64_parallel_call(X64Stream *s, const AirFunction *f,
                             const AirAllocation *a, const X64Layout *l,
                             const AirValue *v, const AirCall *c, AirOffsets *off) {
  unsigned call_r = l->tmp1;
  if (!c->is_short) {
    unsigned arg_clob = (1u << l->tmp0) | (1u << l->tmp2);
    for (unsigned j = 0; j < c->nargs; j++)
    arg_clob |= 1u << (unsigned)l->abi.int_args[j];
#if !AIR_X64_WIN64
    if (x64_sysv_varg_uses_rax(f, c, 0)) arg_clob |= 1u;
#endif
    unsigned src = x64_read_gpr(s, f, a, l, v->a, l->tmp1);
    if (!(arg_clob & (1u << src))) call_r = src;
    else if (src != l->tmp1) x64_mov(s, l->tmp1, src);
  }
#if !AIR_X64_WIN64
  /* A dynamic count may itself occupy an argument register and need not
   * also be a positional argument. Consume it before the parallel moves.
   * Without pins, RAX is reserved and never a move destination/scratch. */
  if (x64_sysv_varg_uses_rax(f, c, 0)) x64_sysv_varg_rax(s, f, a, l, c, 0);
#endif
  x64_parallel_int_args(s, f, a, l, c, NULL, c->nargs,l->abi.int_args);
  if (!c->is_short) {
    x64_call_reg(s, call_r);
  } else {
    unsigned site = x64_call_rel32(s);
    if (!x64_record_blob_ref(off, site, c->short_data_idx, 0, 2)) return 0;
  }
  return !s->failed;
}

static void x64_emit_masked_branch(X64Stream *s, const AirFunction *f,
                                   const AirAllocation *a, const X64Layout *l,
                                   const AirBlock *b, int invert,
                                   const void *mem_opnd) {
  AirMaskedBranch p = air_selected_masked_branch(f, b);
  unsigned cc = (p.equal ? 4u : 5u) ^ (unsigned)(invert ? 1u : 0u);
  if (mem_opnd) {
    /* Caller verified single-use AIR_LOAD + guard-page-safe width/disp/imm. */
    const int *m = (const int *)mem_opnd;
    /* Layout: {base_reg, index_reg, scale, disp, width, imm_lo, imm_hi} */
    uint64_t imm = (uint64_t)(uint32_t)m[5] | ((uint64_t)(uint32_t)m[6] << 32);
    x64_test_mem_imm(s, (unsigned)m[0], m[1], (unsigned)m[2], (int32_t)m[3], m[4], imm);
    (void)x64_jcc_rel32(s, cc);
    return;
  }
  if (a->spill[p.a] == X64_MASK_BYTE_FRAME) {
    int64_t off = (int64_t)l->frame_base_disp +(int64_t)f->v[f->v[p.a].a].imm;
    if (off < INT32_MIN || off > INT32_MAX) {
      s->failed = 1;
      return;
    }
    x64_put(s, 0xf6, 1);
    x64_mem_disp(s, 0, 5 /* rbp */, (int32_t)off);
    x64_put(s, p.mask, 1);
    (void)x64_jcc_rel32(s, cc);
    return;
  }
  unsigned lhs = x64_read_gpr(s, f, a, l, p.a, l->tmp0);
  uint64_t imm = p.mask;
  if (p.literal && imm <= UINT8_MAX) {
    if (lhs == 0) {
      x64_put(s, 0xa8, 1); /* test al, imm8 */
      x64_put(s, imm, 1);
    } else {
      if (lhs >= 4) x64_put(s, x64_rex_w(0, 0, 0, lhs), 1); /* REX selects spl/bpl/sil/dil/r8b..r15b */
      x64_put(s, 0xf6, 1);
      x64_put(s, x64_modrm(0, lhs), 1);
      x64_put(s, imm, 1);
    }
  } else if (p.literal && (imm <= UINT32_MAX ||
             imm == (uint64_t)(int64_t)(int32_t)imm)) {
    x64_put(s, x64_rex_w(imm > UINT32_MAX, 0, 0, lhs), 1);
    x64_put(s, 0xf7, 1);
    x64_put(s, x64_modrm(0, lhs), 1);
    x64_put(s, (uint32_t)imm, 4);
  } else {
    unsigned rhs = l->tmp1;
    if (p.literal) x64_imm(s, rhs, imm);
    else rhs = x64_read_gpr(s, f, a, l, p.b, rhs);
    x64_put(s, x64_rex_w(p.width > 32, rhs, 0, lhs), 1);
    x64_put(s, 0x85, 1);
    x64_put(s, x64_modrm(rhs, lhs), 1);
  }
  (void)x64_jcc_rel32(s, cc);
}

/* GNU's native x86-64 non-local-jump buffer stores saved RBP, receiver
 * PC and exact RSP. C23 owns the returns-twice CFG edge and pinned R11;
 * the AIR backend owns every instruction and the final unwind transition. */
static inline int x64_emit_native_fragment(X64Stream *s,const AirFunction *f,
                                           const X64Layout *L, AirX64Fragment kind) {
  enum { AX = 0, SP = 4, BP = 5, PC = 10, BUF = 11 };
  if (AIR_X64_WIN64 || !x64_ensure(s,48))return 0;
  if (kind==AIR_X64_FRAGMENT_GNU_SETJMP||kind==AIR_X64_FRAGMENT_GNU_LONGJMP) {
    bool pin = false;
    for (int j=0;j<f->npins;j++)pin |= f->pin_regs[j] == BUF;
    if (!pin||f->x64_realign_rsp||(kind==AIR_X64_FRAGMENT_GNU_SETJMP&&!f->x64_gnu_setjmp))
    return 0;
  }
  switch (kind) {
    case AIR_X64_FRAGMENT_THREAD_FENCE : x64_mfence(s);
    break;
    case AIR_X64_FRAGMENT_SIGNAL_FENCE : x64_nop(s);
    break;
    case AIR_X64_FRAGMENT_GNU_SETJMP : {
      x64_store_mem(s,BUF,0,BP,8);
      unsigned receiver = x64_lea_rip(s,AX);
      x64_store_mem(s,BUF,8,AX,8);
      x64_store_mem(s,BUF,16,SP,8);
      x64_zero(s,BUF); /* initial return supplies zero */
      x64_put(s,0xeb,1); /* bounded private rel8 over ENDBR64 plus a MOV */
      unsigned done = s->len;
      x64_put(s,0,1);
      if (!x64_patch_rel32(s,receiver,(int32_t)(s->len-(receiver+4))))return 0;
      x64_endbr64(s);
      x64_imm(s,BUF,1); /* resumed return supplies one */
      if (s->failed || s->len-done-1>INT8_MAX)return 0;
      s->bytes[done] = (uint8_t)(s->len-done-1);
      break;
    }
    case AIR_X64_FRAGMENT_GNU_LONGJMP :
    x64_load_mem(s,PC,BUF,8,8,0);
    x64_load_mem(s,AX,BUF,0,8,0);
    x64_load_mem(s,SP,BUF,16,8,0);
    x64_rr(s,0x89,AX,BP); /* mov %rax,%rbp in its store-direction spelling */
    if (f->x64_cfi) {
      /* The receiver's FDE owns the resumed frame. Do not advertise a
       * recoverable return PC at the final transfer in this frame. */
      x64_cfi_emit(f,L,s->len,AIR_X64_CFI_REMEMBER,0);
      x64_cfi_emit(f,L,s->len,AIR_X64_CFI_UNDEFINED_RETURN,0);
    }
    x64_jmp_reg(s,PC);
    if (f->x64_cfi)x64_cfi_emit(f,L,s->len,AIR_X64_CFI_RESTORE_STATE,0);
    break;
    default : return 0;
  }
  return !s->failed;
}

/* The divisor must survive staging the low and high machine operands.
 * This is the incumbent repair, shared with the literal mul/rem fallback. */
static inline unsigned x64_stage_word_pair(X64Stream *s, unsigned lhs, unsigned rhs,
                                           unsigned tmp2, unsigned low, unsigned high) {
  if (rhs == low || rhs == high) {
    unsigned safe = (tmp2 != low && tmp2 != high) ? tmp2 : 11u;
    x64_mov(s, safe, rhs);
    rhs = safe;
  }
  x64_mov(s, low, lhs);
  return rhs;
}
