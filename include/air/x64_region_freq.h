/* Profile-weighted block and edge frequency model for x86-64 regional
 * live-range splitting and spill eviction, inspired by FTLC's compute_block_freq
 * and funcalloc.h. Uses measured PGO block counts / branch probabilities when
 * attached, and otherwise propagates loop-depth-weighted branch estimates over
 * the CFG dominator/natural-loop structure. */
#pragma once

#include "block_flow.h"
#include <math.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  unsigned nb;
  uint8_t consistent,measured;
  double tail_mass,profile_residual;
  float *sink; /* documented finite-horizon loss in a closed cyclic class */
  float *freq;       /* estimated dynamic execution frequency per block (>= 1/64) */
  float *loop_freq;  /* execution probability within enclosing loop in (0, 1] */
  float *edge_share; /* probability at its precise CSR ordinal */
  float *branch_w;   /* static per-block successor preference weight */
  uint8_t *depth;    /* natural loop nesting depth (0..6) */
  uint8_t *has_call; /* block contains AIR_CALL or AIR_BOUNDS_CHECK */
  uint8_t *has_div;  /* block contains DIV/MOD/UMULHI (clobbers RAX/RDX) */
  uint8_t *has_vshift; /* block contains variable shift (clobbers RCX) */
  uint8_t *header;   /* block is a natural loop header */
  uint8_t *back;     /* per-edge backedge flag (g->off[nb] entries) */
} X64RegionFreq;

static inline void x64_region_freq_free(X64RegionFreq *rf) {
  free(rf->freq);
  free(rf->depth);
  *rf = (X64RegionFreq){0};
}

static inline float x64_rf_depth_weight(unsigned d) {
  if (d > 4u) d = 4u;
  return (float)(1u << (3u * d)); /* 8^d, capped at 4096 (FTLC style) */
}

static inline float x64_rf_block_freq(const X64RegionFreq *rf, unsigned b) {
  if(rf->consistent)return b<rf->nb?rf->freq[b]:0;
  return (b < rf->nb && rf->freq[b] > (1.0f / 64.0f)) ? rf->freq[b] : (1.0f / 64.0f);
}

/* Compute static branch preference for entering successor block s.
 * Penalizes trap blocks, single-pred returns, and cold call-only error arms. */
static inline float x64_rf_weight_for_preds(const AirFunction *f,unsigned s,unsigned npreds,
                                            const uint8_t *has_call) {
  if (s >= f->nb) return 1.0f;
  const AirBlock *sb = &f->block[s];
  if (sb->exit == AIR_TRAP) return 1.0f / 16.0f;
  if (sb->exit == AIR_RET && npreds == 1u) return 0.25f;
  /* Cold error/slowpath check: single-pred block with a call that exits or
   * has few instructions compared to a call-free sibling. */
  if (npreds == 1u && has_call[s]) return 0.5f;
  return 1.0f;
}

static inline float x64_rf_branch_weight(const AirFunction *f,const AirFlow *g,unsigned s,
                                         const uint8_t *has_call,int grouped) {
  unsigned n=g->roff[s+1]-g->roff[s];
  if(grouped&&n>1){
    /* Reverse CSR is emitted in predecessor order. Multiple case keys
     * from the same source must not turn a single-pred slow arm into a
     * multiply-entered hot body. Two unique predecessors suffice. */
    unsigned prev=UINT_MAX;n=0;
    for(unsigned e=g->roff[s];e<g->roff[s+1];e++){
      unsigned p=g->from[e];if(p!=prev&&g->reachable[p]){prev=p;if(++n==2)break;}
    }
  }
  return x64_rf_weight_for_preds(f,s,n,has_call);
}

