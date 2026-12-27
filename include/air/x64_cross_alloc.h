/* SysV allocation of the typed, scheduled AirCross side table. The usual
 * x64 scan/graph still owns block-local temporaries. Only ranges crossing
 * a block boundary or taking part in a parallel transfer need a color here. */
#pragma once
#include "block_cross_ssa.h"
#include "x64_layout.h"
#include "x64_region_freq.h"

/* Different views of one SIMD register interfere in a single class,
 * but only equal views can share a handle, spill slot or phi move. */
static unsigned x64_cross_key(const AirCrossValue *d) {
  return d->bytes ? AIR_TYPE_COUNT + (d->bytes == 16 ? 0 : d->bytes == 32 ? 1 : 2) : d->type;
}

static unsigned x64_cross_root(AirCross *x, unsigned id) {
  while (x->value[id].root != id) {
    unsigned next = x->value[id].root;
    x->value[id].root = x->value[next].root;
    id = next;
  }
  return id;
}

/* Ignore self inputs, including loop backedges. A successful union can
 * expose another trivial phi. Bound repeated scans by the shared budget.
 * Keep phi indices intact for source queries and edge ordinals. */
static int x64_cross_collapse(AirCross *x) {
  unsigned changed;
  do {
    changed = 0;
    for (unsigned p = 1; p <= x->np; p++) {
      AirCrossPhi *phi = x->phi + p;
      AirCrossValue *d = x->value + phi->id;
      if (d->root != phi->id)
        continue;
      if (!air_flow_charge(&x->budget, phi->count + 1))
        return 0;
      unsigned same = 0;
      for (unsigned j = 0; j < phi->count; j++) {
        AirCrossInput *in = x->input + phi->first + j;
        unsigned id = x64_cross_root(x, in->value);
        if (id == phi->id)
          continue;
        if (in->lhs || (same && id != same) || x64_cross_key(x->value + id) != x64_cross_key(d)) {
          same = 0;
          break;
        }
        same = id;
      }
      if (same) {
        d->root = same;
        x->request->trivial++;
        changed++;
      }
    }
  } while (changed);
  for (unsigned i = 1; i <= x->f->nv; i++)
    x->value[i].root = x64_cross_root(x, i);
  for (unsigned i = 0; i < x->ni; i++) {
    AirCrossInput *in = x->input + i;
    in->value = x64_cross_root(x, in->value);
    if (in->lhs) {
      in->lhs = x64_cross_root(x, in->lhs);
      in->rhs = x64_cross_root(x, in->rhs);
    }
  }
  return 1;
}

typedef struct {
  unsigned block, end, next;
} X64CrossUse;

typedef struct {
  X64GGraph gr;
  unsigned *first, *stamp, *end;
  X64CrossUse *uses;
  unsigned count, cap;
} X64CrossRanges;

static int x64_cross_use(X64CrossRanges *r, AirCross *x, unsigned id, unsigned b, unsigned end) {
  if (air_cross_literal(x, id))
    return 1;
  if (!id || id > x->max_id || r->count == r->cap)
    return 0;
  r->uses[++r->count] = (X64CrossUse){b, end, r->first[id]};
  r->first[id] = r->count;
  return 1;
}

/* Reserve distinct coordinates for entry and outgoing edges even for
 * empty blocks. A renamed VGET is a snapshot: after this point the local
 * allocator protects it through its actual uses and any intervening call.
 * Phi inputs, in contrast, must survive the entire predecessor. */
static int x64_cross_uses(X64CrossRanges *r, AirCross *x) {
  const AirFunction *f = x->f;
  for (unsigned i = 0; i < f->nv; i++) {
    unsigned b = x->graph.block[i], id = x->value[i + 1].root;
    AirCrossValue *d = x->value + id;
    AirOp op = f->v[i].op;
    if ((op == AIR_CALL || op == AIR_BOUNDS_CHECK) &&
        !x64g_push_pos(&r->gr.calls, &r->gr.ncalls, &r->gr.callcap, i + 2 * b))
      return 0;
    if (x->live[i + 1] && op != AIR_VSET && (d->phi || d->block != b) &&
        !x64_cross_use(r, x, id, b, i + 2 * b + 1))
      return 0;
  }
  for (unsigned p = 1; p <= x->np; p++) {
    const AirCrossPhi *phi = x->phi + p;
    if (x->value[phi->id].root != phi->id)
      continue;
    for (unsigned j = 0; j < phi->count; j++) {
      const AirCrossInput *in = x->input + phi->first + j;
      unsigned b = in->pred, end = f->block[b].end + 2 * b + 2;
      if (in->lhs) {
        if (!x64_cross_use(r, x, in->lhs, b, end) || !x64_cross_use(r, x, in->rhs, b, end))
          return 0;
      } else if (!x64_cross_use(r, x, in->value, b, end))
        return 0;
    }
  }
  return 1;
}

/* One backward walk per definition, stopped at the defining block.
 * Reaching a previously seen block only extends its existing segment.
 * No live-in bitsets or independent CFG construction are needed. */
static int x64_cross_range(X64CrossRanges *r, AirCross *x, unsigned id, unsigned *capacity,
                           const X64RegionFreq *rf) {
  X64GGraph *gr = &r->gr;
  AirFlow *g = &x->graph;
  const AirCrossValue *d = x->value + id;
  if (!air_int_width(d->type) && d->type != AIR_BOOL && d->type != AIR_F64 &&
      d->type != AIR_F32 && !d->bytes)
    return 0;
  int node = x64g_nodes_add(&gr->g, air_is_xmm_type(d->type));
  if (node < 0)
    return 0;
  gr->node_of_value[id] = node;
  X64GNode *v = gr->g.n + node;
  v->id = id;
  /* Cross-SSA node IDs are not IR value IDs. The common coalescer uses
   * this explicit width, and never indexes a different producer's IR. */
  v->vec_bytes = d->bytes;
  unsigned n = 0;
  if (rf && x->f->block_counts && d->block < rf->nb) {
    uint64_t dw = (uint64_t)(x64_rf_block_freq(rf, d->block) * 64.0f + 0.5f);
    v->cost += dw ? dw : 1u;
  }
  for (unsigned j = r->first[id]; j; j = r->uses[j].next) {
    unsigned b = r->uses[j].block;
    if (r->stamp[b] != id) {
      r->stamp[b] = id;
      r->end[b] = 0;
      g->queue[n++] = b;
    }
    if (r->end[b] < r->uses[j].end)
      r->end[b] = r->uses[j].end;
    if (rf && x->f->block_counts && b < rf->nb) {
      uint64_t uw = (uint64_t)(x64_rf_block_freq(rf, b) * 64.0f + 0.5f);
      v->cost += uw ? uw : 1u;
    } else {
      v->cost += g->cyclic[b] ? 8 : 1;
    }
    /* Single-exit predecessors can pass a local operand directly if
     * contraction fails. Only remote reads demand a persistent copy. */
    if (!air_cross_local_input(x, b, id))
      v->uses++;
  }
  for (unsigned i = 0; i < n; i++) {
    unsigned b = g->queue[i];
    if (b == d->block)
      continue;
    if (!air_flow_charge(&x->budget, 1 + g->roff[b + 1] - g->roff[b]))
      return 0;
    for (unsigned j = g->roff[b]; j < g->roff[b + 1]; j++) {
      unsigned pred = g->from[j];
      if (r->stamp[pred] != id) {
        r->stamp[pred] = id;
        g->queue[n++] = pred;
      }
      r->end[pred] = x->f->block[pred].end + 2 * pred + 2;
    }
  }
  if (r->stamp[d->block] != id)
    return 0;
  X64GSeg *segs = air_cross_reserve(gr->segs, capacity, gr->nsegs + n, sizeof *segs);
  if (!segs)
    return 0;
  gr->segs = segs;
  for (unsigned i = 0; i < n; i++) {
    unsigned b = g->queue[i];
    unsigned start = 2 * b + (b == d->block && !d->phi ? id : x->f->block[b].start);
    if (start >= r->end[b])
      return 0;
    gr->segs[gr->nsegs++] = (X64GSeg){start, r->end[b], node};
    if (v->cls && x64g_range_has(gr->calls, gr->ncalls, start, r->end[b])) {
      if (d->bytes <= 8u) {
        /* IPRA: scalar F32/F64 values survive calls whose exact XMM clobber
         * mask omits their register (e.g. integer-only private helpers). */
        unsigned cm = 0;
        const AirBlock *bb = &x->f->block[b];
        unsigned ir_lo = start > 2u * b ? start - 2u * b : bb->start;
        unsigned ir_hi = r->end[b] > 2u * b ? r->end[b] - 2u * b : bb->start;
        if (ir_lo < bb->start) ir_lo = bb->start;
        if (ir_hi > bb->end) ir_hi = bb->end;
        for (unsigned ci = ir_lo; ci < ir_hi; ++ci) {
          AirOp cop = x->f->v[ci].op;
          if (cop == AIR_CALL) cm |= x64_call_clob_mask(x->f, ci, 1, 0);
          else if (cop == AIR_BOUNDS_CHECK) { cm = 0xffffu; break; }
        }
        v->forbid |= cm & gr->xmask;
      } else {
        v->forbid = gr->xmask;
      }
    }
  }
  return 1;
}

