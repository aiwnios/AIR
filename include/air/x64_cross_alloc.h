/* SysV allocation of the typed, scheduled AirCross side table. The usual
 * x64 scan/graph still owns block-local temporaries. Only ranges crossing
 * a block boundary or taking part in a parallel transfer need a color here. */
#pragma once
#include "block_cross_ssa.h"
#include "x64_layout.h"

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
static int x64_cross_range(X64CrossRanges *r, AirCross *x, unsigned id, unsigned *capacity) {
  X64GGraph *gr = &r->gr;
  AirFlow *g = &x->graph;
  const AirCrossValue *d = x->value + id;
  if (!air_int_width(d->type) && d->type != AIR_BOOL && d->type != AIR_F64 && !d->bytes)
    return 0;
  int node = x64g_nodes_add(&gr->g, air_is_xmm_type(d->type));
  if (node < 0)
    return 0;
  gr->node_of_value[id] = node;
  X64GNode *v = gr->g.n + node;
  v->id = id;
  unsigned n = 0;
  for (unsigned j = r->first[id]; j; j = r->uses[j].next) {
    unsigned b = r->uses[j].block;
    if (r->stamp[b] != id) {
      r->stamp[b] = id;
      r->end[b] = 0;
      g->queue[n++] = b;
    }
    if (r->end[b] < r->uses[j].end)
      r->end[b] = r->uses[j].end;
    v->cost += g->cyclic[b] ? 8 : 1;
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
    if (v->cls && x64g_range_has(gr->calls, gr->ncalls, start, r->end[b]))
      v->forbid = gr->xmask;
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
static void x64_cross_loop_loan(X64CrossRanges *r, AirCross *x, AirCrossLower *l) {
  const AirFunction *f = x->f;
  if (!air_native_cross_enabled(f,AIR_OPT_FEATURE_CROSS_LOOP_LOANS,"AIR_CROSS_SSA_LOOP_LOANS")) return;
  AirFlow *g = &x->graph;
  X64GGraph *gr = &r->gr;
  unsigned n = g->n, size = x->max_id + 1;
  if (n > 512 || !n || !l->borders || f->nv > 32768) return;
  unsigned *busy = calloc(n, sizeof *busy);
  uint8_t *flags = calloc((size_t)2*n + (size_t)size, 1);
  if (!busy || !flags) { free(busy); free(flags); return; }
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
  unsigned budget = 8 * (f->nv + n + g->off[n]), attempts = 0, free_loops = 0, spills_at_pre = 0, eligible = 0;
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
  unsigned size = x->max_id + 1, n = x->f->nb, capacity = 0;
  int ok = 0;
  X64AbiView abi;
  x64_abi_view_init(x->f, &abi);
  if (abi.explicit_profile)
    return 0;
  for (unsigned i = 0; i < abi.n_callee_gprs; i++) {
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
  capacity = count;
  for (unsigned id = 1; id < size; id++)
    if (r.first[id] && !x64_cross_range(&r, x, id, &capacity))
      goto done;
  ok = x64_cross_color(gr, x, l);
  if (ok) x64_cross_loop_loan(&r, x, l);
done:
  free(r.first);
  free(r.uses);
  free(gr->node_of_value);
  free(gr->calls);
  free(gr->segs);
  x64g_nodes_dispose(&gr->g);
  return ok;
}
