/* Sparse AIR graph. Offsets preserve terminator order and duplicate edges.
 * Start zeroed and release even on failure. Invalidate after CFG/ID edits. */
#pragma once
#include "block_cfg.h"
#define AIR_FLOW_EDGE_LIMIT (1u << 20)
#define AIR_FLOW_NONE UINT32_MAX

typedef uint32_t AirBlockId;
typedef uint32_t AirValueId;
typedef uint32_t AirSlotId;
typedef struct {
  unsigned n;
  uint32_t *off, *roff;
  AirBlockId *to, *from, *block, *queue;
  uint32_t *tail;
  uint8_t *queued, *reachable;
  /* Optional dominance and SCC index. */
  AirBlockId *idom, *child, *next, *component, *pre;
  uint32_t *enter, *leave;
  uint8_t *cyclic;
} AirFlow;

static inline void air_flow_free(AirFlow *w) {
  free(w->off);
  free(w->to);
  free(w->idom);
  *w = (AirFlow){0};
}

static inline int air_flow_enabled(void) {
  const char *v = getenv("AIR_WIDE_FLOW");
  return v && !strcmp(v, "1");
}
/* Typed, per-function request for SSA's compressed indirect-target hub.
 * Unmarked callers keep their legacy environment opt-in. */
static inline int air_flow_sparse_dispatch(const AirFunction *f) {
  return f && f->is_aot && air_function_feature_enabled(f,AIR_OPT_FEATURE_WIDE_FLOW);
}
static inline int air_flow_build_mode(const AirFunction *f, AirFlow *w, const unsigned *targets,
                                      unsigned nt,int compressed) {
  if (!f)
    return 0;
  unsigned n = f->nb, edges = 0;
  if (!n || n > AIR_MAX_BLOCKS || f->nv > AIR_MAX_VALUES || f->nvars > AIR_MAX_VALUES ||
      !f->block || (nt && !targets))
    return 0;
  /* The closed JMPI union is identical at every source. Share a
   * synthetic empty block (id f->nb) to avoid a Cartesian product.
   * Keep the original SSA edge order and budget when disabled. */
  int hub = nt > 1 && compressed;
  if (hub)
    n++;
  w->n = n;
  w->off = calloc(4 * n + 2 + f->nv + ((2 * n + 3) / 4), sizeof *w->off);
  if (!w->off)
    return 0;
  w->roff = w->off + n + 1;
  w->block = w->roff + n + 1;
  w->queue = w->block + f->nv;
  w->tail = w->queue + n;
  w->queued = (uint8_t *)(w->tail + n);
  w->reachable = w->queued + n;
  unsigned end = 0;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    if (b->start != end || b->end < b->start || b->end > f->nv)
      return 0;
    end = b->end;
    unsigned add = 0;
    switch (b->exit) {
    case AIR_RET:
    case AIR_TRAP:
      break;
    case AIR_JNZ:
      add = 2;
      break;
    case AIR_NEXT:
    case AIR_JMP:
      add = 1;
      break;
    case AIR_JMPI:
      if (!nt)
        return 0;
      add = hub ? 1 : nt;
      break;
    case AIR_SWITCH:
      if (!f->switches || b->target >= f->nswitches)
        return 0;
      if (f->switches[b->target].count >= AIR_FLOW_EDGE_LIMIT)
        return 0;
      add = f->switches[b->target].count + 1;
      break;
    default:
      return 0;
    }
    if (add > AIR_FLOW_EDGE_LIMIT - edges)
      return 0;
    w->off[k] = edges;
    edges += add;
    for (unsigned i = b->start; i < b->end; i++)
      w->block[i] = k;
  }
  if (end != f->nv)
    return 0;
  if (hub) {
    if (nt > AIR_FLOW_EDGE_LIMIT - edges)
      return 0;
    w->off[f->nb] = edges;
    edges += nt;
  }
  w->off[n] = edges;
  w->to = calloc(edges ? 2 * edges : 1, sizeof *w->to);
  if (!w->to)
    return 0;
  w->from = w->to + edges;
  for (unsigned k = 0; k < f->nb; k++) {
    const AirBlock *b = &f->block[k];
    unsigned j = w->off[k];
    switch (b->exit) {
    case AIR_JNZ:
      w->to[j++] = k + 1;
      w->to[j++] = b->target;
      break;
    case AIR_NEXT:
      w->to[j++] = k + 1;
      break;
    case AIR_JMP:
      w->to[j++] = b->target;
      break;
    case AIR_JMPI:
      if (hub)
        w->to[j] = f->nb;
      else
        memcpy(w->to + j, targets, (size_t)nt * sizeof *targets);
      break;
    case AIR_SWITCH: {
      const AirSwitch *s = &f->switches[b->target];
      if ((s->count && !f->switch_cases) || s->start > f->nswitch_cases ||
          s->count > f->nswitch_cases - s->start)
        return 0;
      w->to[j++] = s->default_block;
      for (unsigned p = 0; p < s->count; p++)
        w->to[j++] = f->switch_cases[s->start + p].block;
      break;
    }
    default:
      break;
    }
    for (j = w->off[k]; j < w->off[k + 1]; j++) {
      if (w->to[j] >= f->nb && !(hub && b->exit == AIR_JMPI))
        return 0;
      w->roff[w->to[j] + 1]++;
    }
  }
  if (hub) {
    for (unsigned j = 0; j < nt; j++) {
      if (targets[j] >= f->nb)
        return 0;
      w->to[w->off[f->nb] + j] = targets[j];
      w->roff[targets[j] + 1]++;
    }
  }
  for (unsigned k = 1; k <= n; k++)
    w->roff[k] += w->roff[k - 1];
  memcpy(w->tail, w->roff, n * sizeof *w->tail);
  for (unsigned k = 0; k < n; k++)
    for (unsigned j = w->off[k]; j < w->off[k + 1]; j++)
      w->from[w->tail[w->to[j]]++] = k;
  unsigned top = 0;
  w->queue[top++] = 0;
  w->reachable[0] = 1;
  while (top) {
    unsigned k = w->queue[--top];
    for (unsigned j = w->off[k]; j < w->off[k + 1]; j++) {
      unsigned t = w->to[j];
      if (!w->reachable[t]) {
        w->reachable[t] = 1;
        w->queue[top++] = t;
      }
    }
  }
  return 1;
}
static inline int air_flow_build(const AirFunction *f, AirFlow *w,const unsigned *targets,unsigned nt) {
  return air_flow_build_mode(f,w,targets,nt,air_flow_sparse_dispatch(f)||air_flow_enabled());
}
static inline int air_flow_charge(unsigned *budget, unsigned cost) {
  if (cost > *budget)
    return 0;
  *budget -= cost;
  return 1;
}
static inline void air_flow_push(AirFlow *w, unsigned *top, unsigned k) {
  if (!w->queued[k]) {
    w->queued[k] = 1;
    w->queue[(*top)++] = k;
  }
}

