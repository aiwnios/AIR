/* Pruned, function-wide SSA for compiler-owned slots. Definitions and phi
 * inputs are explicit here; the emitters keep consuming block-local AIR.
 * Surviving phis lower through the existing AirVar stores on predecessor
 * paths, so they require neither critical-edge splitting nor global regalloc. */
#pragma once
#include "block_cfg.h"

enum { AIR_SSA_LIMIT = 512, AIR_SSA_SLOTS = 24, AIR_SSA_SLOT_BUDGET = AIR_SSA_LIMIT, AIR_SSA_BUDGET = 2048 };
enum { AIR_SSA_UNSEEN, AIR_SSA_UNDEF, AIR_SSA_DEF_BASE };
enum { AIR_SSA_PENDING, AIR_SSA_KNOWN, AIR_SSA_VARYING };

typedef struct {
  uint64_t reachable, pred[AIR_CFG_MAX_BLOCKS], succ[AIR_CFG_MAX_BLOCKS];
} AirSsaEdges;

typedef struct {
  uint16_t in[AIR_CFG_MAX_BLOCKS], out[AIR_CFG_MAX_BLOCKS];
  uint64_t live, phis;
} AirSsaNames;

typedef struct {
  uint64_t imm;
  int aux;
  uint8_t kind, type, root; /* Keep the per-phi table compact. */
} AirSsaFact;
typedef char AirSsaFactEnumsFit[(AIR_OP_COUNT <= UINT8_MAX + 1 &&
                                AIR_TYPE_COUNT <= UINT8_MAX + 1) ? 1 : -1];

typedef struct {
  unsigned slots, phis, folds, dead;
} AirSsaStats;

static int air_ssa_edges(const AirFunction *f, AirSsaEdges *g) {
  memset(g, 0, sizeof *g);
  g->reachable = 1;
  uint64_t work = 1;
  while (work) {
    unsigned k = air_cfg_take(&work);
    if (!air_cfg_successors(f, k, &g->succ[k])) return 0;
    uint64_t to = g->succ[k];
    while (to) {
      unsigned j = air_cfg_take(&to);
      g->pred[j] |= air_cfg_bit(k);
    }
    work |= g->succ[k] & ~g->reachable;
    g->reachable |= g->succ[k];
  }
  return 1;
}

/* access: 0 unrelated, 1 read, 2 definition. The source of a definition
 * stays an ordinary in-block AIR value. */
static int air_ssa_names(const AirSsaEdges *g, const AirFunction *f,
                         const uint8_t *access, AirSsaNames *s, int live_only) {
  unsigned tail[AIR_CFG_MAX_BLOCKS] = {0};
  uint64_t exposed = 0, killed = 0, done = g->reachable;
  memset(s, 0, sizeof *s);
  while (done) {
    unsigned k = air_cfg_take(&done);
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (access[i] == 2) {
        tail[k] = AIR_SSA_DEF_BASE + i;
        killed |= air_cfg_bit(k);
      } else if (access[i] == 1 && !tail[k]) {
        exposed |= air_cfg_bit(k);
      }
    }
  }

  /* Only place phis where an incoming definition can reach a read. */
  uint64_t work = exposed;
  s->live = exposed;
  while (work) {
    unsigned k = air_cfg_take(&work);
    uint64_t add = g->pred[k] & ~killed & ~s->live;
    s->live |= add;
    work |= add;
  }

  if (live_only) return 1;
  work = g->reachable;
  unsigned phi_base = AIR_SSA_DEF_BASE + f->nv;
  unsigned budget = AIR_SSA_BUDGET;
  while (work && budget) {
    budget--;
    unsigned k = air_cfg_take(&work);
    uint64_t bit = air_cfg_bit(k), incoming = g->pred[k];
    unsigned in = k == 0 ? AIR_SSA_UNDEF : AIR_SSA_UNSEEN;
    if (s->live & bit) {
      while (incoming) {
        unsigned entry = s->out[air_cfg_take(&incoming)];
        if (!entry || entry == in) continue;
        if (!in) in = entry;
        else { in = phi_base + k; break; }
      }
    } else {
      in = AIR_SSA_UNDEF;
    }
    s->in[k] = (uint16_t)in;
    unsigned out = tail[k] ? tail[k] : in;
    if (s->out[k] != out) {
      s->out[k] = (uint16_t)out;
      work |= g->succ[k];
    }
  }
  if (work) return 0;
  done = g->reachable;
  while (done) {
    unsigned k = air_cfg_take(&done);
    if (s->in[k] == phi_base + k) s->phis |= air_cfg_bit(k);
  }
  return 1;
}

