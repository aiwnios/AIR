/* Small per-function pool. All references are local RIP displacements,
 * independent of section placement. A full table falls back to MOVQ. */
enum { X64_FP_LITERALS = 64, X64_FP_REFS = 256 };
typedef struct {
  uint64_t bits[X64_FP_LITERALS];
  unsigned offset[X64_FP_LITERALS], site[X64_FP_REFS];
  uint8_t width[X64_FP_LITERALS], slot[X64_FP_REFS];
  unsigned count, refs;
} X64FpPool;

static inline int x64_fp_literal(X64Stream *s, X64FpPool *pool, const AirFunction *f,
                                  const AirAllocation *a, unsigned id, unsigned op,
                                  unsigned dst, unsigned lhs, int single) {
  const AirValue *m = f->v + id;
  unsigned width = single ? 4 : 8;
  /* A zero has a short register idiom. Do not turn it or a narrow
   * integer-shaped double into an extra memory read. */
  if (m->op != AIR_IMM || m->type != (single ? AIR_F32 : AIR_F64) ||
      !m->imm || (!single && (m->imm <= UINT32_MAX || m->imm >= UINT64_MAX - INT32_MAX)) ||
      f->c_fp_literals != 1 || pool->refs == X64_FP_REFS ||
      x64_reg_at(a, id, s->value_pos) >= 0) return 0;
  unsigned slot = 0;
  while (slot < pool->count &&
         (pool->bits[slot] != m->imm || pool->width[slot] != width)) ++slot;
  if (slot == X64_FP_LITERALS) return 0;
  if (slot == pool->count) {
    pool->bits[slot] = m->imm;
    pool->width[slot] = (uint8_t)width;
    ++pool->count;
  }
  x64_scalar_op_mem(s, op, dst, lhs, X64_SCALAR_RIP, -1, 0, 0, single);
  pool->site[pool->refs] = s->len - 4;
  pool->slot[pool->refs++] = (uint8_t)slot;
  return 1;
}

static int x64_fp_pool_finish(X64Stream *s, X64FpPool *pool) {
  if (!pool->count) return 1;
  if (!x64_ensure(s, 7 + pool->count * 8)) return 0;
  /* Write doubles first so only the leading pad is needed. No control
   * edge can fall through the final terminator. Fixups are already done. */
  for (unsigned w = 8; w >= 4; w /= 2) {
    for (unsigned i = 0; i < pool->count; ++i) {
      if (pool->width[i] != w) continue;
      while (s->len & (w - 1)) x64_nop(s);
      pool->offset[i] = s->len;
      x64_put(s, pool->bits[i], w);
    }
  }
  for (unsigned i = 0; i < pool->refs; ++i) {
    unsigned site = pool->site[i];
    int64_t d = (int64_t)pool->offset[pool->slot[i]] - site - 4;
    if (d < 0 || d > INT32_MAX || !x64_patch_rel32(s, site, (int32_t)d)) return 0;
  }
  return !s->failed;
}

/* Keep the original data vector in the paired-multiply kernel instead of
 * loading it again after extracting the high key dwords. The first version
 * loans a single unused caller-saved XMM in native SysV AOT functions with
 * no abstract FP/vector homes at all. The ordinary two-scratch allocation
 * and its fallback are unchanged; no callee-save or new spill is required.
 * Check lazily only when a live paired multiply actually reaches emission. */
static int x64_pair_keep_x_reg(const AirFunction *f, const X64Layout *L) {
  if (!(f->x64_opt_flags & AIR_X64_OPT_AGGRESSIVE_AOT) || AIR_X64_WIN64 ||
      L->abi.explicit_profile || L->classic_pop || !f->is_aot || f->x64_no_sse ||
      f->nasms || f->npins || f->ncalls || f->is_vararg ||
      f->has_setjmp || f->x64_gnu_setjmp || f->ret_f64 || f->sysv_ret_abi)
  return -1;
  for (unsigned j = 0; j < f->argc; ++j)
  if (f->param_f64[j]) return -1;
  for (unsigned j = 0; j < f->nvars; ++j)
  if (air_is_xmm_type(f->vars[j].type)) return -1;
  for (unsigned j = 0; j < f->nv; ++j)
  if (air_is_xmm_type(f->v[j].type)) return -1;
  /* No typed SIMD/FP values, incoming XMM arguments, or explicit ABI
   * clobbers can own this native caller-saved register. */
  if (x64_xmm_tmp0 == 13 || x64_xmm_tmp1 == 13) return -1;
  return 13;
}

