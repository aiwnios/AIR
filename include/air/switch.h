/* Included by block_ir.h. Shared switch policy; independent of any emitter. */
#pragma once
#include <stdlib.h>

static inline int air_switch_reserve(AirFunction *f, unsigned descriptors, unsigned cases) {
  if (descriptors > AIR_MAX_BLOCKS || cases > AIR_MAX_VALUES) return 0;
  if (descriptors > f->switchcap) {
    unsigned cap = f->switchcap ? f->switchcap * 2 : 8;
    if (cap < descriptors) cap = descriptors;
    AirSwitch *p = realloc(f->switches, cap * sizeof *p);
    if (!p) return 0;
    f->switches = p;
    f->switchcap = cap;
  }
  if (cases > f->switch_casecap) {
    unsigned cap = f->switch_casecap ? f->switch_casecap * 2 : 32;
    if (cap < cases) cap = cases;
    AirSwitchCase *p = realloc(f->switch_cases, cap * sizeof *p);
    if (!p) return 0;
    f->switch_cases = p;
    f->switch_casecap = cap;
  }
  return 1;
}

static inline uint64_t air_switch_order(uint64_t key) {
  return key ^ (UINT64_C(1) << 63);
}

static inline int air_switch_valid(const AirFunction *f, const AirBlock *b,
                                   unsigned *budget) {
  if (f->nswitches > AIR_MAX_BLOCKS || f->nswitch_cases > AIR_MAX_VALUES ||
      !f->switches || b->target >= f->nswitches ||
      (air_int_width(f->v[b->result].type) != 64 && f->v[b->result].type != AIR_BOOL))
    return 0;
  const AirSwitch *sw = &f->switches[b->target];
  if (sw->count > *budget || sw->start > f->nswitch_cases || sw->count > f->nswitch_cases - sw->start ||
      (sw->count && !f->switch_cases) || sw->default_block >= f->nb) return 0;
  *budget -= sw->count;
  for (unsigned j = 0; j < sw->count; j++) {
    const AirSwitchCase *c = &f->switch_cases[sw->start + j];
    if (c->block >= f->nb || c->span > UINT64_MAX - air_switch_order(c->key) ||
        (j && air_switch_order(c[-1].key) + c[-1].span >= air_switch_order(c->key))) return 0;
  }
  return 1;
}

static inline void air_switch_count_preds(const AirFunction *f, const AirBlock *b,
                                          unsigned *pred) {
  const AirSwitch *sw = &f->switches[b->target];
  pred[sw->default_block]++;
  for (unsigned j = 0; j < sw->count; j++)
    pred[f->switch_cases[sw->start + j].block]++;
}

static inline unsigned air_switch_find(const AirFunction *f, const AirSwitch *sw,
                                       uint64_t key) {
  unsigned lo = 0, hi = sw->count;
  while (lo < hi) {
    unsigned mid = lo + (hi - lo) / 2;
    const AirSwitchCase *c = &f->switch_cases[sw->start + mid];
    if (key - c->key <= c->span) return c->block;
    if (air_switch_order(c->key) < air_switch_order(key)) lo = mid + 1;
    else hi = mid;
  }
  return sw->default_block;
}

/* Only used once a bounded codegen table has actually been chosen. */
static inline unsigned air_switch_table_target(const AirSwitchCase *c, unsigned n,
                                                unsigned *cursor, uint64_t key,
                                                unsigned dft) {
  while (*cursor < n && air_switch_order(c[*cursor].key) + c[*cursor].span <
                        air_switch_order(key)) ++*cursor;
  return *cursor < n && key - c[*cursor].key <= c[*cursor].span ? c[*cursor].block : dft;
}

typedef struct { uint64_t first; unsigned span; int guarded; } AirSwitchPlan;

/* A cheap unsigned zero-based bound on the selector. The tested interval
 * is in signed key order, so it must contain zero through that upper bound. */