static inline float x64_rf_succ_share(const AirFunction *f, const AirFlow *g,
                                      const X64RegionFreq *rf, unsigned p, unsigned s) {
  unsigned first = g->off[p], end = g->off[p + 1], ns = end - first;
  if (ns <= 1u) return 1.0f;
  /* Use measured PGO branch probability on JNZ when present. */
  if (f->branch_prob && f->block[p].exit == AIR_JNZ && ns == 2u) {
    unsigned taken = f->block[p].target;
    float tp = (float)f->branch_prob[p] / 65535.0f;
    if (tp < 1.0f / 16.0f) tp = 1.0f / 16.0f;
    if (tp > 15.0f / 16.0f) tp = 15.0f / 16.0f;
    return (s == taken) ? tp : (1.0f - tp);
  }
  /* Use measured PGO block counts when both blocks have counts. */
  if (f->block_counts && p < f->nb && f->block_counts[p] > 0 && ns == 2u) {
    unsigned s0 = g->to[first], s1 = g->to[first + 1];
    if (s0 != s1 && s0 < f->nb && s1 < f->nb) {
      float c0 = (g->roff[s0 + 1] - g->roff[s0] == 1u) ? (float)f->block_counts[s0] : -1.0f;
      float c1 = (g->roff[s1 + 1] - g->roff[s1] == 1u) ? (float)f->block_counts[s1] : -1.0f;
      float pb = (float)f->block_counts[p];
      if (c0 >= 0.0f) {
        float r = c0 / pb;
        if (r < 1.0f / 16.0f) r = 1.0f / 16.0f;
        if (r > 15.0f / 16.0f) r = 15.0f / 16.0f;
        return (s == s0) ? r : (1.0f - r);
      }
      if (c1 >= 0.0f) {
        float r = c1 / pb;
        if (r < 1.0f / 16.0f) r = 1.0f / 16.0f;
        if (r > 15.0f / 16.0f) r = 15.0f / 16.0f;
        return (s == s1) ? r : (1.0f - r);
      }
    }
  }
  float sum = 0.0f, mine = 0.0f;
  for (unsigned e = first; e < end; ++e) {
    unsigned t = g->to[e];
    if (rf->depth[t] >= rf->depth[p]) {
      float w = rf->branch_w[t];
      /* Asymmetric call/no-call diamond: bias toward call-free sibling. */
      if (ns == 2u && !rf->has_call[t]) {
        unsigned other = g->to[e == first ? first + 1 : first];
        if (other != t && rf->has_call[other] && g->roff[other + 1] - g->roff[other] == 1u)
          w *= 3.0f;
      }
      sum += w;
      if (t == s) mine += w;
    }
  }
  return sum > 0.0f ? mine / sum : 1.0f / (float)ns;
}

static inline float x64_region_edge_freq(const AirFunction *f, const AirFlow *g,
                                         const X64RegionFreq *rf, unsigned p, unsigned s) {
  float fp = x64_rf_block_freq(rf, p);
  if(rf->consistent){float sum=0;for(unsigned e=g->off[p];e<g->off[p+1];e++)if(g->to[e]==s)sum+=rf->edge_share[e];return fp*sum;}
  if (rf->depth[s] < rf->depth[p]) {
    unsigned dd = rf->depth[p] - rf->depth[s];
    if (dd > 5u) dd = 5u;
    float ef = fp / x64_rf_depth_weight(dd);
    return ef > (1.0f / 64.0f) ? ef : (1.0f / 64.0f);
  }
  float ef = fp * x64_rf_succ_share(f, g, rf, p, s);
  return ef > (1.0f / 64.0f) ? ef : (1.0f / 64.0f);
}

static inline float x64_region_edge_ordinal_freq(const AirFlow *g,const X64RegionFreq *rf,
                                                unsigned p,unsigned e) {
  unsigned s=g->to[e];float b=x64_rf_block_freq(rf,p);
  if(rf->consistent)return b*rf->edge_share[e];
  float q=rf->depth[s]<rf->depth[p]?b/x64_rf_depth_weight(rf->depth[p]-rf->depth[s]):
          b*rf->edge_share[e];
  return q>1.f/64.f?q:1.f/64.f;
}

/* Depth-only clients need neither branch probabilities nor edge frequencies.
 * Count each dominating header once even when several cases are latches. */
static inline void x64_region_depths(AirFlow *g, uint8_t *depth) {
  unsigned n = g->n, edges = g->off[n];
  memset(depth, 0, n);
  unsigned loop_budget = 8u * (n + edges + 16u);
  for (unsigned h = 0; h < n && loop_budget; ++h) {
    if (!g->cyclic[h]) continue;
    unsigned e = g->roff[h];
    while (e < g->roff[h + 1] && !air_flow_dominates(g, h, g->from[e])) ++e;
    if (e == g->roff[h + 1]) continue;
    unsigned count = 0;
    AirBlockId pre = AIR_FLOW_NONE;
    if (air_flow_loop(g, h, &loop_budget, &count, &pre)) {
      for (unsigned k = 0; k < count; ++k) {
        unsigned m = g->queue[k];
        if (depth[m] < 6u) depth[m]++;
      }
    }
  }
  /* Irreducible cyclic components without a dominating header still get depth >= 1. */
  for (unsigned b = 0; b < n; ++b)
    if (g->reachable[b] && g->cyclic[b] && depth[b] == 0)
      depth[b] = 1;
}

