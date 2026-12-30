/* Native AIR entry-point dispatcher, between generic optimization and
 * scheduling. Keep the existing direct, bridge and literal fallback paths. */
#include "air/cfg_repeated_test.h"
#include "air/cfg_loop_idiom.h"
#include "air/cfg_phi_branch.h"
#include "air/cfg_bridge_branch.h"
#include "air/cfg_loop_test.h"
#include "air/cfg_phi_merge.h"

typedef struct {
  unsigned source,via,later;
  AirCfgEdgeKind arm;
} AirSlotBridgeCandidate;

/* O(1) shape gate, not evidence about reachability, effects or single entry. */
static inline bool air_slot_bridge_candidate(const AirFunction *f,unsigned source,unsigned via,
                                        AirCfgEdgeKind arm,AirSlotBridgeCandidate *out) {
  const AirBlock *mid=&f->block[via];
  if (!via || mid->start==mid->end || (mid->exit!=AIR_NEXT && mid->exit!=AIR_JMP))
    return false;
  unsigned later=mid->exit==AIR_NEXT?via+1:mid->target;
  if (!later || later>=f->nb || f->block[later].exit!=AIR_JNZ ||
      f->block[later].target==later+1)
    return false;
  AirEdgeTest earlier,query;
  if (!air_edge_test(f,&f->block[source],&earlier) ||
      !air_edge_test(f,&f->block[later],&query) ||
      f->v[earlier.id].imm!=f->v[query.id].imm)
    return false;
  *out=(AirSlotBridgeCandidate){source,via,later,arm};
  return true;
}

/* A merge is committed only when it makes the source terminator
 * unconditional: one explicit JNZ arm retargets onto its own fallthrough
 * bridge, so the branch and its compare disappear. Any other merge is left
 * for an explicit caller. */
static void air_rewrite_phi_edges(AirFunction *f, AirAllocation *a) {
  if (!f->nvars || f->nb < 4 || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nv > AIR_CFG_TRANSFER_LIMIT || f->nasms || f->npins || f->ncalls ||
      f->nswitches || f->has_setjmp || f->x64_gnu_setjmp) return;
  AirCfg cfg;
  uint64_t pred[AIR_CFG_MAX_BLOCKS];
  if (!air_cfg_analyze_predecessors(f,&cfg,pred)) return;
  for (unsigned head=1;head<f->nb;head++) {
    const AirBlock *hb=&f->block[head];
    if (hb->exit!=AIR_JNZ) continue;
    for (unsigned read=hb->start;read<hb->end;read++) {
      if (f->v[read].op!=AIR_VGET) continue;
      uint64_t work=pred[head];
      while (work) {
        unsigned from=air_cfg_take(&work);
        const AirBlock *fb=&f->block[from];
        unsigned bridge = fb->exit == AIR_JNZ ? air_jnz_false(fb, from) : f->nb;
        if (bridge>=f->nb || !(pred[head]&air_cfg_bit(bridge)) ||
            fb->exit!=AIR_JNZ || fb->target!=head) continue;
        AirCfgPhiMerge proof;
        if (!air_cfg_prove_phi_merge(f,head,read,from,bridge,&proof)) continue;
        if (!air_cfg_commit_phi_merge(f,&proof)) continue;
        AirBlock *b=&f->block[from];
        unsigned b_ft = air_jnz_false(b, from);
        if (b->exit==AIR_JNZ && b->target==b_ft) {
          b->exit = (b_ft == from + 1) ? AIR_NEXT : AIR_JMP;
          b->target = (b->exit == AIR_NEXT) ? 0 : b_ft;
          b->result = 0;
          air_block_clear_jnz_false(b);
        }
        air_liveness_block(f,a,b);
        return;
      }
    }
  }
}

/* Prefer direct repeated tests and the existing single-entry bridge. In
 * the remaining join candidates, spend at most one additional attempt on
 * a forwarded repeated test without dropping the existing literal fallback.
 * The one-attempt budget is shared across repeated tests, bridges and a
 * literal comparison with at least two explicit or physical inputs.
 * These are structural cost gates, not proofs of reachability or effects. */
static void air_rewrite_slot_branches(AirFunction *f, AirAllocation *a) {
  if (!f->nvars || f->nb < 4 || f->nb > AIR_CFG_MAX_BLOCKS ||
      f->nv > AIR_CFG_REPEATED_TEST_VALUES || f->nasms || f->npins ||
      f->ncalls || f->nswitches || f->has_setjmp || f->x64_gnu_setjmp)
    return;
  uint64_t once=0, multiple=0, all_once=0, all_multiple=0, forwarded=0;
  AirSlotBridgeCandidate bridge={.source=AIR_CFG_NO_BLOCK};
  for (unsigned k=0;k<f->nb;k++) {
    const AirBlock *b=&f->block[k];
    uint64_t edges=0;
    if (b->exit==AIR_NEXT && k+1<f->nb) edges=air_cfg_bit(k+1);
    else if (b->exit==AIR_JNZ) {
      unsigned ft = air_jnz_false(b, k);
      if (ft<f->nb) edges=air_cfg_bit(ft);
    }
    if ((b->exit==AIR_JMP || b->exit==AIR_JNZ) && b->target<f->nb)
      edges|=air_cfg_bit(b->target);
    all_multiple|=all_once&edges;
    all_once|=edges;
    if (b->exit==AIR_NEXT || b->exit==AIR_JMP) forwarded|=edges;
    if (b->exit!=AIR_JNZ || b->target>=f->nb || b->target==air_jnz_false(b,k)) continue;
    multiple|=once&edges;
    once|=edges;
    if (bridge.source==AIR_CFG_NO_BLOCK && !f->skip_verify &&
        !air_slot_bridge_candidate(f,k,b->target,AIR_CFG_EDGE_TAKEN,&bridge))
      (void)air_slot_bridge_candidate(f,k,k+1,AIR_CFG_EDGE_NOT_TAKEN,&bridge);
  }
  while (multiple) {
    unsigned join=air_cfg_take(&multiple);
    AirEdgeTest test;
    if (join && f->block[join].exit==AIR_JNZ && air_edge_test(f,&f->block[join],&test)) {
      if (!air_rewrite_repeated_test_join(f,a,join)) {
        (void)air_rewrite_loop_test(f,a,join);
      }
      air_rewrite_phi_edges(f,a);
      return;
    }
  }
  if (bridge.source!=AIR_CFG_NO_BLOCK) {
    (void)air_rewrite_bridge_branch(f,a,bridge.source,bridge.arm,bridge.via,bridge.later);
    air_rewrite_phi_edges(f,a);
    return;
  }
  /* skip_verify elides redundant verifier work, not the join optimization.
   * Candidate discovery is structural; the one admitted attempt still
   * validates the function, proves all incoming arms, and rechecks on commit. */
  uint64_t maybe_forwarded=all_multiple&forwarded;
  while (all_multiple) {
    unsigned join=air_cfg_take(&all_multiple);
    AirEdgeTest repeated;
    if ((maybe_forwarded&air_cfg_bit(join)) && join && f->block[join].exit==AIR_JNZ &&
        air_edge_test(f,&f->block[join],&repeated)) {
      maybe_forwarded=0;
      if (air_rewrite_repeated_test_join(f,a,join)) return;
    }
    AirCfgPhiTest test;
    if (air_cfg_match_phi_test(f,join,&test)) {
      if (!air_rewrite_phi_literal_branch(f,a,join)) {
        (void)air_rewrite_loop_test(f,a,join);
      }
      air_rewrite_phi_edges(f,a);
      return;
    }
  }
  air_rewrite_phi_edges(f,a);
}