/* Lengauer-Tarjan with iterative path compression. semi[] uses DFS numbers,
 * all links use block IDs. The work stack is dead between DFS traversals. */
static inline AirBlockId air_flow_eval(AirBlockId v, AirBlockId *parent, AirBlockId *label,
                                       const unsigned *semi, AirBlockId *stack) {
  unsigned top = 0;
  for (unsigned x = v; parent[x] != AIR_FLOW_NONE && parent[parent[x]] != AIR_FLOW_NONE;
       x = parent[x])
    stack[top++] = x;
  while (top) {
    unsigned x = stack[--top], p = parent[x];
    if (semi[label[p]] < semi[label[x]])
      label[x] = label[p];
    parent[x] = parent[p];
  }
  return label[v];
}

static inline int air_flow_index(AirFlow *g) {
  unsigned n = g->n, top = 0, count = 0, finished = 0;
  if (!n || !g->to)
    return 0;
  if (g->idom)
    return 1;
  g->idom = calloc(7 * n + (n + 3) / 4, sizeof *g->idom);
  if (!g->idom)
    return 0;
  g->child = g->idom + n;
  g->next = g->child + n;
  g->component = g->next + n;
  g->pre = g->component + n;
  g->enter = g->pre + n;
  g->leave = g->enter + n;
  g->cyclic = (uint8_t *)(g->leave + n);
  memset(g->idom, 255, 5 * n * sizeof *g->idom);
  unsigned *vertex = malloc(6 * n * sizeof *vertex);
  if (!vertex) {
    free(g->idom);
    g->idom = NULL;
    return 0;
  }
  unsigned *tree = vertex + n, *ancestor = tree + n, *label = ancestor + n;
  unsigned *semi = label + n, *post = semi + n, *stack = g->queue;
  memset(ancestor, 255, n * sizeof *ancestor);
  memset(semi, 255, n * sizeof *semi);
  memcpy(g->tail, g->off, n * sizeof *g->tail);
  stack[top++] = 0;
  vertex[count++] = 0;
  semi[0] = label[0] = 0;
  while (top) {
    unsigned k = stack[top - 1];
    if (g->tail[k] == g->off[k + 1]) {
      post[finished++] = k;
      top--;
      continue;
    }
    unsigned v = g->to[g->tail[k]++];
    if (semi[v] != AIR_FLOW_NONE)
      continue;
    tree[v] = k;
    label[v] = v;
    semi[v] = count;
    vertex[count++] = v;
    stack[top++] = v;
  }
  /* Reuse the eventual child lists as semidominator buckets. */
  for (unsigned i = count - 1; i; i--) {
    unsigned k = vertex[i], p = tree[k];
    for (unsigned j = g->roff[k]; j < g->roff[k + 1]; j++) {
      unsigned v = g->from[j];
      if (!g->reachable[v])
        continue;
      unsigned u = air_flow_eval(v, ancestor, label, semi, stack);
      if (semi[u] < semi[k])
        semi[k] = semi[u];
    }
    unsigned s = vertex[semi[k]];
    g->next[k] = g->child[s];
    g->child[s] = k;
    ancestor[k] = p;
    for (unsigned v = g->child[p]; v != AIR_FLOW_NONE; v = g->next[v]) {
      unsigned u = air_flow_eval(v, ancestor, label, semi, stack);
      g->idom[v] = semi[u] < semi[v] ? u : p;
    }
    g->child[p] = AIR_FLOW_NONE;
  }
  g->idom[0] = 0;
  for (unsigned i = 1; i < count; i++) {
    unsigned k = vertex[i], p = g->idom[k];
    if (p != vertex[semi[k]])
      p = g->idom[k] = g->idom[p];
    g->next[k] = g->child[p];
    g->child[p] = k;
  }
  memcpy(g->tail, g->child, n * sizeof *g->tail);
  unsigned time = 1;
  stack[top++] = 0;
  while (top) {
    unsigned k = stack[top - 1], v = g->tail[k];
    if (v == AIR_FLOW_NONE) {
      g->leave[k] = time;
      top--;
      continue;
    }
    g->tail[k] = g->next[v];
    g->enter[v] = time++;
    stack[top++] = v;
  }
  /* Kosaraju reverse pass. Only single-entry cyclic components with one
   * outside predecessor get a hoist point. Irreducible regions stay cyclic. */
  while (finished) {
    unsigned h = post[--finished];
    if (g->component[h] != AIR_FLOW_NONE)
      continue;
    g->component[h] = h;
    stack[top++] = h;
    unsigned pre = AIR_FLOW_NONE;
    int unique = h != 0;
    while (top) {
      unsigned k = stack[--top];
      for (unsigned j = g->roff[k]; j < g->roff[k + 1]; j++) {
        unsigned v = g->from[j];
        if (!g->reachable[v])
          continue;
        if (g->component[v] == AIR_FLOW_NONE) {
          g->component[v] = h;
          stack[top++] = v;
        }
        if (g->component[v] == h)
          g->cyclic[h] = 1;
        else {
          if (k != h || (pre != AIR_FLOW_NONE && pre != v))
            unique = 0;
          pre = v;
        }
      }
    }
    if (unique && g->cyclic[h])
      g->pre[h] = pre;
  }
  for (unsigned i = 0; i < count; i++)
    g->cyclic[vertex[i]] = g->cyclic[g->component[vertex[i]]];
  free(vertex);
  return 1;
}