/*@ predicate air_ssa_same_value(AirSsaFact a, AirSsaFact b) =
      a.imm == b.imm && a.type == b.type && a.root == b.root && a.aux == b.aux;
*/
/*@ assigns \nothing;
    behavior pending_left:
      assumes a.kind == AIR_SSA_PENDING;
      ensures \result.kind == b.kind && air_ssa_same_value(\result,b);
    behavior pending_right:
      assumes a.kind != AIR_SSA_PENDING && b.kind == AIR_SSA_PENDING;
      ensures \result.kind == a.kind && air_ssa_same_value(\result,a);
    behavior agreed:
      assumes a.kind == AIR_SSA_KNOWN && b.kind == AIR_SSA_KNOWN && air_ssa_same_value(a,b);
      ensures \result.kind == AIR_SSA_KNOWN && air_ssa_same_value(\result,a);
    behavior disagreed:
      assumes a.kind != AIR_SSA_PENDING && b.kind != AIR_SSA_PENDING;
      assumes !(a.kind == AIR_SSA_KNOWN && b.kind == AIR_SSA_KNOWN && air_ssa_same_value(a,b));
      ensures \result.kind == AIR_SSA_VARYING;
    complete behaviors;
    disjoint behaviors;
*/
static AirSsaFact air_ssa_meet(AirSsaFact a, AirSsaFact b) {
  if (a.kind == AIR_SSA_PENDING) return b;
  if (b.kind == AIR_SSA_PENDING) return a;
  if (a.kind == AIR_SSA_KNOWN && b.kind == AIR_SSA_KNOWN &&
      a.imm == b.imm && a.type == b.type &&
      a.root == b.root && a.aux == b.aux) return a;
  return (AirSsaFact){.kind = AIR_SSA_VARYING};
}

static AirSsaFact air_ssa_fact(const AirFunction *f, unsigned name,
                              const AirSsaFact *phi, int frame) {
  if (name < AIR_SSA_DEF_BASE) return (AirSsaFact){.kind = AIR_SSA_VARYING};
  unsigned at = name - AIR_SSA_DEF_BASE;
  if (at >= f->nv) return phi[at - f->nv];
  const AirValue *store = &f->v[at];
  const AirValue *src = &f->v[frame ? store->b : store->a];
  /* This is the address of the relocation slot, never the mutable value
   * loaded from it. Its symbol id and addend must match at every join.
   * Do not duplicate FRAME_ADDR here: even a directly foldable frame
   * address regressed the SQLite workload on the AIR-built TinyCC. */
  int address = !frame && src->op == AIR_DATA_ADDR;
  if ((src->op != AIR_IMM && !address) || src->type != store->type)
    return (AirSsaFact){.kind = AIR_SSA_VARYING};
  return (AirSsaFact){.kind = AIR_SSA_KNOWN, .imm = src->imm,
                      .type = src->type, .root = src->op, .aux = address ? src->aux : 0};
}

static int air_ssa_phi_facts(const AirFunction *f, const AirSsaEdges *g,
                             const AirSsaNames *s, AirSsaFact *phi, int frame) {
  uint64_t work = s->phis;
  unsigned budget = AIR_SSA_BUDGET;
  while (work && budget) {
    budget--;
    unsigned k = air_cfg_take(&work);
    uint64_t incoming = g->pred[k];
    AirSsaFact fact = {.kind = k ? AIR_SSA_PENDING : AIR_SSA_VARYING};
    while (incoming && fact.kind != AIR_SSA_VARYING) {
      unsigned p = air_cfg_take(&incoming);
      fact = air_ssa_meet(fact, air_ssa_fact(f, s->out[p], phi, frame));
    }
    fact = air_ssa_meet(phi[k], fact);
    if (fact.kind != phi[k].kind) {
      phi[k] = fact;
      /* Sparse phis; a definition may flow through intermediate blocks. */
      work |= s->phis;
    }
  }
  return !work;
}

static void air_ssa_slot(AirFunction *f, const AirSsaEdges *g, uint8_t *access,
                         int frame, int private_local, const AirAllocation *a,
                         AirSsaStats *stats) {
  AirSsaNames s;
  if (!air_ssa_names(g, f, access, &s, 0)) return;
  AirSsaFact phi[AIR_CFG_MAX_BLOCKS] = {{0}};
  if (!air_ssa_phi_facts(f, g, &s, phi, frame)) return;
  unsigned old_folds = stats->folds;
  stats->slots++;
  stats->phis += (unsigned)__builtin_popcountll(s.phis);
  uint64_t work = g->reachable;
  while (work) {
    unsigned k = air_cfg_take(&work), name = s.in[k];
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->start; i < b->end; i++) {
      if (access[i] == 2) name = AIR_SSA_DEF_BASE + i;
      else if (access[i] == 1) {
        AirValue *v = &f->v[i];
        AirSsaFact fact = air_ssa_fact(f, name, phi, frame);
        if (fact.kind == AIR_SSA_KNOWN && fact.type == v->type) {
          *v = (AirValue){.op = fact.root, .aux = fact.aux, .type = v->type,
                          .imm = fact.imm, .line = v->line};
          access[i] = 0;
          stats->folds++;
        }
      }
    }
  }

  /* Only the private negative portion of the frame dies at return. Never
   * drop a write to an incoming argument home. The caller has proved
   * exact full-width accesses, a nonescaping frame and no calls. */
  if (frame && !private_local) return;
  /* Dead-store elimination needs live-in bits, not a second forward solve.
   * If no read disappeared, the first solve's bits already apply. */
  if (stats->folds != old_folds) air_ssa_names(g, f, access, &s, 1);
  work = g->reachable;
  while (work) {
    unsigned k = air_cfg_take(&work);
    int needed = (g->succ[k] & s.live) != 0;
    const AirBlock *b = &f->block[k];
    for (unsigned i = b->end; i-- > b->start;) {
      if (access[i] == 1) needed = 1;
      else if (access[i] == 2) {
        if (!needed && a->last[i] == i + 1) { f->v[i].op = AIR_NOP; stats->dead++; }
        needed = 0;
      }
    }
  }
}

