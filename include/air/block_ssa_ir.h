/* Canonical target-independent cross-block SSA mid-end IR (`AirSsa`).
 *
 * Represents an AirFunction in pruned SSA form with explicit block parameters
 * (phis), intrusive per-block doubly-linked instruction lists, explicit
 * 2-target AIR_JNZ terminators, on-demand CSR def-use rows, structural verifier
 * (`air_ssa_verify`), and parallel-move SSA destructor (`air_ssa_destroy`)
 * lowering back to valid block-local AirVar AIR for any backend.
 *
 * Header-only with static inline helpers so all targets and header-hygiene
 * builds (`-Wall -Wextra -Werror=unused-function`) compile cleanly. */
#pragma once

#include "block_flow.h"
#include "packed_relation.h"
#include "ssa_csr_rows.h"
#include "air_aa.h"
#include "block_loop_info.h"
#include "canonicalize.h"
#include "coproc.h"
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
  AIR_SSA_KIND_NONE = 0,
  AIR_SSA_KIND_INST = 1,
  AIR_SSA_KIND_PHI  = 2
} AirSsaKind;

typedef struct {
  AirBlockId pred;
  uint32_t edge;   /* AirFlow forward CSR edge index (or AIR_FLOW_NONE) */
  AirValueId val;  /* 1-based AirSsa value ID */
} AirSsaPhiArg;

typedef struct {
  uint8_t kind;          /* AirSsaKind */
  uint8_t dead;          /* 1 = removed / unlinked */
  uint8_t vec_bytes;     /* concrete AIR_SVEC width (16/32/64) or 0 */
  uint8_t flags;         /* scratch / pass flags */
  AirOp op;              /* opcode when kind == AIR_SSA_KIND_INST */
  AirType type;
  AirBlockId block;      /* owning block ID */
  AirValueId root;       /* union-find canonical ID (initially == self) */
  AirValueId a, b, c;    /* 1-based SSA operand IDs when kind == INST */
  int aux;               /* opcode aux (or original call index) */
  uint64_t imm;          /* immediate / opaque AirVar slot */
  int line;
  unsigned debug_location;
  AirSymbolKind symbol_kind;
  unsigned symbol_id;
  /* Intrusive doubly-linked list within owning block (phi list or inst list). */
  AirValueId prev, next;
  /* Phi payload (kind == AIR_SSA_KIND_PHI). */
  AirSlotId orig_slot;   /* original AirVar slot or AIR_FLOW_NONE */
  uint32_t arg_first, arg_count;
  /* Call payload (kind == AIR_SSA_KIND_INST && op == AIR_CALL). */
  uint32_t call_idx;     /* index into ssa->calls[] */
  /* Original 1-based AirFunction value index (0 if newly synthesized). */
  uint32_t orig_id;
} AirSsaVal;

typedef struct {
  AirExit exit;
  AirValueId result;       /* 1-based SSA ID when air_exit_has_value(exit), else 0 */
  AirBlockId target;       /* JMP target, JNZ yes-target, or index into ssa->switches */
  AirBlockId target_false; /* JNZ no-target (always explicit in AirSsa) */
  int line;
  AirValueId first_phi, last_phi;
  AirValueId first_inst, last_inst;
} AirSsaBlock;

typedef struct {
  AirCall desc;          /* arg_start indexes ssa->call_args[] */
  AirValueId vargc_ssa;  /* 1-based SSA ID when desc.has_vargc_val */
} AirSsaCall;

typedef struct {
  AirValueId val;        /* 1-based SSA ID */
  uint8_t is_f64;
  AirStackArg on_stack;
} AirSsaCallArg;

typedef struct {
  AirValueId user;       /* 1-based SSA ID, or 0 when block terminator uses def */
  AirBlockId block;      /* owning block of terminator when user == 0 */
} AirSsaUse;

typedef AirPlacementDfLink AirSsaDfLink;

typedef struct {
  const AirFunction *src;
  AirFlow flow;
  AirSsaBlock *blocks;
  uint32_t nb, bcap;
  AirSsaVal *vals;            /* 1-based: vals[1..nvals] */
  uint32_t nvals, vcap;
  AirSsaPhiArg *phi_args;
  uint32_t nphi_args, phi_arg_cap;
  AirSsaCall *calls;
  uint32_t ncalls, call_cap;
  AirSsaCallArg *call_args;
  uint32_t ncall_args, call_arg_cap;
  AirSwitch *switches;
  uint32_t nswitches, switch_cap;
  AirSwitchCase *switch_cases;
  uint32_t nswitch_cases, switch_case_cap;
  uint8_t *eligible;          /* orig_nvars entries: 1 if promoted, 0 if opaque */
  uint32_t orig_nvars;
  /* On-demand CSR def-use rows. */
  uint32_t *use_off;          /* nvals + 2 entries: uses[off[id]..off[id+1]) */
  AirSsaUse *uses;
  uint32_t nuses, use_cap, use_off_cap;
  uint8_t uses_valid;
  uint8_t pruned_clean;
  uint8_t borrowed_flow;
  /* Stats & budget. */
  uint32_t nphis;
  uint32_t promoted_slots;
  uint32_t nsplits;           /* critical-edge split blocks created during destroy */
  unsigned budget;
} AirSsa;

/* Optional companion to the lowered AirFunction, never a second IR.
 * owned is empty when the final index still belongs to the original caller.
 * opaque_orig[output slot] = 1-based original slot; synthetic homes follow
 * this prefix and do not have single-source provenance. */
typedef struct {
  AirFlow owned;
  AirFlowRemap cfg;
  uint32_t *opaque_orig;
  unsigned nopaque;
} AirSsaLowering;

static inline void air_ssa_lowering_free(AirSsaLowering *l) {
  if (!l) return;
  air_flow_free(&l->owned);
  air_flow_remap_free(&l->cfg);
  free(l->opaque_orig);
  *l = (AirSsaLowering){0};
}

/* ---------------------------------------------------------------------------
 * Memory Management & Core Helpers
 * ------------------------------------------------------------------------- */

static inline void air_ssa_free(AirSsa *ssa) {
  if (!ssa) return;
  if (ssa->borrowed_flow) {
    if (ssa->flow.queued) memset(ssa->flow.queued, 0, ssa->flow.n);
    if (ssa->flow.tail) memset(ssa->flow.tail, 0, (size_t)ssa->flow.n * sizeof *ssa->flow.tail);
    ssa->flow = (AirFlow){0};
  } else {
    air_flow_free(&ssa->flow);
  }
  free(ssa->blocks);
  free(ssa->vals);
  free(ssa->phi_args);
  free(ssa->calls);
  free(ssa->call_args);
  free(ssa->switches);
  free(ssa->switch_cases);
  free(ssa->eligible);
  free(ssa->use_off);
  free(ssa->uses);
  *ssa = (AirSsa){0};
}

static inline void air_ssa_destroy_free(AirFunction *f) {
  if (!f) return;
  free(f->v);
  free(f->block);
  free(f->vars);
  free(f->calls);
  free(f->call_args);
  free(f->call_effects);
  free(f->switches);
  free(f->switch_cases);
  free(f->block_lines);
  free(f->edge_arg_off);
  free(f->edge_args);
  f->v = NULL;
  f->block = NULL;
  f->vars = NULL;
  f->calls = NULL;
  f->call_args = NULL;
  f->switches = NULL;
  f->switch_cases = NULL;
  f->nv = f->vcap = 0;
  f->nb = f->bcap = 0;
  f->nvars = f->varcap = 0;
  f->ncalls = f->callcap = 0;
  f->ncall_args = f->call_argcap = 0;
  f->nswitches = f->switchcap = 0;
  f->nswitch_cases = f->switch_casecap = 0;
}

static inline void *air_ssa_grow(void *old, uint32_t *cap, uint32_t need,
                                 size_t stride, uint32_t limit) {
  if (need <= *cap) return old;
  if (need > limit) return NULL;
  uint32_t n = *cap ? *cap : 16u;
  while (n < need) {
    if (n > limit / 2u) { n = limit; break; }
    n *= 2u;
  }
  void *p = realloc(old, (size_t)n * stride);
  if (p) *cap = n;
  return p;
}

/* Follow union-find forwarding links (read-only). */
static inline AirValueId air_ssa_root_const(const AirSsa *ssa, AirValueId id) {
  if (!ssa || !id || id > ssa->nvals) return 0;
  unsigned guard = 0;
  while (id && id <= ssa->nvals && ssa->vals[id].root != id) {
    if (++guard > 1024u) return 0;
    id = ssa->vals[id].root;
  }
  return id;
}

/* Follow union-find forwarding links with path compression. */
static inline AirValueId air_ssa_root(AirSsa *ssa, AirValueId id) {
  if (!ssa || !id || id > ssa->nvals) return 0;
  AirSsaVal *vals = ssa->vals;
  const unsigned nvals = ssa->nvals;
  AirValueId r = id, next = vals[id].root;
  /* The ordinary case is a canonical value, including most already
   * resolved operands. Do not enter either path-compression loop. */
  if (next == id) return id;
  unsigned guard = 0;
  while (next != r) {
    if (++guard > 1024u || !next || next > nvals) return 0;
    r = next;
    next = vals[r].root;
  }
  while (id != r) {
    next = vals[id].root;
    if (next == r) break; /* already compressed */
    vals[id].root = r;
    id = next;
  }
  return r;
}

/* Root-specialized helpers for callers that just canonicalized operands. */
static inline int air_ssa_is_literal_root(const AirSsa *ssa, AirValueId id) {
  if (!id) return 0;
  const AirSsaVal *v = &ssa->vals[id];
  return v->kind == AIR_SSA_KIND_INST && v->op == AIR_IMM &&
         v->symbol_kind == AIR_SYMBOL_NONE && !v->aux && v->type != AIR_SVEC;
}

static inline int air_ssa_is_literal(const AirSsa *ssa, AirValueId id) {
  return air_ssa_is_literal_root(ssa, air_ssa_root_const(ssa, id));
}

static inline int air_ssa_is_const_i64_root(const AirSsa *ssa, AirValueId id,
                                            uint64_t *out) {
  if (!id) return 0;
  const AirSsaVal *v = &ssa->vals[id];
  if (v->kind != AIR_SSA_KIND_INST || v->op != AIR_IMM ||
      v->symbol_kind != AIR_SYMBOL_NONE || v->aux)
    return 0;
  if (air_int_width(v->type) != 64u && v->type != AIR_BOOL) return 0;
  if (out) *out = v->imm;
  return 1;
}

static inline int air_ssa_is_const_i64(const AirSsa *ssa, AirValueId id,
                                       uint64_t *out) {
  return air_ssa_is_const_i64_root(ssa, air_ssa_root_const(ssa, id), out);
}

static inline void air_ssa_unlink_inst(AirSsa *ssa, AirValueId id) {
  AirSsaVal *v = &ssa->vals[id];
  AirSsaBlock *bb = &ssa->blocks[v->block];
  if (v->prev) ssa->vals[v->prev].next = v->next;
  else if (bb->first_inst == id) bb->first_inst = v->next;
  if (v->next) ssa->vals[v->next].prev = v->prev;
  else if (bb->last_inst == id) bb->last_inst = v->prev;
  v->prev = v->next = 0;
}

static inline void air_ssa_append_inst(AirSsa *ssa, AirBlockId b, AirValueId id) {
  AirSsaVal *v = &ssa->vals[id];
  AirSsaBlock *bb = &ssa->blocks[b];
  v->block = b;
  v->prev = bb->last_inst;
  v->next = 0;
  if (bb->last_inst) ssa->vals[bb->last_inst].next = id;
  else bb->first_inst = id;
  bb->last_inst = id;
}

static inline void air_ssa_unlink_phi(AirSsa *ssa, AirValueId id) {
  AirSsaVal *v = &ssa->vals[id];
  AirSsaBlock *bb = &ssa->blocks[v->block];
  if (v->prev) ssa->vals[v->prev].next = v->next;
  else if (bb->first_phi == id) bb->first_phi = v->next;
  if (v->next) ssa->vals[v->next].prev = v->prev;
  else if (bb->last_phi == id) bb->last_phi = v->prev;
  v->prev = v->next = 0;
}

static inline void air_ssa_append_phi(AirSsa *ssa, AirBlockId b, AirValueId id) {
  AirSsaVal *v = &ssa->vals[id];
  AirSsaBlock *bb = &ssa->blocks[b];
  v->block = b;
  v->prev = bb->last_phi;
  v->next = 0;
  if (bb->last_phi) ssa->vals[bb->last_phi].next = id;
  else bb->first_phi = id;
  bb->last_phi = id;
}

static inline void air_ssa_move_inst(AirSsa *ssa, AirValueId id, AirBlockId dst) {
  air_ssa_unlink_inst(ssa, id);
  air_ssa_append_inst(ssa, dst, id);
}

static inline AirValueId air_ssa_new_val(AirSsa *ssa) {
  AirValueId id = ssa->nvals + 1u;
  void *p = air_ssa_grow(ssa->vals, &ssa->vcap, id + 1u, sizeof *ssa->vals,
                         2u * AIR_MAX_VALUES);
  if (!p) return 0;
  ssa->vals = (AirSsaVal *)p;
  ssa->nvals = id;
  ssa->vals[id] = (AirSsaVal){.root = id};
  return id;
}

static inline AirValueId air_ssa_add_inst(AirSsa *ssa, AirBlockId b,
                                          AirSsaVal tmpl) {
  AirValueId id = air_ssa_new_val(ssa);
  if (!id) return 0;
  tmpl.kind = AIR_SSA_KIND_INST;
  tmpl.dead = 0;
  tmpl.root = id;
  tmpl.prev = tmpl.next = 0;
  ssa->vals[id] = tmpl;
  air_ssa_append_inst(ssa, b, id);
  ssa->uses_valid = 0;
  ssa->pruned_clean = 0;
  return id;
}

static inline AirBlockId air_ssa_add_block(AirSsa *ssa, AirExit exit,
                                           AirBlockId target,
                                           AirBlockId target_false, int line) {
  uint32_t nb = ssa->nb + 1u;
  void *p = air_ssa_grow(ssa->blocks, &ssa->bcap, nb, sizeof *ssa->blocks,
                         AIR_MAX_BLOCKS);
  if (!p) return AIR_FLOW_NONE;
  ssa->blocks = (AirSsaBlock *)p;
  AirBlockId b = ssa->nb++;
  ssa->blocks[b] = (AirSsaBlock){
      .exit = exit,
      .target = target,
      .target_false = target_false,
      .line = line,
  };
  return b;
}

