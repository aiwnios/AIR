static inline int32_t x64_spill_disp(const X64Layout *L, int slot) {
  return L->spill_base_disp + slot * 8;
}

/* Width-polymorphic vector register/memory helpers keyed by concrete byte width
 * (16 = XMM SSE2/VEX.128, 32 = YMM VEX.256, 64 = ZMM EVEX.512). */
static inline void x64_vec_mov(X64Stream *s, unsigned vb, unsigned dst, unsigned src) {
  if (vb == 64u) x64_vmovapd_zmm(s, dst, src);
  else if (vb == 32u) x64_vmovapd(s, dst, src);
  else x64_movapd(s, dst, src);
}
static inline void x64_vec_load(X64Stream *s, unsigned vb, unsigned reg,
                                unsigned base, int32_t disp) {
  if (vb == 64u) x64_zmm_load(s, reg, base, disp);
  else if (vb == 32u) x64_ymm_load(s, reg, base, disp);
  else x64_movdqu_ldst(s, reg, base, disp, 0);
}
static inline void x64_vec_load_scaled_disp(X64Stream *s, unsigned vb, unsigned reg,
                                            unsigned base, int idx, unsigned scale,
                                            int32_t disp) {
  if (idx < 0) {
    x64_vec_load(s, vb, reg, base, disp);
    return;
  }
  if (vb == 32u) x64_ymm_load_scaled_disp(s, reg, base, (unsigned)idx, scale, disp);
  else if (vb == 16u) x64_movdqu_ldst_scaled_disp(s, reg, base, (unsigned)idx, scale, disp, 0);
  else s->failed = 1;
}
static inline void x64_vec_store(X64Stream *s, unsigned vb, unsigned reg,
                                 unsigned base, int32_t disp) {
  if (vb == 64u) x64_zmm_store(s, reg, base, disp);
  else if (vb == 32u) x64_ymm_store(s, reg, base, disp);
  else x64_movdqu_ldst(s, reg, base, disp, 1);
}
static inline void x64_vec_store_scaled_disp(X64Stream *s, unsigned vb, unsigned reg,
                                             unsigned base, int idx, unsigned scale,
                                             int32_t disp) {
  if (idx < 0) {
    x64_vec_store(s, vb, reg, base, disp);
    return;
  }
  if (vb == 32u) x64_ymm_store_scaled_disp(s, reg, base, (unsigned)idx, scale, disp);
  else if (vb == 16u) x64_movdqu_ldst_scaled_disp(s, reg, base, (unsigned)idx, scale, disp, 1);
  else s->failed = 1;
}

/* Fold into the two reserved SIMD temporaries. A spill reload can alias x,
 * so read src into t first. A register-resident src may still be live. */
