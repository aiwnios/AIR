#include "e2k_alloc.h"
#include "air/e2k.h"

void air_e2k_plan_dispose(AirE2kPlan *p) {
  if (!p) return;
  free(p->calls);
  *p = (AirE2kPlan){0};
}

const AirE2kCallLive *air_e2k_call_live(const AirE2kPlan *p, unsigned at) {
  unsigned lo = 0, hi = p->ncalls;
  while (lo < hi) {
    unsigned mid = lo + (hi - lo) / 2;
    if (p->calls[mid].at < at) lo = mid + 1;
    else hi = mid;
  }
  return lo < p->ncalls && p->calls[lo].at == at ? &p->calls[lo] : NULL;
}

/* Static cost, not a measured latency. A frame load is more expensive than
 * a store on the next dependent path. Saving a live GPR around a call takes
 * both; a value used once after many calls belongs in the frame throughout.
 * Count an operand multiple times if lowering has to fetch it multiple times. */
static unsigned collect_uses(const AirFunction *f, const AirAllocation *a,
                             unsigned *uses, unsigned *prefix) {
  unsigned calls = 0, hot = 0;
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    if (air_exit_has_value(b->exit)) ++uses[b->result];
    for (unsigned i = b->start; i < b->end; ++i) {
      prefix[i] = hot;
      if (!a->last[i]) continue;
      const AirValue *v = &f->v[i];
      /* Do not spill at every instrumented access just because an error
       * reporter might run. Only charge unconditional calls to the score. */
      if (air_e2k_call_site(f, v)) ++calls;
      if (v->op == AIR_CALL) {
        const AirCall *c = &f->calls[v->aux];
        ++hot;
        if (!c->is_short) ++uses[v->a];
        for (unsigned j = 0; j < c->nargs; ++j)
          ++uses[f->call_args[c->arg_start + j].val];
        if (c->has_vargc_val) ++uses[c->vargc_val];
      } else {
        int arity = air_mode_arity(v->op, v->aux);
        if (arity >= 1) ++uses[v->a];
        if (arity >= 2) ++uses[v->b];
        if (arity >= 3) ++uses[v->c];
      }
    }
  }
  prefix[f->nv] = hot;
  return calls;
}

/* Whole-interval eviction is cheap here: the plan is complete before we
 * generate any code. Prefer benefit per unit of register occupancy; ties
 * keep the earlier definition unless a new one ends sooner. No data-dependent
 * sort or first-use freeing of potentially still-live call arguments. */
static int better(unsigned i, unsigned j, const unsigned *score,
                  const unsigned *last) {
  uint64_t x = (uint64_t)score[i] * (last[j] - j - 1);
  uint64_t y = (uint64_t)score[j] * (last[i] - i - 1);
  return x > y || (x == y && last[i] < last[j]);
}

/* Pick a free GPR. Legacy mode greedily reuses the lowest free lane,
 * which creates back-to-back WAW/WAR anti-dependencies in straight-line
 * VLIW regions. With AIR_E2K_OPT_ALLOC_RR, pick the least-recently-freed
 * register and allow a small anti-dependency cushion (free in our single-
 * window jump ABI) before recycling a lane that just died. */
static void assign_gprs(const AirFunction *f, AirAllocation *a, unsigned first,
                        unsigned limit, unsigned opt_flags, unsigned ncalls,
                        unsigned *score, const unsigned *prefix) {
  unsigned owner[AIR_E2K_GPRS];
  const int rr = !!(opt_flags & AIR_E2K_OPT_ALLOC_RR);
  /* E2K-v5 has 64 direct window GPRs (%r0..%r63, no setbn needed) plus 128
   * based GPRs (%db[0..127]). Keep `high` and `cursor` persistent across
   * blocks when RR is enabled so both arms of an if-converted diamond (and
   * merged fallthrough blocks) get disjoint physical registers instead of
   * serializing on false WAR/WAW dependencies. */
  const unsigned cushion = ncalls ? 40u : 64u;
  const unsigned dead_dist = ncalls ? 48u : 128u;
  const unsigned soft_high = first + cushion < limit ? first + cushion : limit;
  unsigned high = first, cursor = first;
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    if (!rr) { high = first; cursor = first; }
    for (unsigned i = b->start; i < b->end; ++i) {
      a->reg[i] = a->spill[i] = -1;
      if (a->last[i] <= i + 1 || f->v[i].op == AIR_IMM || first == limit)
        continue;
      /* Last use at instruction j is encoded as j+1. Neither a call
       * producing this value nor its final consumer needs a save. */
      unsigned crossed = prefix[a->last[i] - 1] - prefix[i + 1];
      uint64_t benefit = 1 + (uint64_t)2 * score[i];
      if (benefit <= 3 * crossed) continue;
      benefit -= 3 * crossed;
      score[i] = benefit > UINT32_MAX ? UINT32_MAX : (unsigned)benefit;

      unsigned r = limit;
      if (rr) {
        const AirValue *vi = &f->v[i];
        /* Coalesce dying AIR_COPY/BITCAST operands into their source GPR so
         * move() elides the copy instead of emitting an extra addd. */
        if ((vi->op == AIR_COPY || vi->op == AIR_BITCAST_F2I || vi->op == AIR_BITCAST_I2F) &&
            a->reg[vi->a] >= (int)first && (unsigned)a->reg[vi->a] < high &&
            a->last[owner[(unsigned)a->reg[vi->a]]] <= i + 1) {
          r = (unsigned)a->reg[vi->a];
        }
        unsigned best = limit, best_dead = UINT32_MAX;
        unsigned span = high - first;
        for (unsigned step = 0; r == limit && step < span; ++step) {
          unsigned cand = first + (cursor - first + step) % span;
          unsigned dead = a->last[owner[cand]];
          if (dead <= i + 1 && dead < best_dead) {
            best = cand;
            best_dead = dead;
          }
        }
        /* Prefer a fresh lane within soft_high until the oldest free lane died
         * at least dead_dist IR ops ago (keeps parallel load/FP chains disjoint). */
        if (r == limit) {
          if (best != limit && (i + 1 >= best_dead + dead_dist || high >= soft_high)) {
            r = best;
          } else if (high < limit) {
            r = high++;
          } else if (best != limit) {
            r = best;
          }
        }
        if (r < limit && high > first)
          cursor = first + (r - first + 1) % (high - first);
      } else {
        r = first;
        while (r < high && a->last[owner[r]] > i + 1) ++r;
        if (r == high && r < limit) ++high;
      }
      if (r == limit) {
        unsigned victim = first;
        for (unsigned t = first + 1; t < limit; ++t)
          if (better(owner[victim], owner[t], score, a->last)) victim = t;
        if (!better(i, owner[victim], score, a->last)) continue;
        r = victim;
        a->reg[owner[r]] = -1;
      }
      owner[r] = i;
      a->reg[i] = (int)r;
    }
  }
}