/* Replace `id` with dominating `rep` of identical type & vector width. */
static inline void air_ssa_replace_with(AirSsa *ssa, AirValueId id,
                                        AirValueId rep) {
  id = air_ssa_root(ssa, id);
  rep = air_ssa_root(ssa, rep);
  if (!id || !rep || id == rep) return;
  AirSsaVal *v = &ssa->vals[id];
  if (v->kind == AIR_SSA_KIND_INST) air_ssa_unlink_inst(ssa, id);
  else if (v->kind == AIR_SSA_KIND_PHI) air_ssa_unlink_phi(ssa, id);
  v->root = rep;
  v->dead = 1;
  ssa->uses_valid = 0;
  ssa->pruned_clean = 0;
}

/* ---------------------------------------------------------------------------
 * Rebuild AirFlow Directly from AirSsa Blocks (after CFG edits)
 * ------------------------------------------------------------------------- */

static inline int air_ssa_rebuild_flow(AirSsa *ssa) {
  if (!ssa || !ssa->nb || ssa->nb > AIR_MAX_BLOCKS) return 0;
  if (ssa->borrowed_flow) {
    if (ssa->flow.queued) memset(ssa->flow.queued, 0, ssa->flow.n);
    if (ssa->flow.tail) memset(ssa->flow.tail, 0, (size_t)ssa->flow.n * sizeof *ssa->flow.tail);
    ssa->flow = (AirFlow){0};
    ssa->borrowed_flow = 0;
  } else {
    air_flow_free(&ssa->flow);
  }
  AirFlow *w = &ssa->flow;
  unsigned n = ssa->nb, edges = 0;
  w->n = n;
  w->off = (uint32_t *)calloc((size_t)4u * n + 2u + ((2u * n + 3u) / 4u),
                              sizeof *w->off);
  if (!w->off) return 0;
  w->roff = w->off + n + 1u;
  w->block = NULL;
  w->queue = w->roff + n + 1u;
  w->tail = w->queue + n;
  w->queued = (uint8_t *)(w->tail + n);
  w->reachable = w->queued + n;

  for (unsigned k = 0; k < n; k++) {
    const AirSsaBlock *b = &ssa->blocks[k];
    unsigned add = 0;
    switch (b->exit) {
    case AIR_RET:
    case AIR_TRAP:
      add = 0;
      break;
    case AIR_JMP:
    case AIR_NEXT:
      add = 1u;
      break;
    case AIR_JNZ:
      add = 2u;
      break;
    case AIR_SWITCH:
      if (b->target >= ssa->nswitches) { air_flow_free(w); return 0; }
      add = ssa->switches[b->target].count + 1u;
      break;
    default:
      air_flow_free(w);
      return 0;
    }
    if (add > AIR_FLOW_EDGE_LIMIT - edges) { air_flow_free(w); return 0; }
    w->off[k] = edges;
    edges += add;
  }
  w->off[n] = edges;
  w->to = (AirBlockId *)calloc(edges ? (size_t)2u * edges : 1u, sizeof *w->to);
  if (!w->to) { air_flow_free(w); return 0; }
  w->from = w->to + edges;

  for (unsigned k = 0; k < n; k++) {
    const AirSsaBlock *b = &ssa->blocks[k];
    unsigned o = w->off[k];
    switch (b->exit) {
    case AIR_RET:
    case AIR_TRAP:
      break;
    case AIR_NEXT:
      w->to[o] = k + 1u;
      break;
    case AIR_JMP:
      w->to[o] = b->target;
      break;
    case AIR_JNZ:
      /* Match block_flow.h edge ordinal convention: 0 = false, 1 = true. */
      w->to[o] = b->target_false;
      w->to[o + 1u] = b->target;
      break;
    case AIR_SWITCH: {
      const AirSwitch *sw = &ssa->switches[b->target];
      w->to[o] = sw->default_block;
      for (unsigned j = 0; j < sw->count; j++)
        w->to[o + 1u + j] = ssa->switch_cases[sw->start + j].block;
      break;
    }
    default:
      air_flow_free(w);
      return 0;
    }
    for (unsigned j = w->off[k]; j < w->off[k + 1u]; j++) {
      if (w->to[j] >= n) { air_flow_free(w); return 0; }
      w->roff[w->to[j] + 1u]++;
    }
  }
  for (unsigned k = 1u; k <= n; k++) w->roff[k] += w->roff[k - 1u];
  memcpy(w->tail, w->roff, (size_t)n * sizeof *w->tail);
  for (unsigned k = 0; k < n; k++)
    for (unsigned j = w->off[k]; j < w->off[k + 1u]; j++)
      w->from[w->tail[w->to[j]]++] = k;

  unsigned top = 0;
  w->queue[top++] = 0;
  w->reachable[0] = 1;
  while (top) {
    unsigned k = w->queue[--top];
    for (unsigned j = w->off[k]; j < w->off[k + 1u]; j++) {
      unsigned t = w->to[j];
      if (!w->reachable[t]) {
        w->reachable[t] = 1;
        w->queue[top++] = t;
      }
    }
  }
  if (!air_flow_index(w)) {
    air_flow_free(w);
    return 0;
  }
  return 1;
}

/* Rebuild a live phi after CFG edges have been removed or redirected.
 * Reverse CSR visits predecessors in forward-edge order. A redirect can
 * permute that order relative to the old phi slice, so consuming old inputs
 * in place must preserve the displaced, not-yet-consumed input. Parallel
 * edges from one predecessor carry the same SSA slot value, but each must
 * retain its distinct forward edge number for phi lowering.
 * On an incomplete or ambiguous remap, the caller must discard this SSA. */
static inline int air_ssa_remap_phi_inputs(AirSsa *ssa, AirSsaVal *pv,
                                           AirBlockId block) {
  const AirFlow *g = &ssa->flow;
  AirSsaPhiArg *args = ssa->phi_args + pv->arg_first;
  uint32_t w = 0, prev_pred = AIR_FLOW_NONE, next_edge = 0;
  for (unsigned j = g->roff[block]; j < g->roff[block + 1u]; j++) {
    AirBlockId pred = g->from[j];
    if (!g->reachable[pred]) continue;
    if (w >= pv->arg_count) return -1;
    uint32_t k = w;
    AirValueId value = 0;
    /* Even when SCCP removes a parallel edge, all old inputs from
     * that predecessor must agree. Do not select an arbitrary value. */
    for (uint32_t t = w; t < pv->arg_count; t++) {
      if (args[t].pred != pred) continue;
      AirValueId v = air_ssa_root(ssa, args[t].val);
      if (!v || (value && v != value)) return -1;
      if (!value) { value = v; k = t; }
    }
    if (!value) return -1;
    if (pred != prev_pred) next_edge = g->off[pred];
    while (next_edge < g->off[pred + 1u] && g->to[next_edge] != block)
      next_edge++;
    if (next_edge == g->off[pred + 1u]) return -1;
    args[k] = args[w];
    args[w++] = (AirSsaPhiArg){.pred = pred, .edge = next_edge++, .val = value};
    prev_pred = pred;
  }
  if (!w) return -1;
  pv->arg_count = w;
  return (int)w;
}

/* ---------------------------------------------------------------------------
 * On-Demand CSR Def-Use Rows
 * ------------------------------------------------------------------------- */

/* Walk root references once to count rows and canonicalize operands, then
 * once to fill the rows.  Prefix ends double as reverse-write cursors:
 * decrementing each cursor leaves its final row start.  Reverse filling
 * preserves the old prepend-chain iteration order, without a second graph. */
static inline int air_ssa_row_use(AirSsa *ssa, AirValueId *ref,
                                  AirValueId user, AirBlockId block, int fill) {
  if (!fill) *ref = air_ssa_root(ssa, *ref);
  AirValueId def = *ref;
  if (!def) return 1;
  if (fill) {
    uint32_t pos = --ssa->use_off[def];
    ssa->uses[pos] = (AirSsaUse){.user = user, .block = block};
  } else {
    if (ssa->nuses >= 8u * AIR_MAX_VALUES - 1u) return 0;
    ssa->use_off[def]++;
    ssa->nuses++;
  }
  return 1;
}

static inline int air_ssa_walk_uses(AirSsa *ssa, int fill) {
  for (unsigned b = 0; b < ssa->nb; b++) {
    if (!ssa->flow.reachable[b]) continue;
    AirSsaBlock *bb = &ssa->blocks[b];
    for (AirValueId p = bb->first_phi; p; p = ssa->vals[p].next) {
      AirSsaVal *pv = &ssa->vals[p];
      if (pv->dead) continue;
      for (uint32_t j = 0; j < pv->arg_count; j++) {
        AirSsaPhiArg *arg = &ssa->phi_args[pv->arg_first + j];
        if (!ssa->flow.reachable[arg->pred]) continue;
        if (!air_ssa_row_use(ssa, &(arg->val), p, b, fill)) return 0;
      }
    }
    for (AirValueId id = bb->first_inst; id; id = ssa->vals[id].next) {
      AirSsaVal *v = &ssa->vals[id];
      if (v->dead) continue;
      if (v->op == AIR_CALL) {
        AirSsaCall *c = &ssa->calls[v->call_idx];
        if (!c->desc.is_short) {
          if (!air_ssa_row_use(ssa, &(v->a), id, b, fill)) return 0;
        }
        for (unsigned j = 0; j < c->desc.nargs; j++) {
          AirValueId *av = &ssa->call_args[c->desc.arg_start + j].val;
          if (!air_ssa_row_use(ssa, &(*av), id, b, fill)) return 0;
        }
        if (c->desc.has_vargc_val) {
          if (!air_ssa_row_use(ssa, &(c->vargc_ssa), id, b, fill)) return 0;
        }
      } else {
        int ar = air_mode_arity(v->op, v->aux);
        if (ar >= 1) {
          if (!air_ssa_row_use(ssa, &(v->a), id, b, fill)) return 0;
        }
        if (ar >= 2) {
          if (!air_ssa_row_use(ssa, &(v->b), id, b, fill)) return 0;
        }
        if (ar == 3) {
          if (!air_ssa_row_use(ssa, &(v->c), id, b, fill)) return 0;
        }
      }
    }
    if (air_exit_has_value(bb->exit)) {
      if (!air_ssa_row_use(ssa, &(bb->result), 0, b, fill)) return 0;
    }
  }
  return 1;
}

static inline int air_ssa_rebuild_uses(AirSsa *ssa) {
  if (!ssa || !ssa->flow.idom) return 0;
  if (ssa->uses_valid && ssa->use_off) return 1;
  ssa->uses_valid = 0;
  unsigned count = ssa->nvals + 2u;
  if (count > ssa->use_off_cap) {
    uint32_t *off = (uint32_t *)realloc(ssa->use_off, (size_t)count * sizeof *off);
    if (!off) return 0;
    ssa->use_off = off;
    ssa->use_off_cap = count;
  }
  memset(ssa->use_off, 0, (size_t)count * sizeof *ssa->use_off);
  ssa->nuses = 0;
  if (!air_ssa_walk_uses(ssa, 0)) return 0;
  if (ssa->nuses > ssa->use_cap) {
    void *p = air_ssa_grow(ssa->uses, &ssa->use_cap, ssa->nuses, sizeof *ssa->uses,
                           8u * AIR_MAX_VALUES);
    if (!p) return 0;
    ssa->uses = (AirSsaUse *)p;
  }
  uint32_t sum = 0;
  for (AirValueId id = 1; id <= ssa->nvals; id++) {
    sum += ssa->use_off[id];
    ssa->use_off[id] = sum;
  }
  ssa->use_off[ssa->nvals + 1u] = sum;
  if (!air_ssa_walk_uses(ssa, 1)) return 0;
  ssa->uses_valid = 1;
  return 1;
}

static inline uint32_t air_ssa_use_count(const AirSsa *ssa, AirValueId id) {
  return ssa->use_off[id + 1u] - ssa->use_off[id];
}

/* ---------------------------------------------------------------------------
 * Dead Code & Dead Phi-Cycle Pruning
 * ------------------------------------------------------------------------- */

static inline int air_ssa_is_volatile(const AirSsaVal *v) {
  return air_is_scalar_memory(v->op) && (v->aux & AIR_MEM_VOLATILE) != 0;
}

static inline int air_ssa_inst_is_root(const AirSsa *ssa, const AirSsaVal *v) {
  if (v->op == AIR_VSET) return 1; /* only opaque VSETs remain linked */
  if (air_ssa_is_volatile(v)) return 1;
  if (air_mode_has_side_effect(v->op, v->aux)) {
    /* Pure div/rem by non-zero non-overflowing constant is non-trapping. */
    if (v->op == AIR_SDIV || v->op == AIR_UDIV ||
        v->op == AIR_SMOD || v->op == AIR_UMOD) {
      uint64_t div = 0;
      if (air_ssa_is_const_i64(ssa, v->b, &div)) {
        unsigned bits = air_int_width(v->type);
        uint64_t mask = air_width_mask(bits);
        uint64_t d = div & mask;
        int is_signed = (v->op == AIR_SDIV || v->op == AIR_SMOD);
        if (d != 0 && (!is_signed || d != mask)) return 0;
      }
    }
    return 1;
  }
  return 0;
}