static inline void x64_reduce(X64Stream *s, unsigned vb, unsigned src, unsigned dst,
                              AirType elem, int is_xor) {
  unsigned x = x64_xmm_tmp0, t = x64_xmm_tmp1;
  unsigned op = is_xor ? 0xef : 0xd4; /* pxor or paddq */
  if (!is_xor && elem == AIR_U32) {
    /* REDUCE returns a full U64 sum. Pair zero-extended dwords before
     * folding qwords so carries survive until the scalar consumer. */
    if (vb == 64) {
      x64_zmm_op_imm(s, 2, t, src, 1, 1, 1, 0x73, 32); /* vpsrlq */
      x64_zmm_op_imm(s, 6, x, src, 1, 1, 1, 0x73, 32); /* vpsllq */
      x64_zmm_op_imm(s, 2, x, x, 1, 1, 1, 0x73, 32);
      x64_zmm_op(s, x, x, t, 1, 1, 1, op);
    } else if (vb == 32) {
      x64_ymm_op_imm(s, 2, t, src, 1, 0x73, 32);
      x64_ymm_op_imm(s, 6, x, src, 1, 0x73, 32);
      x64_ymm_op_imm(s, 2, x, x, 1, 0x73, 32);
      x64_ymm_op(s, x, x, t, 1, op);
    } else {
      x64_pd_op_imm(s, 0x70, t, src, 0xb1); /* swap adjacent dwords */
      x64_movapd(s, x, src);
      x64_pshift_imm(s, 0x73, 2, t, 32);
      x64_pshift_imm(s, 0x73, 2, x, 32);
      x64_pd_op(s, op, x, t);
    }
    src = x;
  }
  if (vb == 64) {
    /* AVX-512F vshufi32x4: exchange 256-bit halves, then adjacent
     * 128-bit quarters. No DQ, VL or BW requirement. */
    x64_zmm_op_imm(s, t, src, src, 1, 3, 0, 0x43, 0x4e);
    x64_zmm_op(s, x, src, t, 1, 1, 1, op);
    x64_zmm_op_imm(s, t, x, x, 1, 3, 0, 0x43, 0xb1);
    x64_zmm_op(s, x, x, t, 1, 1, 1, op);
    src = x;
  } else if (vb == 32) {
    x64_vex256_map(s, t, src, src, 1, 3);
    x64_put(s, 0x46, 1); /* vperm2i128 */
    x64_put(s, x64_modrm(t, src), 1);
    x64_put(s, 0x01, 1);
    x64_ymm_op(s, x, src, t, 1, op);
    src = x;
  }
  x64_pd_op_imm(s, 0x70, t, src, 0x4e); /* swap qwords */
  x64_pd_op(s, op, t, src);
  unsigned width = air_svec_elem_bytes(elem);
  if (is_xor && width < 8) {
    x64_pd_op_imm(s, 0x70, x, t, 0xb1);
    x64_pd_op(s, op, t, x);
    for (unsigned step = 2; step >= width; step /= 2) {
      if (vb == 32) {
        x64_ymm_op_imm(s, 2, x, t, 1, 0x73, step * 8);
      } else {
        x64_movapd(s, x, t);
        x64_pshift_imm(s, 0x73, 2, x, step * 8);
      }
      x64_pd_op(s, op, t, x);
    }
  }
  x64_movq_f2i(s, dst, t, vb > 16);
  /* Sign extension distributes over XOR, so extend just the final lane. */
  if (is_xor && width < 8) {
    if (air_int_signed(elem)) x64_sext(s, dst, dst, width);
    else x64_zext(s, dst, dst, width);
  }
}

/* Home changes scheduled for one value position: saves run before reloads. */
static unsigned x64_remat_gpr(X64Stream *s, const AirFunction *f,
                              const AirAllocation *a, const X64Layout *L,
                              unsigned id, unsigned scratch);
static unsigned x64_remat_xmm(X64Stream *s, const AirFunction *f,
                              const AirAllocation *a, const X64Layout *L,
                              unsigned id, unsigned scratch_xmm);

static inline int x64_run_seg_moves(X64Stream *s, const AirFunction *f,
                                     const AirAllocation *a, const X64Layout *L,
                                     unsigned pos) {
  if (!a->nmoves || pos>=f->nv || a->move_off[pos]==a->move_off[pos+1]) return 1;
  for (unsigned j = a->move_off[pos]; j < a->move_off[pos + 1]; j++) {
    if (!x64_ensure(s,16)) return 0;
    const AirSegMove *m = &a->seg_moves[j];
    const AirValue *mv = &f->v[m->value];
    int fpr = air_is_float_type(mv->type);
    unsigned vb = air_val_vec_bytes(mv);
    if (m->load) {
      if (m->slot == X64_REMAT) {
        if (fpr)(void)x64_remat_xmm(s, f, a, L, m->value, (unsigned)m->reg);
        else(void)x64_remat_gpr(s, f, a, L, m->value, (unsigned)m->reg);
        if (s->failed) return 0;
      } else if (vb) {
        x64_vec_load(s, vb, (unsigned)m->reg, 5 /* rbp */, x64_spill_disp(L, m->slot));
      } else if (fpr) {
        x64_movsd_load(s, (unsigned)m->reg, 5 /* rbp */, x64_spill_disp(L, m->slot));
      } else {
        x64_load_mem(s, (unsigned)m->reg, 5 /* rbp */, x64_spill_disp(L, m->slot), 8, 0);
      }
    } else {
      if (vb) x64_vec_store(s, vb, (unsigned)m->reg, 5 /* rbp */, x64_spill_disp(L, m->slot));
      else if (fpr) x64_movsd_store(s, 5 /* rbp */, x64_spill_disp(L, m->slot), (unsigned)m->reg);
      else x64_store_mem(s, 5 /* rbp */, x64_spill_disp(L, m->slot), (unsigned)m->reg, 8);
    }
  }
  return x64_ensure(s,512);
}

