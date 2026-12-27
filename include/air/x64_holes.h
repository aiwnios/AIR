#pragma once

/* The two scans share a read-only interference index. Bits 0..15 are
 * GPRs, 16..31 XMMs. Only physically assigned cross-block homes enter
 * these palettes. The usual pools still exclude them unconditionally. */
static unsigned x64_hole_bit(const AirFunction *f, const AirAllocation *a, const AirValue *v,
                             unsigned prefix) {
  if ((v->op != AIR_VSET && v->op != AIR_VGET) || v->imm >= prefix)
    return 0;
  int r = a->var_reg[v->imm];
  return r < 0 ? 0 : 1u << (r + 16 * !!air_is_xmm_type(f->vars[v->imm].type));
}

/* The existing frame proof has already checked aliases and must-def.
 * A frame home may borrow a color when every block using that slot
 * initializes it locally and has the entire color free. Reserving the
 * whole block also covers later folding and delayed load snapshots. */
static void x64_hole_frames(const AirFunction *f, const AirAllocation *a, X64Layout *l,
                            unsigned prefix, uint64_t candidates) {
  X64Holes *h = l->holes;
  unsigned busy_stk[X64_FRAME_BLOCKS_STK];
  uint64_t used_stk[X64_FRAME_BLOCKS_STK];
  unsigned *busy = busy_stk;
  uint64_t *used = used_stk;
  int on_heap = f->nb > X64_FRAME_BLOCKS_STK;
  if (on_heap) {
    busy = (unsigned *)calloc(f->nb, sizeof *busy);
    used = (uint64_t *)calloc(f->nb, sizeof *used);
    if (!busy || !used) { free(busy); free(used); return; }
  } else {
    memset(used_stk, 0, (size_t)f->nb * sizeof *used_stk);
  }
  for (unsigned b = 0; b < f->nb; ++b) {
    busy[b] = h->out[b];
    for (unsigned i = f->block[b].start; i < f->block[b].end; ++i) {
      const AirValue *v = f->v + i;
      busy[b] |= x64_hole_bit(f, a, v, prefix);
      if ((v->op != AIR_LOAD && v->op != AIR_STORE) || !a->last[i] ||
          f->v[v->a].op != AIR_FRAME_ADDR)
        continue;
      int64_t off = (int64_t)f->v[v->a].imm;
      int slot = l->n_frame_slots
          ? x64_frame_slot_sparse(l->frame_slot_offs, l->n_frame_slots, off)
          : x64_frame_slot(f, off);
      if (slot < 0)
        continue;
      uint64_t bit = UINT64_C(1) << slot;
      if (v->op == AIR_LOAD && !(used[b] & bit))
        candidates &= ~bit;
      used[b] |= bit;
    }
  }
  for (; candidates; candidates &= candidates - 1) {
    unsigned slot = __builtin_ctzll(candidates), available = h->palette[0] & (h->regional_splits ? a->saved_gprs : ~0u);
    uint64_t bit = UINT64_C(1) << slot;
    for (unsigned b = 0; b < f->nb; ++b)
      if (used[b] & bit)
        available &= ~busy[b];
    if (!available)
      continue;
    unsigned r = __builtin_ctz(available);
    l->frame_regs[slot] = r;
    l->registered_frame_slots |= bit;
    ++h->frames;
    for (unsigned b = 0; b < f->nb; ++b)
      if (used[b] & bit) {
        busy[b] |= 1u << r;
        h->out[b] |= 1u << r;
      }
  }
  if (on_heap) { free(busy); free(used); }
}

/* Some front ends stage call arguments in private named slots. Prove
 * that every access is in one block and that the first access defines
 * the slot. var_slot is free scratch after ranking and before numbering.
 * Never independently promote a spill chosen by the cross-block solver. */
