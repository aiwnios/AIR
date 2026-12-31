typedef struct {
  unsigned load_id;
  unsigned ext_id; /* optional single-use ZEXT/SEXT/COPY id, or UINT32_MAX */
  unsigned other_id; /* register operand id, or UINT32_MAX when is_imm */
  unsigned base_reg;
  int index_reg; /* -1 when displacement-only */
  unsigned scale;
  int32_t disp;
  int wide; /* 1 = 64-bit, 0 = narrower */
  int width; /* exact memory width in bytes: 1, 2, 4, or 8 */
  int mem_lhs; /* 1 = CMP m, r/imm; 0 = op r, m */
  int is_imm; /* 1 = CMP/TEST m, imm */
  uint64_t imm; /* immediate value when is_imm */
  unsigned cc_override; /* 0 = keep original cc; else (AirCc + 1) */
  int is_rip; /* 1 = direct [rip + disp32] via AIR_DATA_ADDR */
  int rip_data_idx;
  int64_t rip_extra;
} X64MemOpnd;

static inline void x64_jmp_mem_scaled(X64Stream *s, unsigned base, int idx,
                                      unsigned scale, int32_t disp) {
  if (base >= 16 || idx < -1 || idx >= 16 || idx == 4 || scale > 3u) {
    s->failed = 1;
    return;
  }
  x64_put_rex_opt(s, 0, 0, idx < 0 ? 0u : (unsigned)idx, base);
  x64_put(s, 0xff, 1);
  if (idx < 0) x64_mem_disp(s, 4, base, disp);
  else x64_mem_scaled_disp(s, 4, base, (unsigned)idx, scale, disp);
}

static inline unsigned x64_jmp_rip(X64Stream *s) {
  x64_put(s, 0xff, 1);
  x64_put(s, 0x25, 1); /* FF /4 [rip + disp32] */
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}

static inline unsigned x64_load_rip(X64Stream *s, unsigned dst, int width, int is_signed) {
  if (dst >= 16 || (width != 1 && width != 2 && width != 4 && width != 8)) {
    s->failed = 1;
    return 0;
  }
  if (width == 1 || width == 2) {
    x64_put_rex_opt(s, is_signed, dst, 0, 0);
    x64_put(s, width == 1 ? (is_signed ? 0xbe0f : 0xb60f)
                          : (is_signed ? 0xbf0f : 0xb70f), 2);
  } else if (width == 4) {
    if (is_signed) {
      x64_put_rex_opt(s, 1, dst, 0, 0);
      x64_put(s, 0x63, 1);
    } else {
      x64_put_rex_opt(s, 0, dst, 0, 0);
      x64_put(s, 0x8b, 1);
    }
  } else {
    x64_put_rex_opt(s, 1, dst, 0, 0);
    x64_put(s, 0x8b, 1);
  }
  x64_put(s, 0x05u | ((dst & 7u) << 3), 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}

static inline unsigned x64_store_rip(X64Stream *s, unsigned src, int width) {
  if (src >= 16 || (width != 1 && width != 2 && width != 4 && width != 8)) {
    s->failed = 1;
    return 0;
  }
  if (width == 2) x64_put(s, 0x66, 1);
  if (width == 1 && (src & 7u) >= 4u)
  x64_put(s, x64_rex_w(0, src, 0, 0), 1);
  else
  x64_put_rex_opt(s, width == 8, src, 0, 0);
  x64_put(s, width == 1 ? 0x88 : 0x89, 1);
  x64_put(s, 0x05u | ((src & 7u) << 3), 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}

static inline unsigned x64_cmp_rip_reg(X64Stream *s, int width, int mem_lhs, unsigned reg) {
  if (reg >= 16 || (width != 1 && width != 2 && width != 4 && width != 8)) {
    s->failed = 1;
    return 0;
  }
  if (width == 1) {
    if (reg >= 4) x64_put(s, x64_rex_w(0, reg, 0, 0), 1);
    x64_put(s, mem_lhs ? 0x38u : 0x3au, 1);
  } else {
    if (width == 2) x64_put(s, 0x66, 1);
    x64_put_rex_opt(s, width == 8, reg, 0, 0);
    x64_put(s, mem_lhs ? 0x39u : 0x3bu, 1);
  }
  x64_put(s, 0x05u | ((reg & 7u) << 3), 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}

static inline unsigned x64_mem_alu_rip(X64Stream *s, unsigned opcode, int wide, unsigned reg) {
  if (reg >= 16) {
    s->failed = 1;
    return 0;
  }
  x64_put_rex_opt(s, wide, reg, 0, 0);
  x64_put(s, (uint8_t)opcode, 1);
  x64_put(s, 0x05u | ((reg & 7u) << 3), 1);
  unsigned site = s->len;
  x64_put(s, 0, 4);
  return site;
}

/* BMI2 RORX dst, src, imm8 (VEX.LZ.F2.0F3A.W{0,1} F0 /r ib). */
static inline void x64_rorx_imm(X64Stream *s, unsigned dst, unsigned src,
                                unsigned bits, unsigned count) {
  if (dst >= 16 || src >= 16 || (bits != 32 && bits != 64) || !count || count >= bits) {
    s->failed = 1;
    return;
  }
  uint8_t b1 = (uint8_t)(((dst < 8u) ? 0x80u : 0u) | 0x40u | ((src < 8u)
      ? 0x20u : 0u) | 0x03u);
  uint8_t b2 = (uint8_t)(((bits == 64u) ? 0x80u : 0u) | 0x78u | 0x03u);
  x64_put(s, 0xc4, 1);
  x64_put(s, b1, 1);
  x64_put(s, b2, 1);
  x64_put(s, 0xf0, 1);
  x64_put(s, x64_modrm(dst, src), 1);
  x64_put(s, (uint8_t)count, 1);
}

/* BMI2 SHLX/SARX/SHRX dst, lhs, rhs (VEX.LZ.{66,F3,F2}.0F38.W{0,1} F7 /r). */
static inline void x64_shift_bmi2(X64Stream *s, AirOp op, unsigned dst,
                                  unsigned lhs, unsigned rhs, int wide) {
  if (dst >= 16 || lhs >= 16 || rhs >= 16) {
    s->failed = 1;
    return;
  }
  unsigned pp = op == AIR_SHL ? 1u : op == AIR_SAR ? 2u : 3u;
  uint8_t b1 = (uint8_t)(((dst < 8u) ? 0x80u : 0u) | 0x40u | ((lhs < 8u)
      ? 0x20u : 0u) | 0x02u);
  uint8_t b2 = (uint8_t)(((wide ? 1u : 0u) << 7) | (((~rhs) & 0xfu) << 3) | pp);
  x64_put(s, 0xc4, 1);
  x64_put(s, b1, 1);
  x64_put(s, b2, 1);
  x64_put(s, 0xf7, 1);
  x64_put(s, x64_modrm(dst, lhs), 1);
}

static inline int x64_val_phys_zext(const AirFunction *f, const uint8_t *var_zext,
                                    unsigned id, int w) {
  if (x64_val_already_zext(f, id, w)) return 1;
  id = x64_peel_ext_copies(f, id);
  if (id >= f->nv || (w != 1 && w != 2 && w != 4)) return 0;
  const AirValue *p = &f->v[id];
  if (p->op == AIR_VGET && var_zext && p->imm < f->nvars &&
      var_zext[p->imm] > 0 && var_zext[p->imm] <= (uint8_t)w)
  return 1;
  return 0;
}

static inline int x64_val_phys_sext(const AirFunction *f, const uint8_t *var_sext,
                                    unsigned id, int w) {
  if (x64_val_already_sext(f, id, w)) return 1;
  id = x64_peel_ext_copies(f, id);
  if (id >= f->nv || (w != 1 && w != 2 && w != 4)) return 0;
  const AirValue *p = &f->v[id];
  if (p->op == AIR_VGET && var_sext && p->imm < f->nvars &&
      var_sext[p->imm] > 0 && var_sext[p->imm] <= (uint8_t)w)
  return 1;
  return 0;
}

static inline int x64_val_already_zext_var(const AirFunction *f, const uint8_t *var_zext,
                                           unsigned id, int w) {
  if (x64_val_already_zext(f, id, w)) return 1;
  id = x64_peel_ext_copies(f, id);
  if (id >= f->nv || (w != 1 && w != 2 && w != 4)) return 0;
  const AirValue *p = &f->v[id];
  if (p->op == AIR_VGET && var_zext && p->imm < f->nvars &&
      var_zext[p->imm] > 0 && var_zext[p->imm] <= (uint8_t)w)
  return 1;
  if ((p->type == AIR_U8 || p->type == AIR_U16 || p->type == AIR_U32) &&
      air_int_width(p->type) <= (unsigned)w * 8u)
  return 1;
  return 0;
}

static inline int x64_val_already_sext_var(const AirFunction *f, const uint8_t *var_sext,
                                           unsigned id, int w) {
  if (x64_val_already_sext(f, id, w)) return 1;
  id = x64_peel_ext_copies(f, id);
  if (id >= f->nv || (w != 1 && w != 2 && w != 4)) return 0;
  const AirValue *p = &f->v[id];
  if (p->op == AIR_VGET && var_sext && p->imm < f->nvars &&
      var_sext[p->imm] > 0 && var_sext[p->imm] <= (uint8_t)w)
  return 1;
  if ((p->type == AIR_I8 || p->type == AIR_I16 || p->type == AIR_I32) &&
      air_int_width(p->type) <= (unsigned)w * 8u)
  return 1;
  return 0;
}

static inline AirCc x64_swap_air_cc(AirCc cc) {
  switch (cc) {
    case AIR_CC_ULT : return AIR_CC_UGT;
    case AIR_CC_ULE : return AIR_CC_UGE;
    case AIR_CC_UGT : return AIR_CC_ULT;
    case AIR_CC_UGE : return AIR_CC_ULE;
    case AIR_CC_SLT : return AIR_CC_SGT;
    case AIR_CC_SLE : return AIR_CC_SGE;
    case AIR_CC_SGT : return AIR_CC_SLT;
    case AIR_CC_SGE : return AIR_CC_SLE;
    default : return cc;
  }
}

static inline AirCc x64_signed_to_unsigned_cc(AirCc cc) {
  switch (cc) {
    case AIR_CC_SLT : return AIR_CC_ULT;
    case AIR_CC_SLE : return AIR_CC_ULE;
    case AIR_CC_SGT : return AIR_CC_UGT;
    case AIR_CC_SGE : return AIR_CC_UGE;
    default : return cc;
  }
}

static AirCc x64_cmp_value_ex(X64Stream *s, const AirFunction *f,
                              const AirAllocation *a, const X64Layout *L,
                              const uint8_t *var_zext, const AirValue *cmp,
                              int *narrowed_out) {
  AirCc cc = (AirCc)cmp->aux;
  if (narrowed_out) *narrowed_out = 0;
  int wide = air_int_width(f->v[cmp->a].type) != 32;
  const AirValue *lhs_v = &f->v[cmp->a];
  const AirValue *rhs_v = &f->v[cmp->b];
  if (wide) {
    /* Narrow 64-bit compares between a proven zero-extended u32 value and an
     * unsigned 32-bit constant in [2^31, 2^32-1] to a 32-bit CMP imm32.
     * Both operands lie in [0, UINT32_MAX] (sign bit 63 == 0), so signed and
     * unsigned 64-bit comparisons agree with unsigned 32-bit CMP (avoiding a
     * scratch constant load, e.g. CPython Py_INCREF `rc >= 0xc0000000u`). */
    if (rhs_v->op == AIR_IMM && rhs_v->symbol_kind == AIR_SYMBOL_NONE &&
        rhs_v->imm <= UINT32_MAX &&
        ((int64_t)rhs_v->imm < INT32_MIN || (int64_t)rhs_v->imm > INT32_MAX) &&
        x64_val_already_zext_var(f, var_zext, cmp->a, 4)) {
      unsigned lhs = x64_read_gpr(s, f, a, L, cmp->a, L->tmp0);
      if (cc == AIR_CC_SLT || cc == AIR_CC_SLE ||
          cc == AIR_CC_SGT || cc == AIR_CC_SGE)
      cc = x64_signed_to_unsigned_cc(cc);
      x64_alu_imm_width(s, 7 /* cmp */, lhs, (int32_t)(uint32_t)rhs_v->imm, 0);
      if (narrowed_out) *narrowed_out = 1;
      return cc;
    }
    if (lhs_v->op == AIR_IMM && lhs_v->symbol_kind == AIR_SYMBOL_NONE &&
        lhs_v->imm <= UINT32_MAX &&
        ((int64_t)lhs_v->imm < INT32_MIN || (int64_t)lhs_v->imm > INT32_MAX) &&
        x64_val_already_zext_var(f, var_zext, cmp->b, 4)) {
      unsigned rhs = x64_read_gpr(s, f, a, L, cmp->b, L->tmp0);
      cc = x64_swap_air_cc(cc);
      if (cc == AIR_CC_SLT || cc == AIR_CC_SLE ||
          cc == AIR_CC_SGT || cc == AIR_CC_SGE)
      cc = x64_signed_to_unsigned_cc(cc);
      x64_alu_imm_width(s, 7 /* cmp */, rhs, (int32_t)(uint32_t)lhs_v->imm, 0);
      if (narrowed_out) *narrowed_out = 1;
      return cc;
    }
  }
  if (!L->leaf_noframe) {
    int lr = -1, lsp = -1, rr = -1, rsp = -1;
    x64_selected_home(s, a, L, cmp->a, 0, &lr, &lsp);
    x64_selected_home(s, a, L, cmp->b, 0, &rr, &rsp);
    if (lr < 0 && lsp >= 0 && lhs_v->op != AIR_IMM) {
      if (rhs_v->op == AIR_IMM && rhs_v->symbol_kind == AIR_SYMBOL_NONE) {
        int64_t iv = wide
            ? (int64_t)rhs_v->imm : (int64_t)(int32_t)(uint32_t)rhs_v->imm;
        if (!wide || (iv >= INT32_MIN && iv <= INT32_MAX)) {
          x64_cmp_mem_imm(s, 5, -1, 0, x64_spill_disp(L, lsp), wide ? 8 : 4, (uint64_t)iv);
          return cc;
        }
      } else if (rr >= 0) {
        x64_cmp_mem_reg(s, wide ? 8 : 4, 1, (unsigned)rr, 5, -1, 0, x64_spill_disp(L, lsp));
        return cc;
      }
    } else if (rr < 0 && rsp >= 0 && rhs_v->op != AIR_IMM && lr >= 0) {
      x64_cmp_mem_reg(s, wide ? 8 : 4, 0, (unsigned)lr, 5, -1, 0, x64_spill_disp(L, rsp));
      return cc;
    }
  }
  x64_cmp_value(s, f, a, L, cmp);
  return cc;
}

static inline int x64_has_seg_move_at(const AirFunction *f,
                                      const AirAllocation *a, unsigned pos) {
  return a->nmoves && pos < f->nv && a->move_off[pos] != a->move_off[pos + 1];
}

/* A dword destination also clears the upper half. Require an adjacent
 * sole consumer in the same home: last[] alone cannot exclude an earlier
 * full-width use. Keep the allocator's definitions and reads intact. */
static inline int x64_adjacent_zext32(const AirFunction *f, const AirAllocation *a,
                                      const X64Layout *L, const AirBlock *b, unsigned i,
                                      unsigned *z_out) {
  unsigned j = i + 1;
  while (j < b->end && !a->last[j]) ++j;
  if (j >= b->end || a->last[i] != j + 1 || a->reg[i] < 0 ||
      a->reg[i] != a->reg[j] || !a->last[j]) return 0;
  const AirValue *z = f->v + j;
  if (z->op != AIR_ZEXT || z->a != i || z->aux != 4 ||
      air_int_width(z->type) != 64 || air_int_width(f->v[i].type) != 64 ||
      x64_has_seg_move_at(f, a, j)) return 0;
  /* The selected SSA object can also feed an edge or another view. */
  const X64RaBinding *ra = L->holes ? L->holes->residency : NULL;
  if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i, j))) return 0;
  if (z_out) *z_out = j;
  return 1;
}

