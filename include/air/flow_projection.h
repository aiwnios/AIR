/* Reuse an indexed, reachable graph after canonical SSA destruction. The
 * destructor only removes unreachable blocks and subdivides physical edges;
 * any subsequent rewrite not matching that exact witness falls back to the
 * ordinary index. Both graphs are private to one compilation. */
#pragma once
#include "block_flow.h"

static inline unsigned air_flow_map_optional(const AirFlowRemap *m, unsigned b) {
  return b == AIR_FLOW_NONE ? b : m->block[b];
}

/* g is a fresh unindexed physical CSR for the actual consumer, not a guessed
 * copy of the producer. On refusal it is usable by air_flow_index. */
static inline int air_flow_project_index(const AirFlow *old, const AirFlowRemap *m, AirFlow *g) {
  if (!m->block || !m->split || !old->idom || !g->n || g->idom ||
      !m->live || m->live > g->n || m->splits != g->n - m->live) return 0;
  memset(g->tail + m->live, 255, m->splits * sizeof *g->tail);
  unsigned live = 0, splits = 0;
  for (unsigned b = 0; b < old->n; b++) {
    unsigned k = m->block[b];
    if (!old->reachable[b]) {
      if (k != AIR_FLOW_NONE) return 0;
      continue;
    }
    if (k != live++ || k >= m->live ||
        old->off[b+1]-old->off[b] != g->off[k+1]-g->off[k]) return 0;
    unsigned j = g->off[k];
    for (unsigned e = old->off[b]; e < old->off[b+1]; e++, j++) {
      unsigned t = m->block[old->to[e]], q = m->split[e];
      if (t >= m->live) return 0;
      if (q) {
        unsigned v = q-1u;
        if (v < m->live || v >= g->n || g->off[v+1]-g->off[v] != 1u ||
            g->to[g->off[v]] != t) return 0;
        if (g->tail[v] == AIR_FLOW_NONE) { g->tail[v] = k; splits++; }
        else if (g->tail[v] != k) return 0;
        t = v;
      }
      if (g->to[j] != t) return 0;
    }
  }
  if (live != m->live || splits != m->splits || !air_flow_alloc_index(g)) return 0;
  for (unsigned b = 0; b < old->n; b++) {
    unsigned k=m->block[b];
    if (k==AIR_FLOW_NONE) continue;
    g->idom[k] = m->block[old->idom[b]];
    g->component[k] = m->block[old->component[b]];
    g->cyclic[k] = old->cyclic[b];
    if (m->splits == 0) {
      /* Deleting unreachable vertices preserves DFS and dom-tree order.
       * Only the block-number fields need translation. */
      g->child[k] = air_flow_map_optional(m,old->child[b]);
      g->next[k] = air_flow_map_optional(m,old->next[b]);
      g->pre[k] = air_flow_map_optional(m,old->pre[b]);
      g->enter[k] = old->enter[b];
      g->leave[k] = old->leave[b];
    }
  }
  if (!m->splits) return 1;

  for (unsigned v=m->live; v<g->n; v++) {
    unsigned p=g->tail[v], t=g->to[g->off[v]];
    g->idom[v]=p;
    /* A subdivision belongs to its endpoints' common SCC, otherwise it
     * is an acyclic singleton. The first-discovered original SCC member
     * is unchanged by inserting a one-successor vertex on an edge. */
    if (g->component[p] == g->component[t]) {
      g->component[v] = g->component[p];
      g->cyclic[v] = 1;
    } else {
      g->component[v] = v;
    }
    /* The only possible new immediate dominator of t is the split of
     * (old_idom[t],t). Mark candidates, then check all incoming edges. */
    if (t && t != p && g->idom[t] == p) g->idom[t] = v;
  }
  for (unsigned b=1; b<old->n; b++) {
    unsigned t=m->block[b];
    if (t==AIR_FLOW_NONE || g->idom[t]<m->live) continue;
    unsigned p=old->idom[b];
    for (unsigned e=old->roff[b]; e<old->roff[b+1]; e++) {
      unsigned a=old->from[e];
      if (old->reachable[a] && a != p && !air_flow_dominates(old,b,a)) {
        g->idom[t]=m->block[p]; break;
      }
    }
    /* The destructor coalesces every duplicate (p,b) edge through the
     * same split. Keep checking this condition for alternate producers. */
    if (g->idom[t]>=m->live)
      for (unsigned e=g->roff[t]; e<g->roff[t+1]; e++)
        if (g->from[e]==m->block[p]) { g->idom[t]=m->block[p]; break; }
  }
  /* An existing unique external entry via old pre may now arrive via
   * a copy block. Distinct incoming sources never merge in this lowering. */
  for (unsigned b=0; b<old->n; b++) {
    if (!old->reachable[b] || old->pre[b]==AIR_FLOW_NONE) continue;
    unsigned k=m->block[b];
    for (unsigned e=g->roff[k]; e<g->roff[k+1]; e++) {
      unsigned p=g->from[e];
      if (g->component[p]!=k) { g->pre[k]=p; break; }
    }
  }

  /* Match the production index's DFS child order, including inserted
   * split vertices. No semidominators or reverse SCC walk are needed. */
  unsigned top=0;
  memcpy(g->tail,g->off,g->n*sizeof *g->tail);
  g->queue[top++]=0; g->queued[0]=1;
  while (top) {
    unsigned k=g->queue[top-1u];
    if (g->tail[k] == g->off[k+1]) { top--; continue; }
    unsigned v=g->to[g->tail[k]++];
    if (g->queued[v]) continue;
    g->queued[v]=1;
    unsigned p=g->idom[v];
    g->next[v]=g->child[p]; g->child[p]=v;
    g->queue[top++]=v;
  }
  memset(g->queued,0,g->n);
  air_flow_number_dom_tree(g);
  return 1;
}