static inline int air_ssa_prune_dead(AirSsa *ssa) {
  if (!ssa || !ssa->flow.idom) return 0;
  uint8_t *live = (uint8_t *)calloc((size_t)ssa->nvals + 1u, 1);
  AirValueId *stack = (AirValueId *)malloc(((size_t)ssa->nvals + 1u) * sizeof *stack);
  if (!live || !stack) {
    free(live);
    free(stack);
    return 0;
  }
  unsigned top = 0;

#define SSA_MARK_ROOT_LIVE(id_)                                                    \
  do {                                                                        \
    AirValueId r_ = (id_);                                 \
    if (r_ && !live[r_] && !ssa->vals[r_].dead) {                             \
      live[r_] = 1;                                                           \
      stack[top++] = r_;                                                      \
    }                                                                         \
  } while (0)

  for (unsigned b = 0; b < ssa->nb; b++) {
    if (!ssa->flow.reachable[b]) continue;
    AirSsaBlock *bb = &ssa->blocks[b];
    if (air_exit_has_value(bb->exit)) {
      bb->result = air_ssa_root(ssa, bb->result);
      SSA_MARK_ROOT_LIVE(bb->result);
    }
    for (AirValueId id = bb->first_inst; id; id = ssa->vals[id].next) {
      const AirSsaVal *v = &ssa->vals[id];
      if (!v->dead && air_ssa_inst_is_root(ssa, v))
        SSA_MARK_ROOT_LIVE(air_ssa_root(ssa, id));
    }
  }

  while (top) {
    AirValueId id = stack[--top];
    AirSsaVal *v = &ssa->vals[id];
    if (v->kind == AIR_SSA_KIND_PHI) {
      for (uint32_t j = 0; j < v->arg_count; j++) {
        AirSsaPhiArg *arg = &ssa->phi_args[v->arg_first + j];
        if (!ssa->flow.reachable[arg->pred]) continue;
        arg->val = air_ssa_root(ssa, arg->val);
        SSA_MARK_ROOT_LIVE(arg->val);
      }
      continue;
    }
    if (v->op == AIR_CALL) {
      AirSsaCall *c = &ssa->calls[v->call_idx];
      if (!c->desc.is_short) {
        v->a = air_ssa_root(ssa, v->a);
        SSA_MARK_ROOT_LIVE(v->a);
      }
      for (unsigned j = 0; j < c->desc.nargs; j++) {
        AirValueId *av = &ssa->call_args[c->desc.arg_start + j].val;
        *av = air_ssa_root(ssa, *av);
        SSA_MARK_ROOT_LIVE(*av);
      }
      if (c->desc.has_vargc_val) {
        c->vargc_ssa = air_ssa_root(ssa, c->vargc_ssa);
        SSA_MARK_ROOT_LIVE(c->vargc_ssa);
      }
    } else {
      int ar = air_mode_arity(v->op, v->aux);
      if (ar >= 1) { v->a = air_ssa_root(ssa, v->a); SSA_MARK_ROOT_LIVE(v->a); }
      if (ar >= 2) { v->b = air_ssa_root(ssa, v->b); SSA_MARK_ROOT_LIVE(v->b); }
      if (ar == 3) { v->c = air_ssa_root(ssa, v->c); SSA_MARK_ROOT_LIVE(v->c); }
    }
  }
#undef SSA_MARK_ROOT_LIVE

  unsigned nphis = 0;
  for (unsigned b = 0; b < ssa->nb; b++) {
    AirSsaBlock *bb = &ssa->blocks[b];
    if (!ssa->flow.reachable[b]) {
      for (AirValueId p = bb->first_phi; p;) {
        AirValueId nxt = ssa->vals[p].next;
        ssa->vals[p].dead = 1;
        ssa->vals[p].prev = ssa->vals[p].next = 0;
        p = nxt;
      }
      bb->first_phi = bb->last_phi = 0;
      for (AirValueId id = bb->first_inst; id;) {
        AirValueId nxt = ssa->vals[id].next;
        ssa->vals[id].dead = 1;
        ssa->vals[id].prev = ssa->vals[id].next = 0;
        id = nxt;
      }
      bb->first_inst = bb->last_inst = 0;
      continue;
    }
    for (AirValueId p = bb->first_phi; p;) {
      AirValueId nxt = ssa->vals[p].next;
      if (!live[p]) {
        air_ssa_unlink_phi(ssa, p);
        ssa->vals[p].dead = 1;
      } else {
        nphis++;
      }
      p = nxt;
    }
    for (AirValueId id = bb->first_inst; id;) {
      AirValueId nxt = ssa->vals[id].next;
      if (!live[id]) {
        air_ssa_unlink_inst(ssa, id);
        ssa->vals[id].dead = 1;
      }
      id = nxt;
    }
  }
  ssa->nphis = nphis;
  ssa->uses_valid = 0;
  ssa->pruned_clean = 1;
  free(live);
  free(stack);
  return 1;
}

/* ---------------------------------------------------------------------------
 * AirScevSsaView Adapter (for AirScev in block_loop_info.h)
 * ------------------------------------------------------------------------- */

static inline unsigned air_ssa_scev_root(const void *ctx, unsigned id) {
  return air_ssa_root_const((const AirSsa *)ctx, id);
}

static inline AirBlockId air_ssa_scev_block(const void *ctx, unsigned id) {
  const AirSsa *ssa = (const AirSsa *)ctx;
  id = air_ssa_root_const(ssa, id);
  return id ? ssa->vals[id].block : AIR_FLOW_NONE;
}

static inline unsigned air_ssa_scev_phi_inputs(const void *ctx, unsigned id,
                                               AirBlockId *preds,
                                               unsigned *vals, unsigned cap) {
  const AirSsa *ssa = (const AirSsa *)ctx;
  id = air_ssa_root_const(ssa, id);
  if (!id || ssa->vals[id].kind != AIR_SSA_KIND_PHI || ssa->vals[id].dead)
    return 0;
  const AirSsaVal *pv = &ssa->vals[id];
  unsigned count = 0;
  for (uint32_t j = 0; j < pv->arg_count; j++) {
    const AirSsaPhiArg *arg = &ssa->phi_args[pv->arg_first + j];
    if (!ssa->flow.reachable[arg->pred]) continue;
    if (count < cap) {
      preds[count] = arg->pred;
      vals[count] = air_ssa_root_const(ssa, arg->val);
    }
    count++;
  }
  return count;
}

static inline AirScevSsaView air_ssa_scev_view(const AirSsa *ssa) {
  return (AirScevSsaView){
      .max_id = ssa ? ssa->nvals : 0,
      .root_of = air_ssa_scev_root,
      .block_of = air_ssa_scev_block,
      .phi_inputs = air_ssa_scev_phi_inputs,
      .ctx = ssa,
  };
}

/* ---------------------------------------------------------------------------
 * SSA Builder: AirFunction -> Canonical AirSsa
 * ------------------------------------------------------------------------- */

static inline int air_ssa_can_build(const AirFunction *f) {
  /* x64_debug is a source-ID/PC line sink, not a variable-home map.
   * Surviving original instructions retain their IDs; synthesized phi moves,
   * reloads and LICM materializations have no source ID. Check that invariant
   * again before destruction. CFI, PGO, pins and other metadata remain vetoes. */
  if (!air_flow_safe_mode(f, 1) || f->nasms) return 0;
  for (unsigned b = 0; b < f->nb; b++)
    if (f->block[b].exit == AIR_JMPI) return 0;
  for (unsigned i = 0; i < f->nv; i++) {
    const AirValue *v = &f->v[i];
    if (v->op == AIR_LADDR || v->op == AIR_RAW_ASM ||
        air_mem_has_unknown_mode(v))
      return 0;
  }
  return 1;
}

static inline int air_ssa_build_frontiers(AirSsa *ssa, uint32_t *seen,
                                          uint32_t *front,
                                          AirSsaDfLink **links,
                                          uint32_t *used, uint32_t *cap) {
  const AirFlow *g = &ssa->flow;
  AirSsaDfLink *df = *links;
  for (unsigned b = 0; b < g->n; b++) {
    if (!g->reachable[b]) continue;
    unsigned rpreds = 0;
    for (unsigned j = g->roff[b]; j < g->roff[b + 1u]; j++)
      if (g->reachable[g->from[j]]) rpreds++;
    if (rpreds < 2u) continue;
    for (unsigned j = g->roff[b]; j < g->roff[b + 1u]; j++) {
      unsigned p = g->from[j];
      if (!g->reachable[p]) continue;
      for (unsigned a = p; a != g->idom[b] && seen[a] != b + 1u; a = g->idom[a]) {
        if (!air_flow_charge(&ssa->budget, 1u)) { *links = df; return 0; }
        seen[a] = b + 1u;
        void *np = air_ssa_grow(df, cap, *used + 2u, sizeof *df,
                                4u * AIR_FLOW_EDGE_LIMIT);
        if (!np) { *links = df; return 0; }
        df = (AirSsaDfLink *)np;
        df[++*used] = (AirSsaDfLink){.to = b, .next = front[a]};
        front[a] = *used;
      }
    }
  }
  *links = df;
  return 1;
}

static inline int air_ssa_create_phi(AirSsa *ssa, AirBlockId b, AirSlotId slot,
                                     AirType type, uint8_t vec_bytes,
                                     const uint32_t *edge_of_rev) {
  const AirFlow *g = &ssa->flow;
  unsigned n = 0;
  for (unsigned j = g->roff[b]; j < g->roff[b + 1u]; j++)
    if (g->reachable[g->from[j]]) n++;
  if (!air_flow_charge(&ssa->budget, n + 1u)) return 0;

  AirValueId id = air_ssa_new_val(ssa);
  if (!id) return 0;
  void *pa = air_ssa_grow(ssa->phi_args, &ssa->phi_arg_cap,
                          ssa->nphi_args + n, sizeof *ssa->phi_args,
                          4u * AIR_MAX_VALUES);
  if (!pa) return 0;
  ssa->phi_args = (AirSsaPhiArg *)pa;

  uint32_t first = ssa->nphi_args;
  for (unsigned j = g->roff[b]; j < g->roff[b + 1u]; j++) {
    if (!g->reachable[g->from[j]]) continue;
    ssa->phi_args[ssa->nphi_args++] = (AirSsaPhiArg){
        .pred = g->from[j],
        .edge = edge_of_rev[j],
        .val = 0,
    };
  }
  ssa->vals[id] = (AirSsaVal){
      .kind = AIR_SSA_KIND_PHI,
      .type = type,
      .vec_bytes = vec_bytes,
      .block = b,
      .root = id,
      .orig_slot = slot,
      .arg_first = first,
      .arg_count = n,
  };
  air_ssa_append_phi(ssa, b, id);
  ssa->nphis++;
  return 1;
}

/* A native canonical placement suspension owns the existing build scratch,
 * not another graph or IR. The caller keeps f and borrowed_flow immutable
 * until finish/abort. This address is the exact cohort result lease. */
typedef struct {
  const AirFunction *f;
  AirFlow *borrowed_flow;
  AirSsa *ssa;
  uint32_t *edge_of_rev,*buf;
  AirSsaDfLink *df;
  unsigned df_used;
  int any_eligible,placed_by_provider;
  AirCsrRequestFlags csr_flags;
} AirSsaBuildPending;

static inline void air_ssa_build_abort(AirSsaBuildPending *p) {
  free(p->df);free(p->edge_of_rev);free(p->buf);
  if(p->ssa)air_ssa_free(p->ssa);
  *p=(AirSsaBuildPending){0};
}