static inline int x64_is_zero_emit_node(const AirFunction *f,
                                        const AirAllocation *a, unsigned u) {
  if (!a->last[u]) return 1;
  AirOp op = f->v[u].op;
  if (op == AIR_NOP || op == AIR_IMM) return 1;
  int sp = a->spill[u];
  return sp == AIR_FRAME_FOLDED || sp == X64_REMAT ||
  sp == X64_DISP_ADDRESS || sp == X64_SCALED_ADDRESS ||
  sp == X64_INDEX_ADDRESS || sp == X64_STRUCT_ADDRESS;
}

/* Absorb an unaligned, full-width RHS load into the very next lane or FMA op.
 * Its only possible use is that operand. Both the base and register operand(s)
 * are already in registers and no segment move may intervene. SSE2 memory ALU
 * needs alignment, so this is restricted to AVX2 (32B) and AVX-512F (64B). */
static inline int x64_vec_mem_rhs_mode(const AirFunction *f, const AirAllocation *a,
                                       const X64Layout *L, const AirBlock *b, unsigned i);
static inline int x64_vec_mem_rhs(const AirFunction *f, const AirAllocation *a,
                                  const AirBlock *b, unsigned i) {
  return x64_vec_mem_rhs_mode(f, a, NULL, b, i);
}

static inline int x64_fold_load_address(const AirFunction *f, const AirAllocation *a,
                                        const X64Layout *L, unsigned ld, unsigned use_pos,
                                        X64MemOpnd *mo);
static inline int x64_optional_reg(const X64Layout *l,const AirAllocation *a,unsigned ref,unsigned use);

/* True iff op j between a folded load and its consumer cannot write memory,
 * trap, or clobber flags/registers outside its own dst (and rcx for var shift). */
static inline int x64_mem_fold_pure_op(AirOp op) {
  switch (op) {
    case AIR_VGET : case AIR_COPY : case AIR_ZEXT : case AIR_SEXT :
    case AIR_ADD : case AIR_SUB : case AIR_AND : case AIR_OR : case AIR_XOR :
    case AIR_SHL : case AIR_SHR : case AIR_SAR : case AIR_MUL :
    case AIR_NEG : case AIR_BNOT :
    case AIR_FRAME_ADDR : case AIR_DATA_ADDR : case AIR_SHORT_ADDR : case AIR_LADDR :
    return 1;
    default :
    return 0;
  }
}

static inline int x64_val_refs_id(const AirValue *v, unsigned id) {
  switch (v->op) {
    case AIR_NOP : case AIR_IMM : case AIR_ARG : case AIR_VGET :
    case AIR_FRAME_ADDR : case AIR_DATA_ADDR : case AIR_SHORT_ADDR :
    case AIR_LADDR : case AIR_PIN_ADDR : case AIR_PIN_GET :
    case AIR_STACK_SAVE : case AIR_X64_PAUSE : case AIR_RAW_ASM :
    return 0;
    case AIR_COPY : case AIR_ZEXT : case AIR_SEXT : case AIR_ZERO :
    case AIR_NEG : case AIR_BNOT : case AIR_VSET : case AIR_PIN_SET :
    case AIR_LOAD : case AIR_SEG_LOAD : case AIR_V128_LOAD :
    case AIR_I2F : case AIR_U2F : case AIR_F2I : case AIR_F2U :
    case AIR_FCONVERT : case AIR_FSQRT : case AIR_FNEG : case AIR_FABS :
    case AIR_STRLEN : case AIR_STACK_ALLOC : case AIR_STACK_RESTORE :
    case AIR_POPCNT :
    case AIR_PREFETCH :
    case AIR_X64_ROR_IMM : case AIR_X64_CTZ : case AIR_X64_TZCNT :
    case AIR_X64_BSR32 : case AIR_X64_BSR64 : case AIR_X64_BMI :
    return v->a == id;
    case AIR_SELECT : case AIR_MEMCPY_SMALL : case AIR_MEMSET_SMALL :
    case AIR_MEMCMP_SMALL : case AIR_MEMCHR : case AIR_ATOMIC_CAS :
    case AIR_BYTE_XLAT : case AIR_CUSE : case AIR_BLIT_KEY8 :
    case AIR_V256_FMADD_RR :
    return v->a == id || v->b == id || v->c == id;
    default :
    return v->a == id || v->b == id;
  }
}

static inline int x64_val_or_plan_refs_id(const AirFunction *f, const X64Layout *L,
                                          unsigned j, unsigned id) {
  const AirValue *u = &f->v[j];
  if (x64_val_refs_id(u, id)) return 1;
  if (u->op == AIR_CALL) {
    const AirCall *c = &f->calls[u->aux];
    if (!c->is_short && u->a == id) return 1;
    if (c->has_vargc_val && c->vargc_val == id) return 1;
    for (unsigned q = 0; q < c->nargs; q++)
    if (f->call_args[c->arg_start + q].val == id) return 1;
  }
  const X64AddrPlan *ap0 = x64_addr_plan_at(L, j, 0);
  if (ap0 && (ap0->base == id || ap0->index == id)) return 1;
  if (u->op == AIR_MEMCPY_SMALL) {
    const X64AddrPlan *ap1 = x64_addr_plan_at(L, j, 1);
    if (ap1 && (ap1->base == id || ap1->index == id)) return 1;
  }
  return 0;
}

/* Check whether scalar integer LOAD/STORE or small MEMCPY_SMALL `u_idx`
 * directly addresses an AIR_DATA_ADDR (with optional displacement from
 * X64AddrPlan, no index) that is rematerialized or has `u_idx` as its sole
 * local use in block `b`. */