static inline int x64_region_emit(X64Stream *s, const X64Layout *l, unsigned b,int entry) {
  const X64RaBinding *r = l->holes ? l->holes->residency : NULL;
  if (!r) return 1;
  const unsigned *index = entry ? r->in_index : r->index,
      *length = entry ? r->in_length : r->length;
  if (!index||!index[b])return 1;
  unsigned first = index[b]-1u, n = length[b];
  if (first>r->used||n>r->used-first)return 0;
  for (unsigned j=0;j<n;j++) {
    if (!x64_ensure(s,48))return 0;
    X64RaPlace a = r->steps[first+j].src, d = r->steps[first+j].dst;
    /* tmp2 belongs to the cycle resolver. tmp1, not tmp2, is the
     * encoding scratch for a slot/constant to slot/XMM transfer;
     * x64_xmm_tmp1 breaks vector cycles while x64_xmm_tmp0 encodes slot-to-slot. */
    unsigned from = (unsigned)a.id, to = (unsigned)d.id, t = l->tmp1;
    unsigned vb = d.width ? d.width : a.width;
    if (d.kind==X64_RA_GPR) {
      if (a.kind==X64_RA_GPR)x64_mov(s,to,from);
      else if (a.kind==X64_RA_XMM)x64_movq_f2i(s,to,from,s->use_vex_sse);
      else if (a.kind==X64_RA_SLOT)x64_load_mem(s,to,5,x64_spill_disp(l,(int)from),8,0);
      else x64_imm(s,to,a.id);
    } else if (d.kind==X64_RA_XMM) {
      if (vb) {
        if (a.kind==X64_RA_XMM)x64_vec_mov(s,vb,to,from);
        else if (a.kind==X64_RA_SLOT)x64_vec_load(s,vb,to,5,x64_spill_disp(l,(int)from));
        else return 0;
      } else if (a.kind==X64_RA_XMM)x64_movapd(s,to,from);
      else if (a.kind==X64_RA_SLOT)x64_movsd_load(s,to,5,x64_spill_disp(l,(int)from));
      else {
        if (a.kind==X64_RA_CONST) {
          x64_imm(s,t,a.id);
          from = t;
        }
        x64_movq_i2f(s,to,from,s->use_vex_sse);
      }
    } else if (d.kind==X64_RA_SLOT) {
      int disp = x64_spill_disp(l,(int)to);
      if (vb) {
        if (a.kind==X64_RA_XMM)x64_vec_store(s,vb,from,5,disp);
        else if (a.kind==X64_RA_SLOT) {
          x64_vec_load(s,vb,x64_xmm_tmp0,5,x64_spill_disp(l,(int)from));
          x64_vec_store(s,vb,x64_xmm_tmp0,5,disp);
        } else return 0;
      } else if (a.kind==X64_RA_XMM)x64_movsd_store(s,5,disp,from);
      else {
        if (a.kind==X64_RA_SLOT) {
          x64_load_mem(s,t,5,x64_spill_disp(l,(int)from),8,0);
          from = t;
        }
        if (a.kind==X64_RA_CONST) {
          x64_imm(s,t,a.id);
          from = t;
        }
        x64_store_mem(s,5,disp,from,8);
      }
    } else return 0;
  }
  return !s->failed;
}

static inline int x64_edge_emit(X64Stream *s,const X64Layout *l,unsigned b) {
  return x64_region_emit(s,l,b,0);
}

/* This exact use migrates from the compare instruction to the physical
 * branch. Selection, register interference and emission must agree. */
static inline int x64_terminal_cmp(const AirFunction *f,const AirAllocation *a,const AirBlock *b) {
  if (b->exit!=AIR_JNZ||b->result<b->start||b->result>=b->end||
     (f->v[b->result].op!=AIR_ICMP&&f->v[b->result].op!=AIR_ZERO))return -1;
  if (f->v[b->result].op==AIR_ICMP && a->spill[b->result]==AIR_CMP_SELECT_FUSED && !a->last[b->result])
  return (int)b->result;
  if (a->last[b->result]!=b->end+1u)return -1;
  for (unsigned u=b->result+1;u<b->end;u++)
  if (a->last[u]&&f->v[u].op!=AIR_NOP&&f->v[u].op!=AIR_IMM)return -1;
  return (int)b->result;
}
#include "../x64_ra_branches.h"

/* The residency ledger records a fused comparison's inputs at the exit,
 * not at the AIR_ICMP/AIR_ZERO. Only bypass the result home if that
 * physical read is unique and no other view or edge needs the definition.
 * Keep the normal compare and return selectors (including ABI widening). */
static unsigned x64_exit_call(const AirFunction *f, const AirAllocation *a,
                              const X64Layout *L, unsigned k, int fused_cmp) {
  const AirBlock *b = f->block + k;
  if (b->exit != AIR_JNZ && b->exit != AIR_RET) return UINT32_MAX;
  unsigned id = b->result;
  if (fused_cmp >= 0) {
    const AirValue *cmp = f->v + id;
    if (a->spill[id] == AIR_CMP_SELECT_FUSED ||
        (cmp->op == AIR_ICMP && f->v[cmp->b].op != AIR_IMM)) return UINT32_MAX;
    id = cmp->a;
  }
  if (id < b->start || id >= b->end || f->v[id].op != AIR_CALL ||
      a->reg[id] < 0 || a->spill[id] != -1) return UINT32_MAX;
  const AirCall *c = f->calls + f->v[id].aux;
  const X64RaBinding *ra = L->holes->residency;
  if (c->ret_f64 || c->sysv_ret_abi || c->x64_ms_abi || c->x64_tls_gd ||
      c->x64_preserve_none || c->is_sibling_tail || c->musttail ||
      (b->exit == AIR_RET && (f->ret_f64 || f->sysv_ret_abi)) ||
      (ra->index && ra->index[k]) || !ra->sole_local_read ||
      !ra->sole_local_read(ra->ctx, id, b->end)) return UINT32_MAX;
  /* The only permitted intervening instructions are call-bridge reloads
   * into other registers. No segment program or outgoing edge program. */
  if (L->graph_splits)
  for (unsigned j = ra->bridge_head[id]; j; j = ra->bridge[j].next)
  if (!ra->bridge[j].cls && ra->bridge[j].reg == 0) return UINT32_MAX;
  for (unsigned j = id + 1; j < b->end; ++j) {
    if (x64_has_seg_move_at(f, a, j)) return UINT32_MAX;
    if ((int)j != fused_cmp && f->v[j].op != AIR_IMM && f->v[j].op != AIR_NOP)
    return UINT32_MAX;
  }
  return id;
}

static inline unsigned x64_follow_empty_jmp(const AirFunction *f, const AirAllocation *a,
                                            const X64Layout *L, int allow, unsigned target) {
  if (!allow) return target;
  const X64RaBinding *ra = (L->holes && L->holes->residency)
      ? L->holes->residency : NULL;
  for (unsigned hop = 0; hop < 8 && target < f->nb; hop++) {
    if (ra && ((ra->in_index && ra->in_index[target]) ||
               (ra->index && ra->index[target])))
    break;
    const AirBlock *tb = &f->block[target];
    if (tb->exit != AIR_JMP && tb->exit != AIR_NEXT) break;
    int empty = 1;
    for (unsigned i = tb->start; i < tb->end; i++) {
      if (ra && ra->skip && ra->skip[i]) continue;
      if (x64_has_seg_move_at(f, a, i) || !x64_is_zero_emit_node(f, a, i)) {
        empty = 0;
        break;
      }
    }
    if (!empty) break;
    unsigned nxt = tb->exit == AIR_JMP ? tb->target : target + 1u;
    if (nxt >= f->nb || nxt == target) break;
    target = nxt;
  }
  return target;
}