static inline int air_ssa_build_prepare_flags(const AirFunction *f,
                                        AirFlow *borrowed_flow,
                                        AirSsa *ssa,AirSsaBuildPending *pending,
                                        AirCsrRequestFlags csr_flags) {
  *pending=(AirSsaBuildPending){0};
  if (!ssa) return 0;
  *ssa = (AirSsa){0};
  if (!air_ssa_can_build(f)) return 0;

  if (borrowed_flow && borrowed_flow->idom && borrowed_flow->n == f->nb &&
      borrowed_flow->block != NULL) {
    ssa->flow = *borrowed_flow;
    ssa->borrowed_flow = 1;
  } else if (!air_flow_build(f, &ssa->flow, NULL, 0) || !air_flow_index(&ssa->flow)) {
    air_ssa_free(ssa);
    return 0;
  }
  AirFlow *g = &ssa->flow;
  /* Entry block 0 must have no reachable incoming edges (preserves AIR_ARG
   * entry invariants and dominates all reachable blocks strictly). */
  for (unsigned j = g->roff[0]; j < g->roff[1]; j++) {
    if (g->reachable[g->from[j]]) {
      air_ssa_free(ssa);
      return 0;
    }
  }

  unsigned n = f->nb, m = f->nv, s = f->nvars, e = g->off[n];
  ssa->src = f;
  ssa->orig_nvars = s;
  ssa->budget = 32u * (m + n + e + 16u);

  /* Allocate blocks, initial values (1..m), calls, switches, eligibility. */
  ssa->blocks = (AirSsaBlock *)calloc(n, sizeof *ssa->blocks);
  ssa->bcap = ssa->nb = n;
  ssa->vcap = m + 32u;
  ssa->vals = (AirSsaVal *)calloc(ssa->vcap, sizeof *ssa->vals);
  ssa->nvals = m;
  if (s) ssa->eligible = (uint8_t *)malloc(s);
  if (f->ncalls) {
    ssa->calls = (AirSsaCall *)calloc(f->ncalls, sizeof *ssa->calls);
    ssa->call_cap = ssa->ncalls = f->ncalls;
  }
  if (f->ncall_args) {
    ssa->call_args = (AirSsaCallArg *)calloc(f->ncall_args, sizeof *ssa->call_args);
    ssa->call_arg_cap = ssa->ncall_args = f->ncall_args;
  }
  if (f->nswitches) {
    ssa->switches = (AirSwitch *)malloc((size_t)f->nswitches * sizeof *ssa->switches);
    ssa->switch_cap = ssa->nswitches = f->nswitches;
  }
  if (f->nswitch_cases) {
    ssa->switch_cases = (AirSwitchCase *)malloc((size_t)f->nswitch_cases * sizeof *ssa->switch_cases);
    ssa->switch_case_cap = ssa->nswitch_cases = f->nswitch_cases;
  }
  if (!ssa->blocks || !ssa->vals || (s && !ssa->eligible) ||
      (f->ncalls && !ssa->calls) || (f->ncall_args && !ssa->call_args) ||
      (f->nswitches && !ssa->switches) || (f->nswitch_cases && !ssa->switch_cases)) {
    air_ssa_free(ssa);
    return 0;
  }
  if (f->nswitches)
    memcpy(ssa->switches, f->switches, (size_t)f->nswitches * sizeof *ssa->switches);
  if (f->nswitch_cases)
    memcpy(ssa->switch_cases, f->switch_cases, (size_t)f->nswitch_cases * sizeof *ssa->switch_cases);

  /* Populate blocks and initial instructions (still using original 1-based IDs). */
  for (unsigned b = 0; b < n; b++) {
    const AirBlock *fb = &f->block[b];
    AirSsaBlock *sb = &ssa->blocks[b];
    sb->exit = fb->exit;
    sb->result = air_exit_has_value(fb->exit) ? (fb->result + 1u) : 0;
    sb->target = fb->target;
    sb->target_false = (fb->exit == AIR_JNZ) ? air_jnz_false(fb, b) : 0;
    sb->line = air_block_line(f, b);
    if (!g->reachable[b] || fb->start == fb->end) continue;
    /* Range ownership was checked by air_flow_build. Original IDs are
     * contiguous here, and all slots are fresh from calloc: set the links
     * directly without copying an entire temporary or appending individually. */
    sb->first_inst = fb->start + 1u;
    sb->last_inst = fb->end;
    for (unsigned i = fb->start; i < fb->end; i++) {
      const AirValue *fv = &f->v[i];
      AirValueId id = i + 1u;
      AirSsaVal *sv = &ssa->vals[id];
      int ar = air_mode_arity(fv->op, fv->aux);
      sv->kind = AIR_SSA_KIND_INST;
      sv->vec_bytes = fv->vec_bytes;
      sv->flags = fv->flags;
      sv->op = fv->op;
      sv->type = fv->type;
      sv->block = b;
      sv->root = sv->orig_id = id;
      if (ar >= 1 || (fv->op == AIR_CALL && !f->calls[fv->aux].is_short))
        sv->a = fv->a + 1u;
      if (ar >= 2) sv->b = fv->b + 1u;
      if (ar == 3) sv->c = fv->c + 1u;
      sv->aux = fv->aux;
      sv->imm = fv->imm;
      sv->line = fv->line;
      sv->debug_location = fv->debug_location;
      sv->symbol_kind = fv->symbol_kind;
      sv->symbol_id = fv->symbol_id;
      if (fv->op == AIR_CALL) sv->call_idx = (uint32_t)fv->aux;
      sv->prev = id - 1u;
      sv->next = id + 1u;
    }
    ssa->vals[sb->first_inst].prev = 0;
    ssa->vals[sb->last_inst].next = 0;
  }
  for (unsigned j = 0; j < f->ncalls; j++) {
    ssa->calls[j].desc = f->calls[j];
    /* Use the same effect authority as block AA. Legacy producer bits are
     * accepted by the queries, as are explicit per-call effect records. */
    ssa->calls[j].desc.mem_read_only = air_aa_call_is_readonly(f, j);
    ssa->calls[j].desc.frame_read_only = air_aa_call_is_frame_readonly(f, j);
    ssa->calls[j].vargc_ssa = f->calls[j].has_vargc_val ? (f->calls[j].vargc_val + 1u) : 0;
  }
  for (unsigned j = 0; j < f->ncall_args; j++) {
    ssa->call_args[j] = (AirSsaCallArg){
        .val = f->call_args[j].val + 1u,
        .is_f64 = f->call_args[j].is_f64,
        .on_stack = f->call_args[j].on_stack,
    };
  }

  /* Map reverse CSR indices to forward CSR edge indices. */
  uint32_t *edge_of_rev = (uint32_t *)calloc(e ? e : 1u, sizeof *edge_of_rev);
  uint32_t *buf = (uint32_t *)calloc((size_t)6u * n + m + s + 1u, sizeof *buf);
  AirSsaDfLink *df = NULL;
  uint32_t df_used = 0, df_cap = 0;
  if (!edge_of_rev || !buf) {
    free(edge_of_rev);
    free(buf);
    air_ssa_free(ssa);
    return 0;
  }
  memcpy(g->tail, g->roff, (size_t)n * sizeof *g->tail);
  for (unsigned j = 0; j < e; j++)
    edge_of_rev[g->tail[g->to[j]]++] = j;

  uint32_t *seen = buf, *front = seen + n, *def = front + n,
           *live = def + n, *placed = live + n, *work = placed + n,
           *link = work + n, *access = link + m;

  /* 1. Determine eligible AirVars and collect per-slot access chains. */
  for (unsigned a = 0; a < s; a++) {
    AirType vt = f->vars[a].type;
    int ok_type = (air_int_width(vt) == 64u || air_int_width(vt) == 32u ||
                   vt == AIR_F64 || vt == AIR_F32 || vt == AIR_BOOL ||
                   (vt == AIR_SVEC &&
                    (f->vars[a].vec_bytes == 16u || f->vars[a].vec_bytes == 32u ||
                     f->vars[a].vec_bytes == 64u)));
    ssa->eligible[a] = (uint8_t)ok_type;
  }
  for (unsigned i = m; i--;) {
    if (!g->reachable[g->block[i]]) continue;
    const AirValue *v = &f->v[i];
    if (v->op != AIR_VGET && v->op != AIR_VSET) continue;
    unsigned a = (unsigned)v->imm;
    if (v->aux || v->symbol_kind || v->type != f->vars[a].type ||
        (v->type == AIR_SVEC && air_val_vec_bytes(v) != air_var_vec_bytes(&f->vars[a])) ||
        (v->op == AIR_VSET &&
         (f->v[v->a].type != v->type ||
          (v->type == AIR_SVEC &&
           air_val_vec_bytes(&f->v[v->a]) != air_var_vec_bytes(&f->vars[a]))))) {
      ssa->eligible[a] = 0;
    }
    link[i] = access[a];
    access[a] = i + 1u;
  }

  /* 2. Fused 4-stage Coprocessor Global SSA (`precomputed_ssa` from mega-batch
   *    compilation OR single-launch `cop->batch_ssa_phi_solve`): solves
   *    `idom -> Dom -> DF_T -> LiveIn -> EntryPrune -> IDF+ Pruned Phi` on the
   *    coprocessor BEFORE running `air_ssa_build_frontiers` on the CPU! */
  int any_eligible = 0;
  for (unsigned a = 0; a < s; a++)
    if (ssa->eligible[a] && access[a]) { any_eligible = 1; break; }

  int nnpa_ssa_done = 0;
  if (any_eligible && n >= 2u && n <= 256u && s >= 2u && s <= 256u) {
    const uint64_t (*ssa_sol)[4] = NULL;
    if (f->precomputed_ssa && f->precomputed_ssa_nb == n &&
        f->precomputed_ssa_nv == s) {
      ssa_sol = (const uint64_t (*)[4])f->precomputed_ssa;
    } else {
      const AirCoprocOps *cop = air_get_coproc_ops();
      if (cop && cop->batch_ssa_phi_solve) {
        uint16_t idom_u16[256];
        for (unsigned b = 0; b < n; b++)
          idom_u16[b] = (b == 0u) ? 0u : (g->reachable[b] ? (uint16_t)g->idom[b] : 0xffffu);
        const uint16_t *idom_ptr = idom_u16;
        uint64_t (*out_ptr)[4] = NULL;
        if (cop->batch_ssa_phi_solve(1u, &out_ptr, &f, &idom_ptr, &s))
          ssa_sol = (const uint64_t (*)[4])out_ptr;
      }
    }
    if (ssa_sol) {
      uint64_t elig_mask[4] = {0, 0, 0, 0};
      for (unsigned a = 0; a < s; a++) {
        if (!ssa->eligible[a] || !access[a]) continue;
        unsigned aw = a >> 6;
        uint64_t abit = UINT64_C(1) << (a & 63u);
        if (ssa_sol[0][aw] & abit) {
          ssa->eligible[a] = 0;
        } else {
          elig_mask[aw] |= abit;
          ssa->promoted_slots++;
        }
      }
      if (ssa->promoted_slots > 0) {
        unsigned nw = (s + 63u) >> 6;
        for (unsigned t = 0; t < n; t++) {
          if (!g->reachable[t]) continue;
          for (unsigned cw = 0; cw < nw; cw++) {
            uint64_t mask = ssa_sol[1u + t][cw] & elig_mask[cw];
            while (mask) {
              unsigned bit = (unsigned)__builtin_ctzll(mask);
              mask &= mask - 1u;
              unsigned a = cw * 64u + bit;
              if (!air_ssa_create_phi(ssa, t, a, f->vars[a].type,
                                      f->vars[a].vec_bytes, edge_of_rev)) {
                free(df);
                free(edge_of_rev);
                free(buf);
                air_ssa_free(ssa);
                return 0;
              }
            }
          }
        }
      }
      nnpa_ssa_done = 1;
    }
  }

  if (!nnpa_ssa_done && any_eligible &&
      !air_ssa_build_frontiers(ssa, seen, front, &df, &df_used, &df_cap)) {
    free(df);
    free(edge_of_rev);
    free(buf);
    air_ssa_free(ssa);
    return 0;
  }
#if defined(__s390x__) && defined(__linux__)
  if (any_eligible) {
    AirNnpaSsaCtx nctx;
    if (air_s390x_nnpa_ssa_begin(&nctx, n, s)) {
      unsigned pages_n = (n + 31u) >> 5;
      for (unsigned b = 0; b < n; b++) {
        if (!g->reachable[b]) continue;
        for (unsigned ed = g->off[b]; ed < g->off[b + 1u]; ed++) {
          unsigned succ = g->to[ed];
          if (g->reachable[succ])
            air_nnpa_set_stick_elem(nctx.sA, pages_n, b, succ);
        }
      }
      int any_gen = 0, any_def = 0;
      for (unsigned a = 0; a < s; a++) {
        if (!ssa->eligible[a] || !access[a]) continue;
        unsigned stamp = a + 1u;
        size_t col_base = (size_t)(a >> 6) * pages_n * 2048u + (a & 63u);
        for (unsigned k = access[a]; k; k = link[k - 1u]) {
          unsigned b = g->block[k - 1u];
          if (def[b] == stamp) continue;
          size_t idx = col_base + (size_t)(b >> 5) * 2048u + (size_t)(b & 31u) * 64u;
          if (f->v[k - 1u].op == AIR_VSET) {
            def[b] = stamp;
            nctx.sDEF[idx] = 0x3E00u;
            nctx.sT[idx] = 0u;
            any_def = 1;
          } else if (live[b] != stamp) {
            live[b] = stamp;
            nctx.sG[idx] = 0x3E00u;
            any_gen = 1;
          }
        }
      }
      uint16_t *sIN = NULL;
      if (air_s390x_nnpa_ssa_liveness(&nctx, n, s, any_gen, &sIN)) {
        /* Read row 0 of AIU-resident sIN directly to prune entry_exposed slots! */
        for (unsigned a = 0; a < s; a++) {
          if (!ssa->eligible[a] || !access[a]) continue;
          size_t idx0 = (size_t)(a >> 6) * pages_n * 2048u + (a & 63u);
          if (sIN[idx0] != 0u) {
            ssa->eligible[a] = 0;
            size_t col_base = idx0;
            for (unsigned k = access[a]; k; k = link[k - 1u]) {
              unsigned b = g->block[k - 1u];
              nctx.sDEF[col_base + (size_t)(b >> 5) * 2048u + (size_t)(b & 31u) * 64u] = 0u;
            }
          } else {
            ssa->promoted_slots++;
          }
        }
        if (ssa->promoted_slots == 0 || !any_def || !df_used) {
          nnpa_ssa_done = 1;
        } else {
          /* Reuse sA (buf[0]) in place for Dominance Frontier matrix sF! */
          air_nnpa_zero_active(nctx.sA, n, n);
          for (unsigned b = 0; b < n; b++) {
            for (unsigned j = front[b]; j; j = df[j].next)
              air_nnpa_set_stick_elem(nctx.sA, pages_n, b, df[j].to);
          }
          uint16_t *sPHI = NULL, *sROW_ANY = NULL;
          if (air_s390x_nnpa_ssa_df_plus(&nctx, n, s, sIN, &sPHI, &sROW_ANY)) {
            unsigned nw = (s + 63u) >> 6;
            for (unsigned t = 0; t < n; t++) {
              if (sROW_ANY && sROW_ANY[(t >> 5) * 2048u + (t & 31u) * 64u] == 0u)
                continue;
              for (unsigned cw = 0; cw < nw; cw++) {
                const uint16_t *src = sPHI + (cw * pages_n + (t >> 5)) * 2048u + (t & 31u) * 64u;
                unsigned lim = cw * 64u + 64u <= s ? 64u : (s > cw * 64u ? s - cw * 64u : 0u);
                uint64_t mask = air_nnpa_unpack_64_row(src, lim);
                while (mask) {
                  unsigned bit = (unsigned)__builtin_ctzll(mask);
                  mask &= mask - 1u;
                  unsigned a = cw * 64u + bit;
                  if (!air_ssa_create_phi(ssa, t, a, f->vars[a].type,
                                          f->vars[a].vec_bytes, edge_of_rev)) {
                    free(df);
                    free(edge_of_rev);
                    free(buf);
                    air_ssa_free(ssa);
                    return 0;
                  }
                }
              }
            }
            nnpa_ssa_done = 1;
          } else {
            /* Reset promoted_slots & def/live stamps for clean CPU fallback. */
            ssa->promoted_slots = 0;
            memset(def, 0, (size_t)n * sizeof *def);
            memset(live, 0, (size_t)n * sizeof *live);
          }
        }
      } else {
        memset(def, 0, (size_t)n * sizeof *def);
        memset(live, 0, (size_t)n * sizeof *live);
      }
    }
  }
#endif
  *pending=(AirSsaBuildPending){f,borrowed_flow,ssa,edge_of_rev,buf,df,df_used,
                               any_eligible,nnpa_ssa_done,csr_flags};
  return 1;
}

static inline int air_ssa_build_prepare(const AirFunction *f,AirFlow *borrowed_flow,
                                        AirSsa *ssa,AirSsaBuildPending *pending) {
  return air_ssa_build_prepare_flags(f,borrowed_flow,ssa,pending,air_csr_request_flags());
}

static inline unsigned air_ssa_pending_active(const AirSsaBuildPending *p) {
  const AirFunction *f=p->f;
  if(!f||p->placed_by_provider||!p->any_eligible||!p->df_used||
     f->nb<16u||f->nb>1024u||f->nvars<16u||f->nvars>256u||!f->is_aot)
    return 0;
  const uint32_t *access=p->buf+6u*f->nb+f->nv;
  unsigned active=0;
  for(unsigned a=0;a<f->nvars;++a)active+=p->ssa->eligible[a]&&access[a];
  return active>=16u?active:0;
}

/* Materialize the exact current-generation result in the existing ordering,
 * regardless of single- or multi-function row solution. */
static inline int air_ssa_materialize_csr(AirSsa *ssa,const AirCsrPlacementRows *rows,
                                          const uint32_t *access,const uint32_t *edge_of_rev) {
  const AirFunction *f=ssa->src;unsigned s=f->nvars,n=f->nb;
  ssa->budget=rows->budget;
  for(unsigned a=0;a<s;++a)if(ssa->eligible[a]&&access[a]){
    if(rows->rejected[a>>6]&(UINT64_C(1)<<(a&63u)))ssa->eligible[a]=0;
    else ++ssa->promoted_slots;
  }
  for(unsigned t=0;t<n;++t)for(unsigned w=0;w<rows->nw;++w){
    uint64_t mask=rows->phi[(size_t)t*rows->nw+w];
    while(mask){
      unsigned bit=(unsigned)__builtin_ctzll(mask),a=w*64u+bit;mask&=mask-1u;
      if(!air_ssa_create_phi(ssa,t,a,f->vars[a].type,f->vars[a].vec_bytes,edge_of_rev))
        return 0;
    }
  }
  return 1;
}

