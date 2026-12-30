/* One natural-loop header whose every incoming path independently proves the
 * header test. This is an explicit checked rewrite, not a default pass. */
#pragma once
#include "cfg_phi_branch.h"

enum { AIR_CFG_LOOP_TRACE_HOPS = 16 };

typedef struct {
  const AirFunction *owner;
  AirCfgPhiTest test;         /* Header JNZ, slot read and literal bound. */
  AirEdgeTest query;          /* Header test, as a mask of taken outcomes. */
  uint64_t preheader, latch;   /* Incoming predecessor masks by proven role. */
  uint64_t tested, valued;     /* Edges proven by a local test / by a value. */
  AirType type;
  bool truth;                 /* The one proven outcome of the header test. */
} AirCfgLoopTest;

/* One edge's evidence, always tied to this exact incoming edge. */
typedef struct {
  bool by_test;
  AirEdgeTest test;
  unsigned arm;   /* Arm leaving the test block, or 0 for an unconditional path. */
  unsigned value; /* Last slot write, used only for value evidence. */
} AirCfgLoopEvidence;

/* Effect and alias admission for this proof. Ordinary and volatile scalar
 * loads/stores and frame addresses stay in place: AIR virtual slots are
 * addressless state written only by VSET, no admitted op forms an AirVar
 * address (LADDR is refused), and memory can therefore neither name nor
 * change the header slot. Calls, pins, switches, indirect control, atomics
 * and unknown effects are refused because this proof cannot bound them. */
static inline bool air_cfg_loop_test_supported(const AirFunction *f) {
  if (!f || !f->block || !f->v || !f->nb || f->nb > AIR_CFG_MAX_BLOCKS ||
      !f->nv || f->nv > AIR_CFG_TRANSFER_LIMIT || f->nasms || f->npins ||
      f->ncalls || f->ncall_args || f->nswitches || f->nswitch_cases ||
      f->has_setjmp || f->x64_gnu_setjmp || f->x64_cfi || f->x64_debug ||
      f->x64_place_raw || f->block_counts || f->branch_prob || f->e2k_blocks ||
      f->e2k_stats || f->bc_fail_fn || f->sysv_ret_abi || f->ret_f64 ||
      f->is_vararg || f->param_stack || (f->nvars && !f->vars))
    return false;
  if (!f->skip_verify && !air_valid(f)) return false;
  for (unsigned k = 0; k < f->nb; k++)
    if (f->block[k].exit == AIR_SWITCH || f->block[k].exit == AIR_JMPI) return false;
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (v->debug_location) return false;
    if (!air_edge_pure(v->op) && v->op != AIR_VSET && v->op != AIR_LOAD &&
        v->op != AIR_STORE && v->op != AIR_FRAME_ADDR)
      return false;
  }
  return true;
}

/* A closed natural loop for this header. Other natural loops may exist:
 * members[head] is this header's own union, so only entries into this loop
 * are constrained. Multiple preheader entries are allowed (each incoming
 * edge is proved separately); the only requirement is that no member has an
 * entry from outside and that at least one real backedge exists. A
 * self-loop header has itself as a backedge predecessor. */
static inline bool air_cfg_loop_test_entry(const AirCfg *cfg, const uint64_t *pred,
                                           unsigned head) {
  if (!cfg || !pred || !head || head >= AIR_CFG_MAX_BLOCKS ||
      !(cfg->headers & air_cfg_bit(head)))
    return false;
  uint64_t members = cfg->members[head];
  if (!(members & air_cfg_bit(head))) return false;
  uint64_t rest = members & ~air_cfg_bit(head);
  while (rest) {
    unsigned k = air_cfg_take(&rest);
    if (pred[k] & ~members) return false;
  }
  return (pred[head] & members) != 0;
}

/* Read a JNZ condition as a comparison fact even when the frontend
 * forwarded the compared value instead of re-reading the slot with VGET.
 * `observed` is the value ID the fact is about; it is a VGET for the direct
 * form. Returns false for anything else. */
static inline bool air_cfg_loop_test_fact(const AirFunction *f, const AirBlock *b,
                                          AirEdgeTest *out, unsigned *observed) {
  if (!f || !b || !out || !observed || b->exit != AIR_JNZ ||
      b->result < b->start || b->result >= b->end || b->result >= f->nv)
    return false;
  if (air_edge_test(f, b, out)) {
    *observed = out->id;
    return true;
  }
  const AirValue *cmp = &f->v[b->result];
  bool inverted = false;
  if (cmp->op == AIR_ZERO) {
    inverted = true;
    cmp = &f->v[cmp->a];
  }
  if (cmp->op != AIR_ICMP) return false;
  unsigned id = cmp->a, lit = cmp->b;
  unsigned mask = (unsigned)air_local_cc_mask(cmp->aux);
  if (f->v[lit].op != AIR_IMM) {
    id = cmp->b;
    lit = cmp->a;
    mask = ((mask & 1u) << 2) | (mask & 2u) | ((mask & 4u) >> 2);
  }
  const AirValue *v = &f->v[id], *c = &f->v[lit];
  unsigned vw = air_int_width(v->type);
  if (c->op != AIR_IMM || (vw != 32 && vw != 64) ||
      air_int_width(c->type) != vw)
    return false;
  if (inverted) mask ^= 7; /* zero(cmp) is the complementary outcome set. */
  int fam = air_local_cc_family(cmp->aux);
  uint64_t imm = vw == 32 ? (c->imm & UINT32_MAX) : c->imm;
  *out = (AirEdgeTest){id, mask, fam, imm, (uint8_t)vw};
  *observed = id;
  return true;
}