static int x64_cross_color(X64GGraph *gr, AirCross *x, AirCrossLower *l) {
  X64GNodes *g = &gr->g;
  unsigned n = g->len, sp;
  int *stack = malloc(n * sizeof *stack);
  uint8_t *state = calloc(n, sizeof *state);
  unsigned *seen = calloc(n, sizeof *seen);
  int ok = 0;
  if (!stack || !state || !seen || !x64g_sweep(g, gr->segs, gr->nsegs))
    goto done;
  /* Disjoint segments of the same pair can overlap in many blocks.
   * Compact both directions before the existing contraction algorithm,
   * which removes exactly one adjacency entry per neighbor. */
  for (unsigned i = 0; i < n; i++) {
    X64GNode *v = g->n + i;
    int *adj = x64g_adj_ptr(v);
    unsigned kept = 0;
    for (unsigned j = 0; j < v->nadj; j++) {
      int u = adj[j];
      if (seen[u] != i + 1) {
        seen[u] = i + 1;
        adj[kept++] = u;
      }
    }
    v->nadj = kept;
  }
  for (unsigned p = 1; p <= x->np; p++) {
    AirCrossPhi *phi = x->phi + p;
    if (x->value[phi->id].root != phi->id)
      continue;
    int a = gr->node_of_value[phi->id];
    if (a < 0)
      goto done;
    for (unsigned j = 0; j < phi->count; j++) {
      AirCrossInput *in = x->input + phi->first + j;
      int b = gr->node_of_value[in->value];
      if (!in->lhs && b >= 0 && a != b &&
          x64_cross_key(x->value + phi->id) == x64_cross_key(x->value + in->value)) {
        x64g_move_add(g, g->n + a, b);
        x64g_move_add(g, g->n + b, a);
      }
    }
  }
  if (!x64g_coalesce(gr) || !x64g_simplify(gr, stack, &sp, state))
    goto done;
  x64g_select(gr, stack, sp);
  /* The adapter needs a typed handle for each physical location, never
   * one stack slot per SSA name. Contracted spills share a single slot. */
  unsigned loc[AIR_TYPE_COUNT + 3][16] = {{0}}, spills[AIR_TYPE_COUNT + 3] = {0};
  l->regs = malloc(n * sizeof *l->regs);
  l->locations = malloc(n * sizeof *l->locations);
  if (!l->regs || !l->locations)
    goto done;
  memset(seen, 0, n * sizeof *seen);
  for (unsigned i = 0; i < n; i++) {
    X64GNode *v = g->n + x64g_root(g, i);
    AirCrossValue *d = x->value + g->n[i].id;
    if (v != g->n + i)
      x->request->merged++;
    unsigned place, key = x64_cross_key(d);
    if (v->color >= 0) {
      place = loc[key][v->color];
      x->request->residents++;
    } else {
      if (!g->n[i].uses)
        continue;
      if (v->spill >= 0) {
        d->home = (unsigned)v->spill;
        continue;
      }
      /* Reuse the simplify stack as typed free lists. Each rejected
       * location is occupied by a neighbor, bounding the search by
       * degree. Only the contracted graph matters for spill sharing. */
      const int *adj = x64g_adj_cptr(v);
      for (unsigned j = 0; j < v->nadj; j++) {
        int spill = g->n[adj[j]].spill;
        if (spill >= 0)
          seen[spill - 1] = i + 1;
      }
      place = spills[key];
      while (place && seen[place - 1] == i + 1)
        place = stack[place - 1];
    }
    if (!place) {
      l->locations[l->nlocations] = (AirVar){.type = d->type, .vec_bytes = d->bytes};
      l->regs[l->nlocations] = v->color;
      place = ++l->nlocations;
      if (v->color < 0) {
        stack[place - 1] = spills[key];
        spills[key] = place;
        x->request->stack++;
      } else {
        loc[key][v->color] = place;
      }
    }
    if (v->color < 0)
      v->spill = (int)place;
    d->home = place;
  }
  /* Reuse the sorted interference sweep, before discarding its sparse
   * ranges. Entry includes phi definitions. Exit includes incoming-edge
   * uses, even when a coalesced transfer emits no instructions at all. */
  unsigned nb = x->f->nb, b = 0;
  l->borders = calloc(2 * nb, sizeof *l->borders);
  if (!l->borders)
    goto done;
  for (unsigned i = 0; i < gr->nsegs; i++) {
    X64GSeg s = gr->segs[i];
    while (b + 1 < nb && s.start >= x->f->block[b + 1].start + 2 * (b + 1))
      ++b;
    const AirBlock *bb = &x->f->block[b];
    if (s.start < bb->start + 2 * b || s.end > bb->end + 2 * b + 2)
      goto done;
    X64GNode *root = g->n + x64g_root(g, s.node);
    if (root->color < 0)
      continue;
    unsigned bit = 1u << (root->color + 16 * root->cls);
    if (s.start == bb->start + 2 * b)
      l->borders[b] |= bit;
    if (s.end == bb->end + 2 * b + 2)
      l->borders[nb + b] |= bit;
  }
  x->request->ranges = gr->nsegs;
  ok = 1;
done:
  free(state);
  free(stack);
  free(seen);
  return ok;
}

/* A separate, bounded post-coloring pass. A spill remains authoritative
 * everywhere; reload once on a dedicated preheader edge and use an existing
 * callee-saved color only where it was unused by *all* assigned SSA ranges.
 * Do not change phi-edge reads, merge homes, add a saved register, or borrow
 * across an irreducible/multi-entry loop. The original memory home is never
 * overwritten by the loan. */
static int x64_cross_loop_loan(X64CrossRanges *r, AirCross *x, AirCrossLower *l) {
  const AirFunction *f = x->f;
  if (!air_native_cross_enabled(f,AIR_OPT_FEATURE_CROSS_LOOP_LOANS,"AIR_CROSS_SSA_LOOP_LOANS")) return 1;
  AirFlow *g = &x->graph;
  X64GGraph *gr = &r->gr;
  unsigned n = g->n, size = x->max_id + 1;
  if (!n || n > AIR_MAX_BLOCKS || !l->borders || f->nv > AIR_MAX_VALUES) return 1;
  unsigned *busy = calloc(n, sizeof *busy);
  uint8_t *flags = calloc((size_t)2*n + (size_t)size, 1);
  if (!busy || !flags) { free(busy); free(flags); return 0; }
  uint8_t *member = flags, *best = flags + n, *at_pre = best + n;
  unsigned b = 0, colors = 0, best_score = 0, best_id = 0, best_home = 0, best_pre = 0;
  /* Index existing handles once; selecting a typed color must not rescan
   * every lowered location for each candidate value. */
  unsigned typed_colors[2] = {0, 0}, handles[2][16] = {{0}};
  for (unsigned j = 0; j < l->nlocations; ++j) {
    int reg = l->regs[j];
    AirType type = l->locations[j].type;
    if (reg < 0 || reg >= 16 || (type != AIR_U64 && type != AIR_I64)) continue;
    unsigned t = type == AIR_I64;
    colors |= 1u << reg;
    typed_colors[t] |= 1u << reg;
    if (!handles[t][reg]) handles[t][reg] = j+1;
  }
  for (unsigned i = 0; i < gr->nsegs; ++i) {
    X64GSeg seg = gr->segs[i];
    while (b + 1 < n && seg.start >= f->block[b+1].start + 2*(b+1)) ++b;
    X64GNode *node = gr->g.n + x64g_root(&gr->g, seg.node);
    if (!node->cls && node->color >= 0) busy[b] |= 1u << node->color;
  }
  uint64_t b64 = UINT64_C(8) * ((uint64_t)f->nv + (uint64_t)n + (uint64_t)g->off[n]);
  unsigned budget = b64 > UINT32_MAX ? UINT32_MAX : (unsigned)b64;
  unsigned attempts = 0, free_loops = 0, spills_at_pre = 0, eligible = 0;
  for (unsigned h = 1; h < n && attempts < 24 && budget; ++h) {
    unsigned count, pre;
    if (!air_flow_loop(g, h, &budget, &count, &pre) || pre == AIR_FLOW_NONE ||
        count > 128 || g->off[pre+1] - g->off[pre] != 1 || g->to[g->off[pre]] != h)
      continue;
    ++attempts;
    memset(member, 0, n);
    unsigned available = colors & ~busy[pre];
    for (unsigned k = 0; k < count; ++k) {
      b = g->queue[k]; member[b] = 1; available &= ~busy[b];
      if (!air_flow_dominates(g, h, b)) available = 0;
    }
    if (member[pre]) continue;
    /* A dominated natural body may still have an unusual incoming edge.
     * Enforce one real region entry; appended split blocks are covered by
     * the lowerer's boundary-mask propagation. */
    for (unsigned k = 0; k < count && available; ++k) {
      b = g->queue[k];
      if (!air_flow_charge(&budget, g->roff[b+1] - g->roff[b])) {
        budget = 0; available = 0; break;
      }
      for (unsigned j = g->roff[b]; j < g->roff[b+1]; ++j)
        if (!member[g->from[j]] && !(b == h && g->from[j] == pre)) { available = 0; break; }
    }
    if (!available || !air_flow_charge(&budget, gr->nsegs + size)) continue;
    ++free_loops;
    memset(at_pre, 0, size);
    unsigned out = f->block[pre].end + 2*pre + 2;
    for (unsigned i = 0; i < gr->nsegs; ++i) {
      X64GSeg seg = gr->segs[i];
      if (seg.end == out && seg.start >= f->block[pre].start + 2*pre)
        at_pre[gr->g.n[seg.node].id] = 1;
    }
    for (unsigned id = 1; id < size; ++id) {
      const AirCrossValue *d = x->value + id;
      if (!at_pre[id] || d->root != id || !d->home ||
          d->home > l->nlocations || l->regs[d->home-1] >= 0 ||
          (d->type != AIR_U64 && d->type != AIR_I64) || member[d->block] ||
          !air_flow_dominates(g, d->block, pre)) continue;
      ++spills_at_pre;
      unsigned score = 0, hot = 0, sole = 0;
      for (unsigned j = r->first[id]; j; j = r->uses[j].next) {
        if (!air_flow_charge(&budget, 1)) { budget = 0; break; }
        unsigned use = r->uses[j].block;
        /* Phi transfers intentionally continue reading the original spill.
         * Count only ordinary reads that lowering actually replaces. */
        if (!member[use] || r->uses[j].end == f->block[use].end + 2*use + 2) continue;
        ++score; sole = use;
      }
      /* One load site can still be worthwhile when it is on every
       * backedge path. Only check this for a sole use, and charge all
       * predecessors including duplicate switch edges. */
      if (score == 1 && air_flow_charge(&budget, g->roff[h+1] - g->roff[h])) {
        hot = 1;
        for (unsigned e = g->roff[h]; e < g->roff[h+1]; ++e)
          if (member[g->from[e]] && !air_flow_dominates(g, sole, g->from[e])) { hot = 0; break; }
      }
      if (score && (score >= 2 || hot) && budget) ++eligible;
      if (!score || (score < 2 && !hot) || score <= best_score || !budget) continue;
      unsigned t = d->type == AIR_I64, picks = available & typed_colors[t];
      if (!picks) continue;
      if (!air_flow_charge(&budget, n)) { budget = 0; break; }
      unsigned reg = (unsigned)__builtin_ctz(picks);
      best_score = score; best_id = id; best_home = handles[t][reg]; best_pre = pre;
      memcpy(best, member, n);
    }
  }
  if (getenv("AIR_CROSS_SSA_TRACE"))
    fprintf(stderr, "cross-loop-census blocks=%u loops=%u free=%u spills=%u eligible=%u\n", n, attempts, free_loops, spills_at_pre, eligible);
  if (best_id) {
    l->loan_members = malloc(n);
    if (l->loan_members) {
      memcpy(l->loan_members, best, n);
      l->loan_id = best_id; l->loan_home = best_home; l->loan_pre = best_pre;
      unsigned bit = 1u << l->regs[best_home-1];
      l->borders[n + best_pre] |= bit;
      for (b = 0; b < n; ++b) if (best[b]) {
        l->borders[b] |= bit;
        l->borders[n+b] |= bit;
      }
      if (getenv("AIR_CROSS_SSA_TRACE"))
        fprintf(stderr, "cross-loop-loan value=%u reg=%d pre=%u reads=%u\n", best_id, l->regs[best_home-1], best_pre, best_score);
    }
  }
  free(busy); free(flags);
  return 1;
}

