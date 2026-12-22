/* Whole-function linear scan for the x86-64 AOT/hot path.
 *
 * The per-block scan in x64_layout.h restarts its register state at every
 * block. This pass instead builds cross-block liveness once, turns each
 * value's live set into ranges with holes, and allocates those ranges over
 * the whole function. It keeps the same output contract: AirAllocation.reg
 * and .spill hold the first home of each value, while the segment records
 * (AirAllocation.segments/seg_off) hold every home and the move records
 * (seg_moves/move_off) tell the emitter where to save or reload.
 *
 * Deliberate limits, all of which fall back to the per-block scan:
 *   - raw inline asm, pins, indirect jumps, setjmp, va_start
 *   - functions whose liveness bitsets would exceed the memory budget
 *   - liveness that does not converge within a bounded number of passes
 *
 * Values are allocated independently, except that:
 *   - a value whose ranges span several blocks gets one home held across
 *     its whole span (no edge moves are needed or inserted);
 *   - a value confined to one block may be split at calls and at holes;
 *   - ranges that must survive a call only use callee-saved registers.
 */
#pragma once

#include "block_ir.h"

/* ------------------------------------------------------------------ */
/* Liveness                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
  unsigned nwords;
  uint64_t *live_in, *live_out; /* nblocks * nwords each */
  uint64_t *use, *def;          /* nblocks * nwords each (scratch kept) */
} X64GlobalLiveness;

static inline void x64_gliveness_dispose(X64GlobalLiveness *g) {
  free(g->live_in);
  free(g->live_out);
  free(g->use);
  free(g->def);
  memset(g, 0, sizeof *g);
}

static inline int x64_bit_test(const uint64_t *set, unsigned bit) {
  return (int)((set[bit >> 6] >> (bit & 63)) & 1);
}

static inline void x64_bit_set(uint64_t *set, unsigned bit) {
  set[bit >> 6] |= UINT64_C(1) << (bit & 63);
}

static inline void x64_bit_clear(uint64_t *set, unsigned bit) {
  set[bit >> 6] &= ~(UINT64_C(1) << (bit & 63));
}

/* Operand uses of one AIR value, mirroring air_liveness_block(). */
static void x64_global_mark_uses(const AirFunction *f, unsigned i, uint64_t *use) {
  const AirValue *v = &f->v[i];
  if (v->op == AIR_CALL) {
    const AirCall *c = &f->calls[v->aux];
    if (!c->is_short) x64_bit_set(use, v->a);
    for (unsigned j = 0; j < c->nargs; j++)
      x64_bit_set(use, f->call_args[c->arg_start + j].val);
    if (c->has_vargc_val) x64_bit_set(use, c->vargc_val);
    return;
  }
  int n = air_arity(v->op);
  if (n >= 1) x64_bit_set(use, v->a);
  if (n >= 2) x64_bit_set(use, v->b);
  if (n == 3) x64_bit_set(use, v->c);
}

/* Successors of block k. Returns 0 when an indirect jump makes the CFG
 * unknown; the caller then falls back to the per-block scan. */
static int x64_global_successors(const AirFunction *f, unsigned k, unsigned *succ,
                                unsigned *nsucc) {
  const AirBlock *b = &f->block[k];
  *nsucc = 0;
  switch (b->exit) {
  case AIR_RET:
  case AIR_TRAP:
    break;
  case AIR_NEXT:
    if (k + 1 >= f->nb) return 0;
    succ[(*nsucc)++] = k + 1;
    break;
  case AIR_JMP:
    if (b->target >= f->nb) return 0;
    succ[(*nsucc)++] = b->target;
    break;
  case AIR_JNZ:
    if (b->target >= f->nb) return 0;
    succ[(*nsucc)++] = b->target;
    if (k + 1 >= f->nb) return 0;
    succ[(*nsucc)++] = k + 1;
    break;
  case AIR_SWITCH: {
    const AirSwitch *sw = &f->switches[b->target];
    if (sw->default_block >= f->nb) return 0;
    succ[(*nsucc)++] = sw->default_block;
    for (unsigned j = 0; j < sw->count; j++) {
      unsigned t = f->switch_cases[sw->start + j].block;
      if (t >= f->nb) return 0;
      succ[(*nsucc)++] = t;
    }
    break;
  }
  default:
    return 0; /* AIR_JMPI and unknown exits */
  }
  return 1;
}

/* Backward dataflow over the CFG. Bounded; returns 0 if it does not
 * converge or the bitset budget is exceeded. */
