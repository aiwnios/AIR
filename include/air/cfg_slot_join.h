/* Explicit checked AIR slot joins. No new SSA form or default pass. */
#pragma once
#include "cfg_edge_transfer.h"

typedef struct {
  const AirFunction *owner;
  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
} AirCfgSlotJoinGraph;

/* One validated, effect-gated graph may serve multiple candidates without
 * another CFG walk. Discard it on any mutation; failure clears the owner. */
static inline bool air_cfg_open_slot_join_graph_mode(const AirFunction *f,AirCfgSlotJoinGraph *g,
                                                      bool retain_volatile) {
  if (!g) return false;
  g->owner=NULL;
  if (!air_cfg_slot_graph_supported_mode(f,retain_volatile) ||
      !air_cfg_analyze_predecessors(f,&g->cfg,g->pred))
    return false;
  g->owner=f;
  return true;
}

static inline bool air_cfg_open_slot_join_graph(const AirFunction *f,AirCfgSlotJoinGraph *g) {
  return air_cfg_open_slot_join_graph_mode(f,g,false);
}

typedef enum {
  AIR_CFG_SLOT_JOIN_UNSUPPORTED,
  AIR_CFG_SLOT_JOIN_UNREACHABLE,
  AIR_CFG_SLOT_JOIN_ENTRY,
  AIR_CFG_SLOT_JOIN_DUPLICATE,
  AIR_CFG_SLOT_JOIN_INHERITED,
  AIR_CFG_SLOT_JOIN_UNKNOWN_VALUE,
  AIR_CFG_SLOT_JOIN_DIFFERENT,
  AIR_CFG_SLOT_JOIN_EQUAL,
} AirCfgSlotJoinStatus;

typedef struct {
  uint64_t arms[AIR_CFG_EDGE_NOT_TAKEN+1]; /* Reachable physical sources, by edge kind. */
  unsigned target,slot;
  AirType type;
  uint64_t bits; /* Only meaningful for AIR_CFG_SLOT_JOIN_EQUAL. */
} AirCfgSlotJoin;

/* Meet actual last-VSET facts for every reachable physical arm. Unreachable
 * source blocks do not contribute. Entry contains an additional implicit
 * invocation path and never yields equality, even with a known backedge.
 * On any unknown arm, do not summarize other inputs as a complete conflict
 * or equality. DUPLICATE > INHERITED > UNKNOWN_VALUE take precedence when
 * rejections overlap. Only EQUAL/DIFFERENT fill out. */
static inline AirCfgSlotJoinStatus air_cfg_query_slot_join(const AirCfgSlotJoinGraph *g,
                                                           unsigned target,unsigned slot,
                                                           AirCfgSlotJoin *out) {
  if (!g || !g->owner || !out) return AIR_CFG_SLOT_JOIN_UNSUPPORTED;
  const AirFunction *f=g->owner;
  if (target>=f->nb || target>=AIR_CFG_MAX_BLOCKS || slot>=f->nvars ||
      !air_cfg_transfer_type(f->vars[slot].type))
    return AIR_CFG_SLOT_JOIN_UNSUPPORTED;
  if (!(g->cfg.reachable&air_cfg_bit(target))) return AIR_CFG_SLOT_JOIN_UNREACHABLE;
  if (!target) return AIR_CFG_SLOT_JOIN_ENTRY;

  uint64_t work=g->pred[target];
  if (!work) return AIR_CFG_SLOT_JOIN_UNSUPPORTED;
  AirCfgSlotJoin sum={.target=target,.slot=slot,.type=f->vars[slot].type};
  bool inherited=false,unknown=false,different=false,have=false;
  while (work) {
    unsigned src=air_cfg_take(&work);
    if (src>=f->nb) return AIR_CFG_SLOT_JOIN_UNSUPPORTED;
    const AirBlock *b=&f->block[src];
    if (b->exit==AIR_JNZ && b->target==target && air_jnz_false(b,src)==target)
      return AIR_CFG_SLOT_JOIN_DUPLICATE;
    AirCfgEdgeFact edge;
    if (!air_cfg_query_edge(f,&g->cfg,src,target,&edge))
      return AIR_CFG_SLOT_JOIN_UNSUPPORTED;
    sum.arms[edge.kind]|=air_cfg_bit(src);
    AirCfgSlotInput input;
    if (!air_cfg_find_slot_input(f,&edge,slot,&input)) {
      inherited=true;
      continue;
    }
    const AirValue *v=&f->v[input.value];
    if (v->op!=AIR_IMM) {
      unknown=true;
      continue;
    }
    if (!have) { sum.bits=v->imm; have=true; }
    else if (sum.bits!=v->imm) different=true;
  }
  if (inherited) return AIR_CFG_SLOT_JOIN_INHERITED;
  if (unknown || !have) return AIR_CFG_SLOT_JOIN_UNKNOWN_VALUE;
  if (different) sum.bits=0;
  *out=sum;
  return different?AIR_CFG_SLOT_JOIN_DIFFERENT:AIR_CFG_SLOT_JOIN_EQUAL;
}

typedef struct {
  const AirFunction *owner;
  AirCfgSlotJoin join;
  unsigned read;
} AirCfgSlotJoinRead;

/* A true join (at least two predecessors) supplies exactly one value to
 * this upward-exposed VGET. A redefinition in the target ends the input's
 * lifetime, so a later VGET needs a different, block-local decision. */
static inline bool air_cfg_prove_join_read(const AirCfgSlotJoinGraph *g,unsigned target,
                                           unsigned read,AirCfgSlotJoinRead *out) {
  if (!g || !g->owner || !out || target>=g->owner->nb || target>=AIR_CFG_MAX_BLOCKS)
    return false;
  const AirFunction *f=g->owner;
  const AirBlock *b=&f->block[target];
  uint64_t pred=g->pred[target];
  if (!(pred&(pred-1)) || read<b->start || read>=b->end || f->v[read].op!=AIR_VGET)
    return false;
  unsigned slot=(unsigned)f->v[read].imm;
  for (unsigned i=b->start;i<read;i++)
    if (f->v[i].op==AIR_VSET && f->v[i].imm==slot) return false;
  AirCfgSlotJoin join;
  if (air_cfg_query_slot_join(g,target,slot,&join)!=AIR_CFG_SLOT_JOIN_EQUAL) return false;
  *out=(AirCfgSlotJoinRead){f,join,read};
  return true;
}

static inline bool air_cfg_commit_join_read(AirFunction *f,const AirCfgSlotJoinRead *p) {
  AirCfgSlotJoinGraph g;
  AirCfgSlotJoinRead now;
  if (!p || p->owner!=f || !air_cfg_open_slot_join_graph(f,&g) ||
      !air_cfg_prove_join_read(&g,p->join.target,p->read,&now) ||
      p->join.slot!=now.join.slot || p->join.type!=now.join.type || p->join.bits!=now.join.bits)
    return false;
  for (unsigned k=0;k<=AIR_CFG_EDGE_NOT_TAKEN;k++)
    if (p->join.arms[k]!=now.join.arms[k]) return false;

  /* Lower the read in place. Its users keep the same block-local value ID
   * and source line. This updates neither a CFG edge nor any other slot. */
  AirValue *v=&f->v[now.read];
  *v=(AirValue){.op=AIR_IMM,.type=now.join.type,.imm=now.join.bits,.line=v->line};
  if (f->vars[now.join.slot].uses) f->vars[now.join.slot].uses--;
  return true;
}