/* Ordinary allocations have exactly one home. A split range has both a
 * register and a spill slot, but uses the slot only while the call owns
 * that register. Split ranges have a bounded distance to that one call,
 * avoiding side arrays or whole-block rescans in the common emitter. */
static int x64_graph_call_bridge(X64Stream *s, const AirFunction *f, const AirAllocation *a,
                                 const X64Layout *l, const AirBlock *b, unsigned pos, int load) {
  (void)f;
  (void)a;
  (void)b;
  const X64RaBinding *ra = l->holes ? l->holes->residency : NULL;
  if (!ra) return 1;
  /* Exact selected machine-clobber events, including values whose
   * definition and last use are in different blocks. */
  for (unsigned k=ra->bridge_head[pos];k;k=ra->bridge[k].next) {
    X64RaBridge v = ra->bridge[k];
    int d = x64_spill_disp(l,v.slot);
    if (!x64_ensure(s,24))return 0;
    if (v.vec_bytes) {
      if (load)x64_vec_load(s,v.vec_bytes,v.reg,5,d);
      else x64_vec_store(s,v.vec_bytes,v.reg,5,d);
    }
    else if (v.cls) {
      if (load)x64_movsd_load(s,v.reg,5,d);
      else x64_movsd_store(s,5,d,v.reg);
    }
    else {
      if (load)x64_load_mem(s,v.reg,5,d,8,0);
      else x64_store_mem(s,5,d,v.reg,8);
    }
  }
  return 1;
}
static inline int32_t x64_var_disp(const X64Layout *L, int slot) {
  return L->var_base_disp + slot * 8;
}
static inline int32_t x64_pin_disp(const X64Layout *L, int idx) {
  return L->pin_base_disp + idx * 8;
}

/* Re-emit a rematerialized value into scratch. Every form here preserves
 * EFLAGS, so a use between a compare and its branch stays valid. */