static inline int air_flow_dominates(const AirFlow *g, AirBlockId a, AirBlockId b) {
  return a < g->n && b < g->n && g->reachable[b] && g->enter[a] <= g->enter[b] &&
         g->enter[b] < g->leave[a];
}

/* Natural loop for a single header, including all dominated latches.
 * Members are returned in queue[0..count), valid until the next worklist
 * operation. Charge a caller-owned budget across nested loop queries.
 * The queue must be idle. Failed queries leave no queued marks behind. */
static inline int air_flow_loop(AirFlow *g, AirBlockId h, unsigned *budget, unsigned *count,
                                AirBlockId *entry) {
  *count = 0;
  *entry = AIR_FLOW_NONE;
  if (!g->idom || h >= g->n || !g->cyclic[h])
    return 0;
  unsigned n = 0;
  int back = 0, unique = h != 0;
  AirBlockId pre = AIR_FLOW_NONE;
  air_flow_push(g, &n, h);
  for (unsigned i = 0; i < n; i++) {
    unsigned k = g->queue[i];
    if (!air_flow_charge(budget, 1 + g->roff[k + 1] - g->roff[k]))
      goto clear;
    for (unsigned j = g->roff[k]; j < g->roff[k + 1]; j++) {
      AirBlockId p = g->from[j];
      if (!g->reachable[p])
        continue;
      if (k == h && !air_flow_dominates(g, h, p)) {
        if (pre != AIR_FLOW_NONE && pre != p)
          unique = 0;
        pre = p;
      } else {
        back = 1;
        air_flow_push(g, &n, p);
      }
    }
  }
  if (back) {
    *count = n;
    if (unique)
      *entry = pre;
  }
clear:
  for (unsigned i = 0; i < n; i++)
    g->queued[g->queue[i]] = 0;
  return *count != 0;
}