/* Share the rotate shape with native placement. A match here justifies
 * a register preference. Emission still proves sole uses and preservation. */
static inline int x64_rotate_pair(const AirFunction *f, const AirAllocation *a,
                                  const AirBlock *b, unsigned or_id, unsigned *src,
                                  unsigned *bits, unsigned *count) {
  if (or_id < b->start || or_id >= b->end) return 0;
  const AirValue *v = &f->v[or_id];
  if (v->op != AIR_OR && v->op != AIR_XOR && v->op != AIR_ADD) return 0;
  unsigned w = air_int_width(v->type);
  if (w != 32u && w != 64u) return 0;
  unsigned va = v->a, vb = v->b;
  if (va == vb || va < b->start || va >= or_id || vb < b->start || vb >= or_id) return 0;
  if (a->last[va] != or_id + 1u || a->last[vb] != or_id + 1u) return 0;
  if (a->spill[va] < -1 || a->spill[vb] < -1) return 0;
  if (air_exit_has_value(b->exit) && (b->result == va || b->result == vb)) return 0;
  const AirValue *sa = &f->v[va], *sb = &f->v[vb];
  unsigned shl_id, shr_id;
  if (sa->op == AIR_SHL && sb->op == AIR_SHR) {
    shl_id = va;
    shr_id = vb;
  }
  else if (sa->op == AIR_SHR && sb->op == AIR_SHL) {
    shl_id = vb;
    shr_id = va;
  }
  else return 0;
  const AirValue *shl = &f->v[shl_id], *shr = &f->v[shr_id];
  if (shl->a != shr->a) return 0;
  unsigned x = shl->a;
  if (air_int_width(shl->type) != w || air_int_width(shr->type) != w ||
      air_int_width(f->v[x].type) != w)
  return 0;
  if (f->v[shl->b].op != AIR_IMM || f->v[shr->b].op != AIR_IMM) return 0;
  uint64_t c_shl = f->v[shl->b].imm, c_shr = f->v[shr->b].imm;
  if (!c_shl || !c_shr || c_shl >= w || c_shr >= w || c_shl + c_shr != w) return 0;
  unsigned s1 = va < vb ? va : vb;
  if (or_id - s1 > 16u) return 0;
  *src = x;
  *bits = w;
  *count = (unsigned)c_shr;
  return 1;
}

/* Match `(x << c1) | (x >> c2)` (or `^` / `+`) with `c1 + c2 == width`
 * (32 or 64) where both shifts are single-use local values and `x`'s GPR is
 * preserved intact until `or_id`. Emits `rorx` (BMI2) or `ror`. */