static int x64_global_liveness(const AirFunction *f, X64GlobalLiveness *g) {
  memset(g, 0, sizeof *g);
  unsigned nw = (f->nv + 63) / 64;
  if (!nw) nw = 1;
  size_t words = (size_t)f->nb * nw;
  /* Four sets of live data plus per-block temporaries; keep it bounded. */
  if (words > (size_t)8u << 20) return 0;
  g->nwords = nw;
  g->live_in = (uint64_t *)calloc(words, sizeof *g->live_in);
  g->live_out = (uint64_t *)calloc(words, sizeof *g->live_out);
  g->use = (uint64_t *)calloc(words, sizeof *g->use);
  g->def = (uint64_t *)calloc(words, sizeof *g->def);
  if (!g->live_in || !g->live_out || !g->use || !g->def) {
    x64_gliveness_dispose(g);
    return 0;
  }
  unsigned succ[64];
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    uint64_t *use = g->use + (size_t)k * nw, *def = g->def + (size_t)k * nw;
    for (unsigned i = b->start; i < b->end; i++) {
      x64_bit_set(def, i);
      x64_global_mark_uses(f, i, use);
    }
    if (air_exit_has_value(b->exit)) x64_bit_set(use, b->result);
    /* Drop uses that are defined earlier in this block (SSA: the entry
     * value never reaches a same-block use). */
    for (unsigned w = 0; w < nw; w++) use[w] &= ~def[w];
  }
  int converged = 0;
  for (unsigned pass = 0; pass < 100 && !converged; pass++) {
    converged = 1;
    for (unsigned kk = f->nb; kk-- > 0;) {
      unsigned k = kk, nsucc = 0;
      if (!x64_global_successors(f, k, succ, &nsucc)) { x64_gliveness_dispose(g); return 0; }
      if (nsucc > 64) { x64_gliveness_dispose(g); return 0; }
      uint64_t *out = g->live_out + (size_t)k * nw;
      uint64_t *in = g->live_in + (size_t)k * nw;
      int changed = 0;
      for (unsigned w = 0; w < nw; w++) {
        uint64_t o = 0;
        for (unsigned j = 0; j < nsucc; j++)
          o |= g->live_in[(size_t)succ[j] * nw + w];
        if (o != out[w]) { out[w] = o; changed = 1; }
      }
      const uint64_t *use = g->use + (size_t)k * nw;
      const uint64_t *def = g->def + (size_t)k * nw;
      for (unsigned w = 0; w < nw; w++) {
        uint64_t v = use[w] | (out[w] & ~def[w]);
        if (v != in[w]) { in[w] = v; changed = 1; }
      }
      if (changed) converged = 0;
    }
  }
  if (!converged) { x64_gliveness_dispose(g); return 0; }
  return 1;
}

/* ------------------------------------------------------------------ */
/* Live ranges with holes                                              */
/* ------------------------------------------------------------------ */

typedef struct {
  unsigned start, end; /* [start, end) */
  unsigned block;
  int next;            /* per-value chain while building */
} X64LiveRange;

typedef struct {
  X64LiveRange *r;
  unsigned n, cap;
  int *head;           /* per value */
} X64RangeSet;

static inline void x64_ranges_dispose(X64RangeSet *rs) {
  free(rs->r);
  free(rs->head);
  memset(rs, 0, sizeof *rs);
}

static int x64_ranges_add(X64RangeSet *rs, unsigned value, unsigned start,
                         unsigned end, unsigned block) {
  if (start >= end) return 1;
  if (rs->n == rs->cap) {
    unsigned nc = rs->cap ? rs->cap * 2 : 256;
    if (nc < rs->n) return 0;
    X64LiveRange *p = (X64LiveRange *)realloc(rs->r, (size_t)nc * sizeof *p);
    if (!p) return 0;
    rs->r = p;
    rs->cap = nc;
  }
  rs->r[rs->n] = (X64LiveRange){start, end, block, rs->head[value]};
  rs->head[value] = (int)rs->n++;
  return 1;
}

/* Collect ranges from the solved liveness. A range is a maximal stretch in
 * one block where the value is live; holes between them are dead. */