static void air_ssa_compact_vars(AirFunction *f) {
  unsigned uses[AIR_SSA_LIMIT] = {0}, map[AIR_SSA_LIMIT], count = 0;
  /* Include unreachable blocks: they are still emitted and must stay valid. */
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_VGET || v->op == AIR_VSET) uses[v->imm]++;
  }
  for (unsigned i = 0; i < f->nvars; i++) {
    if (!uses[i]) continue;
    map[i] = count;
    f->vars[count] = (AirVar){.type = f->vars[i].type, .uses = uses[i]};
    count++;
  }
  for (unsigned i = 0; i < f->nv; i++) {
    AirValue *v = &f->v[i];
    if (v->op == AIR_VGET || v->op == AIR_VSET) v->imm = map[v->imm];
  }
  f->nvars = count;
}

#include "block_ssa_large.h"

static __attribute__((noinline)) AirSsaStats air_global_ssa_policy(AirFunction *f,
                                                                   AirAllocation *a,
                                                                   int frame_slots) {
  AirSsaStats stats = {0};
  if (f->nb < 2 || f->npins || f->nasms) return stats;
  if (f->nb > AIR_CFG_MAX_BLOCKS || f->nv > AIR_SSA_LIMIT || f->nvars > AIR_SSA_LIMIT)
    return air_global_ssa_wide(f,a);
  unsigned left = AIR_SSA_SLOT_BUDGET;
  unsigned char reads[AIR_SSA_LIMIT] = {0}, writes[AIR_SSA_LIMIT] = {0};
  /* Intrusive lists in compact scratch, indexed by virtual slot. An earlier
   * slot may change a store's input, but it never creates or retargets a
   * VGET/VSET of another slot. A zero link ends the list. */
  uint16_t heads[AIR_SSA_LIMIT] = {0}, links[AIR_SSA_LIMIT];
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_LADDR || v->op == AIR_WASM_TRY ||
        v->op == AIR_WASM_LONGJMP || v->op == AIR_WASM_AOT_YIELD) return stats;
    if (!a->last[i]) continue;
    if (v->op == AIR_VGET) reads[v->imm] = 1;
    else if (v->op == AIR_VSET) writes[v->imm] = 1;
    else continue;
    links[i] = heads[v->imm];
    heads[v->imm] = (uint16_t)(i + 1);
  }
  AirSsaEdges g;
  if (!air_ssa_edges(f, &g)) return stats;
  for (unsigned slot = 0; slot < f->nvars && left; slot++) {
    if (!reads[slot] || !writes[slot]) continue;
    uint8_t access[AIR_SSA_LIMIT] = {0};
    for (unsigned entry = heads[slot]; entry; entry = links[entry - 1]) {
      unsigned i = entry - 1;
      if (f->v[i].op == AIR_VGET) access[i] = 1;
      if (f->v[i].op == AIR_VSET) access[i] = 2;
    }
    air_ssa_slot(f, &g, access, 0, 0, a, &stats);
    left--;
  }
  if (stats.folds || stats.dead) air_ssa_compact_vars(f);
  /* Reject the frame domain if any address escapes or call can
   * observe a frame. The existing fact proves aligned disjoint 8B slots. */
  if (!frame_slots || !left || f->ncalls || f->bc_fail_fn) return stats;
  AirScalarFrameSlot slots[AIR_SSA_SLOT_BUDGET];
  air_fold_frame_addresses(f, a);
  unsigned count = air_collect_scalar_frame_slots(f, a, slots, left, 1);
  for (unsigned slot = 0; slot < count; slot++) {
    uint8_t access[AIR_SSA_LIMIT] = {0};
    int used = 0, defined = 0;
    for (unsigned i = 0; i < f->nv; i++) {
      const AirValue *v = &f->v[i];
      if (!a->last[i] || (v->op != AIR_LOAD && v->op != AIR_STORE)) continue;
      const AirValue *addr = &f->v[v->a];
      if (addr->op != AIR_FRAME_ADDR || (int64_t)addr->imm != slots[slot].offset) continue;
      if (v->op == AIR_LOAD) access[i] = used = 1;
      else { access[i] = 2; defined = 1; }
    }
    int private_local = slots[slot].offset < 0;
    if (defined && (used || private_local))
      air_ssa_slot(f, &g, access, 1, private_local, a, &stats);
  }
  return stats;
}

/* Embedded callers with stronger frame-ownership proofs retain this policy. */
static inline AirSsaStats air_global_ssa(AirFunction *f, AirAllocation *a) {
  return air_global_ssa_policy(f, a, 1);
}