static inline int x64_try_fold_rotate(const AirFunction *f, const AirAllocation *a,
                                      const X64Layout *L, const AirBlock *b,
                                      unsigned or_id, unsigned *src_reg_out,
                                      unsigned *bits_out, unsigned *ror_cnt_out,
                                      unsigned *s1_out, unsigned *s2_out) {
  unsigned x, w, c_shr;
  if (!x64_rotate_pair(f, a, b, or_id, &x, &w, &c_shr)) return 0;
  unsigned va = f->v[or_id].a, vb = f->v[or_id].b;
  unsigned s1 = va < vb ? va : vb, s2 = va < vb ? vb : va;
  const X64RaBinding *ra = (L->holes
                            && L->holes->residency)
      ? L->holes->residency : NULL;
  if (ra) {
    if (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, va, or_id) ||
        !ra->sole_local_read(ra->ctx, vb, or_id))
    return 0;
  }
  int xr = x64_optional_reg(L, a, x, s1);
  if (xr < 0 || (unsigned)xr == L->tmp0 || (unsigned)xr == L->tmp1 || (unsigned)xr == L->tmp2)
  return 0;
  int xre = x64_optional_reg(L, a, x, or_id);
  if (xre >= 0 && xre != xr) return 0;
  if (x64_has_seg_move_at(f, a, or_id)) return 0;
  for (unsigned j = s1 + 1u; j < or_id; j++) {
    if (x64_has_seg_move_at(f, a, j)) return 0;
    if (j == s2) continue;
    const AirValue *u = &f->v[j];
    if (a->last[j] && (x64_val_refs_id(u, va) || x64_val_refs_id(u, vb))) return 0;
    if ((ra && ra->skip && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    if (!x64_mem_fold_pure_op(u->op) && u->op != AIR_LOAD && u->op != AIR_VGET) return 0;
    if (a->reg[j] == xr) return 0;
    if (ra && ra->loc_at) {
      int rj = -1, spj = -1;
      if (ra->loc_at(ra->ctx, j, j, 1, &rj, &spj) > 0 && rj == xr) return 0;
    }
    if ((u->op == AIR_SHL || u->op == AIR_SHR || u->op == AIR_SAR) &&
        f->v[u->b].op != AIR_IMM && xr == 1)
    return 0;
  }
  if (src_reg_out) *src_reg_out = (unsigned)xr;
  if (bits_out) *bits_out = w;
  if (ror_cnt_out) *ror_cnt_out = (unsigned)c_shr;
  if (s1_out) *s1_out = s1;
  if (s2_out) *s2_out = s2;
  return 1;
}

/* Check if a single-use GPR value `i` immediately feeds an AIR_VSET (whose
 * AirVar lives in a GPR home) or a pure non-widening AIR_COPY (whose dest is a
 * GPR), so `i` can compute directly into that destination register and elide
 * the copy instruction. */
static inline unsigned x64_vset_retarget_home(X64Stream *s, const AirFunction *f,
                                              const AirAllocation *a, const X64Layout *L,
                                              const AirBlock *b, unsigned i,
                                              int flags_copy, const uint8_t *var_zext,
                                              const uint8_t *var_sext,
                                              unsigned *vreg_out) {
  const AirValue *v = &f->v[i];
  if (air_is_xmm_type(v->type) || v->type == AIR_SVEC) return UINT32_MAX;
  if (a->last[i] <= i + 1u || a->last[i] > b->end) return UINT32_MAX;
  unsigned vs = a->last[i] - 1u;
  if ((int)vs == flags_copy) return UINT32_MAX;
  const AirValue *uv = &f->v[vs];
  if ((uv->op != AIR_VSET && uv->op != AIR_COPY) || uv->a != i)
  return UINT32_MAX;
  if (air_exit_has_value(b->exit) && b->result == i) return UINT32_MAX;
  if (x64_has_seg_move_at(f, a, vs)) return UINT32_MAX;
  int home = -1, spill = -1;
  x64_selected_home(s, a, L, i, 1, &home, &spill);
  if (home < 0 || spill >= 0) return UINT32_MAX;
  const X64RaBinding *ra = (L->holes
                            && L->holes->residency)
      ? L->holes->residency : NULL;
  if (ra && ra->skip && ra->skip[vs]) return UINT32_MAX;
  if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i, vs)))
  return UINT32_MAX;
  int vr = -1, vsp = -1;
  if (uv->op == AIR_VSET) {
    unsigned vid = (unsigned)uv->imm;
    if (vid >= f->nvars || air_is_xmm_type(f->vars[vid].type) ||
        f->vars[vid].type == AIR_SVEC)
    return UINT32_MAX;
    x64_var_home(a, L, vs, vid, &vr, &vsp);
  } else {
    /* AIR_COPY: must be a pure GPR copy (not widening SEXT/ZEXT). */
    if (air_is_xmm_type(uv->type) || uv->type == AIR_SVEC) return UINT32_MAX;
    if (air_int_width(uv->type) == 64u && air_int_width(v->type) == 32u) {
      if (air_int_signed(v->type)) {
        if (!x64_val_phys_sext(f, var_sext, i, 4)) return UINT32_MAX;
      } else {
        if (!x64_val_phys_zext(f, var_zext, i, 4)) return UINT32_MAX;
      }
    }
    unsigned saved_pos = s->value_pos;
    s->value_pos = vs;
    x64_selected_home(s, a, L, vs, 1, &vr, &vsp);
    s->value_pos = saved_pos;
    if (vsp >= 0) return UINT32_MAX;
  }
  if (vr < 0 || (unsigned)vr == L->tmp0 || (unsigned)vr == L->tmp1 ||
      (unsigned)vr == L->tmp2 || vr == home)
  return UINT32_MAX;
  for (unsigned j = i + 1u; j < vs; j++) {
    if (x64_has_seg_move_at(f, a, j)) return UINT32_MAX;
    if ((ra && ra->skip && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    /* Pure address-of-symbol ops read no registers; allow if they do not write vr. */
    if ((f->v[j].op == AIR_DATA_ADDR || f->v[j].op == AIR_FRAME_ADDR ||
         f->v[j].op == AIR_SHORT_ADDR) && a->reg[j] != vr) {
      if (ra && ra->loc_at) {
        int rj = -1, spj = -1;
        if (ra->loc_at(ra->ctx, j, j, 1, &rj, &spj) > 0 && rj == vr) return UINT32_MAX;
      }
      continue;
    }
    return UINT32_MAX;
  }
  *vreg_out = (unsigned)vr;
  return vs;
}

/* Direct-to-consumer register retargeting: when single-use GPR producer `i`
 * feeds an immediately-adjacent destructive 2-op GPR ALU `u` (zero emitted
 * instructions between `i` and `u`) whose destination GPR `vr` does not
 * collide with `u`'s other operand, compute `i` directly into `vr` and
 * redirect `x64_read_gpr(i)` -> `vr`, eliminating `mov home, vr` before `u`. */
static inline int x64_alu_retarget_home(X64Stream *s, const AirFunction *f,
                                        const AirAllocation *a, const X64Layout *L,
                                        const AirBlock *b, unsigned i,
                                        int flags_copy, const uint8_t *var_zext,
                                        const uint8_t *var_sext,
                                        unsigned *vreg_out) {
  if (L->redir_val != UINT32_MAX) return 0;
  const AirValue *v = &f->v[i];
  if (air_is_xmm_type(v->type) || v->type == AIR_SVEC) return 0;
  if (a->last[i] <= i + 1u || a->last[i] > b->end) return 0;
  unsigned u = a->last[i] - 1u;
  if (u >= b->end || (air_exit_has_value(b->exit) && b->result == i)) return 0;
  if (x64_has_seg_move_at(f, a, u)) return 0;
  int home = -1, spill = -1;
  x64_selected_home(s, a, L, i, 1, &home, &spill);
  if (home < 0 || spill >= 0) return 0;
  const X64RaBinding *ra = (L->holes
                            && L->holes->residency)
      ? L->holes->residency : NULL;
  if (ra && ra->skip && ra->skip[u]) return 0;
  if (ra && (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i, u))) return 0;
  for (unsigned j = i + 1u; j < u; j++) {
    if (x64_has_seg_move_at(f, a, j)) return 0;
    if ((ra && ra->skip && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    return 0;
  }
  const AirValue *uv = &f->v[u];
  if (air_is_xmm_type(uv->type) || uv->type == AIR_SVEC) return 0;
  int is_bin = 0, commutes = 0;
  switch (uv->op) {
    case AIR_ADD : case AIR_AND : case AIR_OR : case AIR_XOR : case AIR_MUL :
    if (uv->op == AIR_ADD && x64_addr_plan_at(L, u, 0)) return 0;
    is_bin = 1;
    commutes = 1;
    break;
    case AIR_SUB :
    if (x64_addr_plan_at(L, u, 0)) return 0;
    is_bin = 1;
    break;
    case AIR_SHL : case AIR_SHR : case AIR_SAR :
    if (uv->a != i || f->v[uv->b].op != AIR_IMM) return 0;
    break;
    case AIR_NEG : case AIR_BNOT :
    if (uv->a != i) return 0;
    break;
    case AIR_CALL : {
      const AirCall *c = &f->calls[uv->aux];
      if (c->is_short || uv->a != i || c->is_self_tail || c->is_sibling_tail ||
        c->x64_ms_abi || c->x64_tls_gd || !x64_parallel_call_ok(f, L, c))
      return 0;
      if (c->has_vargc_val && c->vargc_val == i) return 0;
      for (unsigned q = 0; q < c->nargs; q++)
      if (f->call_args[c->arg_start + q].val == i) return 0;
      *vreg_out = L->tmp1;
      return 1;
    }
    default :
    return 0;
  }
  if (is_bin) {
    if (uv->a == uv->b) return 0;
    if (uv->a != i && (!commutes || uv->b != i)) return 0;
    if ((uv->op == AIR_OR || uv->op == AIR_XOR || uv->op == AIR_ADD) &&
        x64_try_fold_rotate(f, a, L, b, u, NULL, NULL, NULL, NULL, NULL))
    return 0;
  }
  unsigned saved_pos = s->value_pos;
  s->value_pos = u;
  int vr = -1, vsp = -1;
  unsigned u_vset_r = 0;
  if (x64_vset_retarget_home(s, f, a, L, b, u, flags_copy, var_zext, var_sext, &u_vset_r) != UINT32_MAX) {
    vr = (int)u_vset_r;
  } else {
    x64_selected_home(s, a, L, u, 1, &vr, &vsp);
  }
  if (vr < 0 || vsp >= 0 || vr == home ||
      (unsigned)vr == L->tmp0 || (unsigned)vr == L->tmp1 || (unsigned)vr == L->tmp2) {
    s->value_pos = saved_pos;
    return 0;
  }
  if (is_bin) {
    unsigned other = (uv->a == i) ? uv->b : uv->a;
    const AirValue *ov = &f->v[other];
    if (ov->op == AIR_IMM) {
      if (uv->op == AIR_MUL) {
        int is_i32 = air_int_width(uv->type) == 32;
        if (!is_i32 && ((int64_t)ov->imm < INT32_MIN || (int64_t)ov->imm > INT32_MAX)) {
          s->value_pos = saved_pos;
          return 0;
        }
      }
    } else {
      /* Reject if `other` is in `vr`, spilled, or could fold a memory operand whose base/idx is `vr`. */
      int or_ = -1, osp = -1;
      x64_selected_home(s, a, L, other, 0, &or_, &osp);
      if (or_ < 0 || or_ == vr || x64_reg_at(a, other, u) == vr ||
          ov->op == AIR_LOAD || ov->op == AIR_VGET ||
          ov->op == AIR_ZEXT || ov->op == AIR_SEXT || ov->op == AIR_COPY) {
        s->value_pos = saved_pos;
        return 0;
      }
    }
  }
  s->value_pos = saved_pos;
  *vreg_out = (unsigned)vr;
  return 1;
}

/* Match 16-bit bytecode dispatch unpack:
 *   i  = LOAD u16 [addr]
 *   i1 = ZEXT(i, 1)  or  AND(i, 0xff)
 *   i2 = SHR(i, imm) (1 <= imm < 16)
 *   i3 = COPY(i2) or VSET(vid, i2)  with GPR dest `vreg`
 * Computing `i` directly into `vreg` eliminates the `mov %rcx, %vreg` copy. */
static inline int x64_dispatch_unpack_vset(X64Stream *s, const AirFunction *f,
                                           const AirAllocation *a, const X64Layout *L,
                                           const AirBlock *b, unsigned i,
                                           int flags_copy,
                                           unsigned *zext_out, unsigned *shr_out,
                                           unsigned *vset_out, unsigned *vreg_out) {
  const AirValue *v = &f->v[i];
  if (v->op != AIR_LOAD || ((unsigned)v->aux & 32u) || ((unsigned)v->aux & 16u) ||
      ((unsigned)v->aux & 15u) != 2u)
  return 0;
  int home = -1, spill = -1;
  x64_selected_home(s, a, L, i, 1, &home, &spill);
  if (home < 0 || spill >= 0) return 0;
  const X64RaBinding *ra = (L->holes
                            && L->holes->residency)
      ? L->holes->residency : NULL;
  unsigned i1 = UINT32_MAX, i2 = UINT32_MAX, i3 = UINT32_MAX;
  for (unsigned j = i + 1u; j < b->end; j++) {
    if (x64_has_seg_move_at(f, a, j)) return 0;
    if ((ra && ra->skip && ra->skip[j]) || x64_is_zero_emit_node(f, a, j)) continue;
    if (i1 == UINT32_MAX) {
      i1 = j;
      continue;
    }
    if (i2 == UINT32_MAX) {
      i2 = j;
      continue;
    }
    if (i3 == UINT32_MAX) {
      i3 = j;
      break;
    }
  }
  if (i3 == UINT32_MAX || (int)i3 == flags_copy) return 0;
  const AirValue *v1 = &f->v[i1], *v2 = &f->v[i2], *v3 = &f->v[i3];
  int ok1 = (v1->op == AIR_ZEXT && v1->a == i && v1->aux == 1) ||
  (v1->op == AIR_AND && v1->a == i && f->v[v1->b].op == AIR_IMM &&
      f->v[v1->b].imm == 0xffu) ||
  (v1->op == AIR_AND && v1->b == i && f->v[v1->a].op == AIR_IMM &&
      f->v[v1->a].imm == 0xffu);
  if (!ok1) return 0;
  if (v2->op != AIR_SHR || v2->a != i || f->v[v2->b].op != AIR_IMM) return 0;
  uint64_t sh = f->v[v2->b].imm;
  if (!sh || sh >= 16u) return 0;
  if ((v3->op != AIR_VSET && v3->op != AIR_COPY) || v3->a != i2) return 0;
  if (a->last[i] != i2 + 1u || a->last[i2] != i3 + 1u) return 0;
  if (air_exit_has_value(b->exit) && (b->result == i || b->result == i2)) return 0;
  if (ra) {
    if (!ra->sole_local_read || !ra->sole_local_read(ra->ctx, i2, i3)) return 0;
    if (ra->loc_at) {
      int r_end = -1, sp_end = -1;
      if (ra->loc_at(ra->ctx, i, b->end, 2, &r_end, &sp_end) > 0) return 0;
    }
  }
  int vr = -1, vsp = -1;
  if (v3->op == AIR_VSET) {
    unsigned vid = (unsigned)v3->imm;
    if (vid >= f->nvars || air_is_xmm_type(f->vars[vid].type) ||
        f->vars[vid].type == AIR_SVEC)
    return 0;
    x64_var_home(a, L, i3, vid, &vr, &vsp);
  } else {
    if (air_is_xmm_type(v3->type) || v3->type == AIR_SVEC) return 0;
    /* Result of SHR(u16, 1..15) is always in [0, 0x7fff], already zext+sext. */
    unsigned saved_pos = s->value_pos;
    s->value_pos = i3;
    x64_selected_home(s, a, L, i3, 1, &vr, &vsp);
    s->value_pos = saved_pos;
    if (vsp >= 0) return 0;
  }
  if (vr < 0 || (unsigned)vr == L->tmp0 || (unsigned)vr == L->tmp1 ||
      (unsigned)vr == L->tmp2)
  return 0;
  /* Ensure i1 does not clobber vreg. */
  int r1 = a->reg[i1];
  if (ra && ra->loc_at) {
    int rr = -1, sp1 = -1;
    if (ra->loc_at(ra->ctx, i1, i1, 1, &rr, &sp1) > 0) r1 = rr;
  }
  if (r1 < 0 || r1 == vr) return 0;
  *zext_out = i1;
  *shr_out = i2;
  *vset_out = i3;
  *vreg_out = (unsigned)vr;
  return 1;
}

typedef struct {
  AirX64IcachePlan icache;
  unsigned *label_dest;
  uint8_t *reach;
  unsigned *guard_switch_end;
  unsigned *owned_order;
  X64PgoFixup *heap_fix;
  uint8_t *var_zext;
  uint8_t *var_sext;
  X64RbpCache rbp_cache;
} X64GenScratch;

static inline void x64_gen_scratch_dispose(X64GenScratch *sc) {
  air_x64_icache_plan_dispose(&sc->icache);
  free(sc->label_dest);
  free(sc->reach);
  free(sc->guard_switch_end);
  free(sc->owned_order);
  free(sc->heap_fix);
  free(sc->var_zext);
  free(sc->var_sext);
  memset(sc, 0, sizeof *sc);
}

/* Collect pure zero-byte ELF label anchors (computed-goto targets) on AOT
 * functions. Every raw record must be a zero-byte block-entry ELF label with
 * no side effects or clobbers; works at both -O2 and -O3. */
static inline int x64_collect_elf_labels(const AirFunction *f, unsigned *dest) {
  if (!f->is_aot || !f->nasms || !f->asms || f->nasms > f->nb) return 0;
  uint8_t small[256];
  uint8_t *seen = f->nasms <= sizeof small ? small : (uint8_t *)calloc(f->nasms, 1);
  if (!seen) return 0;
  if (seen == small) memset(seen, 0, f->nasms);
  unsigned labels = 0;
  int ok = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op != AIR_RAW_ASM) continue;
      if (i != b->start || (unsigned)v->aux >= f->nasms || seen[v->aux]) goto done;
      const AirRawAsm *m = &f->asms[v->aux];
      if (!air_x64_elf_label(m) || m->contract || m->memory ||
          m->flags_read || m->flags_written || m->gpr_inputs || m->gpr_outputs ||
          m->gpr_clobbers || m->fpr_clobbers || m->gpr_pinned || m->fpr_pinned)
      goto done;
      seen[v->aux] = 1;
      ++labels;
      if (dest) dest[k] = 1;
    }
  }
  ok = (labels == f->nasms);
  done :
  if (seen != small) free(seen);
  return ok;
}