static inline int air_ssa_build_finish(AirSsaBuildPending *pending,
                                      const AirCsrPlacementRows *cohort) {
  const AirFunction *f=pending->f;
  AirFlow *borrowed_flow=pending->borrowed_flow;
  AirSsa *ssa=pending->ssa;
  AirFlow *g=&ssa->flow;
  unsigned n=f->nb,m=f->nv,s=f->nvars,e=g->off[n];
  uint32_t *edge_of_rev=pending->edge_of_rev,*buf=pending->buf;
  AirSsaDfLink *df=pending->df;
  unsigned df_used=pending->df_used;
  int any_eligible=pending->any_eligible,nnpa_ssa_done=pending->placed_by_provider;
  AirCsrRequestFlags csr_flags=pending->csr_flags;
  uint32_t *seen=buf,*front=seen+n,*def=front+n,*live=def+n,*placed=live+n,
           *work=placed+n,*link=work+n,*access=link+m;
  /* A lease is exact owner identity, not merely equal graph dimensions.
   * Invalidate the handle on consumption; only the cohort owns its slab. */
  int valid_cohort=cohort&&cohort->lease==pending&&cohort->f==f&&cohort->g==g&&
                   cohort->front==front&&cohort->df==df;
  *pending=(AirSsaBuildPending){0};
  AIR_CSR_PHASE_BEGIN(csr_phase,n,s,ssa->budget,csr_flags);
  if(valid_cohort&&!nnpa_ssa_done&&!cohort->failed){
    AIR_CSR_PHASE_PACKED(csr_phase);
    if(!air_ssa_materialize_csr(ssa,cohort,access,edge_of_rev)){
      free(df);free(edge_of_rev);free(buf);air_ssa_free(ssa);return 0;
    }
    nnpa_ssa_done=1;
  }
  if (!valid_cohort && !nnpa_ssa_done && any_eligible && df_used && n>=16u && n<=1024u && s>=16u && s<=256u &&
      f->is_aot && (csr_flags&AIR_CSR_CANONICAL)) {
    unsigned active=0;
    for(unsigned a=0;a<s;++a)active+=ssa->eligible[a]&&access[a];
    AIR_CSR_PHASE_ACTIVE(csr_phase,active);
    if(active>=16u){
      AirCsrPlacementRows rows={0};
      if(air_csr_rows_open(&rows,f,g,front,df,ssa->budget)){
        for(unsigned a=0;a<s;++a)if(ssa->eligible[a]&&access[a])
          air_csr_rows_add_slot(&rows,a,access[a],link);
        if(air_csr_rows_solve(&rows,1)){
          if((csr_flags&AIR_CSR_TRACE))
            fprintf(stderr,"CSR_ROWS canonical blocks=%u slots=%u active=%u words=%zu charge=%u\n",
                    n,s,active,rows.words,(ssa->budget-rows.budget));
          AIR_CSR_PHASE_PACKED(csr_phase);
          nnpa_ssa_done=1;
          if(!air_ssa_materialize_csr(ssa,&rows,access,edge_of_rev)){
            air_csr_rows_close(&rows);free(df);free(edge_of_rev);free(buf);air_ssa_free(ssa);return 0;
          }
        }
        air_csr_rows_close(&rows);
      }
    }
  }
  if (!nnpa_ssa_done && any_eligible && s >= 2u && s <= 1024u && n >= 2u && n <= 1024u) {
    const AirCoprocOps *cop = air_get_coproc_ops();
    if (cop && cop->csr_fixpoint) {
      unsigned nw = (s + 63u) >> 6;
      size_t bw = (size_t)n * nw;
      uint64_t *cbuf = (uint64_t *)calloc(5u * bw, sizeof *cbuf);
      if (cbuf) {
        uint64_t *c_gen = cbuf, *c_def = cbuf + bw, *c_in = cbuf + 2u * bw,
                 *c_out = cbuf + 3u * bw, *c_nkin = cbuf + 4u * bw;
        int any_def = 0;
        for (unsigned a = 0; a < s; a++) {
          if (!ssa->eligible[a] || !access[a]) continue;
          unsigned stamp = a + 1u, aw = a >> 6;
          uint64_t abit = UINT64_C(1) << (a & 63u);
          for (unsigned k = access[a]; k; k = link[k - 1u]) {
            unsigned b = g->block[k - 1u];
            if (!g->reachable[b] || def[b] == stamp) continue;
            if (f->v[k - 1u].op == AIR_VSET) {
              def[b] = stamp;
              c_def[(size_t)b * nw + aw] |= abit;
              any_def = 1;
            } else if (live[b] != stamp) {
              live[b] = stamp;
              c_gen[(size_t)b * nw + aw] |= abit;
            }
          }
        }
        int conv1 = 0;
        if (cop->csr_fixpoint(n, nw, n + 4u, g->off, g->to, c_gen, c_def,
                              c_in, c_out, &conv1) && conv1) {
          for (unsigned a = 0; a < s; a++) {
            if (!ssa->eligible[a] || !access[a]) continue;
            unsigned aw = a >> 6;
            uint64_t abit = UINT64_C(1) << (a & 63u);
            if (c_in[aw] & abit) {
              ssa->eligible[a] = 0;
              for (unsigned b = 0; b < n; b++)
                c_def[(size_t)b * nw + aw] &= ~abit;
            } else {
              ssa->promoted_slots++;
            }
          }
          if (ssa->promoted_slots == 0 || !any_def || !df_used) {
            nnpa_ssa_done = 1;
          } else {
            /* Build reverse DF CSR (t -> b for t in DF(b)) and solve DF+ via csr_fixpoint! */
            uint32_t *r_off = (uint32_t *)calloc((size_t)n + 1u + df_used, sizeof *r_off);
            if (r_off) {
              uint32_t *r_to = r_off + n + 1u;
              for (unsigned b = 0; b < n; b++)
                for (unsigned j = front[b]; j; j = df[j].next)
                  r_off[df[j].to + 1u]++;
              for (unsigned t = 1u; t <= n; t++) r_off[t] += r_off[t - 1u];
              memcpy(seen, r_off, (size_t)n * sizeof *seen);
              for (unsigned b = 0; b < n; b++)
                for (unsigned j = front[b]; j; j = df[j].next)
                  r_to[seen[df[j].to]++] = b;
              for (size_t idx = 0; idx < bw; idx++) c_nkin[idx] = ~c_in[idx];
              memset(c_out, 0, bw * sizeof *c_out);
              memcpy(c_gen, c_def, bw * sizeof *c_gen); /* W_0 = DEF */
              int conv2 = 0, ok_phi = 1;
              if (cop->csr_fixpoint(n, nw, n + 4u, r_off, r_to, c_def, c_nkin,
                                    c_gen, c_out, &conv2) && conv2) {
                for (unsigned t = 0; t < n && ok_phi; t++) {
                  for (unsigned cw = 0; cw < nw; cw++) {
                    uint64_t mask = c_out[(size_t)t * nw + cw] & c_in[(size_t)t * nw + cw];
                    while (mask) {
                      unsigned bit = (unsigned)__builtin_ctzll(mask);
                      mask &= mask - 1u;
                      unsigned a = cw * 64u + bit;
                      if (a < s && !air_ssa_create_phi(ssa, t, a, f->vars[a].type,
                                                       f->vars[a].vec_bytes, edge_of_rev)) {
                        ok_phi = 0;
                        break;
                      }
                    }
                  }
                }
                if (!ok_phi) {
                  free(r_off); free(cbuf); free(df); free(edge_of_rev); free(buf);
                  air_ssa_free(ssa);
                  return 0;
                }
                nnpa_ssa_done = 1;
              } else {
                ssa->promoted_slots = 0;
                memset(def, 0, (size_t)n * sizeof *def);
                memset(live, 0, (size_t)n * sizeof *live);
              }
              free(r_off);
            } else {
              ssa->promoted_slots = 0;
              memset(def, 0, (size_t)n * sizeof *def);
              memset(live, 0, (size_t)n * sizeof *live);
            }
          }
        } else {
          memset(def, 0, (size_t)n * sizeof *def);
          memset(live, 0, (size_t)n * sizeof *live);
        }
        free(cbuf);
      }
    }
  }

  if (!nnpa_ssa_done) {
  for (unsigned a = 0; a < s; a++) {
    if (!ssa->eligible[a] || !access[a]) continue;
    unsigned stamp = a + 1u, nd = 0, nl = 0;
    for (unsigned k = access[a]; k; k = link[k - 1u]) {
      unsigned b = g->block[k - 1u];
      if (def[b] == stamp) continue;
      if (f->v[k - 1u].op == AIR_VSET) {
        def[b] = stamp;
        work[nd++] = b;
      } else if (live[b] != stamp) {
        live[b] = stamp;
        g->queue[nl++] = b;
      }
    }
    /* Backward pruned liveness: if a read reaches entry block 0 without a
     * dominating write, keep this slot opaque instead of failing the build. */
    int entry_exposed = (live[0] == stamp);
    while (nl && !entry_exposed) {
      unsigned b = g->queue[--nl];
      if (!air_flow_charge(&ssa->budget, 1u + g->roff[b + 1u] - g->roff[b])) {
        free(df);
        free(edge_of_rev);
        free(buf);
        air_ssa_free(ssa);
        return 0;
      }
      for (unsigned j = g->roff[b]; j < g->roff[b + 1u]; j++) {
        unsigned pred = g->from[j];
        if (!g->reachable[pred]) continue;
        if (live[pred] != stamp && def[pred] != stamp) {
          live[pred] = stamp;
          if (pred == 0) { entry_exposed = 1; break; }
          g->queue[nl++] = pred;
        }
      }
    }
    if (entry_exposed) {
      ssa->eligible[a] = 0;
      continue;
    }
    ssa->promoted_slots++;
    while (nd) {
      unsigned b = work[--nd];
      for (unsigned j = front[b]; j; j = df[j].next) {
        if (!air_flow_charge(&ssa->budget, 1u)) {
          free(df);
          free(edge_of_rev);
          free(buf);
          air_ssa_free(ssa);
          return 0;
        }
        unsigned t = df[j].to;
        if (live[t] != stamp || placed[t] == stamp) continue;
        if (!air_ssa_create_phi(ssa, t, a, f->vars[a].type,
                                f->vars[a].vec_bytes, edge_of_rev)) {
          free(df);
          free(edge_of_rev);
          free(buf);
          air_ssa_free(ssa);
          return 0;
        }
        placed[t] = stamp;
        if (def[t] != stamp) work[nd++] = t;
      }
    }
  }
  }
  AIR_CSR_PHASE_END(csr_phase,"canonical",n,s,ssa->budget);
  free(df);
  free(buf);

  /* 3. Iterative dominator-tree preorder rename (eliminating eligible VSET/VGET/COPY).
   * When borrowed_flow and promoted_slots == 0, there are zero phis and zero
   * eligible slots; operands were already initialized to orig_id + 1. */
  if (!(borrowed_flow && ssa->promoted_slots == 0)) {
  uint32_t *rbuf = (uint32_t *)calloc((size_t)ssa->nvals + 1u + s + e + 1u, sizeof *rbuf);
  if (!rbuf) {
    free(edge_of_rev);
    air_ssa_free(ssa);
    return 0;
  }
  uint32_t *undo = rbuf;
  uint32_t *cur = undo + ssa->nvals + 1u;
  uint32_t *ordinal = cur + s;
  for (unsigned b = 0; b < n; b++) {
    unsigned ord = 0;
    for (unsigned j = g->roff[b]; j < g->roff[b + 1u]; j++) {
      if (!g->reachable[g->from[j]]) continue;
      ordinal[edge_of_rev[j]] = ord++;
    }
  }
  free(edge_of_rev);

  unsigned top = 0, b = 0;
  for (;;) {
    g->queue[top++] = b;
    g->tail[b] = g->child[b];
    AirSsaBlock *bb = &ssa->blocks[b];
    for (AirValueId p = bb->first_phi; p; p = ssa->vals[p].next) {
      AirSlotId slot = ssa->vals[p].orig_slot;
      undo[p] = cur[slot];
      cur[slot] = p;
    }
    for (AirValueId id = bb->first_inst; id;) {
      AirValueId nxt = ssa->vals[id].next;
      AirSsaVal *v = &ssa->vals[id];
      if ((v->op == AIR_VSET || v->op == AIR_VGET) && ssa->eligible[v->imm]) {
        AirSlotId slot = (AirSlotId)v->imm;
        if (v->op == AIR_VSET) {
          undo[id] = cur[slot];
          AirValueId rhs = air_ssa_root(ssa, v->a);
          if (!rhs) { free(rbuf); air_ssa_free(ssa); return 0; }
          cur[slot] = rhs;
          v->root = rhs;
        } else {
          if (!cur[slot]) { free(rbuf); air_ssa_free(ssa); return 0; }
          v->root = cur[slot];
        }
        air_ssa_unlink_inst(ssa, id);
        v->dead = 1;
      } else if (v->op == AIR_COPY && !v->aux && v->symbol_kind == AIR_SYMBOL_NONE) {
        AirValueId src = air_ssa_root(ssa, v->a);
        if (src && ssa->vals[src].type == v->type &&
            ssa->vals[src].vec_bytes == v->vec_bytes) {
          v->root = src;
          air_ssa_unlink_inst(ssa, id);
          v->dead = 1;
        } else {
          v->a = src;
        }
      } else if (v->op == AIR_CALL) {
        AirSsaCall *c = &ssa->calls[v->call_idx];
        if (!c->desc.is_short) v->a = air_ssa_root(ssa, v->a);
        for (unsigned j = 0; j < c->desc.nargs; j++)
          ssa->call_args[c->desc.arg_start + j].val =
              air_ssa_root(ssa, ssa->call_args[c->desc.arg_start + j].val);
        if (c->desc.has_vargc_val)
          c->vargc_ssa = air_ssa_root(ssa, c->vargc_ssa);
      } else {
        int ar = air_mode_arity(v->op, v->aux);
        if (ar >= 1) v->a = air_ssa_root(ssa, v->a);
        if (ar >= 2) v->b = air_ssa_root(ssa, v->b);
        if (ar == 3) v->c = air_ssa_root(ssa, v->c);
      }
      id = nxt;
    }
    if (air_exit_has_value(bb->exit))
      bb->result = air_ssa_root(ssa, bb->result);

    for (unsigned ed = g->off[b]; ed < g->off[b + 1u]; ed++) {
      AirBlockId succ = g->to[ed];
      unsigned ord = ordinal[ed];
      for (AirValueId p = ssa->blocks[succ].first_phi; p; p = ssa->vals[p].next) {
        AirSsaVal *pv = &ssa->vals[p];
        if (!cur[pv->orig_slot]) { free(rbuf); air_ssa_free(ssa); return 0; }
        ssa->phi_args[pv->arg_first + ord].val = cur[pv->orig_slot];
      }
    }

    while (top) {
      b = g->queue[top - 1u];
      unsigned child = g->tail[b];
      if (child != AIR_FLOW_NONE) {
        g->tail[b] = g->next[child];
        b = child;
        break;
      }
      /* Restore VSETs in reverse original block order, then phis. */
      const AirBlock *fb = &f->block[b];
      for (unsigned i = fb->end; i-- > fb->start;) {
        const AirValue *fv = &f->v[i];
        if (fv->op == AIR_VSET && ssa->eligible[fv->imm])
          cur[fv->imm] = undo[i + 1u];
      }
      for (AirValueId p = ssa->blocks[b].first_phi; p; p = ssa->vals[p].next)
        cur[ssa->vals[p].orig_slot] = undo[p];
      top--;
    }
    if (!top) break;
  }
  free(rbuf);
  } else {
    free(edge_of_rev);
  }

  int need_prune = !borrowed_flow;
  if (!need_prune) {
    for (unsigned bk = 0; bk < n; bk++)
      if (!g->reachable[bk]) { need_prune = 1; break; }
  }
  if (need_prune && !air_ssa_prune_dead(ssa)) {
    air_ssa_free(ssa);
    return 0;
  }
  return 1;
}