static inline int air_switch_range_proven(const AirFunction *f, const AirBlock *b,
                                          uint64_t first, uint64_t last) {
  const AirValue *v = &f->v[b->result];
  uint64_t upper = UINT64_MAX;
  if (v->op == AIR_AND) {
    const AirValue *a = &f->v[v->a], *d = &f->v[v->b];
    if (a->op == AIR_IMM) upper = a->imm;
    else if (d->op == AIR_IMM) upper = d->imm;
  } else if (v->op == AIR_ZEXT && (v->aux == 1 || v->aux == 2 || v->aux == 4)) {
    upper = (UINT64_C(1) << (8 * v->aux)) - 1;
  } else if (v->op == AIR_SHR && f->v[v->b].op == AIR_IMM) {
    upper >>= f->v[v->b].imm & 63;
  }
  return air_switch_order(first) <= air_switch_order(0) &&
         air_switch_order(last) >= air_switch_order(0) && upper <= last;
}

enum { AIR_SWITCH_MAX_RUNS = 4 };
typedef struct { uint64_t first, last; unsigned target; } AirSwitchRun;
typedef enum { AIR_SWITCH_GENERAL, AIR_SWITCH_RUNS, AIR_SWITCH_BITS } AirSwitchKind;
typedef struct {
  unsigned nruns;
  int guarded;
  uint64_t mask;
  AirSwitchRun runs[AIR_SWITCH_MAX_RUNS];
} AirSwitchCompact;

/* A frontend can give labels that share a case body separate empty
 * blocks. Compare the effective destinations without mutating case maps
 * or rewriting any address-taken blocks. */
static inline unsigned air_switch_case_body_protected(const AirFunction *f, unsigned target,
                                                        const unsigned *protected_blocks) {
  for (unsigned hops = 0; hops < 8; hops++) {
    const AirBlock *b = &f->block[target];
    /* A native-private edge may have effects after the final AIR value.
     * Its exact block identity is then part of the transfer contract, even
     * when the compatibility value interval is empty. */
    if (b->start != b->end || (protected_blocks && protected_blocks[target])) break;
    unsigned next;
    if (b->exit == AIR_JMP) next = b->target;
    else if (b->exit == AIR_NEXT) next = target + 1;
    else break;
    if (next == target) break;
    target = next;
  }
  return target;
}

static inline unsigned air_switch_case_body(const AirFunction *f, unsigned target) {
  return air_switch_case_body_protected(f, target, NULL);
}

/* One bounded-storage scan, with early exit for ordinary multiway switches.
 * Only use a short chain when merging really shrinks it. A bit test needs
 * one nondefault destination and a window no wider than one machine word. */
static inline AirSwitchKind air_switch_compact_protected(const AirFunction *f, const AirBlock *b,
                                                          AirSwitchCompact *out,
                                                          const unsigned *protected_blocks) {
  const AirSwitch *sw = &f->switches[b->target];
  if (!sw->count || (sw->count == 1 && !f->switch_cases[sw->start].span))
    return AIR_SWITCH_GENERAL;
  const AirSwitchCase *c = &f->switch_cases[sw->start];
  uint64_t first = 0, last = 0, mask = 0;
  unsigned hit = 0, n = 0, nkeys = 0, nruns = 0;
  unsigned dft = air_switch_case_body_protected(f, sw->default_block, protected_blocks);
  int bits = 1;
  for (unsigned j = 0; j < sw->count; j++) {
    unsigned target = air_switch_case_body_protected(f, c[j].block, protected_blocks);
    if (target == dft) continue;
    uint64_t key = c[j].key;
    if (!n) { first = key; hit = target; }
    uint64_t delta = key - first;
    uint64_t span = c[j].span;
    bits &= delta < 64 && span < 64 - (delta & 63) && target == hit;
    if (bits) mask |= (UINT64_MAX >> (63 - span)) << delta;
    last = key + span;
    nkeys += span >= 7 ? 8 : (unsigned)span + 1;
    n++;
    if (nruns <= AIR_SWITCH_MAX_RUNS) {
      AirSwitchRun *tail = nruns ? &out->runs[nruns - 1] : NULL;
      if (tail && key - tail->last == 1 && tail->target == target) {
        tail->last = last;
      } else {
        if (nruns < AIR_SWITCH_MAX_RUNS)
          out->runs[nruns] = (AirSwitchRun){key, last, target};
        nruns++;
      }
    }
    if (!bits && nruns > AIR_SWITCH_MAX_RUNS) return AIR_SWITCH_GENERAL;
  }
  if (bits && nkeys >= 4 && nruns >= 3) {
    out->guarded = !air_switch_range_proven(f, b, first, last);
    out->runs[0] = (AirSwitchRun){first, last, hit};
    out->mask = mask;
    return AIR_SWITCH_BITS;
  }
  if (nruns <= AIR_SWITCH_MAX_RUNS &&
      (!nruns || (nkeys > nruns && (nruns <= 2 || nkeys >= 2 * nruns)))) {
    out->nruns = nruns;
    out->guarded = nruns != 1 || !air_switch_range_proven(f, b, first, last);
    return AIR_SWITCH_RUNS;
  }
  return AIR_SWITCH_GENERAL;
}