/* Compute exact block reachability for AOT emission: block 0, any AIR_LADDR
 * target, and any certified closed ELF label (computed-goto target) are roots.
 * Returns a malloc'd nb-byte mask iff at least one block is unreachable. */
static inline uint8_t *x64_compute_reachable_blocks(const AirFunction *f,
                                                    const unsigned *label_dest) {
  unsigned nb = f->nb;
  if (nb < 2) return NULL;
  uint8_t *reach = (uint8_t *)calloc(nb, 1);
  unsigned *q = (unsigned *)malloc(nb * sizeof *q);
  if (!reach || !q) {
    free(reach);
    free(q);
    return NULL;
  }
  unsigned head = 0, tail = 0;
  reach[0] = 1;
  q[tail++] = 0;
  if (label_dest) {
    for (unsigned k = 1; k < nb; k++) {
      if (label_dest[k] && !reach[k]) {
        reach[k] = 1;
        q[tail++] = k;
      }
    }
  }
  for (unsigned i = 0; i < f->nv; i++) {
    if (f->v[i].op == AIR_LADDR && (unsigned)f->v[i].aux < nb) {
      unsigned tb = (unsigned)f->v[i].aux;
      if (!reach[tb]) {
        reach[tb] = 1;
        q[tail++] = tb;
      }
    }
  }
  while (head < tail) {
    unsigned k = q[head++];
    const AirBlock *b = &f->block[k];
    if (b->exit == AIR_NEXT) {
      if (k + 1 < nb && !reach[k + 1]) {
        reach[k + 1] = 1;
        q[tail++] = k + 1;
      }
    } else if (b->exit == AIR_JMP) {
      if (b->target < nb && !reach[b->target]) {
        reach[b->target] = 1;
        q[tail++] = b->target;
      }
    } else if (b->exit == AIR_JNZ) {
      unsigned ft = air_jnz_false(b, k);
      if (ft < nb && !reach[ft]) {
        reach[ft] = 1;
        q[tail++] = ft;
      }
      if (b->target < nb && !reach[b->target]) {
        reach[b->target] = 1;
        q[tail++] = b->target;
      }
    } else if (b->exit == AIR_SWITCH && f->switches && b->target < f->nswitches) {
      const AirSwitch *sw = &f->switches[b->target];
      if (sw->default_block < nb && !reach[sw->default_block]) {
        reach[sw->default_block] = 1;
        q[tail++] = sw->default_block;
      }
      for (unsigned j = 0; j < sw->count; j++) {
        unsigned tb = f->switch_cases[sw->start + j].block;
        if (tb < nb && !reach[tb]) {
          reach[tb] = 1;
          q[tail++] = tb;
        }
      }
    }
  }
  free(q);
  if (tail == nb) {
    free(reach);
    return NULL;
  }
  return reach;
}