static inline int air_ssa_build_borrowed_flags(const AirFunction *f,AirFlow *borrowed_flow,
                                         AirSsa *ssa,AirCsrRequestFlags csr_flags) {
  AirSsaBuildPending pending;
  return air_ssa_build_prepare_flags(f,borrowed_flow,ssa,&pending,csr_flags)&&
         air_ssa_build_finish(&pending,NULL);
}

static inline int air_ssa_build_borrowed(const AirFunction *f,AirFlow *borrowed_flow,AirSsa *ssa) {
  return air_ssa_build_borrowed_flags(f,borrowed_flow,ssa,air_csr_request_flags());
}

static inline int air_ssa_build(const AirFunction *f, AirSsa *ssa) {
  return air_ssa_build_borrowed(f, NULL, ssa);
}

/* ---------------------------------------------------------------------------
 * Structural SSA Verifier
 * ------------------------------------------------------------------------- */

static inline int air_ssa_operand_dominates(const AirSsa *ssa,
                                            const uint32_t *pos,
                                            AirBlockId use_blk,
                                            uint32_t use_pos,
                                            AirValueId op_id) {
  AirValueId r = air_ssa_root_const(ssa, op_id);
  if (!r || r > ssa->nvals) return 0;
  const AirSsaVal *def = &ssa->vals[r];
  if (def->dead || def->kind == AIR_SSA_KIND_NONE) return 0;
  if (def->block >= ssa->nb || !ssa->flow.reachable[def->block]) return 0;
  if (def->block == use_blk) {
    if (def->kind == AIR_SSA_KIND_PHI) return 1;
    return pos[r] != 0 && pos[r] < use_pos;
  }
  return air_flow_dominates(&ssa->flow, def->block, use_blk);
}

static inline int air_ssa_verify(const AirSsa *ssa) {
  if (!ssa || !ssa->nb || ssa->nb > AIR_MAX_BLOCKS || !ssa->blocks ||
      !ssa->vals || !ssa->flow.idom || ssa->flow.n != ssa->nb)
    return 0;
  if (!ssa->flow.reachable[0]) return 0;

  uint32_t *pos = (uint32_t *)calloc((size_t)ssa->nvals + 1u, sizeof *pos);
  if (!pos) return 0;

  /* 1. Verify doubly-linked lists and assign per-block instruction ordinals. */
  for (unsigned b = 0; b < ssa->nb; b++) {
    const AirSsaBlock *bb = &ssa->blocks[b];
    if (!ssa->flow.reachable[b]) continue;

    AirValueId prev = 0;
    for (AirValueId p = bb->first_phi; p; p = ssa->vals[p].next) {
      if (p > ssa->nvals) goto fail;
      const AirSsaVal *pv = &ssa->vals[p];
      if (pv->dead || pv->kind != AIR_SSA_KIND_PHI || pv->block != b ||
          pv->prev != prev || pv->root != p || pos[p])
        goto fail;
      pos[p] = 1u;
      prev = p;
    }
    if (prev != bb->last_phi) goto fail;

    prev = 0;
    uint32_t ord = 2u;
    for (AirValueId id = bb->first_inst; id; id = ssa->vals[id].next) {
      if (id > ssa->nvals) goto fail;
      const AirSsaVal *v = &ssa->vals[id];
      if (v->dead || v->kind != AIR_SSA_KIND_INST || v->block != b ||
          v->prev != prev || v->root != id || pos[id])
        goto fail;
      pos[id] = ord++;
      prev = id;
    }
    if (prev != bb->last_inst) goto fail;
  }

  /* 2. Verify dominance, phi arguments, terminators, and types. */
  for (unsigned b = 0; b < ssa->nb; b++) {
    const AirSsaBlock *bb = &ssa->blocks[b];
    if (!ssa->flow.reachable[b]) continue;

    unsigned rpreds = 0;
    for (unsigned j = ssa->flow.roff[b]; j < ssa->flow.roff[b + 1u]; j++)
      if (ssa->flow.reachable[ssa->flow.from[j]]) rpreds++;

    for (AirValueId p = bb->first_phi; p; p = ssa->vals[p].next) {
      const AirSsaVal *pv = &ssa->vals[p];
      if (pv->arg_first > ssa->nphi_args ||
          pv->arg_count > ssa->nphi_args - pv->arg_first)
        goto fail;
      unsigned live_args = 0;
      for (uint32_t j = 0; j < pv->arg_count; j++) {
        const AirSsaPhiArg *arg = &ssa->phi_args[pv->arg_first + j];
        if (arg->pred >= ssa->nb) goto fail;
        if (!ssa->flow.reachable[arg->pred]) continue;
        live_args++;
        AirValueId r = air_ssa_root_const(ssa, arg->val);
        if (!r || ssa->vals[r].dead || ssa->vals[r].type != pv->type ||
            ssa->vals[r].vec_bytes != pv->vec_bytes)
          goto fail;
        if (!air_flow_dominates(&ssa->flow, ssa->vals[r].block, arg->pred))
          goto fail;
      }
      if (live_args != rpreds) goto fail;
    }

    for (AirValueId id = bb->first_inst; id; id = ssa->vals[id].next) {
      const AirSsaVal *v = &ssa->vals[id];
      uint32_t upos = pos[id];
      if (v->op == AIR_CALL) {
        if (v->call_idx >= ssa->ncalls) goto fail;
        const AirSsaCall *c = &ssa->calls[v->call_idx];
        if (!c->desc.is_short &&
            !air_ssa_operand_dominates(ssa, pos, b, upos, v->a))
          goto fail;
        for (unsigned j = 0; j < c->desc.nargs; j++)
          if (!air_ssa_operand_dominates(ssa, pos, b, upos,
                                         ssa->call_args[c->desc.arg_start + j].val))
            goto fail;
        if (c->desc.has_vargc_val &&
            !air_ssa_operand_dominates(ssa, pos, b, upos, c->vargc_ssa))
          goto fail;
      } else {
        int ar = air_mode_arity(v->op, v->aux);
        if (ar < 0) goto fail;
        if (ar >= 1 && !air_ssa_operand_dominates(ssa, pos, b, upos, v->a))
          goto fail;
        if (ar >= 2 && !air_ssa_operand_dominates(ssa, pos, b, upos, v->b))
          goto fail;
        if (ar == 3 && !air_ssa_operand_dominates(ssa, pos, b, upos, v->c))
          goto fail;
      }
    }

    if (air_exit_has_value(bb->exit) &&
        !air_ssa_operand_dominates(ssa, pos, b, UINT32_MAX, bb->result))
      goto fail;
    switch (bb->exit) {
    case AIR_RET:
    case AIR_TRAP:
      break;
    case AIR_NEXT:
      if (b + 1u >= ssa->nb) goto fail;
      break;
    case AIR_JMP:
      if (bb->target >= ssa->nb) goto fail;
      break;
    case AIR_JNZ:
      if (bb->target >= ssa->nb || bb->target_false >= ssa->nb) goto fail;
      break;
    case AIR_SWITCH: {
      if (bb->target >= ssa->nswitches) goto fail;
      const AirSwitch *sw = &ssa->switches[bb->target];
      if (sw->default_block >= ssa->nb || sw->start > ssa->nswitch_cases ||
          sw->count > ssa->nswitch_cases - sw->start)
        goto fail;
      for (unsigned j = 0; j < sw->count; j++)
        if (ssa->switch_cases[sw->start + j].block >= ssa->nb) goto fail;
      break;
    }
    default:
      goto fail;
    }
  }

  free(pos);
  return 1;
fail:
  free(pos);
  return 0;
}

/* ---------------------------------------------------------------------------
 * Parallel-Move SSA Destructor: AirSsa -> Valid Block-Local AirFunction
 * ------------------------------------------------------------------------- */

typedef struct {
  AirSsa *ssa;
  AirFunction *out;
  uint32_t *home;        /* nvals + 1: 1-based slot in out->vars[], or 0 */
  uint32_t *opaque_map;  /* orig_nvars: mapped slot in out->vars[] */
  uint32_t *local_val;   /* nvals + 1: emitted local value idx in cur block */
  uint32_t *local_epoch; /* nvals + 1: block_id + 1 when local_val is valid */
  uint32_t *snap_val;    /* nvals + 1: cached VGET/IMM snapshot in cur block */
  uint32_t *snap_epoch;  /* nvals + 1: block_id + 1 when snap_val is valid */
  uint32_t *phi_tmp;     /* nvals + 1: scratch for parallel-move phase 1 */
  int overflow;
} AirSsaDestroyCtx;

static inline unsigned air_ssa_emit_val(AirSsaDestroyCtx *d, AirValue v) {
  AirFunction *o = d->out;
  if (o->nv == o->vcap) {
    uint32_t cap = o->vcap ? o->vcap * 2u : 64u;
    if (cap > AIR_MAX_VALUES) cap = AIR_MAX_VALUES;
    if (o->nv >= cap) { d->overflow = 1; return 0; }
    AirValue *nv = (AirValue *)realloc(o->v, (size_t)cap * sizeof *nv);
    if (!nv) { d->overflow = 1; return 0; }
    o->v = nv;
    o->vcap = cap;
  }
  if (v.op == AIR_VGET || v.op == AIR_VSET)
    o->vars[v.imm].uses++;
  unsigned idx = o->nv++;
  o->v[idx] = v;
  return idx;
}

static inline unsigned air_ssa_alloc_home(AirSsaDestroyCtx *d, AirValueId id) {
  id = air_ssa_root(d->ssa, id);
  if (!id || d->home[id]) return d->home[id];
  AirFunction *o = d->out;
  if (o->nvars == o->varcap) {
    uint32_t cap = o->varcap ? o->varcap * 2u : 32u;
    if (cap > AIR_MAX_VALUES) cap = AIR_MAX_VALUES;
    if (o->nvars >= cap) { d->overflow = 1; return 0; }
    AirVar *nv = (AirVar *)realloc(o->vars, (size_t)cap * sizeof *nv);
    if (!nv) { d->overflow = 1; return 0; }
    o->vars = nv;
    o->varcap = cap;
  }
  const AirSsaVal *sv = &d->ssa->vals[id];
  o->vars[o->nvars] = (AirVar){.type = sv->type, .vec_bytes = sv->vec_bytes};
  return d->home[id] = ++o->nvars;
}

static inline unsigned air_ssa_emit_read(AirSsaDestroyCtx *d, AirValueId id,
                                         uint32_t epoch, int allow_local,
                                         int line) {
  id = air_ssa_root(d->ssa, id);
  if (!id) { d->overflow = 1; return 0; }
  if (allow_local && d->local_epoch[id] == epoch)
    return d->local_val[id];
  if (d->snap_epoch[id] == epoch)
    return d->snap_val[id];
  const AirSsaVal *sv = &d->ssa->vals[id];
  unsigned idx = 0;
  if (air_ssa_is_literal(d->ssa, id)) {
    idx = air_ssa_emit_val(d, (AirValue){
                                  .op = AIR_IMM,
                                  .type = sv->type,
                                  .imm = sv->imm,
                                  .line = line ? line : sv->line,
                              });
  } else {
    unsigned h = d->home[id];
    if (!h) { d->overflow = 1; return 0; }
    idx = air_ssa_emit_val(d, (AirValue){
                                  .op = AIR_VGET,
                                  .type = sv->type,
                                  .vec_bytes = sv->vec_bytes,
                                  .imm = h - 1u,
                                  .line = line ? line : sv->line,
                              });
  }
  d->snap_val[id] = idx;
  d->snap_epoch[id] = epoch;
  return idx;
}

/* Emit parallel phi transfers for edge (pred -> succ):
 * Phase 1 reads all incoming sources before Phase 2 writes any phi home,
 * so cyclic/swap phis (a,b) = (b,a) execute with exact parallel semantics. */
static inline void air_ssa_emit_phi_edge(AirSsaDestroyCtx *d, AirBlockId pred,
                                         AirBlockId succ, uint32_t epoch,
                                         int allow_local, int line) {
  AirSsa *ssa = d->ssa;
  const AirSsaBlock *sb = &ssa->blocks[succ];
  /* Phase 1: read all phi sources for `pred`. */
  for (AirValueId p = sb->first_phi; p; p = ssa->vals[p].next) {
    const AirSsaVal *pv = &ssa->vals[p];
    if (pv->dead) continue;
    AirValueId in_val = 0;
    for (uint32_t j = 0; j < pv->arg_count; j++) {
      const AirSsaPhiArg *arg = &ssa->phi_args[pv->arg_first + j];
      if (arg->pred == pred) { in_val = air_ssa_root(ssa, arg->val); break; }
    }
    if (!in_val || in_val == p) { d->phi_tmp[p] = UINT32_MAX; continue; }
    if (!air_ssa_is_literal(ssa, in_val) && d->home[in_val] &&
        d->home[in_val] == d->home[p]) {
      d->phi_tmp[p] = UINT32_MAX;
      continue;
    }
    d->phi_tmp[p] = air_ssa_emit_read(d, in_val, epoch, allow_local, line);
  }
  /* Phase 2: write all phi destinations. */
  for (AirValueId p = sb->first_phi; p; p = ssa->vals[p].next) {
    const AirSsaVal *pv = &ssa->vals[p];
    if (pv->dead || d->phi_tmp[p] == UINT32_MAX) continue;
    unsigned h = d->home[p];
    if (!h) { d->overflow = 1; return; }
    air_ssa_emit_val(d, (AirValue){
                            .op = AIR_VSET,
                            .type = pv->type,
                            .vec_bytes = pv->vec_bytes,
                            .a = d->phi_tmp[p],
                            .imm = h - 1u,
                            .line = line,
                        });
  }
}