static int x64_global_ranges(const AirFunction *f, const X64GlobalLiveness *g,
                             X64RangeSet *rs) {
  memset(rs, 0, sizeof *rs);
  rs->head = (int *)malloc((size_t)f->nv * sizeof *rs->head);
  if (!rs->head) return 0;
  for (unsigned i = 0; i < f->nv; i++) rs->head[i] = -1;
  unsigned nw = g->nwords;
  unsigned *open_end = (unsigned *)calloc(f->nv ? f->nv : 1, sizeof *open_end);
  unsigned *touched = (unsigned *)malloc((size_t)(f->nv ? f->nv : 1) * sizeof *touched);
  if (!open_end || !touched) { free(open_end); free(touched); x64_ranges_dispose(rs); return 0; }
  int ok = 1;
  for (unsigned k = 0; k < f->nb && ok; k++) {
    const AirBlock *b = &f->block[k];
    const uint64_t *out = g->live_out + (size_t)k * nw;
    unsigned ntouched = 0;
    /* Seed the backward walk with live-out values: they are live from the
     * block start to the block end. */
    for (unsigned w = 0; w < nw; w++) {
      for (uint64_t bits = out[w]; bits; bits &= bits - 1) {
        unsigned v = w * 64 + (unsigned)__builtin_ctzll(bits);
        if (open_end[v]) continue;
        open_end[v] = b->end;
        touched[ntouched++] = v;
      }
    }
    if (air_exit_has_value(b->exit) && b->result < f->nv) {
      if (!open_end[b->result]) { open_end[b->result] = b->end; touched[ntouched++] = b->result; }
      open_end[b->result] = b->end + 1; /* the exit consumes it */
    }
    for (unsigned i = b->end; i-- > b->start;) {
      /* Uses open/extend a live range. */
      const AirValue *v = &f->v[i];
      unsigned ids[3];
      unsigned nids = 0;
      if (v->op == AIR_CALL) {
        const AirCall *c = &f->calls[v->aux];
        if (!c->is_short) ids[nids++] = v->a;
        for (unsigned j = 0; j < c->nargs; j++) {
          unsigned id = f->call_args[c->arg_start + j].val;
          if (!open_end[id]) { open_end[id] = i + 1; touched[ntouched++] = id; }
          else if (open_end[id] < i + 1) open_end[id] = i + 1;
        }
        if (c->has_vargc_val) {
          unsigned id = c->vargc_val;
          if (!open_end[id]) { open_end[id] = i + 1; touched[ntouched++] = id; }
          else if (open_end[id] < i + 1) open_end[id] = i + 1;
        }
      } else {
        int n = air_arity(v->op);
        if (n >= 1) ids[nids++] = v->a;
        if (n >= 2) ids[nids++] = v->b;
        if (n == 3) ids[nids++] = v->c;
      }
      for (unsigned j = 0; j < nids; j++) {
        unsigned id = ids[j];
        if (!open_end[id]) { open_end[id] = i + 1; touched[ntouched++] = id; }
        else if (open_end[id] < i + 1) open_end[id] = i + 1;
      }
      /* A definition closes the range after the instruction. */
      if (open_end[i]) {
        if (!x64_ranges_add(rs, i, i + 1, open_end[i], k)) { ok = 0; break; }
        open_end[i] = 0;
      }
      if (rs->n > f->nv * 8u + f->nb * 64u + 1024u) { ok = 0; break; }
    }
    if (!ok) break;
    for (unsigned j = 0; j < ntouched; j++) {
      unsigned v = touched[j];
      if (!open_end[v]) continue;
      if (!x64_ranges_add(rs, v, b->start, open_end[v], k)) { ok = 0; break; }
      open_end[v] = 0;
    }
  }
  free(open_end);
  free(touched);
  if (!ok) { x64_ranges_dispose(rs); return 0; }
  return 1;
}

/* ------------------------------------------------------------------ */
/* Units and the register sweep                                        */
/* ------------------------------------------------------------------ */

typedef struct {
  unsigned start, end, value;
  uint64_t weight;
  int reg, spill;
  int prev;           /* previous piece of the same value, or -1 */
  unsigned save_at;   /* position of the save when this piece ends at a call */
  uint8_t cross;      /* spans blocks: one home, never split or evicted */
  uint8_t must_cs;    /* survives a call that cannot be split around */
  uint8_t after_call; /* starts on the far side of a call split */
} X64Unit;

typedef struct {
  X64Unit *u;
  unsigned n, cap;
  int *end_head;   /* per position: units ending there */
  int *end_next;
  uint32_t *pos_block;
} X64UnitSet;

static inline void x64_units_dispose(X64UnitSet *us) {
  free(us->u);
  free(us->end_head);
  free(us->end_next);
  free(us->pos_block);
  memset(us, 0, sizeof *us);
}