static void x64_hole_vars(const AirFunction *f, AirAllocation *a, X64Holes *h,
                          unsigned prefix, uint16_t incoming_gpr_mask,
                          uint16_t incoming_xmm_mask) {
  for (unsigned v = prefix; v < f->nvars; ++v)
    a->var_slot[v] = -1;
  for (unsigned b = 0; b < f->nb; ++b)
    for (unsigned i = f->block[b].start; i < f->block[b].end; ++i) {
      const AirValue *v = f->v + i;
      if ((v->op != AIR_VGET && v->op != AIR_VSET) || v->imm < prefix)
        continue;
      int *owner = a->var_slot + v->imm;
      if (*owner == -1 && v->op == AIR_VSET && a->last[i])
        *owner = (int)b;
      if (*owner != (int)b || v->aux || v->type != f->vars[v->imm].type)
        *owner = -2;
    }
  for (unsigned b = 0; b < f->nb; ++b) {
    const AirBlock *bb = f->block + b;
    unsigned busy = h->out[b];
    if (b == 0)
      busy |= (unsigned)incoming_gpr_mask | ((unsigned)incoming_xmm_mask << 16);
    for (unsigned i = bb->start; i < bb->end; ++i) {
      const AirValue *v = f->v + i;
      busy |= x64_hole_bit(f, a, v, prefix);
      if (v->op == AIR_CALL || v->op == AIR_BOUNDS_CHECK)
        busy |= 0xffff0000u | (h->regional_splits ? (h->palette[0] & ~a->saved_gprs) : 0u);
      else if (v->op == AIR_RAW_ASM)
        busy |= ~0u;
      else if (v->op == AIR_UMULHI || v->op == AIR_SDIV || v->op == AIR_UDIV ||
               v->op == AIR_SMOD || v->op == AIR_UMOD)
        busy |= AIR_X64_WORD_DIV_FIXED_MASK;
      else if ((v->op == AIR_SHL || v->op == AIR_SHR || v->op == AIR_SAR) &&
               v->b < f->nv && f->v[v->b].op != AIR_IMM)
        busy |= 1u << 1;
    }
    for (unsigned i = bb->start; i < bb->end; ++i) {
      const AirValue *v = f->v + i;
      if (v->op != AIR_VSET || v->imm < prefix || a->var_slot[v->imm] != (int)b ||
          a->var_reg[v->imm] >= 0 || f->vars[v->imm].uses < 2 || v->type == AIR_SVEC)
        continue;
      unsigned cls = !!air_is_xmm_type(v->type);
      unsigned mask = h->palette[cls] & ~(busy >> (16 * cls));
      if (!mask)
        continue;
      unsigned r = __builtin_ctz(mask);
      a->var_reg[v->imm] = r;
      busy |= 1u << (r + 16 * cls);
      h->out[b] |= 1u << (r + 16 * cls);
      ++h->vars;
    }
  }
}

/* Expand the solver's boundary masks in the final instruction coordinates.
 * A VSET kills the old physical value, even when the AirVar type changes.
 * A stable VGET may itself be the home through its *last* planned use.
 * Accumulate every such snapshot independently of that backwards kill. */
static int x64_holes_build(const AirFunction *f, const AirAllocation *a, X64Holes *h,
                           unsigned prefix) {
  if (!h->out || !f->nv || f->nv > AIR_MAX_VALUES)
    return 0;
  h->n = f->nv;
  h->tree = calloc(2 * h->n, sizeof *h->tree);
  if (!h->tree)
    return 0;
  unsigned *at = h->tree + h->n;
  for (unsigned b = 0; b < f->nb; ++b) {
    const AirBlock *bb = f->block + b;
    unsigned live = h->out[b];
    for (unsigned i = bb->end; i-- > bb->start;) {
      const AirValue *v = f->v + i;
      unsigned bit = x64_hole_bit(f, a, v, prefix);
      at[i] |= live | bit;
      if (v->op == AIR_VSET) {
        live &= ~bit;
        /* x64_bind_slot_results can move this write back one instruction. */
        if (i > bb->start && v->a == i - 1)
          at[i - 1] |= bit;
      } else
        live |= bit;
    }
    unsigned until[32] = {0}, reads = 0;
    for (unsigned i = bb->start; i < bb->end; ++i) {
      const AirValue *v = f->v + i;
      unsigned bit = x64_hole_bit(f, a, v, prefix);
      if (bit && v->op == AIR_VGET) {
        unsigned r = __builtin_ctz(bit);
        if (a->last[i] > until[r])
          until[r] = a->last[i];
        reads |= bit;
      }
      for (unsigned bits = reads; bits; bits &= bits - 1) {
        unsigned r = __builtin_ctz(bits);
        if (until[r] <= i)
          reads &= ~(1u << r);
      }
      at[i] |= reads;
    }
  }
  for (unsigned i = h->n; --i;)
    h->tree[i] = h->tree[i * 2] | h->tree[i * 2 + 1];
  return 1;
}