/* Prove one exact incoming edge src -> head. Walk backward along a single
 * predecessor chain at most AIR_CFG_LOOP_TRACE_HOPS blocks. The closest
 * local test of the slot must execute after the closest local write, so a
 * stale test can never authorize the edit. A write without such a test is
 * still admissible as value evidence for the header-slot outcome. */
static inline bool air_cfg_loop_walk_edge(const AirFunction *f, const uint64_t *pred,
                                          unsigned src, unsigned head, unsigned slot,
                                          AirType type, AirCfgLoopEvidence *out) {
  if (!f || !pred || !out || src == head) return false;
  unsigned cur = src, toward = head;
  uint64_t seen = air_cfg_bit(src);
  bool have_test = false, have_write = false;
  AirCfgLoopEvidence e = {0};
  for (unsigned hop = 0; hop < AIR_CFG_LOOP_TRACE_HOPS; hop++) {
    if (cur == head) break;
    if (cur >= f->nb) return false;
    const AirBlock *b = &f->block[cur];
    /* One physical arm must be identifiable; both arms to the same block
     * would make the taken/fallthrough fact ambiguous. */
    if (b->exit == AIR_JNZ && b->target == air_jnz_false(b, cur)) return false;
    AirEdgeTest test;
    unsigned observed = 0;
    if (air_cfg_loop_test_fact(f, b, &test, &observed)) {
      unsigned this_arm = b->target == toward ? AIR_CFG_EDGE_TAKEN
                        : toward == air_jnz_false(b, cur) ? AIR_CFG_EDGE_NOT_TAKEN : 0;
      if (!this_arm) return false;
      if (!have_test) {
        e.test = test;
        e.arm = this_arm;
        have_test = true;
        /* A direct read of this very slot observes the value here. */
        if (f->v[test.id].op == AIR_VGET && f->v[test.id].imm == slot)
          e.by_test = true;
      }
    }
    for (unsigned i = b->end; i > b->start;) {
      const AirValue *v = &f->v[--i];
      if (v->op != AIR_VSET || v->imm != slot) continue;
      if (v->type != type) return false;
      have_write = true;
      e.value = v->a;
      if (have_test && !e.by_test)
        e.by_test = observed == v->a;
      break;
    }
    /* Any earlier test is stale once a write is nearest; a direct slot read
     * needs no write and no further backward path. */
    if (have_write || (have_test && e.by_test)) break;
    uint64_t in = pred[cur];
    if (!in || (in & (in - 1))) return false;
    unsigned next = air_cfg_take(&in);
    if (seen & air_cfg_bit(next)) return false;
    seen |= air_cfg_bit(next);
    toward = cur;
    cur = next;
  }
  if (have_test && e.by_test) {
    *out = e;
    return true;
  }
  if (!have_write) return false;
  /* A forwarded fact without its producer is not evidence. */
  e.by_test = false;
  e.test = (AirEdgeTest){0};
  e.arm = 0;
  *out = e;
  return true;
}

/* Literal or forced-bit outcome of one materialized slot value. Only the
 * same typed word forms as the existing PHI outcome proof are admitted. */
static inline AirEdgeTest air_cfg_loop_value_test(const AirFunction *f, unsigned value,
                                                  AirType type, uint64_t key) {
  unsigned vw = air_int_width(type);
  AirEdgeTest none = {0, 0, 0, key, (uint8_t)vw};
  if (value >= f->nv) return none;
  const AirValue *v = &f->v[value];
  if (v->type != type) return none;
  uint64_t mask_w = vw == 32 ? UINT32_MAX : UINT64_MAX;
  uint64_t k = key & mask_w;
  if (v->op == AIR_IMM) return (AirEdgeTest){0, (v->imm & mask_w) == k ? 2u : 5u, 0, k, (uint8_t)vw};
  if (v->op != AIR_OR) return none;
  const AirValue *x = &f->v[v->a], *m = &f->v[v->b];
  if (x->op == AIR_IMM) {
    const AirValue *swap = x;
    x = m;
    m = swap;
  }
  if (x->op != AIR_ARG || m->op != AIR_IMM || x->type != type || m->type != type ||
      !((m->imm & mask_w) & ~k))
    return none;
  return (AirEdgeTest){0, 5u, 0, k, (uint8_t)vw};
}

/* Query and prove the complete incoming edge set of one loop header. The
 * function must be unmodified. Failure leaves out untouched; a partial
 * predecessor set is never reported as complete. */