static inline int air_ssa_edge_needs_moves(AirSsa *ssa, AirBlockId pred,
                                           AirBlockId succ) {
  const AirSsaBlock *sb = &ssa->blocks[succ];
  for (AirValueId p = sb->first_phi; p; p = ssa->vals[p].next) {
    const AirSsaVal *pv = &ssa->vals[p];
    if (pv->dead) continue;
    for (uint32_t j = 0; j < pv->arg_count; j++) {
      const AirSsaPhiArg *arg = &ssa->phi_args[pv->arg_first + j];
      if (arg->pred == pred) {
        if (air_ssa_root(ssa, arg->val) != p) return 1;
        break;
      }
    }
  }
  return 0;
}

/* Exact instruction-level backward-liveness coalescing of SSA-created AirVars
 * (`first_ssa .. out->nvars-1`). Merges non-interfering same-type SSA homes so
 * block-local allocators never see inflated AirVar counts or unnecessary
 * callee-saved register pressure, while keeping cyclic/swap phis 100% disjoint. */
static inline void air_ssa_coalesce_vars(AirFunction *out, unsigned first_ssa) {
  unsigned nv = out->nvars, nb = out->nb;
  if (!nv || nv <= first_ssa + 1u || nv > 128u || !nb || nb > 256u) return;
  unsigned nw = (nv + 63u) / 64u; /* 1 or 2 */
  size_t bwords = (size_t)nb * nw;
  uint64_t *bits = (uint64_t *)calloc(4u * bwords, sizeof *bits);
  if (!bits) return;
  uint64_t *use = bits, *def = bits + bwords, *in = bits + 2u * bwords,
           *out_b = bits + 3u * bwords;
  uint64_t bad[128 * 2];
  const int deferred = out->is_aot && air_relation_defer(nv,out->nv);
  memset(bad, 0, (size_t)nv*nw*sizeof *bad);

  for (unsigned k = 0; k < nb; k++) {
    const AirBlock *b = &out->block[k];
    uint64_t *uk = use + (size_t)k * nw;
    uint64_t *dk = def + (size_t)k * nw;
    for (unsigned i = b->start; i < b->end; i++) {
      const AirValue *v = &out->v[i];
      if (v->op != AIR_VSET && v->op != AIR_VGET) continue;
      unsigned s = (unsigned)v->imm;
      uint64_t bit = UINT64_C(1) << (s & 63u);
      if (v->op == AIR_VSET) dk[s >> 6] |= bit;
      else if (!(dk[s >> 6] & bit)) uk[s >> 6] |= bit;
    }
  }

  /* Backward liveness fixpoint over explicit 2-target CFG (z17 NNPA 0xB93B or CPU). */
  int ok = 0;
  int nnpa_ok = 0;
  if (air_s390x_nnpa_slot_live(out, nw, nb + 9u, use, def, in, out_b, &nnpa_ok)) {
    ok = nnpa_ok;
  } else {
  for (unsigned pass = 0; pass <= nb + 8u; pass++) {
    int changed = 0;
    for (unsigned k = nb; k--;) {
      const AirBlock *b = &out->block[k];
      uint64_t o[2] = {0, 0};
      switch (b->exit) {
      case AIR_RET: case AIR_TRAP: break;
      case AIR_NEXT:
        for (unsigned w = 0; w < nw; w++) o[w] |= in[(size_t)(k + 1u) * nw + w];
        break;
      case AIR_JMP:
        for (unsigned w = 0; w < nw; w++) o[w] |= in[(size_t)b->target * nw + w];
        break;
      case AIR_JNZ: {
        unsigned nf = air_jnz_false(b, k);
        for (unsigned w = 0; w < nw; w++)
          o[w] |= in[(size_t)b->target * nw + w] | in[(size_t)nf * nw + w];
        break;
      }
      case AIR_SWITCH: {
        const AirSwitch *sw = &out->switches[b->target];
        for (unsigned w = 0; w < nw; w++)
          o[w] |= in[(size_t)sw->default_block * nw + w];
        for (unsigned j = 0; j < sw->count; j++) {
          unsigned tb = out->switch_cases[sw->start + j].block;
          for (unsigned w = 0; w < nw; w++) o[w] |= in[(size_t)tb * nw + w];
        }
        break;
      }
      default:
        free(bits);
        return;
      }
      uint64_t *ik = in + (size_t)k * nw;
      uint64_t *okp = out_b + (size_t)k * nw;
      const uint64_t *uk = use + (size_t)k * nw;
      const uint64_t *dk = def + (size_t)k * nw;
      for (unsigned w = 0; w < nw; w++) {
        uint64_t ni = uk[w] | (o[w] & ~dk[w]);
        if (o[w] != okp[w] || ni != ik[w]) {
          okp[w] = o[w];
          ik[w] = ni;
          changed = 1;
        }
      }
    }
    if (!changed) { ok = 1; break; }
  }
  }
  if (!ok) { free(bits); return; }

  /* Build exact interference matrix (every VSET interferes with all live vars). */
  for (unsigned k = 0; k < nb; k++) {
    const AirBlock *b = &out->block[k];
    uint64_t live[2] = {0, 0};
    for (unsigned w = 0; w < nw; w++) live[w] = out_b[(size_t)k * nw + w];
    for (unsigned i = b->end; i-- > b->start;) {
      const AirValue *v = &out->v[i];
      if (v->op != AIR_VSET && v->op != AIR_VGET) continue;
      unsigned d = (unsigned)v->imm;
      uint64_t dbit = UINT64_C(1) << (d & 63u);
      if (v->op == AIR_VGET) {
        live[d >> 6] |= dbit;
        continue;
      }
      live[d >> 6] &= ~dbit;
      air_relation_join_live(bad, nw, nw, d, live, deferred);
    }
  }
  free(bits);
  if (deferred) air_relation_close_symmetric(bad, nv, nw);

  /* Greedy coloring of SSA-created vars (`first_ssa..nv-1`) into minimal slots. */
  unsigned color[128];
  unsigned rep_of[128];
  unsigned ncolors = first_ssa;
  for (unsigned s = 0; s < first_ssa; s++) { color[s] = s; rep_of[s] = s; }
  uint64_t grp_bad[128][2];
  /* A color row is initialized when the first member is installed. */
  for (unsigned s = first_ssa; s < nv; s++) {
    unsigned chosen = UINT_MAX;
    uint64_t sbit = UINT64_C(1) << (s & 63u);
    for (unsigned c = first_ssa; c < ncolors; c++) {
      unsigned r = rep_of[c];
      if (out->vars[r].type != out->vars[s].type ||
          out->vars[r].vec_bytes != out->vars[s].vec_bytes)
        continue;
      if (grp_bad[c][s >> 6] & sbit) continue;
      chosen = c;
      break;
    }
    if (chosen == UINT_MAX) {
      chosen = ncolors++;
      rep_of[chosen] = s;
      for (unsigned w = 0; w < nw; w++) grp_bad[chosen][w] = bad[(size_t)s * nw + w];
    } else {
      for (unsigned w = 0; w < nw; w++) grp_bad[chosen][w] |= bad[(size_t)s * nw + w];
    }
    color[s] = chosen;
  }
  if (ncolors >= nv) return;

  for (unsigned c = 0; c < ncolors; c++) {
    out->vars[c] = (AirVar){
        .type = out->vars[rep_of[c]].type,
        .uses = 0,
        .vec_bytes = out->vars[rep_of[c]].vec_bytes,
    };
  }
  out->nvars = ncolors;
  for (unsigned i = 0; i < out->nv; i++) {
    AirValue *v = &out->v[i];
    if (v->op == AIR_VGET || v->op == AIR_VSET) {
      v->imm = color[v->imm];
      out->vars[v->imm].uses++;
    }
  }
}

/* Destroy canonical AirSsa back into a newly allocated valid AirFunction `out`.
 * `out` owns v/block/vars/calls/call_args/switches/switch_cases (release with
 * `air_ssa_destroy_free(out)`), and borrows immutable metadata from `ssa->src`. */