static unsigned x64_remat_gpr(X64Stream *s, const AirFunction *f,
                              const AirAllocation *a, const X64Layout *L,
                              unsigned id, unsigned scratch) {
  const AirValue *v = &f->v[id];
  switch (v->op) {
    case AIR_LOAD : {
      unsigned base_reg = 0;
      int32_t disp = 0;
      if (!x64_remat_load_plan(f, a, L, id, &base_reg, &disp)) {
        s->failed = 1;
        break;
      }
      int width = v->aux & 0xf;
      int is_signed = (v->aux >> 4) & 1;
      x64_load_mem(s, scratch, base_reg, disp, width, is_signed);
      break;
    }
    case AIR_FRAME_ADDR :
    x64_frame_address(s, scratch, (int64_t)L->frame_base_disp + (int64_t)v->imm);
    break;
    case AIR_PIN_ADDR :
    x64_lea_disp(s, scratch, 5 /* rbp */, x64_pin_disp(L, v->aux));
    break;
    case AIR_DATA_ADDR : {
      unsigned site = x64_lea_rip(s, scratch);
      if (!x64_record_blob_ref(L->remat_off, site, v->aux, (int64_t)v->imm, 0)) s->failed =
          1;
      break;
    }
    case AIR_SHORT_ADDR : {
      unsigned site = x64_lea_rip(s, scratch);
      if (!x64_record_blob_ref(L->remat_off, site, v->aux, 0, 1)) s->failed = 1;
      break;
    }
    case AIR_LADDR : {
      unsigned site = x64_lea_rip(s, scratch);
      if (!x64_record_laddr(L->remat_off, site, (unsigned)v->aux)) s->failed =
          1;
      break;
    }
    case AIR_X64_ABS_ADDR32 : {
      unsigned sign = v->type == AIR_I64;
      if (sign) {
        /* Keep the sign-extended form for the high canonical kernel image. */
        x64_put_rex_opt(s, 1, 0, 0, scratch);
        x64_put(s, 0xc7, 1);
        x64_put(s, x64_modrm(0, scratch), 1);
      } else {
        x64_put_rex_opt(s, 0, 0, 0, scratch);
        x64_put(s, 0xb8u + (scratch & 7u), 1);
      }
      unsigned site = s->len;
      x64_put(s, 0, 4);
      if (!x64_record_blob_ref(L->remat_off, site, v->aux, (int64_t)v->imm, 3 + (int)sign))
      s->failed = 1;
      break;
    }
    default :
    s->failed = 1; /* The allocator marks only the forms above. */
    break;
  }
  return scratch;
}

static unsigned x64_remat_xmm(X64Stream *s, const AirFunction *f,
                              const AirAllocation *a, const X64Layout *L,
                              unsigned id, unsigned scratch_xmm) {
  const AirValue *v = &f->v[id];
  unsigned base_reg = 0;
  int32_t disp = 0;
  if (v->op != AIR_LOAD || !x64_remat_load_plan(f, a, L, id, &base_reg, &disp)) {
    s->failed = 1;
    return scratch_xmm;
  }
  x64_scalar_load(s, scratch_xmm, base_reg, disp, v->type == AIR_F32);
  return scratch_xmm;
}

static inline void x64_selected_home(X64Stream *s,const AirAllocation *a,const X64Layout *l,
                                     unsigned id,int def,int *r,int *sp) {
  const X64RaBinding *p = l->holes ? l->holes->residency : NULL;
  /* The terminal marker supersedes the earlier residency assignment. */
  if (p && def && a->spill[id] == X64_RET_RAX) {
    *r = -1;
    *sp = X64_RET_RAX;
    return;
  }
  if (p&&p->loc_at) {
    int rc = p->loc_at(p->ctx,id,s->value_pos,def,r,sp);
    if (rc>0)return;
    if (rc<0) {
      s->failed = 1;
      *r = *sp = -1;
      return;
    }
  }
  air_home_at(a,id,s->value_pos,r,sp);
}
static inline void x64_var_home(const AirAllocation *a,const X64Layout *L,
                                unsigned pos,unsigned vid,int *r,int *sp) {
  const X64RaBinding *p = L->holes ? L->holes->residency : NULL;
  if (p&&p->var_at&&p->var_at(p->ctx,pos,r,sp))return;
  *r = a->var_reg[vid];
  *sp = a->var_slot[vid];
}
static unsigned x64_read_gpr(X64Stream *s, const AirFunction *f,
                             const AirAllocation *a, const X64Layout *L,
                             unsigned id, unsigned scratch) {
  if (L->redir_val == id) return L->redir_reg;
  int reg, spill;
  x64_selected_home(s,a,L,id,0,&reg,&spill);
  if (reg >= 0) return (unsigned)reg;
  if (f->v[id].op == AIR_IMM) {
    uint64_t imm = f->v[id].imm;
    if (air_int_width(f->v[id].type) == 32) imm &= UINT32_MAX;
    x64_imm(s, scratch, imm);
    return scratch;
  }
  if (spill == X64_REMAT) return x64_remat_gpr(s, f, a, L, id, scratch);
  if (L->holes&&L->holes->residency&&spill<0) {
    s->failed = 1;
    return scratch;
  }
  int32_t disp = x64_spill_disp(L, spill);
  if (!L->leaf_noframe && L->rbp_cache && s->len == L->rbp_cache->end &&
      disp == L->rbp_cache->disp&&
      (!L->rbp_cache->extended||scratch==L->rbp_cache->reg)) {
    unsigned cached = L->rbp_cache->reg;
    if (cached != L->tmp0 && cached != L->tmp1 && cached != L->tmp2) return cached;
    x64_mov(s, scratch, cached);
    if (scratch != cached) L->rbp_cache->end = UINT_MAX;
    return scratch;
  }
  unsigned pre_len = s->len;
  x64_load_mem(s, scratch, 5 /* rbp */, disp, 8, 0);
  if (!L->leaf_noframe && L->rbp_cache && pre_len == L->rbp_cache->end &&
      scratch != L->rbp_cache->reg && disp != L->rbp_cache->disp)
  L->rbp_cache->end = s->len;
  return scratch;
}

