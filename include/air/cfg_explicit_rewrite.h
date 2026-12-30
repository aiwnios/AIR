/* Explicit, opt-in CFG rule entry points. Not used by default optimization. */
#pragma once
#include <stdbool.h>
#include "block_cfg.h"

enum { AIR_CFG_BYPASS_MAX_VALUES = 1024 };

/* A named edge is not just a pair of blocks: its physical false edge and
 * the live block-local condition distinguish it from the other JNZ arm. */
typedef struct {
  unsigned src, via, otherwise, condition;
  AirType condition_type;
} AirCfgTakenEdge;

static inline bool air_cfg_read_named_taken(const AirFunction *f, unsigned src,
                                            AirCfgTakenEdge *out) {
  /* This works on owned, in-memory AIR only. Fail closed on metadata or
   * hidden control that this proof cannot update. There is no default scan. */
  if (!f || !f->block || !f->v || !f->nb || f->nb>AIR_CFG_MAX_BLOCKS ||
      !f->nv || f->nv>AIR_CFG_BYPASS_MAX_VALUES || src>=f->nb ||
      src+1>=f->nb || !out || f->nasms || f->npins || f->nswitches ||
      f->nswitch_cases || f->has_setjmp || f->x64_gnu_setjmp ||
      f->block_counts || f->branch_prob || f->x64_cfi || f->x64_debug ||
      f->x64_place_raw || f->e2k_blocks || f->e2k_stats)
    return false;

  const AirBlock *b=&f->block[src];
  if (b->exit!=AIR_JNZ || b->target>=f->nb || b->target==src ||
      b->target==air_jnz_false(b,src) || b->result>=f->nv || b->result<b->start || b->result>=b->end)
    return false;
  AirType ty=f->v[b->result].type;
  if (ty!=AIR_BOOL && !air_int_width(ty)) return false;
  *out=(AirCfgTakenEdge){src,b->target,src+1,b->result,ty};
  return true;
}

/* Source, false successor and condition must still be the same active edge.
 * Generated code consumes this proof immediately, never caches CFG facts. */
static inline bool air_cfg_same_taken(const AirFunction *f, const AirCfgTakenEdge *e) {
  return f && f->block && f->v && e && e->src<f->nb && e->otherwise==e->src+1 &&
         e->otherwise<f->nb && e->via<f->nb && e->condition<f->nv &&
         f->block[e->src].exit==AIR_JNZ &&
         f->block[e->src].target==e->via &&
         f->block[e->src].result==e->condition &&
         f->v[e->condition].type==e->condition_type;
}

/* Prove the skipped block is transparent before collecting structural facts.
 * cfg is usable only on success and only on this same, unmodified function.
 * The generated rule queries one incoming arm and the outgoing backedge. */
static inline bool air_cfg_prepare_transparent_natural_loop(const AirFunction *f,
                                                            const AirCfgTakenEdge *edge,
                                                            AirCfg *cfg,unsigned *head) {
  if (!air_cfg_same_taken(f,edge) || !cfg || !head) return false;
  const AirBlock *via=&f->block[edge->via];
  unsigned dst=via->target;
  if (via->exit!=AIR_JMP || via->start!=via->end || via->line ||
      dst>=f->nb || dst==edge->src || dst==edge->via || dst==edge->otherwise)
    return false;
  if ((f->ncalls && !f->calls) || (f->ncall_args && !f->call_args) ||
      (f->nvars && !f->vars) || !air_valid(f))
    return false;
  for(unsigned k=0;k<f->nb;k++)
    if(f->block[k].exit==AIR_JMPI)return false;
  for(unsigned i=0;i<f->nv;i++)
    if(f->v[i].op==AIR_LADDR)return false;

  if (!air_cfg_analyze(f,cfg)) return false;
  uint64_t header=air_cfg_bit(dst);
  uint64_t pair=air_cfg_bit(edge->src)|air_cfg_bit(edge->via);
  if (!(cfg->headers&header) || (cfg->members[dst]&pair)!=pair ||
      !(air_cfg_dominator_chain(cfg,edge->src)&header))
    return false;

  /* No unique predecessor is required. AIR SSA is block-local, and the
   * bypassed block executes no values, writes no slots and only jumps.
   * Other predecessors continue visiting it, and all live slots arrive at
   * the header unchanged on the selected edge. No edge args/PHIs are invented. */
  *head=dst;
  return true;
}

/* Consumes facts from the immediate prep/query sequence. Recheck the
 * specific arms and skipped block before mutating; neither a different
 * predecessor nor a forward/layout-only jump can authorize this edit. */
static inline bool air_cfg_commit_checked_loop(AirFunction *f,const AirCfgTakenEdge *edge,
                                               const AirCfgEdgeFact *incoming,
                                               const AirCfgEdgeFact *latch) {
  if (!air_cfg_same_taken(f,edge) || !incoming || !latch ||
      incoming->from!=edge->src || incoming->to!=edge->via || incoming->kind!=AIR_CFG_EDGE_TAKEN ||
      latch->from!=edge->via || latch->kind!=AIR_CFG_EDGE_JUMP || !latch->backedge)
    return false;
  unsigned head=latch->to;
  if (head>=f->nb || head==edge->src || head==edge->via || head==edge->otherwise)
    return false;
  const AirBlock *via=&f->block[edge->via];
  if (via->exit!=AIR_JMP || via->target!=head || via->start!=via->end || via->line)
    return false;
  f->block[edge->src].target=head;
  return true;
}

#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_cfg_optin.h>
#else
#include "bootstrap/rewrite_cfg_optin.h"
#endif