/* Append or reuse a typed physical location handle in AirCrossLower. */
static unsigned x64_cross_add_loc(AirCrossLower *l, unsigned *loc_cap,
                                  AirType type, uint8_t bytes, int reg) {
  if (reg >= 0) {
    for (unsigned j = 0; j < l->nlocations; ++j)
      if (l->regs[j] == reg && l->locations[j].type == type &&
          l->locations[j].vec_bytes == bytes)
        return j + 1u;
  }
  if (l->nlocations >= *loc_cap) {
    unsigned nc = *loc_cap ? *loc_cap * 2u : 16u;
    if (nc <= l->nlocations) nc = l->nlocations + 16u;
    int *nr = (int *)realloc(l->regs, (size_t)nc * sizeof *nr);
    if (!nr) return 0;
    l->regs = nr;
    AirVar *nl = (AirVar *)realloc(l->locations, (size_t)nc * sizeof *nl);
    if (!nl) return 0;
    l->locations = nl;
    *loc_cap = nc;
  }
  l->locations[l->nlocations] = (AirVar){.type = type, .vec_bytes = bytes};
  l->regs[l->nlocations] = reg;
  return ++l->nlocations;
}

static int x64_cross_push_split(AirCrossLower *l, AirCrossRegionSplit sp) {
  if (l->nsplits == l->split_cap) {
    unsigned nc = l->split_cap ? l->split_cap * 2u : 8u;
    AirCrossRegionSplit *p = (AirCrossRegionSplit *)realloc(l->splits, (size_t)nc * sizeof *p);
    if (!p) return 0;
    l->splits = p;
    l->split_cap = nc;
  }
  sp.next_for_val = l->split_of[sp.id];
  l->split_of[sp.id] = (int)l->nsplits;
  l->splits[l->nsplits++] = sp;
  return 1;
}

/* Estimate peak simultaneously live block-local integer values in block b,
 * used to ensure caller-saved regional borrows never starve local temps. */
static unsigned x64_cross_block_local_pressure(const AirFunction *f, unsigned b,
                                               const int *var_reg) {
  const AirBlock *bb = &f->block[b];
  unsigned len = bb->end - bb->start;
  if (len <= 2u) return len;
  if (len > 512u) return 6u; /* conservative fallback for huge blocks */
  unsigned last_use[512];
  memset(last_use, 0, len * sizeof(unsigned));
  for (unsigned i = bb->start; i < bb->end; ++i) {
    const AirValue *v = &f->v[i];
    int ar = air_arity(v->op);
    for (int k = 0; k < ar && k < 3; ++k) {
      unsigned op = k == 0 ? v->a : k == 1 ? v->b : v->c;
      if (op >= bb->start && op < i) last_use[op - bb->start] = i;
    }
    if (v->op == AIR_CALL && v->aux >= 0 && (unsigned)v->aux < f->ncalls) {
      const AirCall *c = &f->calls[(unsigned)v->aux];
      if (!c->is_short && v->a >= bb->start && v->a < i) last_use[v->a - bb->start] = i;
      for (unsigned j = 0; j < c->nargs; ++j) {
        unsigned av = f->call_args[c->arg_start + j].val;
        if (av >= bb->start && av < i) last_use[av - bb->start] = i;
      }
    }
  }
  if (air_exit_has_value(bb->exit) && bb->result >= bb->start && bb->result < bb->end)
    last_use[bb->result - bb->start] = bb->end;
  unsigned peak = 0, cur = 0;
  for (unsigned i = bb->start; i < bb->end; ++i) {
    for (unsigned j = bb->start; j < i; ++j)
      if (last_use[j - bb->start] == i) {
        const AirValue *vj = &f->v[j];
        if (!(var_reg && vj->op == AIR_VGET && vj->imm < f->nvars && var_reg[vj->imm] >= 0) &&
            !air_is_xmm_type(vj->type) &&
            vj->op != AIR_IMM && vj->op != AIR_NOP && vj->op != AIR_VSET &&
            vj->op != AIR_STORE && vj->op != AIR_FRAME_ADDR)
          if (cur) cur--;
      }
    const AirValue *v = &f->v[i];
    if (var_reg && v->op == AIR_VGET && v->imm < f->nvars && var_reg[v->imm] >= 0)
      continue;
    if (last_use[i - bb->start] > i && !air_is_xmm_type(v->type) &&
        v->op != AIR_IMM && v->op != AIR_NOP && v->op != AIR_VSET &&
        v->op != AIR_STORE && v->op != AIR_FRAME_ADDR) {
      cur++;
      if (cur > peak) peak = cur;
    }
  }
  return peak;
}

static unsigned x64_cross_block_local_pressure_ssa(const AirCross *x, const AirCrossLower *l,
                                                   unsigned b) {
  const AirFunction *f = x->f;
  const AirBlock *bb = &f->block[b];
  unsigned len = bb->end - bb->start;
  if (len <= 2u) return len;
  if (len > 512u) return 6u;
  unsigned last_use[512];
  uint8_t is_res[512];
  memset(last_use, 0, len * sizeof(unsigned));
  memset(is_res, 0, len);
  for (unsigned i = bb->start; i < bb->end; ++i) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VGET) {
      unsigned id = x->value[i + 1u].root;
      unsigned h = x->value[id].home;
      if (h && h <= l->nlocations && l->regs[h - 1u] >= 0)
        is_res[i - bb->start] = 1;
    }
    int ar = air_arity(v->op);
    for (int k = 0; k < ar && k < 3; ++k) {
      unsigned op = k == 0 ? v->a : k == 1 ? v->b : v->c;
      if (op >= bb->start && op < i) last_use[op - bb->start] = i;
    }
    if (v->op == AIR_CALL && v->aux >= 0 && (unsigned)v->aux < f->ncalls) {
      const AirCall *c = &f->calls[(unsigned)v->aux];
      if (!c->is_short && v->a >= bb->start && v->a < i) last_use[v->a - bb->start] = i;
      for (unsigned j = 0; j < c->nargs; ++j) {
        unsigned av = f->call_args[c->arg_start + j].val;
        if (av >= bb->start && av < i) last_use[av - bb->start] = i;
      }
    }
  }
  if (air_exit_has_value(bb->exit) && bb->result >= bb->start && bb->result < bb->end)
    last_use[bb->result - bb->start] = bb->end;
  unsigned peak = 0, cur = 0;
  for (unsigned i = bb->start; i < bb->end; ++i) {
    for (unsigned j = bb->start; j < i; ++j)
      if (last_use[j - bb->start] == i && !is_res[j - bb->start]) {
        const AirValue *vj = &f->v[j];
        if (!air_is_xmm_type(vj->type) &&
            vj->op != AIR_IMM && vj->op != AIR_NOP && vj->op != AIR_VSET &&
            vj->op != AIR_STORE && vj->op != AIR_FRAME_ADDR)
          if (cur) cur--;
      }
    if (is_res[i - bb->start]) continue;
    const AirValue *v = &f->v[i];
    if (last_use[i - bb->start] > i && !air_is_xmm_type(v->type) &&
        v->op != AIR_IMM && v->op != AIR_NOP && v->op != AIR_VSET &&
        v->op != AIR_STORE && v->op != AIR_FRAME_ADDR) {
      cur++;
      if (cur > peak) peak = cur;
    }
  }
  return peak;
}

typedef struct {
  unsigned id;
  float weight;
} X64CrossSpillCand;

static int x64_cross_cand_cmp(const void *pa, const void *pb) {
  const X64CrossSpillCand *a = (const X64CrossSpillCand *)pa;
  const X64CrossSpillCand *b = (const X64CrossSpillCand *)pb;
  if (a->weight != b->weight) return a->weight > b->weight ? -1 : 1;
  return a->id < b->id ? -1 : (a->id > b->id ? 1 : 0);
}

/* Profile-weighted regional live-range splitting and spill eviction, inspired
 * by FTLC's funcalloc.h. Extends loop loans to general hot CFG regions:
 *   - Natural loops (single- or multi-entry, and loops with cold call/conflict
 *     sub-regions punched out).
 *   - General hot sub-CFGs grown from hot use/def blocks with greedy min-cut
 *     boundary refinement.
 *   - Caller-saved GPRs and XMM8..13 inside proven call-free hot regions.
 *   - Regional spill eviction: evicting or splitting a cold occupant out of a
 *     hot region when net weighted dynamic spill traffic strictly decreases.
 *   - Strict cost/traffic acceptance gate rejecting disproportionate plans. */