static inline uint32_t x64_home_weight(const AirFunction *f, unsigned k,
                                       const uint8_t *depth) {
  if (f->block_counts) return f->block_counts[k];
  unsigned d = depth ? depth[k] : 0;
  return 1u << (3u * (d > 4 ? 4 : d));
}

/* Build frequency & barrier metadata on an already-indexed AirFlow.
 * Works for both PGO-annotated and static functions. Bounded O(V + E). */
#include "x64_flow_frequency.h"
static inline int x64_region_freq_build_mode(const AirFunction *f, AirFlow *g, X64RegionFreq *rf,int consistent) {
  *rf = (X64RegionFreq){0};
  if (!f || !g || !g->idom || !g->n || g->n < f->nb) return 0;
  unsigned n = g->n, edges = g->off[n];
  rf->nb = n;
  rf->freq = (float *)calloc((size_t)(3+!!consistent) * n + edges, sizeof(float));
  rf->depth = (uint8_t *)calloc((size_t)5 * n + edges + 1u, 1);
  if (!rf->freq || !rf->depth) {
    x64_region_freq_free(rf);
    return 0;
  }
  rf->loop_freq = rf->freq + n;
  rf->branch_w = rf->loop_freq + n;
  rf->edge_share=rf->branch_w+n;
  if(consistent)rf->sink=rf->edge_share+edges;
  rf->has_call = rf->depth + n;
  rf->has_div = rf->has_call + n;
  rf->has_vshift = rf->has_div + n;
  rf->header = rf->has_vshift + n;
  rf->back = rf->header + n;

  /* 1. Per-block barrier flags (calls, div/mod, variable shifts). */
  for (unsigned b = 0; b < f->nb; ++b) {
    const AirBlock *bb = &f->block[b];
    for (unsigned i = bb->start; i < bb->end; ++i) {
      AirOp op = f->v[i].op;
      if (op == AIR_CALL || op == AIR_BOUNDS_CHECK || op == AIR_MEMCHR)
        rf->has_call[b] = 1;
      else if (op == AIR_SDIV || op == AIR_UDIV || op == AIR_SMOD ||
               op == AIR_UMOD || op == AIR_UMULHI)
        rf->has_div[b] = 1;
      else if ((op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) &&
               f->v[i].b < f->nv && f->v[f->v[i].b].op != AIR_IMM)
        rf->has_vshift[b] = 1;
    }
  }

  /* 2. Identify natural-loop backedges and compute nesting depth per block. */
  unsigned *fwd_preds = (unsigned *)calloc(n, sizeof *fwd_preds);
  uint8_t *done = (uint8_t *)calloc(n, 1);
  if (!fwd_preds || !done) {
    free(fwd_preds);
    free(done);
    x64_region_freq_free(rf);
    return 0;
  }
  for (unsigned b = 0; b < n; ++b) {
    rf->branch_w[b] = x64_rf_branch_weight(f, g, b, rf->has_call,consistent);
    if (!g->reachable[b]) continue;
    for (unsigned e = g->off[b]; e < g->off[b + 1]; ++e) {
      unsigned s = g->to[e];
      if (air_flow_dominates(g, s, b)) {
        rf->back[e] = 1;
        rf->header[s] = 1;
      } else {
        fwd_preds[s]++;
      }
    }
  }
  x64_region_depths(g, rf->depth);
  if(consistent){
    free(fwd_preds);free(done);
    if(x64_flow_frequency(f,g,rf))return 1;
    x64_region_freq_free(rf);return 0;
  }

  /* Cache each ordinal once; a repeated switch destination is not a
   * license to charge the same aggregate probability for every case. */
  for(unsigned b=0;b<n;b++){
    unsigned first=g->off[b],end=g->off[b+1],ns=end-first;
    if(ns<=2){
      for(unsigned e=first;e<end;e++)rf->edge_share[e]=
        ns==2&&g->to[first]==g->to[first+1]?0.5f:x64_rf_succ_share(f,g,rf,b,g->to[e]);
    }else{
      float sum=0;
      for(unsigned e=first;e<end;e++){
        unsigned t=g->to[e];
        rf->edge_share[e]=rf->depth[t]>=rf->depth[b]?rf->branch_w[t]:0;
        sum+=rf->edge_share[e];
      }
      for(unsigned e=first;e<end;e++)rf->edge_share[e]=sum>0?rf->edge_share[e]/sum:1.f/ns;
    }
  }

  /* 3. Forward topological propagation of loop_freq and global freq. */
  unsigned top = 0;
  g->queue[top++] = 0;
  rf->freq[0] = 1.0f;
  rf->loop_freq[0] = 1.0f;
  while (top) {
    unsigned b = g->queue[--top];
    done[b] = 1;
    float qb = rf->header[b] ? 1.0f : (rf->loop_freq[b] < 1.0f ? rf->loop_freq[b] : 1.0f);
    if (qb < 1.0f / 64.0f) qb = 1.0f / 64.0f;
    rf->loop_freq[b] = qb;
    float maxf = x64_rf_depth_weight(rf->depth[b]);
    float fb = rf->freq[b] < maxf ? rf->freq[b] : maxf;
    if (rf->header[b] && rf->depth[b] > 0) {
      float min_hdr = 0.25f * maxf;
      if (fb < min_hdr) fb = min_hdr;
    }
    if (fb < 1.0f / 64.0f) fb = 1.0f / 64.0f;
    rf->freq[b] = fb;
    unsigned first = g->off[b], end = g->off[b + 1];
    for (unsigned e = first; e < end; ++e) {
      if (rf->back[e]) continue;
      unsigned s = g->to[e];
      float share = x64_rf_succ_share(f, g, rf, b, s);
      rf->loop_freq[s] += qb * share;
      int dd = (int)rf->depth[s] - (int)rf->depth[b];
      if (dd > 5) dd = 5;
      if (dd < -5) dd = -5;
      float scale = dd >= 0 ? x64_rf_depth_weight((unsigned)dd)
                            : (1.0f / x64_rf_depth_weight((unsigned)(-dd)));
      rf->freq[s] += fb * share * scale;
      if (fwd_preds[s] && --fwd_preds[s] == 0)
        g->queue[top++] = s;
    }
  }
  for (unsigned b = 0; b < n; ++b) {
    if (!done[b]) {
      rf->loop_freq[b] = 1.0f;
      rf->freq[b] = x64_rf_depth_weight(rf->depth[b]);
    }
  }

  /* 4. If measured PGO block counts are present and entry > 0, anchor freq directly
   *    to measured execution ratios while preserving loop_freq for cold-block detection. */
  if (f->block_counts && f->nb > 0 && f->block_counts[0] > 0) {
    float base = (float)f->block_counts[0];
    for (unsigned b = 0; b < f->nb; ++b) {
      float fmeas = (float)f->block_counts[b] / base;
      if (fmeas < 1.0f / 64.0f) fmeas = 1.0f / 64.0f;
      rf->freq[b] = fmeas;
    }
  }

  free(fwd_preds);
  free(done);
  return 1;
}

static inline int x64_region_freq_build(const AirFunction *f,AirFlow *g,X64RegionFreq *r){
  return x64_region_freq_build_mode(f,g,r,0);
}

/* Lightweight AirFlow builder for non-cross functions (allows volatile/block_counts,
 * only requires direct edges without AIR_JMPI). Caller frees with air_flow_free. */
static inline int x64_region_flow_build(const AirFunction *f, AirFlow *g) {
  *g = (AirFlow){0};
  if (!f || !f->nb || !f->nv || f->nb > AIR_MAX_BLOCKS || f->nv > AIR_MAX_VALUES)
    return 0;
  for (unsigned b = 0; b < f->nb; ++b)
    if (f->block[b].exit == AIR_JMPI) return 0;
  if (air_flow_build(f, g, NULL, 0) && air_flow_index(g))
    return 1;
  air_flow_free(g);
  return 0;
}

static inline uint8_t *x64_loop_depths(const AirFunction *f) {
  AirFlow g;
  if (!x64_region_flow_build(f, &g)) return NULL;
  uint8_t *depth = (uint8_t *)malloc(g.n);
  if (depth) x64_region_depths(&g, depth);
  air_flow_free(&g);
  return depth;
}