/* Pre-prologue fast-return shrink-wrap: when block[0] is a side-effect-free
 * early-return guard on an incoming SysV register argument (e.g. `if (!r) return 1;`),
 * emit a frameless 3-insn check before pushing callee-saved registers or allocating
 * the stack frame. Leaves normal block[0] and all fixups untouched. */
static int x64_trace_entry_arg(const AirFunction *f, const X64Layout *L,
                               const AirBlock *b0, unsigned id,
                               unsigned *arg_p_out, unsigned *width_out,
                               int *is_sext_out) {
  unsigned w = 8;
  int sext = 0;
  for (unsigned hop = 0; hop < 8 && id >= b0->start && id < b0->end; hop++) {
    const AirValue *v = &f->v[id];
    if (v->op == AIR_COPY) {
      id = v->a;
      continue;
    }
    if (v->op == AIR_ZEXT && v->aux == 4) {
      if (w == 8) {
        w = 4;
        sext = 0;
      }
      id = v->a;
      continue;
    }
    if (v->op == AIR_SEXT && v->aux == 4) {
      if (w == 8) {
        w = 4;
        sext = 1;
      }
      id = v->a;
      continue;
    }
    if (v->op == AIR_VGET) {
      unsigned found = UINT32_MAX;
      for (unsigned j = id; j-- > b0->start;)
      if (f->v[j].op == AIR_VSET && f->v[j].imm == v->imm) {
        found = f->v[j].a;
        break;
      }
      if (found == UINT32_MAX) return 0;
      id = found;
      continue;
    }
    if (v->op == AIR_ARG && v->imm < 6 && L->arg_is_reg[v->imm] &&
        !f->param_f64[v->imm] && !air_x64_vec_arg_bytes(f->param_f64[v->imm])) {
      *arg_p_out = (unsigned)v->imm;
      *width_out = w;
      *is_sext_out = sext;
      return 1;
    }
    return 0;
  }
  return 0;
}