static inline int x64_rip_data_is_direct(const AirFunction *f, const AirAllocation *a,
                                         const X64Layout *L, const AirBlock *b,
                                         unsigned u_idx, unsigned *da_out,
                                         int *data_idx_out, int64_t *extra_out) {
  if (u_idx < b->start || u_idx >= b->end) return 0;
  const AirValue *u = &f->v[u_idx];
  unsigned da = UINT32_MAX;
  int32_t disp = 0;
  if (u->op == AIR_MEMCPY_SMALL) {
    if (u->imm != 1 && u->imm != 2 && u->imm != 4 && u->imm != 8) return 0;
    const X64AddrPlan *ap1 = x64_addr_plan_at(L, u_idx, 1);
    if (ap1) {
      if (ap1->is_lea || ap1->index != X64_ADDR_NONE || ap1->base >= f->nv) return 0;
      da = ap1->base;
      disp = ap1->disp;
    } else {
      if (u->b >= f->nv) return 0;
      da = u->b;
    }
    if (u->a == da) return 0;
    const X64AddrPlan *ap0 = x64_addr_plan_at(L, u_idx, 0);
    if (ap0 && (ap0->base == da || ap0->index == da)) return 0;
  } else if (u->op == AIR_LOAD || u->op == AIR_STORE) {
    if ((unsigned)u->aux & 32u) return 0; /* scalar integer only */
    int w = (int)((unsigned)u->aux & 15u);
    if (w != 1 && w != 2 && w != 4 && w != 8) return 0;
    const X64AddrPlan *ap = x64_addr_plan_at(L, u_idx, 0);
    if (ap) {
      if (ap->is_lea || ap->index != X64_ADDR_NONE || ap->base >= f->nv) return 0;
      da = ap->base;
      disp = ap->disp;
    } else {
      if (u->a >= f->nv) return 0;
      da = u->a;
    }
    if (u->op == AIR_STORE && (u->b == da || f->v[u->b].op == AIR_IMM)) return 0;
  } else {
    return 0;
  }
  const AirValue *dv = &f->v[da];
  if (dv->op != AIR_DATA_ADDR) return 0;
  int64_t base_imm = (int64_t)dv->imm;
  if ((disp > 0 && base_imm > INT64_MAX - disp) ||
      (disp < 0 && base_imm < INT64_MIN - disp))
  return 0;
  if (a->spill[da] != X64_REMAT) {
    if (da < b->start || da >= u_idx || a->last[da] != u_idx + 1u) return 0;
    if (air_exit_has_value(b->exit) && b->result == da) return 0;
    if (x64_has_seg_move_at(f, a, u_idx)) return 0;
    const X64RaBinding *ra = (L->holes
        && L->holes->residency) ? L->holes->residency : NULL;
    if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, da, u_idx)))
    return 0;
    for (unsigned j = da + 1u; j < u_idx; j++) {
      if (x64_has_seg_move_at(f, a, j)) return 0;
      if ((a->last[j] || air_has_side_effect(f->v[j].op)) &&
          x64_val_or_plan_refs_id(f, L, j, da))
      return 0;
    }
  }
  if (da_out) *da_out = da;
  if (data_idx_out) *data_idx_out = dv->aux;
  if (extra_out) *extra_out = base_imm +(int64_t)disp;
  return 1;
}

/* Check whether an integer AIR_VGET at `vg` reads directly from an 8-byte
 * stack AirVar home `[rbp + vdisp]`. */
static inline int x64_vget_stack_disp(const AirFunction *f, const AirAllocation *a,
                                      const X64Layout *L, unsigned vg,
                                      int32_t *disp_out) {
  if (L->leaf_noframe || vg >= f->nv || !a->last[vg]) return 0;
  const AirValue *m = &f->v[vg];
  if (m->op != AIR_VGET) return 0;
  if (L->reload_from && L->reload_from[vg]) return 0;
  const X64RaBinding *ra = (L->holes
                            && L->holes->residency)
      ? L->holes->residency : NULL;
  if (ra && ra->skip && ra->skip[vg]) return 0;
  if (air_is_xmm_type(m->type) || m->type == AIR_SVEC || air_int_width(m->type) != 64u)
  return 0;
  unsigned vid = (unsigned)m->imm;
  if (vid >= f->nvars || air_is_xmm_type(f->vars[vid].type) ||
      f->vars[vid].type == AIR_SVEC || air_int_width(f->vars[vid].type) != 64u)
  return 0;
  int vr = -1, vsp = -1;
  x64_var_home(a, L, vg, vid, &vr, &vsp);
  if (vr >= 0 || vsp < 0) return 0;
  if (disp_out) *disp_out = x64_var_disp(L, vsp);
  return 1;
}

/* Resolve a folded load's address, allowing base/index registers that died at
 * `ld` when the caller proves no intervening instruction or exit transfer
 * overwrites them before `use_pos`. */
static inline int x64_fold_load_address_ex2(const AirFunction *f, const AirAllocation *a,
                                            const X64Layout *L, const AirBlock *b,
                                            unsigned ld, unsigned use_pos, int allow_rip,
                                            X64MemOpnd *mo, int *died_out) {
  const AirValue *m = &f->v[ld];
  if (m->op == AIR_VGET) {
    int32_t vdisp = 0;
    if (!x64_vget_stack_disp(f, a, L, ld, &vdisp)) return 0;
    mo->load_id = ld;
    mo->base_reg = 5; /* rbp */
    mo->index_reg = -1;
    mo->scale = 0;
    mo->disp = vdisp;
    mo->is_rip = 0;
    mo->rip_data_idx = 0;
    mo->rip_extra = 0;
    if (died_out) *died_out = 0;
    return 1;
  }
  if (allow_rip && b) {
    int rdata = 0;
    int64_t rextra = 0;
    if (x64_rip_data_is_direct(f, a, L, b, ld, NULL, &rdata, &rextra)) {
      mo->load_id = ld;
      mo->base_reg = 16;
      mo->index_reg = -1;
      mo->scale = 0;
      mo->disp = 0;
      mo->is_rip = 1;
      mo->rip_data_idx = rdata;
      mo->rip_extra = rextra;
      if (died_out) *died_out = 0;
      return 1;
    }
  }
  unsigned base_reg = 0;
  int index_reg = -1;
  unsigned scale = 0;
  int32_t disp = 0;
  int died = 0;
  const X64AddrPlan *ap = x64_addr_plan_at(L, ld, 0);
  if (ap && !ap->is_lea) {
    if (ap->base == X64_ADDR_FRAME_BASE) {
      int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap->disp;
      if (fd < INT32_MIN || fd > INT32_MAX) return 0;
      base_reg = 5;
      disp = (int32_t)fd;
    } else if (ap->base < f->nv) {
      int r0 = x64_optional_reg(L, a, ap->base, ld);
      if (r0 < 0) return 0;
      int r0e = x64_optional_reg(L, a, ap->base, use_pos);
      if (r0e >= 0 && r0e != r0) return 0;
      if (r0e < 0) died = 1;
      base_reg = (unsigned)r0;
      disp = ap->disp;
    } else {
      return 0;
    }
    if (ap->index != X64_ADDR_NONE) {
      if (ap->index >= f->nv) return 0;
      int r1 = x64_optional_reg(L, a, ap->index, ld);
      if (r1 < 0 || r1 == 4) return 0;
      int r1e = x64_optional_reg(L, a, ap->index, use_pos);
      if (r1e >= 0 && r1e != r1) return 0;
      if (r1e < 0) died = 1;
      index_reg = r1;
      scale = ap->scale;
    }
  } else if (m->a < f->nv && a->spill[m->a] == AIR_FRAME_FOLDED &&
             f->v[m->a].op == AIR_FRAME_ADDR) {
    int64_t fd = (int64_t)L->frame_base_disp +(int64_t)f->v[m->a].imm;
    if (fd < INT32_MIN || fd > INT32_MAX) return 0;
    base_reg = 5;
    disp = (int32_t)fd;
  } else if (a->spill[m->a] == X64_DISP_ADDRESS) {
    unsigned base_id = 0;
    if (!x64_displaced_address(f, m->a, &base_id, &disp)) return 0;
    int r0 = x64_optional_reg(L, a, base_id, ld);
    if (r0 < 0) return 0;
    int r0e = x64_optional_reg(L, a, base_id, use_pos);
    if (r0e >= 0 && r0e != r0) return 0;
    if (r0e < 0) died = 1;
    base_reg = (unsigned)r0;
  } else {
    int r0 = x64_optional_reg(L, a, m->a, ld);
    if (r0 < 0) return 0;
    int r0e = x64_optional_reg(L, a, m->a, use_pos);
    if (r0e >= 0 && r0e != r0) return 0;
    if (r0e < 0) died = 1;
    base_reg = (unsigned)r0;
    disp = 0;
  }
  if (base_reg == L->tmp0 || base_reg == L->tmp1 || base_reg == L->tmp2) return 0;
  if (index_reg >= 0 && ((unsigned)index_reg == L->tmp0 ||
      (unsigned)index_reg == L->tmp1 || (unsigned)index_reg == L->tmp2))
  return 0;
  mo->load_id = ld;
  mo->base_reg = base_reg;
  mo->index_reg = index_reg;
  mo->scale = scale;
  mo->disp = disp;
  mo->is_rip = 0;
  mo->rip_data_idx = 0;
  mo->rip_extra = 0;
  if (died_out) *died_out = died;
  return 1;
}

static inline int x64_fold_load_address_ex(const AirFunction *f, const AirAllocation *a,
                                           const X64Layout *L, unsigned ld, unsigned use_pos,
                                           X64MemOpnd *mo, int *died_out) {
  return x64_fold_load_address_ex2(f, a, L, NULL, ld, use_pos, 0, mo, died_out);
}

/* Verify that `ld` (plus optional single-use wrap `ext_id`) has `stop_pos`
 * (emitted at `use_pos`) as its sole use, and every intervening instruction in
 * `(ld, stop_pos)` is pure, non-faulting, and preserves mo's address registers. */
