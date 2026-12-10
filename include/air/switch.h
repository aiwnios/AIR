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
    if (c->block >= f->nb ||
        (j && air_switch_order(c[-1].key) >= air_switch_order(c->key))) return 0;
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
    if (c->key == key) return c->block;
    if (air_switch_order(c->key) < air_switch_order(key)) lo = mid + 1;
    else hi = mid;
  }
  return sw->default_block;
}

typedef struct { uint64_t first; unsigned span; int guarded; } AirSwitchPlan;

/* Four-byte relative entries, up to 16 KiB/table and at least 50% density.
 * Use a tree for the rest. An unchecked table needs an actual range proof,
 * even when a missing default is represented by a trap. */
static inline AirSwitchPlan air_switch_plan(const AirFunction *f, const AirBlock *b) {
  const AirSwitch *sw = &f->switches[b->target];
  if (sw->count < 5) return (AirSwitchPlan){0};
  const AirSwitchCase *c = &f->switch_cases[sw->start];
  uint64_t first = c[0].key, last = c[sw->count - 1].key;
  uint64_t diff = last - first;  /* wraps across zero, not across signed order */
  if (diff >= 4096 || diff + 1 > 2u * sw->count) return (AirSwitchPlan){0};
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
  /* If zero is in the table, distance to end is exactly last, not wrapped.
   * In-range holes still use the default entry. */
  int guards = !(air_switch_order(first) <= air_switch_order(0) &&
                 air_switch_order(last) >= air_switch_order(0) && upper <= last);
  return (AirSwitchPlan){first,(unsigned)diff + 1,guards};
}