static int x64_entry_fast_ret_target(const AirFunction *f, const X64Layout *L,
                                     unsigned blk, int *is_imm_out, uint64_t *imm_out,
                                     unsigned *arg_p_out, unsigned *arg_w_out, int *arg_sext_out) {
  const AirBlock *b0 = &f->block[0];
  for (unsigned hop = 0; hop < 8 && blk < f->nb; hop++) {
    const AirBlock *tb = &f->block[blk];
    if (tb->start == tb->end && tb->exit == AIR_JMP && tb->target < f->nb && tb->target != blk) {
      blk = tb->target;
      continue;
    }
    if (tb->exit != AIR_RET) return 0;
    for (unsigned j = tb->start; j < tb->end; j++) {
      AirOp op = f->v[j].op;
      if (op != AIR_IMM && op != AIR_COPY && op != AIR_NOP && op != AIR_VGET &&
          op != AIR_ZEXT && op != AIR_SEXT)
      return 0;
    }
    unsigned rid = tb->result;
    if (rid < tb->start || rid >= tb->end) return 0;
    const AirValue *rv = &f->v[rid];
    if (air_is_float_type(rv->type) || rv->type == AIR_SVEC) return 0;
    if (rv->op == AIR_IMM && rv->symbol_kind == AIR_SYMBOL_NONE &&
        ((int64_t)rv->imm >= INT32_MIN && (int64_t)rv->imm <= INT32_MAX ||
         rv->imm <= UINT32_MAX)) {
      *is_imm_out = 1;
      *imm_out = rv->imm;
      return 1;
    }
    if (rv->op == AIR_VGET) {
      unsigned found = UINT32_MAX;
      for (unsigned j = b0->end; j-- > b0->start;)
      if (f->v[j].op == AIR_VSET && f->v[j].imm == rv->imm) {
        found = f->v[j].a;
        break;
      }
      if (found != UINT32_MAX &&
          x64_trace_entry_arg(f, L, b0, found, arg_p_out, arg_w_out, arg_sext_out)) {
        *is_imm_out = 0;
        return 1;
      }
    }
    return 0;
  }
  return 0;
}