static inline int x64_mem_fold_verify_span(const AirFunction *f,
                                           const AirAllocation *a,
                                           const X64Layout *L,
                                           const AirBlock *b, unsigned blk_idx,
                                           unsigned ld, unsigned ext_id,
                                           unsigned stop_pos, unsigned use_pos,
                                           const X64MemOpnd *mo, int addr_died) {
  if (ld < b->start || ld >= stop_pos || stop_pos > use_pos ||
      use_pos > b->end || use_pos - ld > 12u)
  return 0;
  const X64RaBinding *ra = (L->holes
                            && L->holes->residency)
      ? L->holes->residency : NULL;
  if (ra) {
    if (!ra->sole_local_read) return 0;
    if (ext_id != UINT32_MAX) {
      if (!ra->sole_local_read(ra->ctx, ld, ext_id) ||
          !ra->sole_local_read(ra->ctx, ext_id, use_pos))
      return 0;
    } else {
      if (!ra->sole_local_read(ra->ctx, ld, use_pos)) return 0;
    }
  }
  if (ext_id != UINT32_MAX) {
    if (ext_id <= ld || ext_id >= stop_pos) return 0;
    if (a->last[ld] != ext_id + 1u) return 0;
    if (a->last[ext_id] != stop_pos + 1u &&
        !(use_pos == b->end && a->last[ext_id] == b->end + 1u))
    return 0;
  } else {
    if (a->last[ld] != stop_pos + 1u &&
        !(use_pos == b->end && a->last[ld] == b->end + 1u))
    return 0;
  }
  if (use_pos < b->end && air_exit_has_value(b->exit) &&
      (b->result == ld || b->result == ext_id))
  return 0;
  if (x64_has_seg_move_at(f, a, stop_pos)) return 0;
  if (use_pos == b->end) {
    if (x64_has_seg_move_at(f, a, b->end)) return 0;
    if (addr_died) {
      if (ra && ra->index && ra->index[blk_idx]) return 0;
    }
  }
  for (unsigned j = ld + 1u; j < use_pos; j++) {
    if (x64_has_seg_move_at(f, a, j)) return 0;
    if (j == ext_id) continue;
    if (stop_pos < use_pos && j == stop_pos) continue;
    const AirValue *u = &f->v[j];
    if (a->last[j] || air_has_side_effect(u->op)) {
      if (x64_val_or_plan_refs_id(f, L, j, ld)) return 0;
      if (ext_id != UINT32_MAX && j > ext_id && x64_val_or_plan_refs_id(f, L, j, ext_id)) return 0;
      if (stop_pos < use_pos && j > stop_pos && x64_val_or_plan_refs_id(f, L, j, stop_pos)) return 0;
    }
    if (u->op == AIR_STORE || u->op == AIR_V128_STORE || u->op == AIR_CALL ||
        u->op == AIR_RAW_ASM || u->op == AIR_MEMCPY_SMALL || u->op == AIR_MEMSET_SMALL ||
        u->op == AIR_ATOMIC_RMW || u->op == AIR_ATOMIC_CAS || u->op == AIR_X64_V128_MOVNTDQ)
    return 0;
    if (f->v[ld].op == AIR_VGET && u->op == AIR_VSET && u->imm == f->v[ld].imm)
    return 0;
    if ((ra && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    if (!x64_mem_fold_pure_op(u->op)) return 0;
    if (a->reg[j] == (int)mo->base_reg ||
        (mo->index_reg >= 0 && a->reg[j] == mo->index_reg))
    return 0;
    if (ra && ra->loc_at) {
      int rj = -1, spj = -1;
      if (ra->loc_at(ra->ctx, j, j, 1, &rj, &spj) > 0 &&
          (rj == (int)mo->base_reg || (mo->index_reg >= 0 && rj == mo->index_reg)))
      return 0;
    }
    if ((u->op == AIR_SHL || u->op == AIR_SHR || u->op == AIR_SAR) &&
        f->v[u->b].op != AIR_IMM &&
        (mo->base_reg == 1u || mo->index_reg == 1))
    return 0;
  }
  return 1;
}

/* Peel at most one single-use ZEXT/SEXT/COPY around an integer AIR_LOAD (or
 * stack-home 64-bit AIR_VGET), returning effective byte width (<= load width)
 * and signedness. */
static inline int x64_peel_mem_load(const AirFunction *f, const AirAllocation *a,
                                    const X64Layout *L, const AirBlock *b, unsigned opnd,
                                    unsigned *ld_out, unsigned *ext_out,
                                    int *width_out, int *signed_out) {
  if (opnd < b->start || opnd >= b->end) return 0;
  unsigned ext_id = UINT32_MAX;
  unsigned ld = opnd;
  const AirValue *ov = &f->v[opnd];
  if (ov->op == AIR_ZEXT || ov->op == AIR_SEXT || ov->op == AIR_COPY) {
    if (ov->a < b->start || ov->a >= opnd) return 0;
    ext_id = opnd;
    ld = ov->a;
  }
  const AirValue *m = &f->v[ld];
  unsigned lw = 0;
  int is_s = 0;
  if (m->op == AIR_LOAD) {
    if (!a->last[ld]) return 0;
    unsigned mw = air_int_width(m->type);
    if (mw != 64 && mw != 32) return 0;
    if (air_mem_is_volatile(m) || air_mem_has_unknown_mode(m) || ((unsigned)m->aux & 32u))
    return 0;
    lw = (unsigned)m->aux & 15u;
    if (lw != 1 && lw != 2 && lw != 4 && lw != 8) return 0;
    is_s = ((unsigned)m->aux & 16u) != 0;
  } else if (m->op == AIR_VGET && x64_vget_stack_disp(f, a, L, ld, NULL)) {
    unsigned mw = air_int_width(m->type);
    if (mw != 32 && mw != 64) return 0;
    lw = mw / 8u;
    is_s = air_int_signed(m->type);
  } else {
    return 0;
  }
  if (ext_id != UINT32_MAX) {
    if (ov->op == AIR_ZEXT) {
      unsigned ew = (unsigned)ov->aux;
      if (ew != 1 && ew != 2 && ew != 4) return 0;
      if (ew <= lw) {
        lw = ew;
        is_s = 0;
      }
      else if (is_s) return 0; /* ZEXT of wider signed load changes upper bits */
    } else if (ov->op == AIR_SEXT) {
      unsigned ew = (unsigned)ov->aux;
      if (ew != 1 && ew != 2 && ew != 4) return 0;
      if (ew <= lw) {
        lw = ew;
        is_s = 1;
      }
      /* SEXT wider than unsigned load keeps non-negative value; wider than signed keeps signed. */
    }
  }
  *ld_out = ld;
  *ext_out = ext_id;
  *width_out = (int)lw;
  *signed_out = is_s;
  return 1;
}

/* Try folding a single-use integer AIR_LOAD (optionally wrapped in ZEXT/SEXT/COPY)
 * into an x86-64 memory-operand CMP (reg or imm, widths 1/2/4/8) or ALU op
 * (ADD/SUB/AND/OR/XOR, 64-bit). Preserves exact fault point, memory order,
 * load width (never widens), and flags. */
static inline int x64_try_fold_mem_alu_ex(const AirFunction *f,
                                          const AirAllocation *a,
                                          const X64Layout *L, const AirBlock *b,
                                          unsigned blk_idx, unsigned i, int fused_cmp,
                                          const uint8_t *var_zext,
                                          const uint8_t *var_sext,
                                          X64MemOpnd *mo) {
  if (!(f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT)))
  return 0;
  if (i <= b->start || i >= b->end || !a->last[i]) return 0;
  const AirValue *v = &f->v[i];
  if ((v->op == AIR_ADD || v->op == AIR_SUB) && x64_addr_plan_at(L, i, 0))
  return 0;
  if (v->op != AIR_ICMP && v->op != AIR_ADD && v->op != AIR_SUB &&
      v->op != AIR_AND && v->op != AIR_OR && v->op != AIR_XOR)
  return 0;
  if (v->a == v->b) return 0;

  unsigned use_pos = ((int)i == fused_cmp) ? b->end : i;
  unsigned cand_opnd[2], other_opnd[2];
  int cand_mem_lhs[2], ncand = 0;
  if (v->op == AIR_SUB) {
    cand_opnd[0] = v->b;
    other_opnd[0] = v->a;
    cand_mem_lhs[0] = 0;
    ncand = 1;
  } else if (v->op == AIR_ICMP) {
    /* Prefer folding the closer operand first (typically v->b or v->a). */
    if (v->b > v->a) {
      cand_opnd[0] = v->b;
      other_opnd[0] = v->a;
      cand_mem_lhs[0] = 0;
      cand_opnd[1] = v->a;
      other_opnd[1] = v->b;
      cand_mem_lhs[1] = 1;
    } else {
      cand_opnd[0] = v->a;
      other_opnd[0] = v->b;
      cand_mem_lhs[0] = 1;
      cand_opnd[1] = v->b;
      other_opnd[1] = v->a;
      cand_mem_lhs[1] = 0;
    }
    ncand = 2;
  } else {
    if (v->b > v->a) {
      cand_opnd[0] = v->b;
      other_opnd[0] = v->a;
      cand_mem_lhs[0] = 0;
      cand_opnd[1] = v->a;
      other_opnd[1] = v->b;
      cand_mem_lhs[1] = 0;
    } else {
      cand_opnd[0] = v->a;
      other_opnd[0] = v->b;
      cand_mem_lhs[0] = 0;
      cand_opnd[1] = v->b;
      other_opnd[1] = v->a;
      cand_mem_lhs[1] = 0;
    }
    ncand = 2;
  }

  for (int ci = 0; ci < ncand; ci++) {
    unsigned ld = 0, ext_id = UINT32_MAX;
    int lw = 0, is_s = 0;
    if (!x64_peel_mem_load(f, a, L, b, cand_opnd[ci], &ld, &ext_id, &lw, &is_s))
    continue;
    const AirValue *m = &f->v[ld];
    if (m->op == AIR_LOAD && x64_promoted_frame_reg(f, L, m->a) >= 0) continue;
    if (a->spill[ld] == AIR_FRAME_FOLDED || a->spill[ld] == X64_REMAT ||
        a->spill[ld] == X64_MASK_BYTE_FRAME)
    continue;
    if (v->op != AIR_ICMP) {
      unsigned vw = air_int_width(v->type);
      if ((vw != 32 && vw != 64) || ext_id != UINT32_MAX ||
          (unsigned)lw * 8u != vw || air_int_width(m->type) != vw)
      continue;
    }
    unsigned other = other_opnd[ci];
    if (other >= f->nv) continue;
    const AirValue *ov = &f->v[other];
    int is_imm = (ov->op == AIR_IMM);
    if (is_imm) {
      if (v->op != AIR_ICMP || ov->symbol_kind != AIR_SYMBOL_NONE) continue;
    } else {
      unsigned ow = air_int_width(ov->type);
      if (v->op != AIR_ICMP) {
        if (ow != air_int_width(v->type)) continue;
      } else if (ow != 64 && ow != 32) {
        continue;
      }
    }

    int mem_lhs = cand_mem_lhs[ci];
    unsigned cc_ov = 0;
    uint64_t imm_val = 0;
    if (v->op == AIR_ICMP) {
      unsigned cw = air_int_width(f->v[v->a].type);
      if ((cw != 32 && cw != 64) || air_int_width(f->v[v->b].type) != cw)
      continue;
      if ((unsigned)lw * 8u > cw) continue;
      AirCc cc = (AirCc)v->aux;
      if (is_imm) {
        imm_val = ov->imm;
        if (!mem_lhs) {
          cc = x64_swap_air_cc(cc);
          mem_lhs = 1;
        }
        int cc_s = (cc == AIR_CC_SLT || cc == AIR_CC_SLE || cc == AIR_CC_SGT
                    || cc == AIR_CC_SGE);
        int cc_u = (cc == AIR_CC_ULT || cc == AIR_CC_ULE || cc == AIR_CC_UGT
                    || cc == AIR_CC_UGE);
        if ((unsigned)lw * 8u == cw) {
          if (lw == 8 && ((int64_t)imm_val < INT32_MIN || (int64_t)imm_val > INT32_MAX))
          continue;
        } else if (!is_s) {
          uint64_t u_imm = (cw == 32) ? (imm_val & UINT32_MAX) : imm_val;
          uint64_t umax = (UINT64_C(1) << ((unsigned)lw * 8u)) - 1u;
          if (u_imm > umax) continue;
          if (cc_s) cc = x64_signed_to_unsigned_cc(cc);
        } else {
          int64_t s_imm = (cw == 32)
              ? (int64_t)(int32_t)(uint32_t)imm_val : (int64_t)imm_val;
          int64_t smin = -(INT64_C(1) << ((unsigned)lw * 8u - 1u));
          int64_t smax = (INT64_C(1) << ((unsigned)lw * 8u - 1u)) - 1;
          if (cc_u || s_imm < smin || s_imm > smax) continue;
        }
        if (cc != (AirCc)v->aux) cc_ov = (unsigned)cc + 1u;
      } else if ((unsigned)lw * 8u < cw) {
        int cc_s = (cc == AIR_CC_SLT || cc == AIR_CC_SLE || cc == AIR_CC_SGT
                    || cc == AIR_CC_SGE);
        int cc_u = (cc == AIR_CC_ULT || cc == AIR_CC_ULE || cc == AIR_CC_UGT
                    || cc == AIR_CC_UGE);
        if (is_s) {
          if (cc_u || !x64_val_already_sext_var(f, var_sext, other, lw)) continue;
        } else {
          if (!x64_val_already_zext_var(f, var_zext, other, lw)) continue;
          if (cc_s) cc = x64_signed_to_unsigned_cc(cc);
        }
        if (cc != (AirCc)v->aux) cc_ov = (unsigned)cc + 1u;
      }
    }

    X64MemOpnd cand = {0};
    int addr_died = 0;
    if (!x64_fold_load_address_ex2(f, a, L, b, ld, use_pos, !is_imm, &cand, &addr_died))
    continue;
    if (!cand.is_rip && L->tmp2_used && cand.index_reg >= 0 && use_pos < f->nv &&
        a->reg[use_pos] == cand.index_reg)
    continue;
    if (!x64_mem_fold_verify_span(f, a, L, b, blk_idx, ld, ext_id, i, use_pos,
                                  &cand, addr_died))
    continue;
    cand.ext_id = ext_id;
    cand.other_id = is_imm ? UINT32_MAX : other;
    cand.wide = (lw == 8);
    cand.width = lw;
    cand.mem_lhs = mem_lhs;
    cand.is_imm = is_imm;
    cand.imm = imm_val;
    cand.cc_override = cc_ov;
    *mo = cand;
    return 1;
  }
  return 0;
}

typedef struct {
  unsigned ld_id;
  unsigned op_id;
  unsigned st_id;
  unsigned base_reg;
  int index_reg;
  unsigned scale;
  int32_t disp;
  int width;
  int32_t imm;
  uint8_t alu_op; /* x86 0x81/0x83 /ext: 0=add, 1=or, 4=and, 6=xor */
  int sets_zf;
} X64MemRmw;

/* Return 1 if SSA operands `a1` and `a2` are provably identical at `id2`
 * (either identical SSA value IDs, or two AIR_VGETs of the same AirVar with
 * no intervening write/call/asm in block `b`). */
static inline int x64_same_ssa_val(const AirFunction *f, const AirBlock *b,
                                   unsigned a1, unsigned a2, unsigned id2) {
  if (a1 == a2) return 1;
  if (a1 >= f->nv || a2 >= f->nv) return 0;
  const AirValue *v1 = &f->v[a1], *v2 = &f->v[a2];
  if (v1->op == AIR_VGET && v2->op == AIR_VGET && v1->imm == v2->imm) {
    unsigned lo = a1 < a2 ? a1 : a2;
    unsigned hi = id2;
    if (lo < b->start || hi > b->end || lo >= hi) return 0;
    for (unsigned j = lo + 1u; j < hi; j++) {
      const AirValue *u = &f->v[j];
      if ((u->op == AIR_VSET && u->imm == v1->imm) ||
          u->op == AIR_CALL || u->op == AIR_RAW_ASM)
      return 0;
    }
    return 1;
  }
  return 0;
}

/* Verify two memory instructions in block b target the exact same SSA address. */
static inline int x64_same_mem_addr_ssa(const AirFunction *f, const X64Layout *L,
                                        const AirBlock *b,
                                        unsigned id1, unsigned id2) {
  const X64AddrPlan *ap1 = x64_addr_plan_at(L, id1, 0);
  const X64AddrPlan *ap2 = x64_addr_plan_at(L, id2, 0);
  if (ap1 && !ap1->is_lea && ap2 && !ap2->is_lea) {
    if (ap1->scale != ap2->scale || ap1->disp != ap2->disp) return 0;
    if (ap1->base != ap2->base && !x64_same_ssa_val(f, b, ap1->base, ap2->base, id2))
    return 0;
    if (ap1->index != ap2->index && !x64_same_ssa_val(f, b, ap1->index, ap2->index, id2))
    return 0;
    return 1;
  }
  if ((ap1 && !ap1->is_lea) || (ap2 && !ap2->is_lea)) return 0;
  const AirValue *v1 = &f->v[id1], *v2 = &f->v[id2];
  if (x64_same_ssa_val(f, b, v1->a, v2->a, id2)) return 1;
  if (v1->a < f->nv && v2->a < f->nv &&
      f->v[v1->a].op == AIR_FRAME_ADDR && f->v[v2->a].op == AIR_FRAME_ADDR &&
      f->v[v1->a].imm == f->v[v2->a].imm)
  return 1;
  return 0;
}

/* Try folding `ld = LOAD [addr]; op = ADD/SUB(ld, imm); st = STORE [addr], op`
 * into a single x86-64 memory RMW (`inc`/`dec`/`add`/`sub [mem]`).
 * Strictly preserves aliasing (only pure non-mem/non-call ops in (ld, st)),
 * single-use invariants, and optional ZF-only flag reuse at block exit. */
static inline int x64_try_fold_mem_rmw(const AirFunction *f, const AirAllocation *a,
                                       const X64Layout *L, const AirBlock *b,
                                       unsigned blk_idx, unsigned ld_id, unsigned op_id,
                                       int fused_cmp, int flags_copy, unsigned fp_branch_cc,
                                       X64MemRmw *out) {
  if (!(f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT)))
  return 0;
  if (ld_id < b->start || op_id <= ld_id || op_id >= b->end) return 0;
  const AirValue *ld = &f->v[ld_id];
  const AirValue *op = &f->v[op_id];
  if (ld->op != AIR_LOAD || air_mem_is_volatile(ld) || air_mem_has_unknown_mode(ld) ||
      ((unsigned)ld->aux & 32u))
  return 0;
  int width = (int)((unsigned)ld->aux & 15u);
  if (width != 4 && width != 8) return 0;
  if (x64_promoted_frame_reg(f, L, ld->a) >= 0) return 0;
  if (a->spill[ld_id] == AIR_FRAME_FOLDED || a->spill[ld_id] == X64_REMAT ||
      a->spill[ld_id] == X64_MASK_BYTE_FRAME)
  return 0;
  if (op->op != AIR_ADD && op->op != AIR_SUB &&
      op->op != AIR_AND && op->op != AIR_OR && op->op != AIR_XOR) return 0;
  if (x64_addr_plan_at(L, op_id, 0)) return 0;
  unsigned opw = air_int_width(op->type);
  if (opw != 32 && opw != 64) return 0;
  if (width == 8 && opw != 64) return 0;

  unsigned imm_id = UINT32_MAX;
  int is_sub = (op->op == AIR_SUB);
  if (op->a == ld_id && op->b < f->nv && f->v[op->b].op == AIR_IMM &&
      f->v[op->b].symbol_kind == AIR_SYMBOL_NONE) {
    imm_id = op->b;
  } else if (!is_sub && op->b == ld_id && op->a < f->nv && f->v[op->a].op == AIR_IMM &&
             f->v[op->a].symbol_kind == AIR_SYMBOL_NONE) {
    imm_id = op->a;
  } else {
    return 0;
  }
  int64_t raw_imm = (width == 4) ? (int64_t)(int32_t)(uint32_t)f->v[imm_id].imm
  : (int64_t)f->v[imm_id].imm;
  uint8_t alu_op = 0;
  int64_t eff_imm = raw_imm;
  if (op->op == AIR_ADD || op->op == AIR_SUB) {
    if (is_sub && raw_imm == INT64_MIN) return 0;
    eff_imm = is_sub ? -raw_imm : raw_imm;
    /* A dword store observes the low 32 bits. In particular subtracting
     * INT32_MIN is the same modulo-32 update as adding INT32_MIN. The qword
     * form must still fit a signed 32-bit immediate without truncation. */
    if (width == 4) eff_imm = (int64_t)(int32_t)(uint32_t)eff_imm;
    if (eff_imm == 0 || eff_imm < INT32_MIN || eff_imm > INT32_MAX) return 0;
    alu_op = 0; /* add (or inc/dec for +-1) */
  } else {
    if (eff_imm < INT32_MIN || eff_imm > INT32_MAX) return 0;
    alu_op = (op->op == AIR_OR) ? 1u : (op->op == AIR_AND) ? 4u : 6u;
  }

  /* Locate the matching AIR_STORE within a small pure window after op_id. */
  const X64RaBinding *ra = (L->holes
                            && L->holes->residency)
      ? L->holes->residency : NULL;
  unsigned st_id = UINT32_MAX;
  unsigned scan_lim = op_id + 10u;
  if (scan_lim > b->end) scan_lim = b->end;
  for (unsigned j = op_id + 1u; j < scan_lim; j++) {
    const AirValue *u = &f->v[j];
    if (u->op == AIR_STORE && u->b == op_id) {
      st_id = j;
      break;
    }
    if ((ra && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    if (!x64_mem_fold_pure_op(u->op)) return 0;
  }
  if (st_id == UINT32_MAX || st_id - ld_id > 16u) return 0;
  const AirValue *st = &f->v[st_id];
  if (air_mem_is_volatile(st) || air_mem_has_unknown_mode(st) ||
      ((unsigned)st->aux & 32u) || ((int)((unsigned)st->aux & 15u)) != width)
  return 0;
  if (x64_promoted_frame_reg(f, L, st->a) >= 0) return 0;
  if (!x64_same_mem_addr_ssa(f, L, b, ld_id, st_id)) return 0;

  X64MemOpnd mo_ld = {0}, mo_st = {0};
  int died = 0, st_died = 0;
  if (!x64_fold_load_address_ex(f, a, L, ld_id, st_id, &mo_ld, &died)) return 0;
  if (!x64_fold_load_address_ex(f, a, L, st_id, st_id, &mo_st, &st_died)) return 0;
  if (mo_ld.base_reg != mo_st.base_reg || mo_ld.index_reg != mo_st.index_reg ||
      mo_ld.scale != mo_st.scale || mo_ld.disp != mo_st.disp)
  return 0;

  /* Verify ld_id is solely used by op_id and (ld_id, op_id) is pure & preserves addr regs. */
  if (!x64_mem_fold_verify_span(f, a, L, b, blk_idx, ld_id, UINT32_MAX,
                                op_id, op_id, &mo_ld, 0))
  return 0;
  if (x64_has_seg_move_at(f, a, st_id)) return 0;

  /* Verify (op_id, st_id) is pure, preserves addr regs, and never uses ld_id or op_id. */
  for (unsigned j = op_id + 1u; j < st_id; j++) {
    if (x64_has_seg_move_at(f, a, j)) return 0;
    const AirValue *u = &f->v[j];
    if ((a->last[j] || air_has_side_effect(u->op)) &&
        (x64_val_or_plan_refs_id(f, L, j, ld_id) || x64_val_or_plan_refs_id(f, L, j, op_id)))
    return 0;
    if ((ra && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    if (!x64_mem_fold_pure_op(u->op)) return 0;
    if (a->reg[j] == (int)mo_ld.base_reg ||
        (mo_ld.index_reg >= 0 && a->reg[j] == mo_ld.index_reg))
    return 0;
    if (ra && ra->loc_at) {
      int rj = -1, spj = -1;
      if (ra->loc_at(ra->ctx, j, j, 1, &rj, &spj) > 0 &&
          (rj == (int)mo_ld.base_reg || (mo_ld.index_reg >= 0 && rj == mo_ld.index_reg)))
      return 0;
    }
    if ((u->op == AIR_SHL || u->op == AIR_SHR || u->op == AIR_SAR) &&
        f->v[u->b].op != AIR_IMM &&
        (mo_ld.base_reg == 1u || mo_ld.index_reg == 1))
    return 0;
  }

  /* Check op_id uses: either dead after st_id, or used solely by st_id + terminal ZF JNZ. */
  int sets_zf = 0;
  if (a->last[op_id] == st_id + 1u &&
      !(air_exit_has_value(b->exit) && b->result == op_id)) {
    if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, op_id, st_id)))
    return 0;
  } else if (b->exit == AIR_JNZ && flags_copy < 0 && !fp_branch_cc &&
             a->spill[b->result] != AIR_MASKED_BRANCH_FUSED &&
             opw == (unsigned)width * 8u &&
             x64_edge_preserves_flags(L, blk_idx) &&
             !x64_has_seg_move_at(f, a, b->end)) {
    unsigned zuse = UINT32_MAX;
    if (fused_cmp < 0 && b->result == op_id) {
      zuse = b->end;
    } else if (fused_cmp >= 0 && (unsigned)fused_cmp > st_id) {
      const AirValue *cv = &f->v[b->result];
      if ((cv->op == AIR_ZERO && cv->a == op_id) ||
          x64_cmp_matches_flags(f, cv, (int)op_id, NULL))
      zuse = (unsigned)fused_cmp;
    }
    if (zuse == UINT32_MAX) return 0;
    unsigned zuse2 = (fused_cmp >= 0) ? b->end : zuse;
    if (a->last[op_id] != zuse + 1u && a->last[op_id] != zuse2 + 1u)
    return 0;
    if (ra && (!ra->two_local_reads ||
               (!ra->two_local_reads(ra->ctx, op_id, st_id, zuse) &&
                !ra->two_local_reads(ra->ctx, op_id, st_id, zuse2))))
    return 0;
    /* Nothing after st_id before JNZ may emit instructions that clobber ZF or read op_id. */
    for (unsigned j = st_id + 1u; j < b->end; j++) {
      if ((int)j == fused_cmp) continue;
      if (x64_has_seg_move_at(f, a, j)) return 0;
      const AirValue *u = &f->v[j];
      if ((ra && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
      return 0;
    }
    sets_zf = 1;
  } else {
    return 0;
  }

  *out = (X64MemRmw){
    .ld_id = ld_id, .op_id = op_id, .st_id = st_id,
    .base_reg = mo_ld.base_reg, .index_reg = mo_ld.index_reg,
    .scale = mo_ld.scale, .disp = mo_ld.disp,
    .width = width, .imm = (int32_t)eff_imm, .alu_op = alu_op,
    .sets_zf = sets_zf,
  };
  return 1;
}

/* Check if AIR_X64_ABS_ADDR32(AIR_SYMBOL_X64_TLS_TPOFF) can fold directly into
 * its sole same-block AIR_X64_SEG_LOAD / AIR_X64_SEG_STORE (%fs:sym@TPOFF). */
static inline unsigned x64_tpoff_seg_fold_target(const AirFunction *f,
                                                 const AirAllocation *a,
                                                 const X64Layout *L,
                                                 const AirBlock *b, unsigned i) {
  const AirValue *v = &f->v[i];
  if (v->op != AIR_X64_ABS_ADDR32 || v->symbol_kind != AIR_SYMBOL_X64_TLS_TPOFF)
  return UINT32_MAX;
  if (a->last[i] <= i + 1u || a->last[i] > b->end) return UINT32_MAX;
  unsigned u_idx = a->last[i] - 1u;
  const AirValue *u = &f->v[u_idx];
  if ((u->op != AIR_X64_SEG_LOAD && u->op != AIR_X64_SEG_STORE) ||
      u->imm != 0 || u->a != i || (u->op == AIR_X64_SEG_STORE && u->b == i))
  return UINT32_MAX;
  if (air_exit_has_value(b->exit) && b->result == i) return UINT32_MAX;
  if (x64_has_seg_move_at(f, a, u_idx)) return UINT32_MAX;
  const X64RaBinding *ra = (L->holes
                            && L->holes->residency)
      ? L->holes->residency : NULL;
  if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i, u_idx)))
  return UINT32_MAX;
  for (unsigned j = i + 1u; j < u_idx; j++) {
    if (x64_has_seg_move_at(f, a, j)) return UINT32_MAX;
    if (a->last[j] && x64_val_refs_id(&f->v[j], i)) return UINT32_MAX;
  }
  return u_idx;
}