static int x64_units_add(X64UnitSet *us, X64Unit u) {
  if (us->n == us->cap) {
    unsigned nc = us->cap ? us->cap * 2 : 256;
    if (nc < us->n) return 0;
    X64Unit *p = (X64Unit *)realloc(us->u, (size_t)nc * sizeof *p);
    if (!p) return 0;
    us->u = p;
    us->cap = nc;
  }
  u.prev = -1;
  us->u[us->n] = u;
  return (int)us->n++;
}

/* Weight of [start, end) from the block weights: a loop body counts more
 * than straight-line code, and a PGO profile replaces the static guess. */
static uint64_t x64_span_weight(const unsigned *bw, const uint32_t *pos_block,
                                unsigned start, unsigned end) {
  uint64_t w = 0;
  for (unsigned p = start; p < end; p++) w += bw[pos_block[p]];
  return w;
}

static int x64_cmp_units(const void *pa, const void *pb) {
  const X64Unit *a = *(const X64Unit *const *)pa;
  const X64Unit *b = *(const X64Unit *const *)pb;
  if (a->start != b->start) return a->start < b->start ? -1 : 1;
  if (a->weight != b->weight) return a->weight > b->weight ? -1 : 1;
  return a->value < b->value ? -1 : a->value > b->value;
}

/* Nearest call-class barrier at or after pos, or UINT_MAX. */
static unsigned x64_next_call(const unsigned *calls, unsigned ncalls, unsigned pos) {
  unsigned lo = 0, hi = ncalls;
  while (lo < hi) {
    unsigned mid = (lo + hi) / 2;
    if (calls[mid] < pos) lo = mid + 1; else hi = mid;
  }
  return lo < ncalls ? calls[lo] : UINT_MAX;
}

/* Does [start, end) contain a call it must survive? A call at c is survived
 * only when the value is still needed at c+1 or later. */
static int x64_span_crosses_call(const unsigned *calls, unsigned ncalls,
                                 unsigned start, unsigned end) {
  unsigned c = x64_next_call(calls, ncalls, start);
  return c != UINT_MAX && c + 1 < end;
}

/* Position of the first entry in a sorted array that is >= pos. */
static unsigned x64_lower_bound(const unsigned *v, unsigned n, unsigned pos) {
  unsigned lo = 0, hi = n;
  while (lo < hi) {
    unsigned mid = (lo + hi) / 2;
    if (v[mid] < pos) lo = mid + 1; else hi = mid;
  }
  return lo;
}

static int x64_has_in_range(const unsigned *v, unsigned n, unsigned start, unsigned end) {
  unsigned j = x64_lower_bound(v, n, start);
  return j < n && v[j] < end;
}

static int x64_cmp_u32(const void *pa, const void *pb) {
  unsigned a = *(const unsigned *)pa, b = *(const unsigned *)pb;
  return a < b ? -1 : a > b;
}

/* Weight per block: PGO counts when present, else a loop-membership guess.
 * The natural-loop span of each backedge is marked with a difference array;
 * this is only a ranking, never a correctness input. */
static void x64_global_block_weights(const AirFunction *f, unsigned *weight) {
  int *diff = (int *)calloc(f->nb + 1, sizeof *diff);
  if (!diff) {
    for (unsigned k = 0; k < f->nb; k++) weight[k] = 1;
    return;
  }
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if ((b->exit == AIR_JMP || b->exit == AIR_JNZ) && b->target < k) {
      diff[b->target]++;
      diff[k + 1]--;
    }
  }
  int d = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    d += diff[k];
    uint32_t c = f->block_counts ? f->block_counts[k] : 0;
    weight[k] = c ? c : (d > 3 ? 512u : (1u << (unsigned)d));
  }
  free(diff);
}

/* True when the value needs no register home of its own. */
static int x64_global_skips_value(const AirFunction *f, const AirAllocation *a, unsigned i) {
  const AirValue *v = &f->v[i];
  if (a->spill[i] < -1) return 1; /* fused/folded into an operand */
  if (!a->last[i] || v->op == AIR_IMM || v->op == AIR_NOP ||
      v->op == AIR_VSET || v->op == AIR_PIN_SET || v->op == AIR_STORE ||
      v->op == AIR_MEMCPY_SMALL || v->op == AIR_MEMSET_SMALL ||
      v->op == AIR_BOUNDS_CHECK || v->op == AIR_RAW_ASM ||
      v->op == AIR_X64_PAUSE || v->op == AIR_X64_V128_MOVNTDQ)
    return 1;
  if (v->op == AIR_ATOMIC_RMW && a->last[i] == i + 1 &&
      air_rmw_op_valid(air_rmw_decode(v->aux).op))
    return 1;
  return 0;
}