/* Definitions keep their first home; operands of a later machine operation
 * may have moved. Fold markers are immutable selection metadata instead. */
static inline int x64_reg_at(const AirAllocation *a,unsigned id,unsigned pos) {
  if (!a->seg_off) return a->reg[id];
  int r, h;
  air_home_at(a,id,pos,&r,&h);
  return r;
}
static inline int x64_spill_at(const AirAllocation *a,unsigned id,unsigned pos) {
  if (!a->seg_off) return a->spill[id];
  int r, h;
  air_home_at(a,id,pos,&r,&h);
  return h;
}

typedef struct {
  unsigned end;
  uint64_t bits;
  uint8_t return_proven; /* exact 64-bit non-symbol value remains in tmp0 */
} X64StoreLiteral;

/* The store consumes only its declared width. Do not truncate a wide
 * constant to the sign-extended imm32 of MOVQ. Retain the smaller
 * XOR-zero/register-store sequence for zero dwords and qwords. */
static void x64_store_integer_value(X64Stream *s, const AirFunction *f, const AirAllocation *a,
                                    const X64Layout *L, X64StoreLiteral *prior,
                                    unsigned id, unsigned base, int idx,
                                    unsigned scale, int32_t disp, int width) {
  const AirValue *v = &f->v[id];
  if (v->op == AIR_IMM &&
      (air_x64_target_x64_store_immediate((uint64_t)(unsigned)width, v->imm) ||
       (v->imm == 0 && !v->symbol_kind && (width == 4 || width == 8) &&
        f->heavy_opt && (f->x64_opt_flags & AIR_X64_OPT_GLOBAL_REGALLOC)))) {
    x64_store_mem_imm(s, base, idx, scale, disp, width, v->imm);
  } else {
    /* Raw assembly can define a jump target without emitting bytes. */
    const int literal = !f->nasms && v->op == AIR_IMM && v->imm &&
    x64_reg_at(a,id,s->value_pos) < 0 && base != L->tmp0 && idx != (int)L->tmp0;
    /* The previous store does not write its source register. Reuse its
       reserved scratch only if no code, including address formation, has
       been emitted since. The cache is reset for every block. */
    int reuse = literal && prior->end == s->len && prior->bits == v->imm;
    unsigned src = reuse ? L->tmp0 : x64_read_gpr(s, f, a, L, id, L->tmp0);
    int return_proven = literal && src == L->tmp0 &&
        air_int_width(v->type) == 64u && v->symbol_kind == AIR_SYMBOL_NONE &&
        (!reuse || prior->return_proven);
    if (idx < 0) x64_store_mem(s, base, disp, src, width);
    else x64_store_scaled_disp(s, base, (unsigned)idx, scale, src, width, disp);
    if (base == 5 && !L->leaf_noframe && idx < 0 && width == 8 && L->rbp_cache) {
      L->rbp_cache->end = s->len;
      L->rbp_cache->disp = disp;
      L->rbp_cache->reg = (uint8_t)src;
      L->rbp_cache->private_home=0;L->rbp_cache->extended=0;
    }
    if (literal) *prior = (X64StoreLiteral){.end = s->len, .bits = v->imm,
        .return_proven = (uint8_t)return_proven};
  }
}