static inline bool air_cfg_prove_loop_test(const AirFunction *f, unsigned head,
                                           AirCfgLoopTest *out) {
  AirCfgPhiTest t;
  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
  if (!out || !f || !air_cfg_match_phi_test(f, head, &t) ||
      !air_cfg_loop_test_supported(f) ||
      !air_cfg_analyze_predecessors(f, &cfg, pred))
    return false;
  const AirBlock *b = &f->block[head];
  if (t.read < b->start || t.read >= b->end || f->v[t.read].op != AIR_VGET)
    return false;
  unsigned slot = (unsigned)f->v[t.read].imm;
  for (unsigned i = b->start; i < t.read; i++)
    if (f->v[i].op == AIR_VSET && f->v[i].imm == slot) return false;
  if (!air_cfg_loop_test_entry(&cfg, pred, head)) return false;

  AirCfgLoopTest p = {.owner = f, .test = t, .type = f->v[t.read].type};
  unsigned qvw = air_int_width(p.type);
  uint64_t qimm = qvw == 32 ? (f->v[t.bound].imm & UINT32_MAX)
                            : f->v[t.bound].imm;
  p.query = (AirEdgeTest){t.read,
                          f->v[t.result].aux == AIR_CC_EQ ? 2u : 5u, 0,
                          qimm, (uint8_t)qvw};
  p.preheader = pred[head] & ~cfg.members[head];
  p.latch = pred[head] & cfg.members[head];
  uint64_t work = pred[head];
  bool have = false;
  while (work) {
    unsigned src = air_cfg_take(&work);
    if (src == head) {
      /* A self-edge on the taken arm carries exactly the outcome that made
       * it taken, provided the header does not overwrite the slot after the
       * read (the next iteration would then see an untested value). This is
       * one inductive edge fact, never evidence for the first entry. */
      if (b->exit != AIR_JNZ || b->target != head || (have && !p.truth))
        return false;
      for (unsigned i = t.read; i < b->end; i++)
        if (f->v[i].op == AIR_VSET && f->v[i].imm == slot) return false;
      p.truth = true;
      p.tested |= air_cfg_bit(head);
      have = true;
      continue;
    }
    AirCfgLoopEvidence e;
    if (!air_cfg_loop_walk_edge(f, pred, src, head, slot, p.type, &e)) return false;
    AirEdgeTest observed;
    if (e.by_test) {
      observed = e.test;
      if (e.arm == AIR_CFG_EDGE_NOT_TAKEN) observed.mask ^= 7;
      p.tested |= air_cfg_bit(src);
    } else {
      if (e.value >= f->nv || f->v[e.value].type != p.type) return false;
      observed = air_cfg_loop_value_test(f, e.value, p.type, p.query.imm);
      p.valued |= air_cfg_bit(src);
    }
    unsigned outcomes = air_edge_outcomes(&observed, &p.query);
    unsigned hits = outcomes & p.query.mask;
    if (!outcomes || (hits && hits != outcomes) ||
        (have && p.truth != (hits != 0)))
      return false;
    p.truth = hits != 0;
    have = true;
  }
  if (!have) return false;
  *out = p;
  return true;
}

/* Recompute topology, dominance, effects and every edge fact immediately
 * before the terminator edit. Only the header's conditional exit changes;
 * producers, slots, memory operations and all block-local value IDs are
 * preserved, so every live-out value on the surviving path is untouched. */
static inline bool air_cfg_commit_loop_test(AirFunction *f, AirAllocation *a,
                                            const AirCfgLoopTest *old) {
  AirCfgLoopTest now;
  if (!old || old->owner != f || !f || !a || !a->last || a->cap < f->nv ||
      !air_cfg_prove_loop_test(f, old->test.head, &now) ||
      old->test.head != now.test.head || old->test.result != now.test.result ||
      old->test.read != now.test.read || old->test.bound != now.test.bound ||
      old->test.taken != now.test.taken ||
      old->query.id != now.query.id || old->query.mask != now.query.mask ||
      old->query.family != now.query.family || old->query.imm != now.query.imm ||
      old->preheader != now.preheader || old->latch != now.latch ||
      old->tested != now.tested || old->valued != now.valued ||
      old->type != now.type || old->truth != now.truth)
    return false;
  AirBlock *b = &f->block[now.test.head];
  unsigned dst = now.truth ? now.test.taken : air_jnz_false(b, now.test.head);
  b->exit = (dst == now.test.head + 1) ? AIR_NEXT : AIR_JMP;
  b->target = (b->exit == AIR_NEXT) ? 0 : dst;
  b->result = 0;
  air_block_clear_jnz_false(b);
  air_liveness_block(f, a, b);
  return true;
}

#define AIR_REWRITE_CFG_LOOP_TEST 1
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_cfg_optin.h>
#else
#include "bootstrap/rewrite_cfg_optin.h"
#endif
#undef AIR_REWRITE_CFG_LOOP_TEST
