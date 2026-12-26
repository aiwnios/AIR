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
done:
  free(r.first);
  free(r.uses);
  free(gr->node_of_value);
  free(gr->calls);
  free(gr->segs);
  x64g_nodes_dispose(&gr->g);
  return ok;
}