/* Read the select arms after CMP. In particular, zero must use MOV,
 * since the ordinary zero-idiom XOR would overwrite the comparison flags. */
static unsigned x64_read_select_arm(X64Stream *s, const AirFunction *f,
                                    const AirAllocation *a, const X64Layout *L,
                                    unsigned id, unsigned scratch, int flags_live) {
  if (flags_live && f->v[id].op == AIR_IMM && !f->v[id].imm) {
    if (scratch >= 8) x64_put(s, 0x41, 1);
    x64_put(s, 0xb8u | (scratch & 7u), 1);
    x64_put(s, 0, 4);
    return scratch;
  }
  return x64_read_gpr(s, f, a, L, id, scratch);
}

static void x64_cmp_value(X64Stream *s, const AirFunction *f,
                         const AirAllocation *a, const X64Layout *L,
                         const AirValue *cmp) {
  int wide = air_int_width(f->v[cmp->a].type) != 32;
  unsigned lhs = x64_read_gpr(s, f, a, L, cmp->a, L->tmp0);
  const AirValue *rhs = &f->v[cmp->b];
  if (rhs->op == AIR_IMM &&
      (!wide || ((int64_t)rhs->imm >= INT32_MIN &&
                 (int64_t)rhs->imm <= INT32_MAX))) {
    int32_t imm = wide ? (int32_t)(int64_t)rhs->imm
    : (int32_t)(uint32_t)rhs->imm;
    /* The target rule selects TEST for a zero compare; this backend keeps
     * the encoding. TEST r,r sets ZF/SF/CF/OF identically in one fewer byte. */
    if (air_x64_target_x64_cmp_zero_test((uint64_t)(uint32_t)imm) && imm == 0)
    x64_test_rr_width(s, lhs, lhs, wide);
    else
    x64_alu_imm_width(s, 7 /* cmp */, lhs, imm, wide);
  } else {
    x64_cmp_rr_width(s, lhs, x64_read_gpr(s, f, a, L, cmp->b, L->tmp1), wide);
  }
}

static unsigned x64_read_xmm(X64Stream *s, const AirFunction *f,
                             const AirAllocation *a, const X64Layout *L,
                             unsigned id, unsigned scratch_xmm) {
  int reg, spill;
  x64_selected_home(s,a,L,id,0,&reg,&spill);
  if (reg >= 0) return (unsigned)reg;
  if (f->v[id].op == AIR_IMM) {
    x64_imm(s, L->tmp0, f->v[id].imm);
    x64_movq_i2f(s, scratch_xmm, L->tmp0, f->use_avx);
    return scratch_xmm;
  }
  if (spill == X64_REMAT) return x64_remat_xmm(s, f, a, L, id, scratch_xmm);
  if (x64_spill_is_fp_gpr(spill)) {
    x64_movq_i2f(s, scratch_xmm, x64_spill_fp_gpr(spill), f->use_avx);
    return scratch_xmm;
  }
  if (L->holes&&L->holes->residency&&spill<0) {
    s->failed = 1;
    return scratch_xmm;
  }
  if (f->v[id].type == AIR_SVEC) {
    x64_vec_load(s, air_val_vec_bytes(&f->v[id]), scratch_xmm, 5 /* rbp */, x64_spill_disp(L, spill));
  } else {
    x64_movsd_load(s, scratch_xmm, 5 /* rbp */, x64_spill_disp(L, spill));
  }
  return scratch_xmm;
}