/* Fold single-use 8-byte AIR_LOAD feeding AIR_JMPI directly into `jmp *[mem]`
 * (or `jmp *[rip+disp32]`). */
static inline int x64_try_fold_mem_jmpi(const AirFunction *f,
                                        const AirAllocation *a,
                                        const X64Layout *L, const AirBlock *b,
                                        unsigned blk_idx, X64MemOpnd *mo) {
  if (b->exit != AIR_JMPI) return 0;
  unsigned ld = b->result;
  if (ld < b->start || ld >= b->end) return 0;
  const AirValue *m = &f->v[ld];
  if (m->op != AIR_LOAD || !a->last[ld] || air_int_width(m->type) != 64u) return 0;
  if (air_mem_is_volatile(m) || air_mem_has_unknown_mode(m) || ((unsigned)m->aux & 32u))
  return 0;
  if (((unsigned)m->aux & 15u) != 8u) return 0;
  if (x64_promoted_frame_reg(f, L, m->a) >= 0) return 0;
  if (a->spill[ld] == AIR_FRAME_FOLDED || a->spill[ld] == X64_REMAT ||
      a->spill[ld] == X64_MASK_BYTE_FRAME)
  return 0;
  X64MemOpnd cand = {0};
  int addr_died = 0;
  if (!x64_fold_load_address_ex2(f, a, L, b, ld, b->end, 1, &cand, &addr_died))
  return 0;
  if (!x64_mem_fold_verify_span(f, a, L, b, blk_idx, ld, UINT32_MAX, b->end,
                                b->end, &cand, addr_died))
  return 0;
  cand.ext_id = UINT32_MAX;
  cand.other_id = UINT32_MAX;
  cand.wide = 1;
  cand.width = 8;
  *mo = cand;
  return 1;
}