static inline AirSwitchKind air_switch_compact(const AirFunction *f, const AirBlock *b,
                                                AirSwitchCompact *out) {
  return air_switch_compact_protected(f, b, out, NULL);
}

/* Four-byte relative entries, up to 16 KiB/table and at least 50% density.
 * Use a tree for the rest. An unchecked table needs an actual range proof,
 * even when a missing default is represented by a trap. */
static inline AirSwitchPlan air_switch_plan_cases(const AirFunction *f, const AirBlock *b,
                                                 const AirSwitchCase *c, unsigned count) {
  uint64_t first = c[0].key, last = c[count - 1].key + c[count - 1].span;
  uint64_t diff = last - first;  /* wraps across zero, not across signed order */
  if (diff >= 4096) return (AirSwitchPlan){0};
  uint64_t occupied = 0;
  for (unsigned j = 0; j < count; j++) occupied += c[j].span + 1;
  if (occupied < 5 || diff + 1 > 2 * occupied) return (AirSwitchPlan){0};
  int guards = !air_switch_range_proven(f, b, first, last);
  return (AirSwitchPlan){first,(unsigned)diff + 1,guards};
}

static inline AirSwitchPlan air_switch_plan(const AirFunction *f, const AirBlock *b) {
  const AirSwitch *sw = &f->switches[b->target];
  if (!sw->count) return (AirSwitchPlan){0};
  return air_switch_plan_cases(f, b, f->switch_cases + sw->start, sw->count);
}

enum { AIR_SWITCH_CLUSTER_OUTLIERS = 2 };
typedef struct {
  AirSwitchPlan table;
  unsigned first, count; /* subarray of the original sorted case array */
} AirSwitchCluster;

/* Try one sufficiently large dense table with a small peeled fringe. The
 * constant search budget and four entries per interval cap avoid turning a
 * handful of long ranges, or multiple sparse clusters, into large tables.
 * This is a structure-based heuristic, not a claim about case frequency. */
static inline AirSwitchCluster air_switch_cluster_plan(const AirFunction *f, const AirBlock *b) {
  const AirSwitch *sw = &f->switches[b->target];
  AirSwitchCluster best = {0};
  if (sw->count < 9) return best;
  const AirSwitchCase *c = &f->switch_cases[sw->start];
  for (unsigned peel = 1; peel <= AIR_SWITCH_CLUSTER_OUTLIERS; peel++) {
    unsigned count = sw->count - peel;
    if (count < 8) break;
    for (unsigned left = 0; left <= peel; left++) {
      AirSwitchPlan p = air_switch_plan_cases(f, b, c + left, count);
      if (p.span && p.span <= 4 * count && (!best.count || p.span < best.table.span)) {
        p.guarded = 1; /* Misses must test the excluded cases, not default immediately. */
        best = (AirSwitchCluster){p,left,count};
      }
    }
    if (best.count) break; /* Prefer covering more intervals. */
  }
  return best;
}
