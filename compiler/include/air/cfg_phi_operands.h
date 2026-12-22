/* A checked observation of the virtual slot supplying an AIR join read.
 * This is not a new SSA opcode or permission to move producer value IDs. */
#pragma once
#include "cfg_slot_join.h"

#ifndef AIR_EXPERIMENTAL_LOOP_PHI_BRANCH
#define AIR_EXPERIMENTAL_LOOP_PHI_BRANCH 1
#endif

typedef struct {
  unsigned pred, def_block, definition, value;
  AirCfgEdgeKind kind;
  AirType type;
  bool backedge;
} AirCfgPhiOperand;

typedef struct {
  const AirFunction *owner; /* Identity only; no borrowed array pointers. */
  unsigned join, read, slot, count;
  AirType type;
  uint64_t loop_members;       /* Nonzero only when join is the header. */
  unsigned preheader;         /* AIR_CFG_NO_BLOCK for a nonheader. */
  bool cyclic_graph;
  AirCfgPhiOperand operands[AIR_CFG_MAX_BLOCKS];
} AirCfgPhiOperands;

/* Find the last slot write for this physical arm. A missing write can
 * be inherited only along proven single-predecessor edges. The recorded
 * ID belongs to that defining block, not to the named incoming edge or
 * the join. Never walk around a cycle or through the queried join. */
static inline bool air_cfg_trace_phi_input(const AirCfgSlotJoinGraph *g,
                                             AirCfgEdgeFact edge, unsigned slot,
                                             AirCfgSlotInput *out) {
  uint64_t visited=air_cfg_bit(edge.to);
  for (;;) {
    uint64_t bit=air_cfg_bit(edge.from);
    if (visited&bit) return false;
    visited|=bit;
    if (air_cfg_find_slot_input(g->owner,&edge,slot,out)) return true;
    unsigned src=edge.from;
    if (!src) return false; /* Entry also has its implicit invocation edge. */
    uint64_t pred=g->pred[src];
    if (!pred || (pred&(pred-1))) return false;
    unsigned prev=air_cfg_take(&pred);
    if (!air_cfg_query_edge(g->owner,&g->cfg,prev,src,&edge)) return false;
  }
}

typedef enum {
  AIR_CFG_PHI_OBSERVE,
  AIR_CFG_PHI_EDIT_BRANCH,
} AirCfgPhiQueryMode;

static inline bool air_cfg_phi_loop_entry(const AirCfgSlotJoinGraph *g,unsigned head) {
  uint64_t header=air_cfg_bit(head), members=g->cfg.members[head];
  unsigned pre=g->cfg.entry_pred[head];
  if (!members || !head || !(g->cfg.dedicated_preheaders&header) ||
      pre==AIR_CFG_NO_BLOCK || (g->pred[head]&~members)!=air_cfg_bit(pre))
    return false;
  uint64_t rest=members&~header;
  while (rest) {
    unsigned k=air_cfg_take(&rest);
    if (!(air_cfg_dominator_chain(&g->cfg,k)&header) || (g->pred[k]&~members))
      return false;
  }
  return true;
}

/* All or nothing: deterministic ascending predecessor order and the actual
 * arm of every reachable edge. Returns false without touching *out. */
static inline bool air_cfg_query_phi_operands_mode(const AirFunction *f,unsigned join,
                                                     unsigned read,AirCfgPhiOperands *out,
                                                     AirCfgPhiQueryMode mode) {
  AirCfgSlotJoinGraph g;
  if (!out || !f || !join || join>=f->nb ||
      !air_cfg_open_slot_join_graph_mode(f,&g,mode==AIR_CFG_PHI_EDIT_BRANCH))
    return false;
  uint64_t header=air_cfg_bit(join);
  bool loop=(g.cfg.headers&header)!=0;
  /* Editors may use acyclic evidence or evidence for this one natural
   * loop only; no unrelated, nested, or cyclic nonheader edit. */
  if (mode==AIR_CFG_PHI_EDIT_BRANCH && g.cfg.headers &&
      (!AIR_EXPERIMENTAL_LOOP_PHI_BRANCH || g.cfg.headers!=header))
    return false;
  if (loop && !air_cfg_phi_loop_entry(&g,join)) return false;
  uint64_t pred=g.pred[join];
  const AirBlock *b=&f->block[join];
  if (!(pred&(pred-1)) || read<b->start || read>=b->end || f->v[read].op!=AIR_VGET)
    return false;
  unsigned slot=(unsigned)f->v[read].imm;
  for (unsigned i=b->start;i<read;i++)
    if (f->v[i].op==AIR_VSET && f->v[i].imm==slot) return false;
  AirCfgPhiOperands p={.owner=f,.join=join,.read=read,.slot=slot,.type=f->v[read].type,
      .loop_members=loop?g.cfg.members[join]:0,
      .preheader=loop?g.cfg.entry_pred[join]:AIR_CFG_NO_BLOCK,
      .cyclic_graph=g.cfg.headers!=0};
  bool have_backedge=false;
  while (pred) {
    unsigned src=air_cfg_take(&pred);
    AirCfgEdgeFact edge;
    AirCfgSlotInput input;
    if (!air_cfg_query_edge(f,&g.cfg,src,join,&edge)) return false;
    if (loop) {
      /* Record actual loop-carried definitions in their own latch blocks.
       * Do not recurse into the computation or trace inherited values
       * around a cycle, even if a slot appears invariant. */
      if (edge.backedge!=(src!=p.preheader) ||
          !air_cfg_find_slot_input(f,&edge,slot,&input))
        return false;
      have_backedge|=edge.backedge!=0;
    } else if (edge.backedge || !air_cfg_trace_phi_input(&g,edge,slot,&input)) return false;
    if (input.type!=p.type) return false;
    p.operands[p.count++]=(AirCfgPhiOperand){.pred=src,.kind=edge.kind,
        .def_block=input.edge.from,.definition=input.definition,.value=input.value,
        .type=input.type,.backedge=edge.backedge!=0};
  }
  if (loop && !have_backedge) return false;
  *out=p;
  return true;
}