/* Fold single-use AIR_LOAD feeding AIR_ZERO(load) or direct AIR_JNZ(load)
 * into `cmp [mem], 0`. */
static inline int x64_try_fold_mem_zero(const AirFunction *f,
                                        const AirAllocation *a,
                                        const X64Layout *L, const AirBlock *b,
                                        unsigned blk_idx, unsigned opnd,
                                        unsigned stop_pos, X64MemOpnd *mo) {
  if (!(f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT)))
  return 0;
  unsigned ld = 0, ext_id = UINT32_MAX;
  int lw = 0, is_s = 0;
  if (!x64_peel_mem_load(f, a, L, b, opnd, &ld, &ext_id, &lw, &is_s)) return 0;
  (void)is_s;
  const AirValue *m = &f->v[ld];
  if (m->op == AIR_LOAD && x64_promoted_frame_reg(f, L, m->a) >= 0) return 0;
  if (a->spill[ld] == AIR_FRAME_FOLDED || a->spill[ld] == X64_REMAT ||
      a->spill[ld] == X64_MASK_BYTE_FRAME)
  return 0;
  X64MemOpnd cand = {0};
  int addr_died = 0;
  if (!x64_fold_load_address_ex(f, a, L, ld, b->end, &cand, &addr_died))
  return 0;
  if (!x64_mem_fold_verify_span(f, a, L, b, blk_idx, ld, ext_id, stop_pos,
                                b->end, &cand, addr_died))
  return 0;
  cand.ext_id = ext_id;
  cand.other_id = UINT32_MAX;
  cand.wide = (lw == 8);
  cand.width = lw;
  cand.mem_lhs = 1;
  cand.is_imm = 1;
  cand.imm = 0;
  *mo = cand;
  return 1;
}

/* Fold single-use AIR_LOAD feeding AIR_MASKED_BRANCH_FUSED ((load & imm) == 0)
 * into `test [base+idx*scale+disp], imm` without widening the memory read. */