static void x64_cross_regional_split(X64CrossRanges *r, AirCross *x, AirCrossLower *l,
                                     const X64RegionFreq *rf, const X64AbiView *abi) {
  const AirFunction *f = x->f;
  if (!rf || !rf->freq || !l->borders) return;
  if (!air_native_cross_enabled(f, AIR_OPT_FEATURE_REGIONAL_SPLIT, "AIR_REGIONAL_SPLIT"))
    return;
  AirFlow *g = &x->graph;
  X64GGraph *gr = &r->gr;
  unsigned n = g->n, size = x->max_id + 1u, edges = g->off[n];
  if (n < 2u || n > 4096u || f->nv > 65536u || !gr->nsegs) return;
  /* Guard against Win64 or explicit ABI profiles. */
  if (abi->explicit_profile) return;

  /* Compute incoming argument masks and callee-saved mask matching x64_layout.h. */
  static const int sysv_arg_gprs[6] = {7, 6, 2, 1, 8, 9};
  unsigned incoming_gpr = 0, incoming_xmm = 0;
  unsigned gi = 0, xi = 0;
  for (unsigned p = 0; p < f->argc; ++p) {
    if (f->param_f64 && f->param_f64[p]) {
      if (xi < 8u) incoming_xmm |= 1u << xi;
      xi++;
    } else {
      if (gi < 6u) incoming_gpr |= 1u << (unsigned)sysv_arg_gprs[gi];
      gi++;
    }
  }
  unsigned cs_gpr_mask = 0;
  for (unsigned i = 0; i < abi->n_callee_gprs; ++i)
    cs_gpr_mask |= 1u << abi->callee_gprs[i];

  /* Available caller-saved GPRs in call-free hot regions (excluding scratch
   * rax/r10/r11). Regions for caller-saved GPRs never include block 0, so
   * incoming argument registers are free in all blocks b >= 1 after entry. */
  static const int vol_order[4] = {8, 9, 2, 1};
  int vol_gprs[4];
  unsigned n_vol_gprs = 0;
  unsigned base_local_gprs = 6;
  for (unsigned i = 0; i < 4u; ++i)
    vol_gprs[n_vol_gprs++] = vol_order[i];
  (void)incoming_gpr;

  unsigned used_cs_mask = 0;
  for (unsigned j = 0; j < l->nlocations; ++j) {
    int rr = l->regs[j];
    if (rr >= 0 && !air_is_xmm_type(l->locations[j].type) &&
        (cs_gpr_mask & (1u << (unsigned)rr)))
      used_cs_mask |= 1u << (unsigned)rr;
  }

  /* Build per-block register ownership table and per-value live block CSR. */
  int *owner = (int *)calloc((size_t)n * 32u, sizeof *owner);
  unsigned *seg_off = (unsigned *)calloc((size_t)size + 1u, sizeof *seg_off);
  unsigned *seg_blk = (unsigned *)malloc((size_t)gr->nsegs * sizeof *seg_blk);
  uint8_t *local_pres = (uint8_t *)calloc(n, 1);
  uint8_t *vol_used = (uint8_t *)calloc(n, 1);
  uint8_t *edge_has_phi = (uint8_t *)calloc(edges ? edges : 1u, 1);
  float *val_phi_w = (float *)calloc(size, sizeof(float));
  float *val_use_tot = (float *)calloc(size, sizeof(float));
  uint8_t *live_mark = (uint8_t *)calloc((size_t)6u * n, 1);
  uint16_t *block_clob_gpr = (uint16_t *)calloc(n, sizeof *block_clob_gpr);
  uint16_t *block_clob_xmm = (uint16_t *)calloc(n, sizeof *block_clob_xmm);
  int *split_of = (int *)malloc((size_t)size * sizeof *split_of);
  X64CrossSpillCand *cands = (X64CrossSpillCand *)malloc((size_t)size * sizeof *cands);
  if (!owner || !seg_off || !seg_blk || !local_pres || !vol_used ||
      !edge_has_phi || !val_phi_w || !val_use_tot || !live_mark ||
      !block_clob_gpr || !block_clob_xmm || !split_of || !cands) {
    free(owner); free(seg_off); free(seg_blk); free(local_pres); free(vol_used);
    free(edge_has_phi); free(val_phi_w); free(val_use_tot); free(live_mark);
    free(block_clob_gpr); free(block_clob_xmm); free(split_of); free(cands);
    return;
  }
  for (unsigned b = 0; b < n; ++b) {
    if (!rf->has_call[b]) continue;
    unsigned cg = 0, cx = 0;
    for (unsigned vi = f->block[b].start; vi < f->block[b].end; ++vi) {
      AirOp op = f->v[vi].op;
      if (op == AIR_CALL) {
        cg |= x64_call_clob_mask(f, vi, 0, cs_gpr_mask);
        cx |= x64_call_clob_mask(f, vi, 1, 0);
      } else if (op == AIR_BOUNDS_CHECK) {
        cg = ~cs_gpr_mask & 0xffffu;
        cx = 0xffffu;
      }
    }
    block_clob_gpr[b] = (uint16_t)cg;
    block_clob_xmm[b] = (uint16_t)cx;
  }
  for (unsigned i = 0; i < size; ++i) split_of[i] = -1;
  uint8_t *cand_R = live_mark + n;
  uint8_t *best_R = cand_R + n;
  uint8_t *val_live = best_R + n;
  uint8_t *tmp_R = val_live + n;
  uint8_t *val_cov = tmp_R + n;

  /* Map each segment to its block and build CSR + owner[]. */
  {
    unsigned b = 0;
    for (unsigned i = 0; i < gr->nsegs; ++i) {
      X64GSeg seg = gr->segs[i];
      while (b + 1u < n && seg.start >= f->block[b + 1u].start + 2u * (b + 1u)) ++b;
      unsigned id = gr->g.n[seg.node].id;
      if (id < size) seg_off[id + 1u]++;
      X64GNode *root = gr->g.n + x64g_root(&gr->g, seg.node);
      if (root->color >= 0) {
        unsigned pr = (unsigned)root->color + 16u * root->cls;
        int *slot = &owner[(size_t)b * 32u + pr];
        if (*slot == 0) *slot = (int)id;
        else if (*slot != (int)id) *slot = -1;
      }
    }
    for (unsigned id = 1; id <= size; ++id) seg_off[id] += seg_off[id - 1u];
    unsigned *fill = (unsigned *)malloc((size_t)size * sizeof *fill);
    if (!fill) {
      free(owner); free(seg_off); free(seg_blk); free(local_pres); free(vol_used);
      free(edge_has_phi); free(val_phi_w); free(val_use_tot); free(live_mark);
      free(split_of); free(cands);
      return;
    }
    memcpy(fill, seg_off, (size_t)size * sizeof *fill);
    b = 0;
    for (unsigned i = 0; i < gr->nsegs; ++i) {
      X64GSeg seg = gr->segs[i];
      while (b + 1u < n && seg.start >= f->block[b + 1u].start + 2u * (b + 1u)) ++b;
      unsigned id = gr->g.n[seg.node].id;
      if (id < size) seg_blk[fill[id]++] = b;
    }
    free(fill);
  }
  /* Lock registers already claimed by x64_cross_loop_loan. */
  if (l->loan_id && l->loan_home && l->loan_members) {
    int lr = l->regs[l->loan_home - 1u];
    if (lr >= 0 && lr < 16) {
      owner[(size_t)l->loan_pre * 32u + (unsigned)lr] = -1;
      for (unsigned b = 0; b < n; ++b)
        if (l->loan_members[b]) owner[(size_t)b * 32u + (unsigned)lr] = -1;
    }
  }
  for (unsigned b = 0; b < n; ++b)
    local_pres[b] = (uint8_t)x64_cross_block_local_pressure_ssa(x, l, b);

  /* Record existing phi copy edges and phi copy weights per value. */
  for (unsigned p = 1; p <= x->np; ++p) {
    const AirCrossPhi *phi = x->phi + p;
    if (x->value[phi->id].root != phi->id) continue;
    for (unsigned j = 0; j < phi->count; ++j) {
      const AirCrossInput *in = x->input + phi->first + j;
      float ef = x64_region_edge_freq(f, g, rf, in->pred, phi->block);
      if (air_cross_move(x, phi, in)) edge_has_phi[in->edge] = 1;
      else if (!in->lhs && in->value != phi->id && in->value < size && phi->id < size) {
        /* Coalesced phi edge: evicting either endpoint would uncoalesce it. */
        val_phi_w[phi->id] += ef;
        val_phi_w[in->value] += ef;
      }
    }
  }

  /* Precompute natural loops (up to 64 loops) for loop-region & cold-hole candidates. */
  enum { MAX_LOOPS = 64 };
  unsigned loop_hdr[MAX_LOOPS], loop_off[MAX_LOOPS + 1];
  unsigned *loop_mem = NULL;
  unsigned nloops = 0, loop_cap = 0, loop_used = 0;
  unsigned loop_budget = 8u * (n + edges + 32u);
  loop_off[0] = 0;
  for (unsigned h = 1; h < n && nloops < MAX_LOOPS && loop_budget; ++h) {
    if (!rf->header[h]) continue;
    unsigned count = 0;
    AirBlockId pre = AIR_FLOW_NONE;
    if (!air_flow_loop(g, h, &loop_budget, &count, &pre) || count > 512u) continue;
    if (loop_used + count > loop_cap) {
      unsigned nc = loop_cap ? loop_cap * 2u : 256u;
      while (nc < loop_used + count) nc *= 2u;
      unsigned *nm = (unsigned *)realloc(loop_mem, (size_t)nc * sizeof *nm);
      if (!nm) break;
      loop_mem = nm;
      loop_cap = nc;
    }
    loop_hdr[nloops] = h;
    for (unsigned k = 0; k < count; ++k) loop_mem[loop_used++] = g->queue[k];
    loop_off[++nloops] = loop_used;
  }

  /* Score every cross-SSA value's dynamic access traffic and collect spilled candidates. */
  unsigned ncands = 0;
  double baseline_spill_traffic = 0.0;
  for (unsigned id = 1; id < size; ++id) {
    const AirCrossValue *d = x->value + id;
    if (d->root != id || !d->home || d->home > l->nlocations) continue;
    if (seg_off[id] == seg_off[id + 1u]) continue;
    float w = d->block < n ? x64_rf_block_freq(rf, d->block) : 0.0f;
    for (unsigned j = r->first[id]; j; j = r->uses[j].next)
      w += x64_rf_block_freq(rf, r->uses[j].block);
    val_use_tot[id] = w;
    if (l->regs[d->home - 1u] >= 0) continue;
    baseline_spill_traffic += (double)w;
    if (id == l->loan_id || d->bytes) continue;
    if (!air_int_width(d->type) && d->type != AIR_BOOL && d->type != AIR_F64 &&
        d->type != AIR_F32) continue;
    if (w > 0.25f) cands[ncands++] = (X64CrossSpillCand){id, w};
  }
  if (!ncands) {
    free(loop_mem);
    free(owner); free(seg_off); free(seg_blk); free(local_pres); free(vol_used);
    free(edge_has_phi); free(val_phi_w); free(val_use_tot); free(live_mark);
    free(split_of); free(cands);
    return;
  }
  qsort(cands, ncands, sizeof *cands, x64_cross_cand_cmp);

  /* Precompute per-block loop membership and fast scratch for cold punching. */
  uint32_t *blk_stamp = (uint32_t *)calloc(n, sizeof *blk_stamp);
  uint32_t *loop_has_v = (uint32_t *)calloc(nloops ? nloops : 1u, sizeof *loop_has_v);
  unsigned *dom_work = (unsigned *)malloc((size_t)n * sizeof *dom_work);
  if (!blk_stamp || !loop_has_v || !dom_work) {
    free(blk_stamp); free(loop_has_v); free(dom_work);
    free(loop_mem);
    free(owner); free(seg_off); free(seg_blk); free(local_pres); free(vol_used);
    free(edge_has_phi); free(val_phi_w); free(val_use_tot); free(live_mark);
    free(split_of); free(cands);
    return;
  }
  uint32_t stamp_gen = 0;

  /* Helper state for location growth and overall acceptance accounting. */
  unsigned loc_cap = l->nlocations;
  l->split_of = split_of;
  l->weighted_spill_before = baseline_spill_traffic;
  l->weighted_spill_after = baseline_spill_traffic;
  unsigned total_new_splits = 0;
  enum { MAX_REGION_SPLITS = 24, MAX_TOTAL_NEW_EDGES = 24, MAX_VICTIMS = 2,
         MAX_CAND_EVAL = 32, MAX_REGIONS_PER_VAL = 3 };
  unsigned budget = 20u * (f->nv + n + edges + 64u);
  unsigned eval_limit = ncands < MAX_CAND_EVAL ? ncands : MAX_CAND_EVAL;

  for (unsigned ci = 0; ci < eval_limit && l->nsplits < MAX_REGION_SPLITS &&
       total_new_splits < MAX_TOTAL_NEW_EDGES && budget; ++ci) {
    unsigned v = cands[ci].id;
    const AirCrossValue *dv = x->value + v;
    unsigned cls = !!air_is_xmm_type(dv->type);
    unsigned s0 = seg_off[v], s1 = seg_off[v + 1u];
    if (s1 - s0 < 2u || !air_flow_charge(&budget, s1 - s0 + 8u)) continue;

    /* Mark live blocks of v, blocks already covered by a region of v, and
     * which blocks actually use/define v. */
    memset(val_live, 0, n);
    memset(val_cov, 0, n);
    for (unsigned si = s0; si < s1; ++si) val_live[seg_blk[si]] = 1;
    for (int idx = l->split_of[v]; idx >= 0; idx = l->splits[idx].next_for_val) {
      for (unsigned si = s0; si < s1; ++si)
        if (l->splits[idx].member[seg_blk[si]]) val_cov[seg_blk[si]] = 1;
    }
    ++stamp_gen;
    if (dv->block < n) blk_stamp[dv->block] = stamp_gen;
    for (unsigned j = r->first[v]; j; j = r->uses[j].next)
      blk_stamp[r->uses[j].block] = stamp_gen;

    /* Assemble candidate physical registers for this value's class. */
    int reg_cands[16];
    unsigned n_reg_cands = 0;
    if (!cls) {
      for (unsigned i = 0; i < (unsigned)gr->gnpal; ++i)
        reg_cands[n_reg_cands++] = gr->gpal[i];
      for (unsigned i = 0; i < n_vol_gprs; ++i)
        reg_cands[n_reg_cands++] = vol_gprs[i];
    } else {
      for (unsigned i = 0; i < (unsigned)gr->xnpal; ++i) {
        int xr = gr->xpal[i];
        if (!(incoming_xmm & (1u << (unsigned)xr)))
          reg_cands[n_reg_cands++] = xr;
      }
    }

    /* Allow up to MAX_REGIONS_PER_VAL disjoint profitable register regions
     * for each hot spilled value (e.g. separate hot loops in zlib/LZ4). */
    for (unsigned reg_iter = 0; reg_iter < MAX_REGIONS_PER_VAL &&
         l->nsplits < MAX_REGION_SPLITS &&
         total_new_splits < MAX_TOTAL_NEW_EDGES && budget; ++reg_iter) {
    /* Pre-filter loops containing at least one uncovered use or def of v. */
    unsigned v_loops[MAX_LOOPS], nv_loops = 0;
    for (unsigned li = 0; li < nloops; ++li) {
      unsigned lo = loop_off[li], hi = loop_off[li + 1u];
      for (unsigned k = lo; k < hi; ++k) {
        unsigned b = loop_mem[k];
        if (val_live[b] && !val_cov[b] && blk_stamp[b] == stamp_gen) {
          v_loops[nv_loops++] = li;
          break;
        }
      }
    }

    float best_net = 0.0f, best_saved = 0.0f, best_cost = 0.0f;
    int best_reg = -1;
    uint8_t best_sad = 0;
    unsigned best_new_splits = 0;
    unsigned best_nvictims = 0;
    unsigned best_victims[MAX_VICTIMS] = {0};
    uint8_t best_vfull[MAX_VICTIMS] = {0};
    uint8_t best_vsad[MAX_VICTIMS] = {0};

    for (unsigned ri = 0; ri < n_reg_cands && budget; ++ri) {
      int reg = reg_cands[ri];
      unsigned pr = (unsigned)reg + 16u * cls;
      int is_cs = !cls && ((cs_gpr_mask & (1u << (unsigned)reg)) != 0);
      float prologue_cost = (is_cs && !(used_cs_mask & (1u << (unsigned)reg))) ? 4.0f : 0.0f;

      /* Evaluate candidate region cand_R[] for (v, reg). */
      /* We test: (a) natural loops touching v + cold-hole-punched loops,
       * (b) all legal free blocks of v (cold-conflict / call-hole splitting),
       * and (c) hot-seed region with greedy boundary refinement. */
      unsigned ntrials = 2u + 2u * nv_loops;
      for (unsigned tr = 0; tr < ntrials && budget; ++tr) {
        /* Clear only v's live blocks in cand_R instead of full O(n) memset. */
        for (unsigned si = s0; si < s1; ++si) cand_R[seg_blk[si]] = 0;
        unsigned rcount = 0;
        if (tr < 2u * nv_loops) {
          unsigned li = v_loops[tr / 2u];
          int punch_cold = (int)(tr & 1u);
          unsigned lo = loop_off[li], hi = loop_off[li + 1u];
          unsigned hdr = loop_hdr[li];
          int any_use_in_loop = 0;
          for (unsigned k = lo; k < hi; ++k) {
            unsigned b = loop_mem[k];
            if (!val_live[b] || val_cov[b]) continue;
            cand_R[b] = 1;
            rcount++;
          }
          if (!rcount) continue;
          if (punch_cold) {
            /* O(|L|) dominator-tree DFS punching of cold call/conflict sub-regions. */
            unsigned wtop = 0;
            int punched = 0;
            for (unsigned k = lo; k < hi; ++k) {
              unsigned b = loop_mem[k];
              if (!cand_R[b] || b == hdr) continue;
              int bad = (!is_cs && ((cls ? block_clob_xmm[b] : block_clob_gpr[b]) & (1u << (unsigned)reg))) ||
                        (!cls && reg == 2 && rf->has_div[b]) ||
                        (!cls && reg == 1 && rf->has_vshift[b]) ||
                        (!is_cs && !cls && (b == 0 || local_pres[b] + vol_used[b] + 2u > base_local_gprs)) ||
                        (owner[(size_t)b * 32u + pr] != 0 && rf->loop_freq[b] <= 0.35f);
              if (bad) {
                cand_R[b] = 0;
                rcount--;
                punched = 1;
                dom_work[wtop++] = b;
              }
            }
            while (wtop) {
              unsigned u = dom_work[--wtop];
              for (unsigned ch = g->child[u]; ch != AIR_FLOW_NONE; ch = g->next[ch]) {
                if (cand_R[ch]) {
                  cand_R[ch] = 0;
                  rcount--;
                  dom_work[wtop++] = ch;
                }
              }
            }
            if (!punched || !rcount) continue;
          }
          for (unsigned j = r->first[v]; j; j = r->uses[j].next)
            if (cand_R[r->uses[j].block]) { any_use_in_loop = 1; break; }
          if (!any_use_in_loop && !cand_R[dv->block]) continue;
        } else if (tr == 2u * nv_loops) {
          /* General cold-hole / call-hole split: include every uncovered live block
           * of v where reg is legal and free (keeps v in reg everywhere except the
           * conflicting or call-clobbered cold blocks!). */
          for (unsigned si = s0; si < s1; ++si) {
            unsigned b = seg_blk[si];
            if (!g->reachable[b] || val_cov[b]) continue;
            if (!is_cs && ((cls ? block_clob_xmm[b] : block_clob_gpr[b]) & (1u << (unsigned)reg))) continue;
            if (!cls && !is_cs && (b == 0 || (reg == 2 && rf->has_div[b]) ||
                                   (reg == 1 && rf->has_vshift[b]) ||
                                   local_pres[b] + vol_used[b] + 2u > base_local_gprs))
              continue;
            if (owner[(size_t)b * 32u + pr] != 0) continue;
            cand_R[b] = 1;
            rcount++;
          }
          if (!rcount) continue;
        } else {
          /* Hot-seed region (allows evicting cold occupants in hot blocks) +
           * greedy min-cut boundary refinement. */
          float max_f = 0.0f;
          for (unsigned j = r->first[v]; j; j = r->uses[j].next) {
            unsigned ub = r->uses[j].block;
            if (val_cov[ub]) continue;
            float bf = x64_rf_block_freq(rf, ub);
            if (bf > max_f) max_f = bf;
          }
          if (dv->block < n && !val_cov[dv->block] && x64_rf_block_freq(rf, dv->block) > max_f)
            max_f = x64_rf_block_freq(rf, dv->block);
          float thresh = max_f * 0.25f;
          for (unsigned j = r->first[v]; j; j = r->uses[j].next) {
            unsigned b = r->uses[j].block;
            if (!val_live[b] || val_cov[b] || !g->reachable[b] || cand_R[b]) continue;
            if (x64_rf_block_freq(rf, b) < thresh) continue;
            if (!is_cs && ((cls ? block_clob_xmm[b] : block_clob_gpr[b]) & (1u << (unsigned)reg))) continue;
            if (!cls && !is_cs && (b == 0 || (reg == 2 && rf->has_div[b]) ||
                                   (reg == 1 && rf->has_vshift[b]) ||
                                   local_pres[b] + vol_used[b] + 2u > base_local_gprs))
              continue;
            if (owner[(size_t)b * 32u + pr] < 0) continue;
            cand_R[b] = 1;
            rcount++;
          }
          if (dv->block < n && val_live[dv->block] && !val_cov[dv->block] && g->reachable[dv->block] &&
              !cand_R[dv->block] && x64_rf_block_freq(rf, dv->block) >= thresh &&
              (is_cs || !((cls ? block_clob_xmm[dv->block] : block_clob_gpr[dv->block]) & (1u << (unsigned)reg))) &&
              (cls || is_cs || (dv->block != 0 && !(reg == 2 && rf->has_div[dv->block]) &&
                                !(reg == 1 && rf->has_vshift[dv->block]) &&
                                local_pres[dv->block] + vol_used[dv->block] + 2u <= base_local_gprs)) &&
              owner[(size_t)dv->block * 32u + pr] >= 0) {
            cand_R[dv->block] = 1;
            rcount++;
          }
          if (!rcount) continue;
        }

        /* Cost-based CFG edge spill/reload placement refinement: expand into
         * adjacent free uncovered blocks or trim zero-use boundary blocks when
         * doing so strictly moves spill/reload transfers to lower-frequency edges. */
        if (tr != 2u * nv_loops) {
          for (unsigned step = 0; step < 4u && budget; ++step) {
            int best_y = -1;
            float best_delta = 0.0f;
            for (unsigned si = s0; si < s1; ++si) {
              unsigned y = seg_blk[si];
              if (cand_R[y] || val_cov[y] || !g->reachable[y]) continue;
              if (!is_cs && ((cls ? block_clob_xmm[y] : block_clob_gpr[y]) & (1u << (unsigned)reg))) continue;
              if (!cls && !is_cs && (y == 0 || (reg == 2 && rf->has_div[y]) ||
                                     (reg == 1 && rf->has_vshift[y]) ||
                                     local_pres[y] + vol_used[y] + 2u > base_local_gprs))
                continue;
              if (owner[(size_t)y * 32u + pr] != 0) continue;
              float to_in = 0.0f, to_out = 0.0f;
              int touches = 0;
              if (y != dv->block) {
                for (unsigned e = g->roff[y]; e < g->roff[y + 1u]; ++e) {
                  unsigned p = g->from[e];
                  if (p == y || !g->reachable[p]) continue;
                  float ef = x64_region_edge_freq(f, g, rf, p, y);
                  if (cand_R[p]) { to_in += ef; touches = 1; }
                  else to_out += ef;
                }
              }
              for (unsigned e = g->off[y]; e < g->off[y + 1u]; ++e) {
                unsigned s = g->to[e];
                if (s == y || !val_live[s] || s == dv->block) continue;
                float ef = x64_region_edge_freq(f, g, rf, y, s);
                if (cand_R[s]) { to_in += ef; touches = 1; }
                else if (cand_R[dv->block]) to_out += ef;
              }
              if (!touches) continue;
              float delta = to_in - to_out;
              if (delta > best_delta) { best_delta = delta; best_y = (int)y; }
            }
            if (best_y < 0 || !air_flow_charge(&budget, 4u)) break;
            cand_R[best_y] = 1;
            rcount++;
          }
          /* Also trim zero-use/non-def boundary blocks whose removal strictly
           * lowers boundary edge transfer frequency (pushes spills off hot paths). */
          for (unsigned step = 0; step < 3u && rcount > 1u && budget; ++step) {
            int best_drop = -1;
            float best_gain = 0.0f;
            for (unsigned si = s0; si < s1; ++si) {
              unsigned y = seg_blk[si];
              if (!cand_R[y] || blk_stamp[y] == stamp_gen) continue;
              float cur_cut = 0.0f, new_cut = 0.0f;
              for (unsigned e = g->roff[y]; e < g->roff[y + 1u]; ++e) {
                unsigned p = g->from[e];
                if (p == y || !g->reachable[p]) continue;
                float ef = x64_region_edge_freq(f, g, rf, p, y);
                if (!cand_R[p]) cur_cut += ef;
                else if (cand_R[dv->block]) new_cut += ef;
              }
              for (unsigned e = g->off[y]; e < g->off[y + 1u]; ++e) {
                unsigned s = g->to[e];
                if (s == y || !val_live[s] || s == dv->block) continue;
                float ef = x64_region_edge_freq(f, g, rf, y, s);
                if (cand_R[s]) new_cut += ef;
                else if (cand_R[dv->block]) cur_cut += ef;
              }
              float gain = cur_cut - new_cut;
              if (gain > best_gain) { best_gain = gain; best_drop = (int)y; }
            }
            if (best_drop < 0 || !air_flow_charge(&budget, 4u)) break;
            cand_R[best_drop] = 0;
            rcount--;
          }
        }

        /* Verify legality of every block in cand_R and collect any victims. */
        if (!air_flow_charge(&budget, rcount + 4u)) break;
        int legal = 1;
        unsigned victims[MAX_VICTIMS] = {0}, nvictims = 0;
        for (unsigned si = s0; si < s1 && legal; ++si) {
          unsigned b = seg_blk[si];
          if (!cand_R[b]) continue;
          if (!g->reachable[b]) { legal = 0; break; }
          if (!is_cs && ((cls ? block_clob_xmm[b] : block_clob_gpr[b]) & (1u << (unsigned)reg))) { legal = 0; break; }
          if (!cls && !is_cs) {
            if (b == 0 || (reg == 2 && rf->has_div[b]) ||
                (reg == 1 && rf->has_vshift[b]) ||
                local_pres[b] + vol_used[b] + 2u > base_local_gprs) {
              legal = 0; break;
            }
          }
          int own = owner[(size_t)b * 32u + pr];
          if (own < 0) { legal = 0; break; }
          if (own > 0 && (unsigned)own != v) {
            /* Without measured PGO counts, avoid evicting globally-colored
             * callee-saved residents based on static loop-depth guesses. */
            if (!f->block_counts) { legal = 0; break; }
            unsigned u = (unsigned)own;
            if (l->split_of[u] >= 0 || u == l->loan_id || x->value[u].bytes) {
              legal = 0; break;
            }
            int dup = 0;
            for (unsigned k = 0; k < nvictims; ++k) if (victims[k] == u) dup = 1;
            if (!dup) {
              if (nvictims >= MAX_VICTIMS) { legal = 0; break; }
              victims[nvictims++] = u;
            }
          }
        }
        if (!legal) continue;

        /* Compute exact profile-weighted savings and boundary transfer costs for v. */
        int def_in_R = dv->block < n && cand_R[dv->block];
        float saved = def_in_R ? x64_rf_block_freq(rf, dv->block) : 0.0f;
        for (unsigned j = r->first[v]; j; j = r->uses[j].next)
          if (cand_R[r->uses[j].block])
            saved += x64_rf_block_freq(rf, r->uses[j].block);
        if (saved <= 0.25f + prologue_cost) continue;

        float entry_cost = 0.0f, exit_cost = 0.0f;
        float multi_pen = f->block_counts ? 0.05f : 0.45f;
        unsigned entry_splits = 0, exit_splits = 0;
        for (unsigned si = s0; si < s1; ++si) {
          unsigned s = seg_blk[si];
          if (s == dv->block) continue; /* defined at s, not live-in before phis */
          for (unsigned e = g->roff[s]; e < g->roff[s + 1u]; ++e) {
            unsigned p = g->from[e];
            if (!g->reachable[p]) continue;
            unsigned fe = x->edge[e];
            int multi = (g->off[p + 1u] - g->off[p]) > 1u && !edge_has_phi[fe];
            if (!cand_R[p] && cand_R[s]) {
              float ef = x64_region_edge_freq(f, g, rf, p, s);
              entry_cost += ef * (multi ? 1.35f : 1.15f) + (multi ? multi_pen : 0.0f);
              if (multi) entry_splits++;
            } else if (def_in_R && cand_R[p] && !cand_R[s]) {
              float ef = x64_region_edge_freq(f, g, rf, p, s);
              exit_cost += ef * (multi ? 1.35f : 1.15f) + (multi ? multi_pen : 0.0f);
              if (multi) exit_splits++;
            }
          }
        }
        uint8_t sad = 0;
        float xfer = entry_cost;
        unsigned nsp = entry_splits;
        if (def_in_R && exit_cost > 0.0f) {
          float def_store = x64_rf_block_freq(rf, dv->block);
          if (def_store < exit_cost) {
            sad = 1;
            xfer += def_store;
          } else {
            xfer += exit_cost;
            nsp += exit_splits;
          }
        }
        if (saved <= xfer + prologue_cost + 0.25f || nsp > 4u) continue;

        /* Compute exact regional eviction / split loss for every victim u. */
        float evict_loss = 0.0f;
        uint8_t vfull[MAX_VICTIMS] = {0}, vsad[MAX_VICTIMS] = {0};
        for (unsigned k = 0; k < nvictims && legal; ++k) {
          unsigned u = victims[k];
          const AirCrossValue *du = x->value + u;
          unsigned u0 = seg_off[u], u1 = seg_off[u + 1u];
          if (!air_flow_charge(&budget, u1 - u0 + 4u)) { legal = 0; break; }
          /* Full eviction cost = spilling u across its entire lifetime. */
          float full_c = val_use_tot[u] + val_phi_w[u];
          /* Regional split-out cost = spilling u ONLY inside cand_R, keeping u
           * in reg outside cand_R (member_u[b] = live(u,b) && !cand_R[b]). */
          int u_def_out = du->block < n && !cand_R[du->block];
          float u_in_uses = (du->block < n && cand_R[du->block]) ? x64_rf_block_freq(rf, du->block) : 0.0f;
          for (unsigned j = r->first[u]; j; j = r->uses[j].next)
            if (cand_R[r->uses[j].block])
              u_in_uses += x64_rf_block_freq(rf, r->uses[j].block);
          /* Without measured PGO counts, only allow live-through eviction
           * (u has ZERO uses/defs inside cand_R), so static depth guesses can
           * never evict a real hot-loop resident in favor of a rare nested loop. */
          if (!f->block_counts && u_in_uses > 0.0f) { legal = 0; break; }
          /* Mark live blocks of u in tmp_R = live(u) \ cand_R. */
          for (unsigned ui = u0; ui < u1; ++ui) {
            unsigned ub = seg_blk[ui];
            tmp_R[ub] = (uint8_t)(!cand_R[ub]);
          }
          float u_save = 0.0f, u_reload = 0.0f;
          unsigned u_save_sp = 0, u_rel_sp = 0;
          for (unsigned ui = u0; ui < u1; ++ui) {
            unsigned s = seg_blk[ui];
            if (s == du->block) continue;
            for (unsigned e = g->roff[s]; e < g->roff[s + 1u]; ++e) {
              unsigned p = g->from[e];
              if (!g->reachable[p]) continue;
              unsigned fe = x->edge[e];
              int multi = (g->off[p + 1u] - g->off[p]) > 1u && !edge_has_phi[fe];
              if (u_def_out && tmp_R[p] && !tmp_R[s]) {
                float ef = x64_region_edge_freq(f, g, rf, p, s);
                u_save += ef * (multi ? 1.35f : 1.15f) + (multi ? multi_pen : 0.0f);
                if (multi) u_save_sp++;
              } else if (!tmp_R[p] && tmp_R[s]) {
                float ef = x64_region_edge_freq(f, g, rf, p, s);
                u_reload += ef * (multi ? 1.35f : 1.15f) + (multi ? multi_pen : 0.0f);
                if (multi) u_rel_sp++;
              }
            }
          }
          for (unsigned ui = u0; ui < u1; ++ui) tmp_R[seg_blk[ui]] = 0;
          uint8_t usad = 0;
          float u_xfer = u_reload;
          unsigned u_sp = u_rel_sp;
          if (u_def_out && u_save > 0.0f) {
            float ud = x64_rf_block_freq(rf, du->block);
            if (ud < u_save) { usad = 1; u_xfer += ud; }
            else { u_xfer += u_save; u_sp += u_save_sp; }
          }
          float split_c = u_in_uses + u_xfer + val_phi_w[u] * 0.5f;
          if (f->block_counts && full_c <= split_c) {
            vfull[k] = 1;
            evict_loss += full_c;
          } else {
            vfull[k] = 0;
            vsad[k] = usad;
            evict_loss += split_c;
            nsp += u_sp;
          }
        }
        if (!legal || nsp > 4u) continue;

        /* Strict cost/traffic acceptance gate: require >= 30% net dynamic spill
         * traffic reduction (50% when evicting an existing register resident). */
        float total_cost = xfer + evict_loss;
        float margin = nvictims ? 1.50f : ((!f->block_counts && nsp > 0u) ? 2.00f : 1.30f);
        float min_net = f->block_counts ? 0.25f : 1.0f;
        float net = saved - total_cost - prologue_cost;
        if (net <= min_net || saved < margin * total_cost + prologue_cost) continue;
        if (net > best_net) {
          best_net = net;
          best_saved = saved;
          best_cost = total_cost;
          best_reg = reg;
          best_sad = sad;
          best_new_splits = nsp;
          best_nvictims = nvictims;
          for (unsigned k = 0; k < nvictims; ++k) {
            best_victims[k] = victims[k];
            best_vfull[k] = vfull[k];
            best_vsad[k] = vsad[k];
          }
          memcpy(best_R, cand_R, n);
        }
      }
    }

    if (best_reg < 0 || total_new_splits + best_new_splits > MAX_TOTAL_NEW_EDGES) break;

    /* Commit the winning regional split (and any victim evictions). */
    unsigned pr = (unsigned)best_reg + 16u * cls;
    int is_cs = !cls && ((cs_gpr_mask & (1u << (unsigned)best_reg)) != 0);
    unsigned reg_home = x64_cross_add_loc(l, &loc_cap, dv->type, dv->bytes, best_reg);
    if (!reg_home) break;

    int commit_ok = 1;
    for (unsigned k = 0; k < best_nvictims; ++k) {
      unsigned u = best_victims[k];
      AirCrossValue *du = x->value + u;
      unsigned u0 = seg_off[u], u1 = seg_off[u + 1u];
      unsigned spill_u = x64_cross_add_loc(l, &loc_cap, du->type, du->bytes, -1);
      if (!spill_u) { commit_ok = 0; break; }
      unsigned old_u_home = du->home;
      if (best_vfull[k]) {
        for (unsigned ui = u0; ui < u1; ++ui) {
          unsigned ub = seg_blk[ui];
          if (owner[(size_t)ub * 32u + pr] == (int)u) owner[(size_t)ub * 32u + pr] = 0;
        }
        du->home = spill_u;
        l->region_evictions++;
      } else {
        uint8_t *umem = (uint8_t *)calloc(n, 1);
        uint8_t *ulive = (uint8_t *)calloc(n, 1);
        if (!umem || !ulive) { free(umem); free(ulive); commit_ok = 0; break; }
        for (unsigned ui = u0; ui < u1; ++ui) {
          unsigned ub = seg_blk[ui];
          if (ub != du->block) ulive[ub] = 1;
          if (!best_R[ub]) umem[ub] = 1;
          else if (owner[(size_t)ub * 32u + pr] == (int)u) owner[(size_t)ub * 32u + pr] = 0;
        }
        du->home = spill_u;
        AirCrossRegionSplit usp = {
            .id = u,
            .reg_home = old_u_home,
            .spill_home = spill_u,
            .member = umem,
            .live_in = ulive,
            .def_in_region = (uint8_t)(du->block < n && umem[du->block]),
            .store_at_def = best_vsad[k],
            .next_for_val = -1,
        };
        if (!x64_cross_push_split(l, usp)) { free(umem); free(ulive); commit_ok = 0; break; }
        l->region_evictions++;
      }
    }
    if (!commit_ok) break;

    uint8_t *vmem = (uint8_t *)malloc(n);
    uint8_t *vlive = (uint8_t *)calloc(n, 1);
    if (!vmem || !vlive) { free(vmem); free(vlive); break; }
    memcpy(vmem, best_R, n);
    for (unsigned si = s0; si < s1; ++si) {
      unsigned b = seg_blk[si];
      if (b != dv->block) vlive[b] = 1;
      if (vmem[b]) {
        val_cov[b] = 1;
        owner[(size_t)b * 32u + pr] = (int)v;
        if (!cls && !is_cs) vol_used[b]++;
      }
    }
    AirCrossRegionSplit vsp = {
        .id = v,
        .reg_home = reg_home,
        .spill_home = dv->home,
        .member = vmem,
        .live_in = vlive,
        .def_in_region = (uint8_t)(dv->block < n && vmem[dv->block]),
        .store_at_def = best_sad,
        .next_for_val = -1,
    };
    if (!x64_cross_push_split(l, vsp)) { free(vmem); free(vlive); break; }
    if (is_cs) used_cs_mask |= 1u << (unsigned)best_reg;
    total_new_splits += best_new_splits;
    l->weighted_spill_after -= (double)(best_saved - best_cost);
    /* Mark newly split edges so subsequent splits don't double-charge split penalties. */
    for (unsigned si = s0; si < s1; ++si) {
      unsigned s = seg_blk[si];
      if (s == dv->block) continue;
      for (unsigned e = g->roff[s]; e < g->roff[s + 1u]; ++e) {
        unsigned p = g->from[e];
        if ((!vmem[p] && vmem[s]) || (vsp.def_in_region && !vsp.store_at_def && vmem[p] && !vmem[s]))
          edge_has_phi[x->edge[e]] = 1;
      }
    }
    } /* end reg_iter */
  }

  /* Rebuild physical boundary liveness masks l->borders[0..2*n-1] accurately
   * from all segments using post-split per-block physical homes. */
  if (l->nsplits > 0) {
    memset(l->borders, 0, (size_t)2u * n * sizeof *l->borders);
    unsigned b = 0;
    for (unsigned i = 0; i < gr->nsegs; ++i) {
      X64GSeg seg = gr->segs[i];
      while (b + 1u < n && seg.start >= f->block[b + 1u].start + 2u * (b + 1u)) ++b;
      const AirBlock *bb = &f->block[b];
      unsigned id = gr->g.n[seg.node].id;
      unsigned home = x->value[id].home;
      if (id < size) {
        for (int idx = l->split_of[id]; idx >= 0; idx = l->splits[idx].next_for_val) {
          if (l->splits[idx].member[b]) { home = l->splits[idx].reg_home; break; }
        }
      }
      if (!home || home > l->nlocations) continue;
      int rr = l->regs[home - 1u];
      if (rr < 0) continue;
      unsigned cls = !!air_is_xmm_type(l->locations[home - 1u].type);
      unsigned bit = 1u << ((unsigned)rr + 16u * cls);
      if (seg.start == bb->start + 2u * b) l->borders[b] |= bit;
      if (seg.end == bb->end + 2u * b + 2u) l->borders[n + b] |= bit;
    }
    if (l->loan_id && l->loan_home && l->loan_members) {
      unsigned bit = 1u << (unsigned)l->regs[l->loan_home - 1u];
      l->borders[n + l->loan_pre] |= bit;
      for (unsigned k = 0; k < n; ++k)
        if (l->loan_members[k]) {
          l->borders[k] |= bit;
          l->borders[n + k] |= bit;
        }
    }
  } else {
    free(l->split_of);
    l->split_of = NULL;
  }

  free(blk_stamp); free(loop_has_v); free(dom_work);
  free(loop_mem);
  free(owner); free(seg_off); free(seg_blk); free(local_pres); free(vol_used);
  free(edge_has_phi); free(val_phi_w); free(val_use_tot); free(live_mark);
  free(block_clob_gpr); free(block_clob_xmm); free(cands);
}