/* Rebuild saves after eviction, not during the first pass: a value selected
 * for spilling retroactively must never reappear in an earlier call mask.
 * Recycle slots in O(n) via death lists. Every spill dies inside its block. */
static int color_slots(const AirFunction *f, AirAllocation *a, unsigned first,
                        AirE2kPlan *p, unsigned *heads, unsigned *next) {
  const unsigned none = UINT32_MAX;
  unsigned ci = 0;
  a->slots = 0;
  memset(heads, 0xff, (f->nv + 1) * sizeof *heads);
  for (unsigned k = 0; k < f->nb; ++k) {
    const AirBlock *b = &f->block[k];
    unsigned until[AIR_E2K_GPRS] = {0};
    unsigned slots = 0, avail = none, high = first;
    /* The previous block's exit has the same numeric position as the first
     * definition in this one. Its free slots are not in this block's arena. */
    heads[b->start] = none;
    for (unsigned i = b->start; i < b->end; ++i) {
      for (unsigned slot = heads[i]; slot != none;) {
        unsigned old = slot;
        slot = next[slot];
        next[old] = avail;
        avail = old;
      }
      if (!a->last[i]) continue;
      if (air_e2k_call_site(f, &f->v[i])) {
        if (ci >= p->ncalls || !p->calls) return 0;
        AirE2kCallLive *live = &p->calls[ci++];
        live->at = i;
        for (unsigned r = first; r < high; ++r) {
          if (until[r] <= i + 1) continue;
          live->regs[r / 64] |= UINT64_C(1) << (r % 64);
          ++live->count;
        }
        if (p->call_slots < live->count) p->call_slots = live->count;
      }
      if (a->reg[i] >= 0) {
        unsigned r = (unsigned)a->reg[i];
        until[r] = a->last[i];
        if (high <= r) high = r + 1;
      } else if (a->last[i] > i + 1 && f->v[i].op != AIR_IMM) {
        unsigned slot = avail;
        if (slot == none) slot = slots++;
        else avail = next[slot];
        unsigned death = a->last[i] - 1;
        a->spill[i] = (int)slot;
        next[slot] = heads[death];
        heads[death] = slot;
      }
    }
    if (a->slots < slots) a->slots = slots;
    if (p->high < high) p->high = high;
  }
  return ci == p->ncalls;
}

int air_e2k_allocate_ex(const AirFunction *f, AirAllocation *a, unsigned first,
                        unsigned limit, unsigned opt_flags, AirE2kPlan *p) {
  if (!f || !a || !p || p->calls || first > limit || limit > AIR_E2K_GPRS ||
      f->npins || f->nasms || a->cap < f->nv || f->nv > AIR_MAX_VALUES ||
      (f->nv && (!a->last || !a->reg || !a->spill))) return 0;
  AirE2kPlan plan = {.high = first};
  unsigned *work = calloc((size_t)f->nv * 2 + 1, sizeof *work);
  if (!work) return 0;
  unsigned *prefix = work + f->nv;
  plan.ncalls = collect_uses(f, a, work, prefix);
  if (plan.ncalls) {
    plan.calls = calloc(plan.ncalls, sizeof *plan.calls);
    if (!plan.calls) {
      free(work);
      return 0;
    }
  }
  assign_gprs(f, a, first, limit, opt_flags, plan.ncalls, work, prefix);
  int ok = color_slots(f, a, first, &plan, prefix, work);
  free(work);
  if (!ok) {
    air_e2k_plan_dispose(&plan);
    return 0;
  }
  *p = plan;
  return 1;
}

int air_e2k_allocate(const AirFunction *f, AirAllocation *a, unsigned first,
                     unsigned limit, AirE2kPlan *p) {
  return air_e2k_allocate_ex(f, a, first, limit, 0, p);
}