/* Half-open intervals include the instruction of the final read.
 * Terminator uses may extend one past the value array. */
static unsigned x64_hole_free(const X64Holes *h, unsigned cls, unsigned start, unsigned end) {
  if (!h || !h->tree || start >= h->n || start >= end)
    return 0;
  unsigned busy = 0;
  start += h->n;
  end = h->n + (end < h->n ? end : h->n);
  while (start < end) {
    if (start & 1)
      busy |= h->tree[start++];
    if (end & 1)
      busy |= h->tree[--end];
    start >>= 1;
    end >>= 1;
  }
  return h->palette[cls] & ~(busy >> (16 * cls));
}

static int x64_hole_local_mask(X64Holes *h, AirType type, unsigned start, unsigned end,
                               unsigned *until, unsigned allowed) {
  if (type == AIR_SVEC)
    return -1;
  unsigned cls = !!air_is_xmm_type(type);
  for (unsigned mask = x64_hole_free(h, cls, start, end) & allowed; mask; mask &= mask - 1) {
    unsigned r = __builtin_ctz(mask), index = r + 16 * cls;
    if (until[index] <= start) {
      until[index] = end;
      ++h->local;
      return r;
    }
  }
  return -1;
}

static inline int x64_hole_local(X64Holes *h, AirType type, unsigned start, unsigned end,
                                 unsigned *until) {
  return x64_hole_local_mask(h, type, start, end, until, ~0u);
}

/* The physical kill is the very next instruction. Earlier snapshots
 * spanning it already have independent homes. The hole index reserves
 * this instruction too. SSE writes its left input, while full-width
 * VEX/EVEX binary operations read both operands before writing dst. */
static int x64_simd_result(const AirFunction *f, const AirAllocation *a, unsigned i) {
  const AirValue *v = f->v + i, *set = v + 1;
  if (v->type != AIR_SVEC || i + 1 >= f->nv || a->last[i] != i + 2 ||
      set->op != AIR_VSET || set->a != i || set->vec_bytes != v->vec_bytes)
    return -1;
  int r = a->var_reg[set->imm];
  if (v->op == AIR_V128_LOAD || v->op == AIR_V128_SPLAT_RR)
    return r;
  if (v->op == AIR_V256_FMADD_RR)
    return (v->vec_bytes >= 32 && r >= 0 && r != a->reg[v->a] && r != a->reg[v->b]) ? r : -1;
  if (v->op != AIR_V128_LANE_RR || v->aux == AIR_LANE_SCAN_ADD ||
      v->aux == AIR_LANE_SPLAT_LAST || v->aux == AIR_LANE_PAIR_ADD64 ||
      v->aux == AIR_LANE_PAIR_MUL32)
    return -1;
  return v->vec_bytes >= 32 || r == a->reg[v->a] ? r : -1;
}

/* The generic verifier permits overlapping aliases of a stable home.
 * A temporary in a hole is not such an alias. Check its entire committed
 * segment, exempting only the actual home read or fused home definition. */
static int x64_hole_valid(const AirFunction *f, const AirAllocation *a, const X64Layout *l,
                          unsigned i, unsigned start, unsigned end, int reg) {
  const X64Holes *h = l->holes;
  const AirValue *v = f->v + i;
  unsigned cls = !!air_is_xmm_type(v->type), bit = 1u << reg;
  if (!h || !(h->palette[cls] & bit) || (x64_hole_free(h, cls, start, end) & bit))
    return 1;
  if (v->op == AIR_VGET && a->var_reg[v->imm] == reg &&
      cls == !!air_is_xmm_type(f->vars[v->imm].type))
    return 1;
  if (cls && x64_simd_result(f, a, i) == reg) return 1;
  if (!cls && v->op == AIR_LOAD && x64_promoted_frame_reg(f, l, v->a) == reg)
    return 1;
  if (!cls && i + 1 < f->nv && a->last[i] == i + 2) {
    const AirValue *set = v + 1;
    if (set->op == AIR_VSET && set->a == i && a->var_reg[set->imm] == reg &&
        v->type == f->vars[set->imm].type)
      return 1;
  }
  return 0;
}