typedef struct {
  unsigned pos;
  int reg, slot;
  unsigned value;
  uint8_t load;
} X64PendingMove;

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

/* Allocate every value of one function. Returns 0 to leave the function to
 * the per-block scan (no state is modified in that case).
 *
 * gpr_pool/xmm_pool are the caller-saved pools the per-block scan uses;
 * cs_pool are callee-saved GPRs left free by AirVar/frame promotion. */
static int x64_global_allocate(const AirFunction *f, AirAllocation *a, X64Layout *L,
                               const int *gpr_pool, int ngpr,
                               const int *xmm_pool, int nxmm,
                               const int *cs_pool, int n_cs,
                               uint16_t incoming_gpr_mask, uint16_t incoming_xmm_mask) {
  if (!f->nv || !f->nb) return 0;
  if (f->nasms || f->npins || f->x64_gnu_setjmp || f->has_setjmp) return 0;
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == AIR_SYSV_VA_START) return 0;

  X64GlobalLiveness lv = {0};
  if (!x64_global_liveness(f, &lv)) return 0;
  X64RangeSet rs = {0};
  if (!x64_global_ranges(f, &lv, &rs)) { x64_gliveness_dispose(&lv); return 0; }
  x64_gliveness_dispose(&lv);

  int ok = 0;
  uint32_t *pos_block = (uint32_t *)malloc((size_t)f->nv * sizeof *pos_block);
  unsigned *bw = (unsigned *)malloc((size_t)f->nb * sizeof *bw);
  unsigned *calls = (unsigned *)malloc((size_t)f->nv * sizeof *calls);
  unsigned *divs = (unsigned *)malloc((size_t)f->nv * sizeof *divs);
  unsigned *shifts = (unsigned *)malloc((size_t)f->nv * sizeof *shifts);
  int *piece_last = (int *)malloc((size_t)f->nv * sizeof *piece_last);
  int *slot_of = (int *)malloc((size_t)f->nv * sizeof *slot_of);
  X64UnitSet us = {0};
  X64PendingMove *pend = NULL;
  unsigned ncall = 0, ndiv = 0, nshift = 0, npend = 0, pend_cap = 0, nslots = 0;
  if (!pos_block || !bw || !calls || !divs || !shifts || !piece_last || !slot_of) goto done;
  for (unsigned k = 0; k < f->nb; k++)
    for (unsigned i = f->block[k].start; i < f->block[k].end; i++) pos_block[i] = k;
  x64_global_block_weights(f, bw);
  for (unsigned i = 0; i < f->nv; i++) {
    AirOp op = f->v[i].op;
    if (op == AIR_CALL || op == AIR_BOUNDS_CHECK) calls[ncall++] = i;
    else if (op == AIR_UMULHI || op == AIR_SDIV || op == AIR_UDIV ||
             op == AIR_SMOD || op == AIR_UMOD) divs[ndiv++] = i;
    else if ((op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) &&
             f->v[f->v[i].b].op != AIR_IMM) shifts[nshift++] = i;
    piece_last[i] = -1;
    slot_of[i] = -1;
  }
  qsort(divs, ndiv, sizeof *divs, x64_cmp_u32);
  qsort(shifts, nshift, sizeof *shifts, x64_cmp_u32);

  us.pos_block = pos_block;
  pos_block = NULL;
  us.end_head = (int *)malloc(((size_t)f->nv + 1) * sizeof *us.end_head);
  if (!us.end_head) goto done;
  for (unsigned i = 0; i <= f->nv; i++) us.end_head[i] = -1;

  /* ---- Build allocation units ---- */
  unsigned scratch_cap = 16;
  for (unsigned v = 0; v < f->nv; v++) {
    int n = 0;
    for (int r = rs.head[v]; r >= 0; r = rs.r[r].next) n++;
    if ((unsigned)n > scratch_cap) scratch_cap = (unsigned)n;
  }
  X64LiveRange *scratch = (X64LiveRange *)malloc((size_t)scratch_cap * sizeof *scratch);
  if (!scratch) goto done;

  for (unsigned v = 0; v < f->nv; v++) {
    if (rs.head[v] < 0) continue;
    if (x64_global_skips_value(f, a, v)) continue;
    unsigned n = 0;
    for (int r = rs.head[v]; r >= 0; r = rs.r[r].next) {
      scratch[n] = rs.r[r];
      scratch[n].next = 0;
      n++;
    }
    /* insertion sort by start: per-value counts are tiny */
    for (unsigned i = 1; i < n; i++) {
      X64LiveRange t = scratch[i];
      unsigned j = i;
      while (j && scratch[j - 1].start > t.start) { scratch[j] = scratch[j - 1]; j--; }
      scratch[j] = t;
    }
    /* merge adjacent ranges (no hole) */
    unsigned nm = 0;
    for (unsigned i = 0; i < n; i++) {
      if (nm && scratch[nm - 1].end == scratch[i].start) scratch[nm - 1].end = scratch[i].end;
      else scratch[nm++] = scratch[i];
    }
    int cross = nm > 1 && scratch[nm - 1].block != scratch[0].block;
    if (cross) {
      X64Unit u = {0};
      u.value = v;
      u.start = scratch[0].start;
      u.end = scratch[nm - 1].end;
      u.cross = 1;
      for (unsigned i = 0; i < nm; i++)
        u.weight += (uint64_t)bw[scratch[i].block] * (scratch[i].end - scratch[i].start);
      u.must_cs = (uint8_t)x64_span_crosses_call(calls, ncall, u.start, u.end);
      int idx = x64_units_add(&us, u);
      if (idx < 0) goto done;
      piece_last[v] = idx;
      continue;
    }
    for (unsigned i = 0; i < nm; i++) {
      unsigned s = scratch[i].start, e = scratch[i].end, blk = scratch[i].block;
      unsigned block_end = f->block[blk].end;
      unsigned cur = s;
      int after = 0;
      for (;;) {
        unsigned c = x64_next_call(calls, ncall, cur);
        if (c == UINT_MAX || c >= e) break;
        if (c + 1 >= e) break;      /* dies at the call: no split needed */
        if (c + 1 >= block_end) break; /* reload would land on the exit */
        X64Unit u = {0};
        u.value = v;
        u.start = cur;
        u.end = c + 1;
        u.weight = (uint64_t)bw[blk] * (u.end - u.start);
        u.save_at = c;
        u.after_call = (uint8_t)after;
        u.must_cs = (uint8_t)x64_span_crosses_call(calls, ncall, u.start, u.end - 1);
        int idx = x64_units_add(&us, u);
        if (idx < 0) goto done;
        us.u[idx].prev = piece_last[v];
        piece_last[v] = idx;
        cur = c + 1;
        after = 1;
      }
      X64Unit u = {0};
      u.value = v;
      u.start = cur;
      u.end = e;
      u.weight = (uint64_t)bw[blk] * (u.end - u.start);
      u.after_call = (uint8_t)after;
      u.must_cs = (uint8_t)x64_span_crosses_call(calls, ncall, u.start, u.end);
      int idx = x64_units_add(&us, u);
      if (idx < 0) goto done;
      us.u[idx].prev = piece_last[v];
      piece_last[v] = idx;
    }
  }
  free(scratch);

  /* ---- Sweep: assign registers in start order ---- */
  us.end_next = (int *)malloc((size_t)(us.n ? us.n : 1) * sizeof *us.end_next);
  X64Unit **order = (X64Unit **)malloc((size_t)(us.n ? us.n : 1) * sizeof *order);
  if (!us.end_next || !order) { free(order); goto done; }
  for (unsigned i = 0; i < us.n; i++) {
    us.end_next[i] = us.end_head[us.u[i].end];
    us.end_head[us.u[i].end] = (int)i;
    order[i] = &us.u[i];
  }
  qsort(order, us.n, sizeof *order, x64_cmp_units);

  int holder[16];
  unsigned busy_g[16] = {0}, busy_x[16] = {0};
  for (unsigned r = 0; r < 16; r++) holder[r] = -1;
  /* Incoming argument registers stay reserved until the entry prefix has
     consumed them (same rule as the per-block scan). */
  unsigned last_arg_pos = 0;
  {
    const AirBlock *b0 = &f->block[0];
    for (unsigned i = b0->start; i < b0->end; i++) {
      const AirValue *v = &f->v[i];
      if (v->op == AIR_ARG && a->last[i] && L->arg_is_reg[v->imm] &&
          f->param_f64[v->imm] != AIR_ARG_XMM128)
        last_arg_pos = i + 1;
    }
    for (unsigned i = 0; i < f->argc; i++) {
      if (!L->arg_is_reg[i]) continue;
      int r = L->arg_loc[i];
      if (r < 0 || r >= 16) continue;
      if (f->param_f64[i]) { if (last_arg_pos > busy_x[r]) busy_x[r] = last_arg_pos; }
      else if (last_arg_pos > busy_g[r]) busy_g[r] = last_arg_pos;
    }
  }

  unsigned ep = 0;
  for (unsigned oi = 0; oi < us.n; oi++) {
    X64Unit *u = order[oi];
    unsigned p = u->start;
    for (; ep <= p && ep <= f->nv; ep++) {
      for (int e = us.end_head[ep]; e >= 0; e = us.end_next[e]) {
        X64Unit *x = &us.u[e];
        if (x->reg >= 0 && holder[x->reg] == e) holder[x->reg] = -1;
      }
    }
    int is_fpr = air_is_float_type(f->v[u->value].type);
    int crosses = x64_span_crosses_call(calls, ncall, u->start, u->end);
    int need_cs = crosses || u->must_cs;
    unsigned forbid = 0;
    if (!is_fpr) {
      if (x64_has_in_range(divs, ndiv, u->start, u->end)) forbid |= AIR_X64_WORD_DIV_FIXED_MASK;
      if (x64_has_in_range(shifts, nshift, u->start, u->end)) forbid |= 1u << 1;
    }
    int pick = -1;
    /* Continue in the previous home when it is still free: no move. */
    if (u->prev >= 0) {
      int r = us.u[u->prev].reg;
      unsigned preserved = is_fpr ? a->saved_xmms : a->saved_gprs;
      const unsigned *busy = is_fpr ? busy_x : busy_g;
      if (r >= 0 && holder[r] < 0 && busy[r] <= p &&
          !(forbid & (1u << (unsigned)r)) &&
          (!u->after_call || (preserved & (1u << (unsigned)r))))
        pick = r;
    }
    if (pick < 0 && is_fpr) {
      for (int j = 0; j < nxmm && pick < 0; j++) {
        int r = xmm_pool[j];
        if (holder[r] < 0 && busy_x[r] <= p) pick = r;
      }
    } else if (pick < 0) {
      if (need_cs) {
        for (int j = 0; j < n_cs && pick < 0; j++) {
          int r = cs_pool[j];
          if (holder[r] < 0 && busy_g[r] <= p && !(forbid & (1u << (unsigned)r))) pick = r;
        }
      } else {
        for (int j = 0; j < ngpr && pick < 0; j++) {
          int r = gpr_pool[j];
          if (holder[r] < 0 && busy_g[r] <= p && !(forbid & (1u << (unsigned)r))) pick = r;
        }
        /* A callee-saved register already saved for another value costs
           nothing extra; a fresh one costs one push/pop pair. */
        for (int j = 0; j < n_cs && pick < 0; j++) {
          int r = cs_pool[j];
          if (holder[r] >= 0 || busy_g[r] > p || (forbid & (1u << (unsigned)r))) continue;
          if ((a->saved_gprs & (1u << (unsigned)r)) || u->weight >= 4) pick = r;
        }
      }
    }
    if (pick >= 0) {
      u->reg = pick;
      holder[pick] = (int)(u - us.u);
      if (!is_fpr) a->saved_gprs |= (uint16_t)(1u << (unsigned)pick);
    } else {
      if (slot_of[u->value] < 0) slot_of[u->value] = (int)nslots++;
      u->spill = slot_of[u->value];
    }
  }
  free(order);

  /* ---- Segments and moves ---- */
  a->seg_off = (unsigned *)malloc(((size_t)f->nv + 1) * sizeof *a->seg_off);
  if (!a->seg_off) goto done;
  a->seg_off[0] = 0;
  unsigned *pieces = (unsigned *)malloc((size_t)(us.n ? us.n : 1) * sizeof *pieces);
  if (!pieces) goto done;
  for (unsigned v = 0; v < f->nv; v++) {
    unsigned np = 0;
    for (int q = piece_last[v]; q >= 0; q = us.u[q].prev) pieces[np++] = (unsigned)q;
    /* reverse into start order */
    for (unsigned i = 0; i < np / 2; i++) {
      unsigned t = pieces[i]; pieces[i] = pieces[np - 1 - i]; pieces[np - 1 - i] = t;
    }
    /* A value can have several homes over its lifetime. A save before a
       reload is enough to bridge any change; the spill slot is the only
       state that survives a call or a hole in between. */
    for (unsigned j = 1; j < np; j++) {
      X64Unit *pa = &us.u[pieces[j - 1]], *pb = &us.u[pieces[j]];
      int hole = pb->start > pa->end;
      int callsplit = pa->save_at && pb->start == pa->end;
      int survives = pa->reg >= 0 && (a->saved_gprs & (1u << (unsigned)pa->reg));
      int store = pa->reg >= 0 &&
                  (pb->reg != pa->reg || hole || (callsplit && !survives));
      int load = pb->reg >= 0 &&
                 (pb->reg != pa->reg || hole || (callsplit && !survives));
      if (!store && !load) continue;
      int slot = slot_of[v];
      if (slot < 0) slot_of[v] = (int)nslots++;
      slot = slot_of[v];
      unsigned spos = callsplit ? pa->save_at : pa->end;
      if (store || load) {
        if (npend + 2 > pend_cap) {
          unsigned nc = pend_cap ? pend_cap * 2 : 256;
          X64PendingMove *q = (X64PendingMove *)realloc(pend, (size_t)nc * sizeof *q);
          if (!q) { free(pieces); goto done; }
          pend = q;
          pend_cap = nc;
        }
        if (store) pend[npend++] = (X64PendingMove){spos, pa->reg, slot, v, 0};
        if (load) pend[npend++] = (X64PendingMove){pb->start, pb->reg, slot, v, 1};
      }
    }
    unsigned first_seg = a->seg_count;
    for (unsigned j = 0; j < np; j++) {
      X64Unit *u = &us.u[pieces[j]];
      AirSegment sg = {u->start, u->end, u->reg, u->spill};
      if (j == 0 && sg.start > v) sg.start = v; /* definition lookup */
      if (a->seg_count > first_seg) {
        AirSegment *prev = &a->segments[a->seg_count - 1];
        if (prev->reg == sg.reg && prev->spill == sg.spill && prev->end == sg.start) {
          prev->end = sg.end;
          continue;
        }
      }
      if (a->seg_count == a->seg_cap) {
        unsigned nc = a->seg_cap ? a->seg_cap * 2 : 256;
        AirSegment *q = (AirSegment *)realloc(a->segments, (size_t)nc * sizeof *q);
        if (!q) { free(pieces); goto done; }
        a->segments = q;
        a->seg_cap = nc;
      }
      a->segments[a->seg_count++] = sg;
    }
    a->seg_off[v + 1] = a->seg_count;
    if (a->seg_count > first_seg) {
      a->reg[v] = a->segments[first_seg].reg;
      a->spill[v] = a->segments[first_seg].spill;
    }
  }
  free(pieces);

  /* Counting sort of moves by (position, save-before-load). */
  a->move_off = (unsigned *)calloc((size_t)f->nv + 1, sizeof *a->move_off);
  if (!a->move_off) goto done;
  for (unsigned j = 0; j < npend; j++) a->move_off[pend[j].pos + 1]++;
  for (unsigned i = 0; i < f->nv; i++) a->move_off[i + 1] += a->move_off[i];
  a->seg_moves = (AirSegMove *)malloc((size_t)(npend ? npend : 1) * sizeof *a->seg_moves);
  if (!a->seg_moves) goto done;
  {
    unsigned *fill = (unsigned *)malloc(((size_t)f->nv + 1) * sizeof *fill);
    if (!fill) goto done;
    memcpy(fill, a->move_off, ((size_t)f->nv + 1) * sizeof *fill);
    /* stores first: walk saves, then loads */
    for (int pass = 0; pass < 2; pass++)
      for (unsigned j = 0; j < npend; j++) {
        if ((int)pend[j].load != pass) continue;
        unsigned at = fill[pend[j].pos]++;
        a->seg_moves[at] = (AirSegMove){pend[j].value, pend[j].reg, pend[j].slot,
                                       (uint8_t)pend[j].load};
      }
    free(fill);
  }
  a->nmoves = npend;
  a->move_cap = npend;
  a->slots = nslots;
  ok = 1;

done:
  free(pos_block);
  free(bw);
  free(calls);
  free(divs);
  free(shifts);
  free(piece_last);
  free(slot_of);
  free(pend);
  x64_units_dispose(&us);
  x64_ranges_dispose(&rs);
  return ok;
}