static inline bool air_cfg_query_phi_operands(const AirFunction *f,unsigned join,
                                                unsigned read,AirCfgPhiOperands *out) {
  return air_cfg_query_phi_operands_mode(f,join,read,out,AIR_CFG_PHI_OBSERVE);
}

static inline bool air_cfg_query_phi_operands_for_branch(const AirFunction *f,unsigned join,
                                                           unsigned read,AirCfgPhiOperands *out) {
  return air_cfg_query_phi_operands_mode(f,join,read,out,AIR_CFG_PHI_EDIT_BRANCH);
}

/* Exact incoming edge, selected by predecessor identity rather than by the
 * ascending array position. Returns NULL when that block is not a
 * predecessor or the snapshot is malformed. */
static inline const AirCfgPhiOperand *air_cfg_phi_operand_at(
    const AirCfgPhiOperands *p, unsigned pred) {
  if (!p || p->count > AIR_CFG_MAX_BLOCKS) return NULL;
  for (unsigned i = 0; i < p->count; i++)
    if (p->operands[i].pred == pred) return &p->operands[i];
  return NULL;
}

/* Bind rows in the caller's named order and require that the names are the
 * complete predecessor set: no extra path, no duplicate name. Each returned
 * row keeps its own edge kind, defining block, definition, value and type,
 * so distinct dynamic values remain distinguishable and a join with more
 * than two predecessors is just a longer name list. The output is written
 * only on success. */
static inline bool air_cfg_phi_named(const AirCfgPhiOperands *p,
                                     const unsigned *preds, unsigned count,
                                     AirCfgPhiOperand *out) {
  if (!p || !preds || !out || !count || count != p->count ||
      count > AIR_CFG_MAX_BLOCKS)
    return false;
  AirCfgPhiOperand rows[AIR_CFG_MAX_BLOCKS];
  for (unsigned i = 0; i < count; i++) {
    const AirCfgPhiOperand *row = air_cfg_phi_operand_at(p, preds[i]);
    if (!row) return false;
    for (unsigned j = 0; j < i; j++)
      if (preds[j] == preds[i]) return false;
    rows[i] = *row;
  }
  for (unsigned i = 0; i < count; i++) out[i] = rows[i];
  return true;
}

static inline bool air_cfg_same_phi_operands(const AirCfgPhiOperands *a,
                                               const AirCfgPhiOperands *b) {
  if (a->owner!=b->owner || a->join!=b->join || a->read!=b->read ||
      a->slot!=b->slot || a->type!=b->type || a->count!=b->count ||
      a->loop_members!=b->loop_members || a->preheader!=b->preheader ||
      a->cyclic_graph!=b->cyclic_graph || a->count>AIR_CFG_MAX_BLOCKS)
    return false;
  for (unsigned i=0;i<a->count;i++) {
    const AirCfgPhiOperand *x=&a->operands[i], *y=&b->operands[i];
    if (x->pred!=y->pred || x->kind!=y->kind || x->def_block!=y->def_block ||
        x->definition!=y->definition || x->value!=y->value || x->type!=y->type || x->backedge!=y->backedge)
      return false;
  }
  return true;
}

/* Revalidate provenance and shape against the current function. The snapshot
 * describes value identity only, not a deep copy of expression semantics.
 * Discard analyses of a producer's expression after any IR mutation; this
 * helper cannot make cached facts about that expression current again. */
static inline bool air_cfg_phi_operands_current(const AirFunction *f,
                                                  const AirCfgPhiOperands *old) {
  AirCfgPhiOperands now;
  return old && old->owner==f && air_cfg_query_phi_operands(f,old->join,old->read,&now) &&
         air_cfg_same_phi_operands(old,&now);
}

#define AIR_REWRITE_CFG_PHI_OPERANDS 1
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_cfg_optin.h>
#else
#include "bootstrap/rewrite_cfg_optin.h"
#endif
#undef AIR_REWRITE_CFG_PHI_OPERANDS