static inline int x64_try_fold_mem_masked(const AirFunction *f,
                                          const AirAllocation *a,
                                          const X64Layout *L, const AirBlock *b,
                                          unsigned blk_idx, X64MemOpnd *mo) {
  if (!(f->x64_opt_flags & (AIR_X64_OPT_GLOBAL_REGALLOC | AIR_X64_OPT_REMAT)))
  return 0;
  if (b->exit != AIR_JNZ || a->spill[b->result] != AIR_MASKED_BRANCH_FUSED)
  return 0;
  AirMaskedBranch p = air_selected_masked_branch(f, b);
  if (!p.literal || !p.mask || a->spill[p.a] == X64_MASK_BYTE_FRAME)
  return 0;
  unsigned ld = 0, ext_id = UINT32_MAX;
  int lw = 0, is_s = 0;
  if (!x64_peel_mem_load(f, a, L, b, p.a, &ld, &ext_id, &lw, &is_s)) return 0;
  const AirValue *m = &f->v[ld];
  if (m->op == AIR_LOAD && x64_promoted_frame_reg(f, L, m->a) >= 0) return 0;
  if (a->spill[ld] == AIR_FRAME_FOLDED || a->spill[ld] == X64_REMAT ||
      a->spill[ld] == X64_MASK_BYTE_FRAME)
  return 0;
  uint64_t mask = p.mask;
  if (lw < 8) {
    uint64_t lmask = (UINT64_C(1) << ((unsigned)lw * 8u)) - 1u;
    if (is_s && (mask & ~lmask)) return 0; /* mask tests sign-extended bits */
    mask &= lmask;
    if (!mask) return 0;
  }
  X64MemOpnd cand = {0};
  int addr_died = 0;
  if (!x64_fold_load_address_ex(f, a, L, ld, b->end, &cand, &addr_died))
  return 0;
  if (!x64_mem_fold_verify_span(f, a, L, b, blk_idx, ld, ext_id, b->end,
                                b->end, &cand, addr_died))
  return 0;
  /* Narrow to a single byte lane inside [0, lw) when all set mask bits sit in
   * one byte (e.g. `flags & 0x400` -> `test byte [r8+1], 0x4`, 4 bytes!). */
  int tw = 0;
  int32_t lane_off = 0;
  uint64_t test_imm = mask;
  for (int lane = 0; lane < lw; lane++) {
    uint64_t lbits = UINT64_C(0xff) << ((unsigned)lane * 8u);
    if ((mask & ~lbits) == 0 && cand.disp <= INT32_MAX - lane) {
      tw = 1;
      lane_off = lane;
      test_imm = (mask >> ((unsigned)lane * 8u)) & 0xffu;
      break;
    }
  }
  if (!tw) {
    if (mask <= UINT16_MAX && lw >= 2) {
      tw = 2;
      test_imm = mask;
    }
    else if (mask <= UINT32_MAX && lw >= 4) {
      tw = 4;
      test_imm = mask;
    }
    else if (lw == 8 && (int64_t)mask >= INT32_MIN && (int64_t)mask <= INT32_MAX) {
      tw = 8;
      test_imm = mask;
    } else return 0;
  }
  cand.disp += lane_off;
  cand.ext_id = ext_id;
  cand.other_id = UINT32_MAX;
  cand.wide = (tw == 8);
  cand.width = tw;
  cand.mem_lhs = 1;
  cand.is_imm = 1;
  cand.imm = test_imm;
  *mo = cand;
  return 1;
}

/* Decide whether a local non-remat AIR_DATA_ADDR at `da` can be elided because
 * its sole local consumer will emit a direct [rip+disp32] instruction. */
static inline int x64_rip_data_can_skip(const AirFunction *f, const AirAllocation *a,
                                        const X64Layout *L, const AirBlock *b,
                                        unsigned blk_idx, unsigned da,
                                        int fused_cmp, int flags_copy,
                                        unsigned fp_branch_cc,
                                        const uint8_t *var_zext,
                                        const uint8_t *var_sext) {
  if (f->v[da].op != AIR_DATA_ADDR || a->spill[da] == X64_REMAT) return 0;
  if (a->last[da] <= da + 1u || a->last[da] > b->end) return 0;
  unsigned u_idx = a->last[da] - 1u;
  unsigned chk_da = UINT32_MAX;
  if (!x64_rip_data_is_direct(f, a, L, b, u_idx, &chk_da, NULL, NULL) || chk_da != da)
  return 0;
  const AirValue *u = &f->v[u_idx];
  if (u->op == AIR_STORE || u->op == AIR_MEMCPY_SMALL) return 1;
  /* For AIR_LOAD, reject only if the load will instead fold into an op that
   * cannot use RIP-relative (RMW, zero-cmp, masked-branch, or cmp-imm). */
  if (!air_mem_is_volatile(u) && !((unsigned)u->aux & 32u) &&
      (((unsigned)u->aux & 15u) == 4u || ((unsigned)u->aux & 15u) == 8u) &&
      a->last[u_idx] > u_idx + 1u && a->last[u_idx] <= b->end) {
    unsigned op_cand = a->last[u_idx] - 1u;
    AirOp cop = f->v[op_cand].op;
    X64MemRmw tmp_rmw;
    if ((cop == AIR_ADD || cop == AIR_SUB || cop == AIR_AND ||
         cop == AIR_OR || cop == AIR_XOR) &&
        x64_try_fold_mem_rmw(f, a, L, b, blk_idx, u_idx, op_cand,
                             fused_cmp, flags_copy, fp_branch_cc, &tmp_rmw))
    return 0;
  }
  X64MemOpnd fold_chk;
  unsigned last_u = a->last[u_idx];
  if (last_u == b->end + 1u) {
    if (b->exit == AIR_JNZ && a->spill[b->result] == AIR_MASKED_BRANCH_FUSED &&
        x64_try_fold_mem_masked(f, a, L, b, blk_idx, &fold_chk) && fold_chk.load_id == u_idx)
    return 0;
    if (fused_cmp >= 0 && f->v[b->result].op == AIR_ZERO &&
        x64_try_fold_mem_zero(f, a, L, b, blk_idx, f->v[b->result].a, (unsigned)fused_cmp, &fold_chk) &&
        fold_chk.load_id == u_idx)
    return 0;
    if (fused_cmp >= 0 && f->v[b->result].op == AIR_ICMP &&
        x64_try_fold_mem_alu_ex(f, a, L, b, blk_idx, (unsigned)fused_cmp, fused_cmp,
                                var_zext, var_sext, &fold_chk) &&
        fold_chk.load_id == u_idx && fold_chk.is_imm)
    return 0;
    if (b->exit == AIR_JNZ && fused_cmp < 0 && flags_copy < 0 && !fp_branch_cc &&
        a->spill[b->result] != AIR_MASKED_BRANCH_FUSED &&
        x64_try_fold_mem_zero(f, a, L, b, blk_idx, b->result, b->end, &fold_chk) &&
        fold_chk.load_id == u_idx)
    return 0;
  } else if (last_u > u_idx + 1u && last_u <= b->end) {
    unsigned c = last_u - 1u;
    if (x64_try_fold_mem_alu_ex(f, a, L, b, blk_idx, c, fused_cmp,
                                var_zext, var_sext, &fold_chk) &&
        fold_chk.load_id == u_idx && fold_chk.is_imm)
    return 0;
    if ((int)c == fused_cmp && f->v[c].op == AIR_ZERO &&
        x64_try_fold_mem_zero(f, a, L, b, blk_idx, f->v[c].a, c, &fold_chk) &&
        fold_chk.load_id == u_idx)
    return 0;
    if (f->v[c].op == AIR_ZEXT || f->v[c].op == AIR_SEXT || f->v[c].op == AIR_COPY) {
      unsigned lc = a->last[c];
      if (lc == b->end + 1u) {
        if (b->exit == AIR_JNZ && a->spill[b->result] == AIR_MASKED_BRANCH_FUSED &&
            x64_try_fold_mem_masked(f, a, L, b, blk_idx, &fold_chk) &&
            fold_chk.load_id == u_idx && fold_chk.ext_id == c)
        return 0;
        if (fused_cmp >= 0 && f->v[b->result].op == AIR_ZERO &&
            x64_try_fold_mem_zero(f, a, L, b, blk_idx, f->v[b->result].a, (unsigned)fused_cmp, &fold_chk) &&
            fold_chk.load_id == u_idx && fold_chk.ext_id == c)
        return 0;
        if (fused_cmp >= 0 && f->v[b->result].op == AIR_ICMP &&
            x64_try_fold_mem_alu_ex(f, a, L, b, blk_idx, (unsigned)fused_cmp, fused_cmp,
                                    var_zext, var_sext, &fold_chk) &&
            fold_chk.load_id == u_idx && fold_chk.ext_id == c && fold_chk.is_imm)
        return 0;
        if (b->exit == AIR_JNZ && fused_cmp < 0 && flags_copy < 0 && !fp_branch_cc &&
            a->spill[b->result] != AIR_MASKED_BRANCH_FUSED &&
            x64_try_fold_mem_zero(f, a, L, b, blk_idx, b->result, b->end, &fold_chk) &&
            fold_chk.load_id == u_idx && fold_chk.ext_id == c)
        return 0;
      } else if (lc > c + 1u && lc <= b->end) {
        unsigned c2 = lc - 1u;
        if (x64_try_fold_mem_alu_ex(f, a, L, b, blk_idx, c2, fused_cmp,
                                    var_zext, var_sext, &fold_chk) &&
            fold_chk.load_id == u_idx && fold_chk.ext_id == c && fold_chk.is_imm)
        return 0;
        if ((int)c2 == fused_cmp && f->v[c2].op == AIR_ZERO &&
            x64_try_fold_mem_zero(f, a, L, b, blk_idx, f->v[c2].a, c2, &fold_chk) &&
            fold_chk.load_id == u_idx && fold_chk.ext_id == c)
        return 0;
      }
    }
  }
  return 1;
}

/* A folded load can only use an address already available without scratch
 * materialization. The caller excludes segment moves through use_pos. */
/* A late fold is an alternative, not a demanded machine input. Do not
 * clamp a dead SSA reference to the color its bytes used to occupy. */