static void x64_emit_entry_fast_guard(X64Stream *s, const AirFunction *f, const X64Layout *L) {
#if AIR_X64_WIN64
  (void)s;
  (void)f;
  (void)L;
#else
  if (!f->heavy_opt || !f->is_aot) return;
  if (L->leaf_noframe || (L->n_saved_gprs == 0 && L->frame_sub <= 0)) return;
  if (air_function_feature_enabled(f, AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN) ||
      f->x64_cfi || (f->x64_debug && !(L->holes && L->holes->residency)) || f->extra_frame || f->has_setjmp ||
      f->x64_gnu_setjmp || f->nasms || f->npins || f->is_vararg ||
      f->x64_realign_rsp || L->classic_pop || L->abi.explicit_profile ||
      f->c_preserve_none == 2 || f->nb < 2 || f->block[0].exit != AIR_JNZ ||
      f->sysv_ret_abi || f->ret_f64)
  return;
  /* Ensure block[0] is never a jump target. */
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *bk = &f->block[k];
    if (air_block_targets_entry(bk, k)) return;
    if (bk->exit == AIR_SWITCH && f->switches && bk->target < f->nswitches) {
      const AirSwitch *sw = &f->switches[bk->target];
      if (sw->default_block == 0) return;
      for (unsigned ci = 0; ci < sw->count; ci++)
      if (f->switch_cases[sw->start + ci].block == 0) return;
    }
    if (bk->exit == AIR_JMPI) return;
  }
  const AirBlock *b0 = &f->block[0];
  /* Verify block[0] has no side effects or trapping memory loads before JNZ. */
  for (unsigned j = b0->start; j < b0->end; j++) {
    AirOp op = f->v[j].op;
    switch (op) {
      case AIR_ARG : case AIR_IMM : case AIR_COPY : case AIR_NOP :
      case AIR_ZEXT : case AIR_SEXT : case AIR_ZERO : case AIR_ICMP :
      case AIR_VGET : case AIR_VSET : case AIR_FRAME_ADDR : case AIR_DATA_ADDR :
      break;
      default :
      return;
    }
  }
  int is_imm = 0, arg_sext = 0, ret_on_true = 0;
  uint64_t ret_imm = 0;
  unsigned ret_arg_p = 0, ret_arg_w = 8;
  unsigned b0_ft = air_jnz_false(b0, 0);
  if (b0_ft >= f->nb || b0->target == b0_ft) return;
  if (x64_entry_fast_ret_target(f, L, b0->target, &is_imm, &ret_imm,
                                &ret_arg_p, &ret_arg_w, &arg_sext)) {
    ret_on_true = 1;
  } else if (x64_entry_fast_ret_target(f, L, b0_ft, &is_imm, &ret_imm,
                                       &ret_arg_p, &ret_arg_w, &arg_sext)) {
    ret_on_true = 0;
  } else {
    return;
  }
  unsigned cid = b0->result;
  if (cid < b0->start || cid >= b0->end) return;
  const AirValue *cv = &f->v[cid];
  unsigned arg_p = 0, cmp_w = 8;
  int cmp_sext = 0, is_test = 0;
  int32_t cmp_imm = 0;
  unsigned cc_true = 0;
  if (cv->op == AIR_ZERO) {
    if (!x64_trace_entry_arg(f, L, b0, cv->a, &arg_p, &cmp_w, &cmp_sext)) return;
    is_test = 1;
    cc_true = 0x4u /* je */;
  } else if (cv->op == AIR_ICMP) {
    unsigned lhs = cv->a, rhs = cv->b;
    AirCc acc = (AirCc)cv->aux;
    if (rhs < b0->start || rhs >= b0->end || f->v[rhs].op != AIR_IMM) return;
    int64_t iv = (int64_t)f->v[rhs].imm;
    if (iv < INT32_MIN || iv > INT32_MAX) return;
    if (!x64_trace_entry_arg(f, L, b0, lhs, &arg_p, &cmp_w, &cmp_sext)) return;
    if (cmp_w == 4) {
      int eq_ne = (acc == AIR_CC_EQ || acc == AIR_CC_NE);
      int uns_ok = !cmp_sext && iv >= 0 && (acc == AIR_CC_ULT
          || acc == AIR_CC_ULE ||
          acc == AIR_CC_UGT || acc == AIR_CC_UGE);
      int sgn_ok = cmp_sext && (acc == AIR_CC_SLT || acc == AIR_CC_SLE ||
          acc == AIR_CC_SGT || acc == AIR_CC_SGE);
      if (!eq_ne && !uns_ok && !sgn_ok) return;
    }
    cmp_imm = (int32_t)iv;
    is_test = (cmp_imm == 0 && (acc == AIR_CC_EQ || acc == AIR_CC_NE));
    cc_true = x64_cc_from_air(acc);
  } else {
    if (!x64_trace_entry_arg(f, L, b0, cid, &arg_p, &cmp_w, &cmp_sext)) return;
    is_test = 1;
    cc_true = 0x5u /* jne */;
  }
  unsigned reg = (unsigned)L->abi.int_args[arg_p];
  unsigned cc_ret = ret_on_true ? cc_true : (cc_true ^ 1u);
  if (is_test) {
    x64_put_rex_opt(s, cmp_w == 8, reg, 0, reg);
    x64_put(s, 0x85, 1); /* test reg, reg */
    x64_put(s, x64_modrm(reg, reg), 1);
  } else {
    x64_alu_imm_width(s, 7 /* cmp */, reg, cmp_imm, cmp_w == 8);
  }
  x64_put(s, (uint8_t)(0x70u | (cc_ret ^ 1u)), 1); /* j!cc_ret rel8 */
  unsigned patch = s->len;
  x64_put(s, 0, 1);
  if (is_imm) {
    if (ret_imm == 0) x64_zero(s, 0);
    else x64_imm(s, 0, ret_imm);
  } else {
    unsigned sr = (unsigned)L->abi.int_args[ret_arg_p];
    if (ret_arg_w == 4 && !arg_sext) x64_zext(s, 0, sr, 4);
    else if (ret_arg_w == 4 && arg_sext) x64_sext(s, 0, sr, 4);
    else x64_mov(s, 0, sr);
  }
  x64_ret(s);
  if (!s->failed && patch < s->len)
  s->bytes[patch] = (uint8_t)(s->len -(patch + 1u));
#endif
}