/* Shared admission for new transforms. Only SSA's existing target proof
 * may supply indirect edges. Do not disturb profile or unwind metadata. */
static inline int air_flow_safe_mode(const AirFunction *f,int line_preserving) {
  if (!f || !f->nb || !f->nv || f->nv > AIR_MAX_VALUES || f->nb > AIR_MAX_BLOCKS ||
      f->nvars > AIR_MAX_VALUES || f->npins || f->has_setjmp || f->x64_gnu_setjmp ||
      f->bc_fail_fn || f->ncir_hazard_certs || f->block_counts || f->branch_prob || f->x64_cfi ||
      (f->x64_debug&&!line_preserving) || f->is_vararg || !air_function_descriptor_valid(f))
    return 0;
  /* Shared descriptor slices must not multiply verifier work. */
  unsigned budget = AIR_MAX_VALUES;
  for (unsigned j = 0; j < f->ncalls; j++)
    if (!air_flow_charge(&budget, f->calls[j].nargs))
      return 0;
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == AIR_CALL) {
      unsigned j = f->v[i].aux;
      if (j >= f->ncalls || !air_flow_charge(&budget, f->calls[j].nargs))
        return 0;
    }
  if (!air_valid(f))
    return 0;
  for (unsigned i = 0; i < f->nv; i++)
    switch (f->v[i].op) {
    case AIR_WASM_TRY:
    case AIR_WASM_LONGJMP:
    case AIR_WASM_AOT_YIELD:
      return 0;
    default:
      break;
    }
  return 1;
}

static inline int air_flow_safe(const AirFunction *f) {return air_flow_safe_mode(f,0);}

static inline int air_flow_direct(const AirFunction *f, AirFlow *g) {
  if (!air_flow_safe(f) || f->nasms)
    return 0;
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == AIR_LADDR || f->v[i].op == AIR_RAW_ASM)
      return 0;
  return air_flow_build(f, g, NULL, 0);
}

/* The caller owns the cache across value-only rewrites. A failed
 * construction leaves no partially initialized cache for the next pass. */
static inline int air_flow_prepare(const AirFunction *f, AirFlow *g) {
  if (g->idom)
    return 1;
  if (air_flow_direct(f, g) && air_flow_index(g))
    return 1;
  air_flow_free(g);
  return 0;
}

/* One-based definition, or zero when absent, repeated or cyclic. */
static inline void air_flow_writers(const AirFunction *f, const AirFlow *g, AirValueId *writer) {
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == AIR_VSET && g->reachable[g->block[i]]) {
      AirSlotId s = f->v[i].imm;
      writer[s] = (writer[s] || g->cyclic[g->block[i]]) ? AIR_FLOW_NONE : i + 1;
    }
  for (unsigned s = 0; s < f->nvars; s++)
    if (writer[s] == AIR_FLOW_NONE)
      writer[s] = 0;
}