/* Proof on the existing colored graph, not on textual or mutable slot
 * identity. Every nontrivial phi input on this original edge must be
 * a remote, fully resident scalar transfer with an exact view. */
static int x64_cross_edge_proof(AirCrossLower *l, unsigned edge, unsigned ordinal,
                                unsigned block, unsigned target, X64EdgeTransfer *e) {
  AirCross *x = l->x;
  AirFlow *g = &x->graph;
  unsigned n = g->n;
  if (!l->regs || !l->locations || !l->borders || l->loan_id ||
      edge >= g->off[n] || block >= l->out.nb || target >= l->out.nb) return 0;
  unsigned succ = g->to[edge], pred = UINT32_MAX;
  if (succ >= n) return 0;
  *e = (X64EdgeTransfer){.edge=edge,.ordinal=ordinal,.succ=succ,.block=block,.target=target};
  for (unsigned p = x->head[succ]; p; p = x->phi[p].next) {
    if (p > x->np) return 0;
    const AirCrossPhi *phi = x->phi + p;
    if (phi->block != succ || ordinal >= phi->count || phi->first >= x->ni ||
        ordinal >= x->ni-phi->first || !phi->id || phi->id > x->max_id) return 0;
    const AirCrossInput *in = x->input + phi->first + ordinal;
    if (!in->value || in->value > x->max_id || in->edge != edge || in->pred >= n ||
        edge < g->off[in->pred] || edge >= g->off[in->pred+1] ||
        !g->reachable[in->pred] || (pred != UINT32_MAX && pred != in->pred)) return 0;
    pred = in->pred;
    if (l->nsplits && (air_cross_has_split(l, phi->id) || air_cross_has_split(l, in->value)))
      return 0;
    if (!air_cross_move(x, phi, in)) continue;
    if (in->lhs || air_cross_local_input(x, pred, in->value) ||
        air_cross_literal(x, in->value)) return 0;
    const AirCrossValue *a = x->value + in->value, *d = x->value + phi->id;
    if (a->root != in->value || d->root != phi->id || !d->phi ||
        a->bytes || d->bytes || a->type != d->type || !x64_edge_scalar(d->type) ||
        !a->home || !d->home || a->home > l->nlocations || d->home > l->nlocations)
      return 0;
    unsigned ah = a->home - 1, dh = d->home - 1;
    int src = l->regs[ah], dst = l->regs[dh];
    if (src < 0 || src >= 16 || dst < 0 || dst >= 16 ||
        l->locations[ah].type != a->type || l->locations[dh].type != d->type ||
        l->locations[ah].vec_bytes || l->locations[dh].vec_bytes ||
        !air_x64_abi_saved_gpr(&x64_abi, (unsigned)src) ||
        !air_x64_abi_saved_gpr(&x64_abi, (unsigned)dst) ||
        e->input[dst]) return 0;
    e->src_mask |= 1u << src; e->dst_mask |= 1u << dst;
    e->input[dst] = (uint8_t)(src+1);
    e->src_home[dst] = ah; e->dst_home[dst] = dh;
    if (++e->moves > 16) return 0;
  }
  if (!e->moves || pred == UINT32_MAX) return 0;
  if (l->nsplits) {
    for (unsigned k = 0; k < l->nsplits; ++k) {
      const AirCrossRegionSplit *sp = &l->splits[k];
      if (!sp->live_in[succ]) continue;
      if ((!sp->member[pred] && sp->member[succ]) ||
          (sp->def_in_region && !sp->store_at_def && sp->member[pred] && !sp->member[succ]))
        return 0;
    }
  }
  e->pred = pred;
  /* Exact original solver boundary states: pre is the predecessor-exit
   * union on branches, post is the actual successor entry. Live-through
   * colors cannot be manufactured by this edge assignment. */
  e->pre = l->borders[n + pred]; e->post = l->borders[succ];
  return !(e->src_mask & ~e->pre) && !(e->dst_mask & ~e->post) &&
         !((e->post & ~e->dst_mask) & ~e->pre);
}