static inline void x64_store_result_vec(X64Stream *s, const AirAllocation *a,
                                        const X64Layout *L, unsigned id,
                                        unsigned vb, unsigned reg) {
  int home, spill;
  x64_selected_home(s,a,L,id,1,&home,&spill);
  if (home >= 0) {
    x64_vec_mov(s, vb, (unsigned)home, reg);
  } else if (spill >= 0) {
    x64_vec_store(s, vb, reg, 5 /* rbp */, x64_spill_disp(L, spill));
  }
}

static inline void x64_store_result_gpr(X64Stream *s, const AirAllocation *a,
                                        const X64Layout *L, unsigned id, unsigned reg) {
  int home, spill;
  x64_selected_home(s,a,L,id,1,&home,&spill);
  if (home >= 0) {
    x64_mov(s, (unsigned)home, reg);
  } else if (spill >= 0) {
    int32_t disp = x64_spill_disp(L, spill);
    x64_store_mem(s, 5 /* rbp */, disp, reg, 8);
    if (!L->leaf_noframe && L->rbp_cache) {
      L->rbp_cache->end = s->len;
      L->rbp_cache->disp = disp;
      L->rbp_cache->reg = (uint8_t)reg;
      L->rbp_cache->private_home=1;L->rbp_cache->extended=0;
    }
  } else if (spill == X64_RET_RAX) {
    x64_mov(s,L->tmp0,reg); /* no-op when the producer wrote RAX directly */
  }
}

static inline void x64_store_result_xmm(X64Stream *s, const AirAllocation *a,
                                        const X64Layout *L, unsigned id, unsigned xmm) {
  int home, spill;
  x64_selected_home(s,a,L,id,1,&home,&spill);
  if (home >= 0) {
    x64_movapd(s, (unsigned)home, xmm);
  } else if (x64_spill_is_fp_gpr(spill)) {
    x64_movq_f2i(s, x64_spill_fp_gpr(spill), xmm, s->use_vex_sse);
  } else if (spill >= 0) {
    x64_movsd_store(s, 5 /* rbp */, x64_spill_disp(L, spill), xmm);
  }
}

/* A call result that is copied home only so that the immediately following
 * SEXT can sign-extend it can be extended straight from the ABI result
 * register. Requires the extension to be the value's only use, so no other
 * reader (including the block result) observes the home location. */
static inline int x64_call_result_feeds_ext(const AirFunction *f,
                                            const AirAllocation *a,
                                            const AirBlock *b, unsigned i) {
  if (i + 1u >= b->end) return 0;
  const AirValue *call = &f->v[i];
  const AirValue *next = &f->v[i + 1u];
  if (call->op != AIR_CALL) return 0;
  if (next->op != AIR_SEXT) return 0; /* the ZEXT case keeps the home value */
  if (next->a != i) return 0;
  if (a->last[i] != i + 2u) return 0; /* the extension is the only use */
  if (air_exit_has_value(b->exit) && b->result == i) return 0;
  /* Raw asm and pinned registers can name values outside the modeled uses. */
  if (f->nasms || f->npins) return 0;
  const AirCall *c = &f->calls[call->aux];
  if (c->ret_f64 || c->sysv_ret_abi) return 0;
  return 1;
}

/* Result register for slot i of the active ABI view. */
static inline unsigned x64_ret_gpr(const X64Layout *L, unsigned i) {
  return i < L->abi.n_ret_gprs ? (unsigned)L->abi.ret_gprs[i] : 0u;
}
static inline unsigned x64_ret_xmm(const X64Layout *L, unsigned i) {
  return i < L->abi.n_ret_xmms ? (unsigned)L->abi.ret_xmms[i] : 0u;
}