static inline int air_ssa_destroy_mapped(AirSsa *ssa, AirFunction *out,
                                          int freshly_pruned, AirSsaLowering *lower) {
  if (!ssa || !out || !ssa->src || !ssa->flow.idom) return 0;
  /* Debug line IDs name producer-owned source locations, never SSA values or
   * block/slot indices. Do not invent a source location for an inserted
   * instruction, nor move an original ID to an unrelated source instruction.
   * Optimized-away expressions need not have line rows. LICM explicitly
   * clears the location on moved operations; synthetic edge moves are zero. */
  if (ssa->src->x64_debug) {
    for (AirValueId i = 1; i <= ssa->nvals; ++i) {
      const AirSsaVal *v = &ssa->vals[i];
      if (v->dead || !v->debug_location) continue;
      if (v->kind != AIR_SSA_KIND_INST || !v->orig_id ||
          v->orig_id > ssa->src->nv ||
          ssa->src->v[v->orig_id - 1u].debug_location != v->debug_location ||
          ssa->src->v[v->orig_id - 1u].line != v->line)
        return 0;
    }
  }
  *out = *ssa->src;
  out->v = NULL; out->nv = out->vcap = 0;
  out->block = NULL; out->nb = out->bcap = 0;
  out->vars = NULL; out->nvars = out->varcap = 0;
  out->calls = NULL; out->ncalls = out->callcap = 0;
  out->call_args = NULL; out->ncall_args = out->call_argcap = 0;
  out->call_effects = NULL; out->ncall_effects = out->call_effect_cap = 0;
  out->switches = NULL; out->nswitches = out->switchcap = 0;
  out->switch_cases = NULL; out->nswitch_cases = out->switch_casecap = 0;
  out->block_counts = NULL;
  out->branch_prob = NULL;
  out->source_hints = NULL;
  out->block_lines = NULL; out->block_line_cap = 0;
  out->edge_arg_off = NULL; out->edge_args = NULL;
  out->nedges = out->edge_cap = out->nedge_args = out->edge_arg_cap = 0;
  out->ssa_mode = 0;

  if (!freshly_pruned && !air_ssa_prune_dead(ssa)) return 0;

  const AirFlow *g = &ssa->flow;
  unsigned n = ssa->nb, edges = g->off[n];

  uint32_t *block_map = (uint32_t *)malloc((size_t)n * sizeof *block_map);
  uint32_t *edge_split = (uint32_t *)calloc(edges ? edges : 1u, sizeof *edge_split);
  AirBlockId *split_pred = NULL, *split_succ = NULL;
  uint32_t nsplits = 0, split_cap = 0;
  AirSsaDestroyCtx d = {.ssa = ssa, .out = out};
  d.home = (uint32_t *)calloc((size_t)ssa->nvals + 1u, sizeof *d.home);
  d.opaque_map = (uint32_t *)calloc(ssa->orig_nvars ? ssa->orig_nvars : 1u, sizeof *d.opaque_map);
  d.local_val = (uint32_t *)malloc(((size_t)ssa->nvals + 1u) * sizeof *d.local_val);
  d.local_epoch = (uint32_t *)calloc((size_t)ssa->nvals + 1u, sizeof *d.local_epoch);
  d.snap_val = (uint32_t *)malloc(((size_t)ssa->nvals + 1u) * sizeof *d.snap_val);
  d.snap_epoch = (uint32_t *)calloc((size_t)ssa->nvals + 1u, sizeof *d.snap_epoch);
  d.phi_tmp = (uint32_t *)malloc(((size_t)ssa->nvals + 1u) * sizeof *d.phi_tmp);

  if (!block_map || !edge_split || !d.home || !d.opaque_map || !d.local_val ||
      !d.local_epoch || !d.snap_val || !d.snap_epoch || !d.phi_tmp)
    goto fail;

  /* 1. Compact reachable blocks and identify multi-successor edges needing splits. */
  uint32_t nb_live = 0;
  for (unsigned b = 0; b < n; b++)
    block_map[b] = g->reachable[b] ? nb_live++ : AIR_FLOW_NONE;

  for (unsigned b = 0; b < n; b++) {
    if (!g->reachable[b]) continue;
    unsigned first = g->off[b], end = g->off[b + 1u];
    if (end - first <= 1u) continue;
    for (unsigned e = first; e < end; e++) {
      AirBlockId succ = g->to[e];
      if (!air_ssa_edge_needs_moves(ssa, b, succ)) continue;
      /* Reuse existing split block for duplicate (b, succ) edges (e.g. switch). */
      uint32_t existing = 0;
      for (unsigned pe = first; pe < e; pe++) {
        if (g->to[pe] == succ && edge_split[pe]) {
          existing = edge_split[pe];
          break;
        }
      }
      if (existing) {
        edge_split[e] = existing;
        continue;
      }
      if (nb_live + nsplits >= AIR_MAX_BLOCKS) goto fail;
      if (nsplits == split_cap) {
        uint32_t nc = split_cap ? split_cap * 2u : 16u;
        AirBlockId *np = (AirBlockId *)realloc(split_pred, (size_t)nc * sizeof *np);
        AirBlockId *ns = (AirBlockId *)realloc(split_succ, (size_t)nc * sizeof *ns);
        if (!np || !ns) {
          if (np) split_pred = np;
          if (ns) split_succ = ns;
          goto fail;
        }
        split_pred = np;
        split_succ = ns;
        split_cap = nc;
      }
      split_pred[nsplits] = b;
      split_succ[nsplits] = succ;
      edge_split[e] = nb_live + nsplits + 1u; /* 1-based new block index */
      nsplits++;
    }
  }
  uint32_t nb_total = nb_live + nsplits;
  ssa->nsplits = nsplits;

  /* 2. Allocate output arrays. */
  out->nb = out->bcap = nb_total;
  out->block = (AirBlock *)calloc(nb_total, sizeof *out->block);
  out->vcap = ssa->nvals * 2u + 32u;
  if (out->vcap > AIR_MAX_VALUES) out->vcap = AIR_MAX_VALUES;
  out->v = (AirValue *)malloc((size_t)out->vcap * sizeof *out->v);
  out->varcap = ssa->orig_nvars + ssa->nphis + 32u;
  if (out->varcap > AIR_MAX_VALUES) out->varcap = AIR_MAX_VALUES;
  out->vars = (AirVar *)calloc(out->varcap, sizeof *out->vars);
  if (!out->block || !out->v || !out->vars) goto fail;

  /* 3. Preserve opaque AirVars first, then assign homes to cross-block SSA values & phis. */
  for (unsigned b = 0; b < n; b++) {
    if (!g->reachable[b]) continue;
    for (AirValueId id = ssa->blocks[b].first_inst; id; id = ssa->vals[id].next) {
      const AirSsaVal *v = &ssa->vals[id];
      if (!v->dead && (v->op == AIR_VGET || v->op == AIR_VSET))
        d.opaque_map[v->imm] = 1u;
    }
  }
  for (unsigned a = 0; a < ssa->orig_nvars; a++) {
    if (!d.opaque_map[a]) continue;
    if (out->nvars == out->varcap) {
      uint32_t cap = out->varcap * 2u;
      AirVar *nv = (AirVar *)realloc(out->vars, (size_t)cap * sizeof *nv);
      if (!nv) goto fail;
      out->vars = nv;
      out->varcap = cap;
    }
    d.opaque_map[a] = out->nvars + 1u; /* 1-based */
    out->vars[out->nvars++] = (AirVar){
        .type = ssa->src->vars[a].type,
        .vec_bytes = ssa->src->vars[a].vec_bytes,
    };
  }
  unsigned first_ssa_var = out->nvars;

  for (unsigned b = 0; b < n; b++) {
    if (!g->reachable[b]) continue;
    const AirSsaBlock *bb = &ssa->blocks[b];
    for (AirValueId p = bb->first_phi; p; p = ssa->vals[p].next) {
      if (ssa->vals[p].dead) continue;
      if (!air_ssa_alloc_home(&d, p)) goto fail;
      const AirSsaVal *pv = &ssa->vals[p];
      for (uint32_t j = 0; j < pv->arg_count; j++) {
        const AirSsaPhiArg *arg = &ssa->phi_args[pv->arg_first + j];
        if (!g->reachable[arg->pred]) continue;
        AirValueId r = air_ssa_root(ssa, arg->val);
        if (!r || air_ssa_is_literal(ssa, r)) continue;
        int multi_out = (g->off[arg->pred + 1u] - g->off[arg->pred]) > 1u;
        if (multi_out || ssa->vals[r].block != arg->pred ||
            ssa->vals[r].kind == AIR_SSA_KIND_PHI) {
          if (!air_ssa_alloc_home(&d, r)) goto fail;
        }
      }
    }
    for (AirValueId id = bb->first_inst; id; id = ssa->vals[id].next) {
      const AirSsaVal *v = &ssa->vals[id];
      if (v->dead) continue;
      if (v->op == AIR_CALL) {
        const AirSsaCall *c = &ssa->calls[v->call_idx];
        if (!c->desc.is_short) {
          AirValueId r = air_ssa_root(ssa, v->a);
          if (r && ssa->vals[r].block != b && !air_ssa_is_literal(ssa, r))
            if (!air_ssa_alloc_home(&d, r)) goto fail;
        }
        for (unsigned j = 0; j < c->desc.nargs; j++) {
          AirValueId r = air_ssa_root(ssa, ssa->call_args[c->desc.arg_start + j].val);
          if (r && ssa->vals[r].block != b && !air_ssa_is_literal(ssa, r))
            if (!air_ssa_alloc_home(&d, r)) goto fail;
        }
        if (c->desc.has_vargc_val) {
          AirValueId r = air_ssa_root(ssa, c->vargc_ssa);
          if (r && ssa->vals[r].block != b && !air_ssa_is_literal(ssa, r))
            if (!air_ssa_alloc_home(&d, r)) goto fail;
        }
      } else {
        int ar = air_mode_arity(v->op, v->aux);
        AirValueId ops[3] = {v->a, v->b, v->c};
        for (int k = 0; k < ar; k++) {
          AirValueId r = air_ssa_root(ssa, ops[k]);
          if (r && ssa->vals[r].block != b && !air_ssa_is_literal(ssa, r))
            if (!air_ssa_alloc_home(&d, r)) goto fail;
        }
      }
    }
    if (air_exit_has_value(bb->exit)) {
      AirValueId r = air_ssa_root(ssa, bb->result);
      if (r && ssa->vals[r].block != b && !air_ssa_is_literal(ssa, r))
        if (!air_ssa_alloc_home(&d, r)) goto fail;
    }
  }

  /* Count live calls & switches for exact descriptor allocation. */
  uint32_t live_calls = 0, live_call_args = 0, live_sw = 0, live_sw_cases = 0;
  for (unsigned b = 0; b < n; b++) {
    if (!g->reachable[b]) continue;
    const AirSsaBlock *bb = &ssa->blocks[b];
    if (bb->exit == AIR_SWITCH) {
      live_sw++;
      live_sw_cases += ssa->switches[bb->target].count;
    }
    for (AirValueId id = bb->first_inst; id; id = ssa->vals[id].next) {
      const AirSsaVal *v = &ssa->vals[id];
      if (!v->dead && v->op == AIR_CALL) {
        live_calls++;
        live_call_args += ssa->calls[v->call_idx].desc.nargs;
      }
    }
  }
  if (live_calls) {
    out->calls = (AirCall *)calloc(live_calls, sizeof *out->calls);
    out->callcap = live_calls;
    if (!out->calls) goto fail;
    if (ssa->src->call_effects && ssa->src->ncall_effects) {
      out->call_effects = (AirCallEffect *)calloc(live_calls, sizeof *out->call_effects);
      out->call_effect_cap = live_calls;
      out->ncall_effects = live_calls;
      if (!out->call_effects) goto fail;
    }
  }
  if (live_call_args) {
    out->call_args = (AirCallArg *)calloc(live_call_args, sizeof *out->call_args);
    out->call_argcap = live_call_args;
    if (!out->call_args) goto fail;
  }
  if (live_sw) {
    out->switches = (AirSwitch *)calloc(live_sw, sizeof *out->switches);
    out->switchcap = live_sw;
    if (!out->switches) goto fail;
  }
  if (live_sw_cases) {
    out->switch_cases = (AirSwitchCase *)calloc(live_sw_cases, sizeof *out->switch_cases);
    out->switch_casecap = live_sw_cases;
    if (!out->switch_cases) goto fail;
  }

  /* 4. Emit reachable blocks in compacted order 0..nb_live-1. */
  for (unsigned b = 0; b < n; b++) {
    if (!g->reachable[b]) continue;
    uint32_t out_b = block_map[b];
    uint32_t epoch = out_b + 1u;
    const AirSsaBlock *sb = &ssa->blocks[b];
    AirBlock *ob = &out->block[out_b];
    ob->start = out->nv;
    air_block_set_line(out, out_b, sb->line);

    for (AirValueId id = sb->first_inst; id; id = ssa->vals[id].next) {
      const AirSsaVal *sv = &ssa->vals[id];
      if (sv->dead) continue;
      AirValue ov = {
          .op = sv->op,
          .type = sv->type,
          .aux = sv->aux,
          .imm = sv->imm,
          .line = sv->line,
          .debug_location = sv->debug_location,
          .symbol_kind = sv->symbol_kind,
          .symbol_id = sv->symbol_id,
          .vec_bytes = sv->vec_bytes,
          .flags = sv->flags,
      };
      if (sv->op == AIR_CALL) {
        const AirSsaCall *sc = &ssa->calls[sv->call_idx];
        if (!sc->desc.is_short)
          ov.a = air_ssa_emit_read(&d, sv->a, epoch, 1, sv->line);
        unsigned ci = out->ncalls++;
        AirCall nc = sc->desc;
        nc.arg_start = out->ncall_args;
        for (unsigned j = 0; j < sc->desc.nargs; j++) {
          const AirSsaCallArg *sa = &ssa->call_args[sc->desc.arg_start + j];
          unsigned av = air_ssa_emit_read(&d, sa->val, epoch, 1, sv->line);
          out->call_args[out->ncall_args++] = (AirCallArg){
              .val = av,
              .is_f64 = sa->is_f64,
              .on_stack = sa->on_stack,
          };
        }
        if (sc->desc.has_vargc_val)
          nc.vargc_val = air_ssa_emit_read(&d, sc->vargc_ssa, epoch, 1, sv->line);
        out->calls[ci] = nc;
        if (out->call_effects && sv->call_idx < ssa->src->ncall_effects)
          out->call_effects[ci] = ssa->src->call_effects[sv->call_idx];
        ov.aux = (int)ci;
      } else {
        int ar = air_mode_arity(sv->op, sv->aux);
        if (ar >= 1) ov.a = air_ssa_emit_read(&d, sv->a, epoch, 1, sv->line);
        if (ar >= 2) ov.b = air_ssa_emit_read(&d, sv->b, epoch, 1, sv->line);
        if (ar == 3) ov.c = air_ssa_emit_read(&d, sv->c, epoch, 1, sv->line);
        if (sv->op == AIR_VGET || sv->op == AIR_VSET) {
          if (!d.opaque_map[sv->imm]) goto fail;
          ov.imm = d.opaque_map[sv->imm] - 1u;
        }
      }
      unsigned emitted = air_ssa_emit_val(&d, ov);
      d.local_val[id] = emitted;
      d.local_epoch[id] = epoch;
      if (d.home[id]) {
        air_ssa_emit_val(&d, (AirValue){
                                 .op = AIR_VSET,
                                 .type = sv->type,
                                 .vec_bytes = sv->vec_bytes,
                                 .a = emitted,
                                 .imm = d.home[id] - 1u,
                                 .line = sv->line,
                             });
      }
    }

    if (air_exit_has_value(sb->exit))
      ob->result = air_ssa_emit_read(&d, sb->result, epoch, 1, sb->line);

    unsigned first = g->off[b], end = g->off[b + 1u];
    if (end - first == 1u) {
      AirBlockId succ = g->to[first];
      if (air_ssa_edge_needs_moves(ssa, b, succ))
        air_ssa_emit_phi_edge(&d, b, succ, epoch, 1, sb->line);
    }
    ob->end = out->nv;

    switch (sb->exit) {
    case AIR_RET:
    case AIR_TRAP:
      ob->exit = sb->exit;
      break;
    case AIR_NEXT:
    case AIR_JMP: {
      AirBlockId succ = g->to[first];
      uint32_t mapped = block_map[succ];
      if (sb->exit == AIR_NEXT && mapped == out_b + 1u) {
        ob->exit = AIR_NEXT;
        ob->target = 0;
      } else {
        ob->exit = AIR_JMP;
        ob->target = mapped;
      }
      break;
    }
    case AIR_JNZ: {
      unsigned e_no = first, e_yes = first + 1u;
      uint32_t dst_no = edge_split[e_no] ? (edge_split[e_no] - 1u) : block_map[sb->target_false];
      uint32_t dst_yes = edge_split[e_yes] ? (edge_split[e_yes] - 1u) : block_map[sb->target];
      air_block_set_jnz(ob, ob->result, dst_yes, dst_no);
      break;
    }
    case AIR_SWITCH: {
      const AirSwitch *src_sw = &ssa->switches[sb->target];
      uint32_t si = out->nswitches++;
      AirSwitch nsw = *src_sw;
      nsw.start = out->nswitch_cases;
      nsw.default_block = edge_split[first] ? (edge_split[first] - 1u)
                                            : block_map[src_sw->default_block];
      for (unsigned k = 0; k < src_sw->count; k++) {
        AirSwitchCase sc = ssa->switch_cases[src_sw->start + k];
        unsigned ek = first + 1u + k;
        sc.block = edge_split[ek] ? (edge_split[ek] - 1u) : block_map[sc.block];
        out->switch_cases[out->nswitch_cases++] = sc;
      }
      out->switches[si] = nsw;
      ob->exit = AIR_SWITCH;
      ob->target = si;
      break;
    }
    default:
      goto fail;
    }
    if (d.overflow) goto fail;
  }

  /* 5. Emit split critical-edge blocks nb_live .. nb_total-1. */
  for (uint32_t s_i = 0; s_i < nsplits; s_i++) {
    uint32_t out_b = nb_live + s_i;
    uint32_t epoch = out_b + 1u;
    AirBlockId pred = split_pred[s_i], succ = split_succ[s_i];
    AirBlock *eb = &out->block[out_b];
    eb->start = out->nv;
    int eline = ssa->blocks[pred].line;
    air_block_set_line(out, out_b, eline);
    air_ssa_emit_phi_edge(&d, pred, succ, epoch, 0, eline);
    eb->end = out->nv;
    eb->exit = AIR_JMP;
    eb->target = block_map[succ];
    if (d.overflow) goto fail;
  }

  free(split_pred);
  free(split_succ);
  free(d.home);
  free(d.local_val);
  free(d.local_epoch);
  free(d.snap_val);
  free(d.snap_epoch);
  free(d.phi_tmp);
  air_ssa_coalesce_vars(out, first_ssa_var);
  if (!out->skip_verify && !air_valid(out)) {
    free(block_map);
    free(edge_split);
    free(d.opaque_map);
    air_ssa_destroy_free(out);
    return 0;
  }
  if (lower) {
    lower->cfg = (AirFlowRemap){block_map, edge_split, nb_live, nsplits};
    /* Densification is monotone: written indices never exceed the current
     * source index. Coalescing touches synthetic homes only. */
    for (unsigned i = 0; i < ssa->orig_nvars; i++)
      if (d.opaque_map[i]) d.opaque_map[d.opaque_map[i]-1u] = i+1u;
    lower->opaque_orig = d.opaque_map;
    lower->nopaque = first_ssa_var;
  } else {
    free(block_map);
    free(edge_split);
    free(d.opaque_map);
  }
  return 1;

fail:
  free(block_map);
  free(edge_split);
  free(split_pred);
  free(split_succ);
  free(d.home);
  free(d.opaque_map);
  free(d.local_val);
  free(d.local_epoch);
  free(d.snap_val);
  free(d.snap_epoch);
  free(d.phi_tmp);
  air_ssa_destroy_free(out);
  return 0;
}

static inline int air_ssa_destroy_impl(AirSsa *ssa, AirFunction *out, int freshly_pruned) {
  return air_ssa_destroy_mapped(ssa, out, freshly_pruned, NULL);
}

static inline int air_ssa_destroy(AirSsa *ssa, AirFunction *out) {
  return air_ssa_destroy_impl(ssa, out, 0);
}