static void x64_cross_edges_dispose(X64EdgePlans *p) {
  free(p->edge); free(p->by_block); *p = (X64EdgePlans){0};
}

static int x64_cross_edge_take(AirCrossLower *l, unsigned edge, unsigned ordinal,
                                 unsigned block, unsigned target, void *ctx) {
  X64EdgePlans *p = ctx;
  X64EdgeTransfer entry;
  if (p->disabled || !l->live_out ||
      !x64_cross_edge_proof(l, edge, ordinal, block, target, &entry)) return 0;
  if (l->live_out[block] != entry.post) return -1;
  if (!p->by_block) {
    p->blocks = l->out.nb;
    p->by_block = calloc(p->blocks, sizeof *p->by_block);
    if (!p->by_block) { p->disabled = 1; return 0; }
  }
  if (block >= p->blocks || p->by_block[block]) return -1;
  if (p->count == p->cap) {
    unsigned cap = p->cap ? p->cap * 2 : 8;
    if (cap > p->blocks) cap = p->blocks;
    if (cap <= p->count) return -1;
    X64EdgeTransfer *more = realloc(p->edge, cap * sizeof *more);
    if (!more) { p->disabled = 1; return 0; }
    p->edge = more; p->cap = cap;
  }
  p->edge[p->count] = entry;
  p->by_block[block] = ++p->count;
  /* The compatibility VSET used to kill destination colors backwards,
   * and the VGET protected source colors until that kill. With neither
   * record present, protect the exact PRE state, not just POST. Reserve
   * POST too in this first experiment so whole-block frame/var hole
   * lending cannot take a color at the implicit assignment boundary. */
  l->live_out[block] = entry.pre | entry.post;
  return 1;
}