static inline int x64_optional_reg(const X64Layout *l,const AirAllocation *a,unsigned ref,unsigned use) {
  const X64RaBinding *p = l && l->holes ? l->holes->residency : NULL;
  if (p&&p->loc_at) {
    int r = -1, h = -1;
    int ok = p->loc_at(p->ctx,ref,use,2,&r,&h);
    if (ok)return ok > 0 ? r : -1;
  }
  return x64_reg_at(a,ref,use);
}
static inline int x64_vec_mem_rhs_mode(const AirFunction *f, const AirAllocation *a,
                                       const X64Layout *L, const AirBlock *b, unsigned i) {
  const AirValue *m = f->v + i;
  unsigned w = m->vec_bytes;
  if (m->op != AIR_V128_LOAD || i + 1 >= b->end || m->aux || a->last[i] != i + 2 ||
      !((w == 32 && (f->target_features & AIR_FEATURE_AVX2)) ||
        (w == 64 && (f->target_features & AIR_FEATURE_AVX512F)))) return 0;
  const X64RaBinding *ra = L && L->holes ? L->holes->residency : NULL;
  if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i, i + 1))) return 0;
  const AirValue *v = m + 1;
  if (v->vec_bytes != w || (v->imm != 4 && v->imm != 8) ||
      x64_is_zero_emit_node(f, a, i + 1) || x64_has_seg_move_at(f, a, i + 1) ||
      x64_optional_reg(L, a, m->a, i) < 0)
  return 0;
  if (v->op == AIR_V128_LANE_RR && v->b == i && v->a != i &&
      x64_optional_reg(L, a, v->a, i + 1) >= 0) {
    return v->aux == AIR_LANE_ADD || v->aux == AIR_LANE_XOR ||
    v->aux == AIR_LANE_FADD || v->aux == AIR_LANE_FSUB ||
    v->aux == AIR_LANE_FMUL || v->aux == AIR_LANE_FMIN ||
    v->aux == AIR_LANE_FMAX;
  }
  /* Exact FMA213 can fold its sole-use adjacent addend load directly.
   * Unlike the old permissive vector FMA, never substitute split rounding.
   * The same checked base-register lifetime and segment-move guards above
   * apply; neither multiplier may be the skipped load. */
  if (v->op==AIR_V256_FMADD_RR&&v->aux==AIR_LANE_FMA_EXACT&&w==32&&
     (f->target_features&AIR_FEATURE_FMA3)&&v->c==i&&v->a!=i&&v->b!=i)
  return 1;
  if (v->op == AIR_V256_FMADD_RR && !v->aux && v->c != i &&
      (w == 64 || (f->target_features & AIR_FEATURE_FMA3)) &&
      ((v->b == i && v->a != i) || (v->a == i && v->b != i))) {
    unsigned other = (v->b == i) ? v->a : v->b;
    int dst = a->reg[i + 1];
    int oreg = x64_optional_reg(L, a, other, i + 1);
    int creg = x64_optional_reg(L, a, v->c, i + 1);
    return dst >= 0 && oreg >= 0 && creg >= 0 && dst != oreg;
  }
  return 0;
}
static inline int x64_fold_load_address(const AirFunction *f, const AirAllocation *a,
                                        const X64Layout *L, unsigned ld, unsigned use_pos,
                                        X64MemOpnd *mo) {
  const AirValue *m = &f->v[ld];
  unsigned base_reg = 0;
  int index_reg = -1;
  unsigned scale = 0;
  int32_t disp = 0;
  const X64AddrPlan *ap = x64_addr_plan_at(L, ld, 0);
  if (ap && !ap->is_lea) {
    if (ap->base == X64_ADDR_FRAME_BASE) {
      int64_t fd = (int64_t)L->frame_base_disp +(int64_t)ap->disp;
      if (fd < INT32_MIN || fd > INT32_MAX) return 0;
      base_reg = 5; /* rbp */
      disp = (int32_t)fd;
    } else if (ap->base < f->nv) {
      int r0 = x64_optional_reg(L,a, ap->base, ld);
      if (r0 < 0 || x64_optional_reg(L,a, ap->base, use_pos) != r0) return 0;
      base_reg = (unsigned)r0;
      disp = ap->disp;
    } else {
      return 0;
    }
    if (ap->index != X64_ADDR_NONE) {
      if (ap->index >= f->nv) return 0;
      int r1 = x64_optional_reg(L,a, ap->index, ld);
      if (r1 < 0 || x64_optional_reg(L,a, ap->index, use_pos) != r1 || r1 == 4) return 0;
      index_reg = r1;
      scale = ap->scale;
    }
  } else if (m->a < f->nv && a->spill[m->a] == AIR_FRAME_FOLDED &&
      f->v[m->a].op == AIR_FRAME_ADDR) {
    int64_t fd = (int64_t)L->frame_base_disp +(int64_t)f->v[m->a].imm;
    if (fd < INT32_MIN || fd > INT32_MAX) return 0;
    base_reg = 5; /* rbp */
    disp = (int32_t)fd;
  } else if (a->spill[m->a] == X64_DISP_ADDRESS) {
    unsigned base_id = 0;
    if (!x64_displaced_address(f, m->a, &base_id, &disp)) return 0;
    int r0 = x64_optional_reg(L,a, base_id, ld);
    if (r0 < 0 || x64_optional_reg(L,a, base_id, use_pos) != r0) return 0;
    base_reg = (unsigned)r0;
  } else {
    int r0 = x64_optional_reg(L,a, m->a, ld);
    if (r0 < 0 || x64_optional_reg(L,a, m->a, use_pos) != r0) return 0;
    base_reg = (unsigned)r0;
    disp = 0;
  }
  mo->load_id = ld;
  mo->base_reg = base_reg;
  mo->index_reg = index_reg;
  mo->scale = scale;
  mo->disp = disp;
  return 1;
}

/* Use the machine operand order. Unary conversions read exactly their
 * source width. F32-to-integer starts with the existing widening step. */
static inline int x64_scalar_source(const AirFunction *f, const AirValue *v,
                                    unsigned id, unsigned *other) {
  AirType t = f->v[id].type;
  *other = UINT_MAX;
  switch (v->op) {
    case AIR_FSQRT : return v->a == id && v->type == t;
    case AIR_FCONVERT : return v->a == id
        && v->type == (t == AIR_F32 ? AIR_F64 : AIR_F32);
    case AIR_F2I : case AIR_F2U : return v->a == id && t == AIR_F32;
    case AIR_FCMP :
    if (x64_fcmp_swapped((AirCc)v->aux)) {
      if (v->a != id) return 0;
      *other = v->b;
      break;
    }
    if (v->b != id) return 0;
    *other = v->a;
    break;
    case AIR_FADD : case AIR_FSUB : case AIR_FMUL : case AIR_FDIV :
    if (v->type != t || v->b != id) return 0;
    *other = v->a;
    break;
    default : return 0;
  }
  return *other != id && f->v[*other].type == t;
}

/* The last use must also be the only use. Between the producer and its
 * consumer accept only holes and independent XMM register moves. Those
 * cannot change an address register, flags, memory or FP exception state.
 * Do not infer address stability from equal homes at the endpoints alone. */
static inline int x64_scalar_mem_rhs(const AirFunction *f, const AirAllocation *a,
                                     const X64Layout *L, const AirBlock *b,
                                     unsigned i, X64MemOpnd *mo) {
  const AirValue *m = f->v + i;
  unsigned use = a->last[i] - 1;
  if ((m->type != AIR_F32 && m->type != AIR_F64) ||
      use <= i || use >= b->end || use - i > 6 || x64_is_zero_emit_node(f, a, use))
  return 0;
  unsigned other;
  if (!x64_scalar_source(f, f->v + use, i, &other)) return 0;
  const X64RaBinding *ra = L->holes ? L->holes->residency : NULL;
  /* A local last-use bound alone does not describe selected SSA reads.
   * In particular, a definition can also supply a remote edge. */
  if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i, use))) return 0;
  for (unsigned j = i + 1; j <= use; ++j) {
    if (x64_has_seg_move_at(f, a, j)) return 0;
    const AirValue *v = f->v + j;
    if (j == use || !a->last[j] || v->op == AIR_NOP || v->op == AIR_IMM) continue;
    if ((v->type != AIR_F32 && v->type != AIR_F64) || a->reg[j] < 0) return 0;
    if (v->op == AIR_COPY && v->a != i && f->v[v->a].type == v->type &&
        x64_optional_reg(L, a, v->a, j) >= 0) continue;
    if (v->op == AIR_VGET && v->imm < f->nvars && f->vars[v->imm].type == v->type) {
      int vr = -1, vs = -1;
      x64_var_home(a, L, j, v->imm, &vr, &vs);
      if (vr >= 0) continue;
    }
    return 0;
  }
  if (m->op == AIR_VGET) {
    int vr = -1, vs = -1;
    if (m->aux || m->imm >= f->nvars || f->vars[m->imm].type != m->type) return 0;
    x64_var_home(a, L, i, m->imm, &vr, &vs);
    if (vr >= 0 || (unsigned)vs >= a->var_slots || (L->reload_from && L->reload_from[i])) return 0;
    mo->base_reg = 5; /* rbp */
    mo->index_reg = -1;
    mo->scale = 0;
    mo->disp = x64_var_disp(L, vs);
    return 1;
  }
  /* SSA address operands may die at the load. Capture their physical
   * registers there, before the view expires. The walk above proves
   * no GPR writes through the consumer's input boundary. A private XMM
   * reload only reads rbp, but literal materialization can write tmp0. */
  if (m->op != AIR_LOAD || m->aux != (32 | (m->type == AIR_F32 ? 4 : 8)) ||
      x64_promoted_frame_reg(f, L, m->a) >= 0 ||
      !x64_fold_load_address(f, a, L, i, ra ? i : use, mo)) return 0;
  if (other == UINT_MAX || x64_optional_reg(L, a, other, use) >= 0) return 1;
  if (f->v[other].op == AIR_IMM)
  return mo->base_reg != L->tmp0 && mo->index_reg != (int)L->tmp0;
  int reg = -1, spill = -1;
  if (ra) {
    if (ra->loc_at(ra->ctx, other, use, 2, &reg, &spill) <= 0) return 0;
  } else air_home_at(a, other, use, &reg, &spill);
  return reg < 0 && (unsigned)spill < a->slots;
}

/* Read the actual home after segment moves. Only the low scalar in a
 * private eight-byte slot is consumed. Never treat a marker as a slot. */
static inline int x64_scalar_spill_rhs(const AirFunction *f, const AirAllocation *a,
                                       const X64Layout *L, unsigned i, unsigned id,
                                       X64MemOpnd *mo) {
  const AirValue *m = f->v + id;
  unsigned other;
  if (m->op == AIR_IMM || (m->type != AIR_F32 && m->type != AIR_F64) ||
      !x64_scalar_source(f, f->v + i, id, &other)) return 0;
  int reg = -1, spill = -1;
  const X64RaBinding *res = L->holes ? L->holes->residency : NULL;
  if (res && res->loc_at) {
    if (res->loc_at(res->ctx, id, i, 2, &reg, &spill) <= 0) return 0;
  } else {
    air_home_at(a, id, i, &reg, &spill);
  }
  if (reg >= 0 || (unsigned)spill >= a->slots) return 0;
  mo->base_reg = 5; /* rbp */
  mo->index_reg = -1;
  mo->scale = 0;
  mo->disp = x64_spill_disp(L, spill);
  return 1;
}

static inline void x64_scalar_unary(X64Stream *s, const AirFunction *f, const AirAllocation *a,
                                    const X64Layout *L, unsigned i, unsigned dst, unsigned op,
                                    int single, int folded, X64MemOpnd *mo) {
  unsigned id = f->v[i].a;
  if (L->scalar_fp_mem && (folded || x64_scalar_spill_rhs(f, a, L, i, id, mo))) {
    x64_ps_op(s, 0x57, dst, dst);
    x64_scalar_op_mem(s, op, dst, dst, mo->base_reg, mo->index_reg, mo->scale, mo->disp, single);
  } else {
    unsigned src = x64_read_xmm(s, f, a, L, id, dst);
    if (dst != src) {
      if (s->use_vex_sse) {
        x64_scalar_binary(s, op, dst, src, src, single);
        return;
      }
      x64_ps_op(s, 0x57, dst, dst);
    }
    x64_scalar_op(s, op, dst, src, single);
  }
}