static int x64_cross_edges_verify(AirCrossLower *l, const X64EdgePlans *p) {
  if (!p->count) return 1;
  if (!p->edge || !p->by_block || p->blocks != l->out.nb || !l->block_map || !l->split_map)
    return 0;
  for (unsigned k = 0; k < p->count; ++k) {
    const X64EdgeTransfer *e = p->edge + k;
    X64EdgeTransfer check;
    if (!x64_cross_edge_proof(l, e->edge, e->ordinal, e->block, e->target, &check) ||
        e->pred != check.pred || e->succ != check.succ ||
        e->pre != check.pre || e->post != check.post || e->src_mask != check.src_mask ||
        e->dst_mask != check.dst_mask || e->moves != check.moves ||
        memcmp(e->input, check.input, sizeof e->input) ||
        memcmp(e->src_home, check.src_home, sizeof e->src_home) ||
        memcmp(e->dst_home, check.dst_home, sizeof e->dst_home) ||
        e->block != (l->split_map[e->edge] ? l->split_map[e->edge] : l->block_map[e->pred]) ||
        e->target != l->block_map[e->succ] || p->by_block[e->block] != k+1 ||
        l->live_out[e->block] != (e->pre | e->post)) return 0;
  }
  return 1;
}

static int x64_cross_plan(AirCross *x, AirCrossLower *l) {
  X64CrossRanges r = {0};
  X64GGraph *gr = &r.gr;
  X64RegionFreq rf = {0};
  unsigned size = x->max_id + 1, n = x->f->nb, capacity = 0;
  int ok = 0;
  X64AbiView abi;
  x64_abi_view_init(x->f, &abi);
  if (abi.explicit_profile)
    return 0;
  unsigned reserved=0;
  if(air_flow_sparse_dispatch(x->f)){
    /* A physical SSA palette is not the only register client: opaque
       named slots survive dynamic/high-fan-in entries. Do not spend all
       saved GPRs on cold SSA fragments then spill those hot global homes. */
    for(unsigned a=0;a<x->f->nvars;a++)
      if(!x->eligible[a]&&!air_is_xmm_type(x->f->vars[a].type)&&
         x->f->vars[a].uses>=32&&reserved+1<abi.n_callee_gprs)++reserved;
  }
  for (unsigned i = reserved; i < abi.n_callee_gprs; i++) {
    unsigned reg = abi.callee_gprs[i];
    gr->gpal[gr->gnpal++] = reg;
    gr->gmask |= 1u << reg;
  }
  /* Exclude all SysV argument and scratch registers. A call forbids
   * every XMM color only for the ranges that actually span it. */
  if (!x->f->x64_no_sse)
    for (unsigned i = 8; i < 14; i++)
      if (i != x64_xmm_tmp0 && i != x64_xmm_tmp1) {
        gr->xpal[gr->xnpal++] = i;
        gr->xmask |= 1u << i;
      }
  r.cap = x->f->nv + 2 * x->ni;
  r.first = calloc(size + 2 * n, sizeof *r.first);
  r.uses = malloc((r.cap + 1) * sizeof *r.uses);
  gr->node_of_value = malloc(size * sizeof *gr->node_of_value);
  if (!r.first || !r.uses || !gr->node_of_value)
    goto done;
  r.stamp = r.first + size;
  r.end = r.stamp + n;
  if (!x64_cross_collapse(x) || !x64_cross_uses(&r, x))
    goto done;
  unsigned count = 0;
  for (unsigned id = 0; id < size; id++) {
    gr->node_of_value[id] = -1;
    count += r.first[id] != 0;
  }
  if (!count || !x64g_prepare_ranges(gr, count))
    goto done;
  int have_rf = air_native_cross_enabled(x->f, AIR_OPT_FEATURE_REGIONAL_SPLIT, "AIR_REGIONAL_SPLIT") &&
      x64_region_freq_build(x->f, &x->graph, &rf);
  capacity = count;
  for (unsigned id = 1; id < size; id++)
    if (r.first[id] && !x64_cross_range(&r, x, id, &capacity, have_rf ? &rf : NULL))
      goto done;
  ok = x64_cross_color(gr, x, l);
  if (ok && x64_cross_loop_loan(&r, x, l) && have_rf)
    x64_cross_regional_split(&r, x, l, &rf, &abi);
done:
  x64_region_freq_free(&rf);
  free(r.first);
  free(r.uses);
  free(gr->node_of_value);
  free(gr->calls);
  free(gr->segs);
  x64g_nodes_dispose(&gr->g);
  return ok;
}
