/* Canonical C optimizer rules. Inventory: docs/optimizer-rules.tsv. */
#include <air/rule_stats.h>
#if defined(AIR_REWRITE_CFG_REPEATED_TEST)
/* repeated_test_join: explicit entry point. */
static inline int air_rewrite_repeated_test_join(AirFunction *f, AirAllocation *a,
                                                  unsigned head) {
  if (!f || !f->block || head>=f->nb || f->block[head].exit!=AIR_JNZ) return 0;
  unsigned condition=f->block[head].result;
  AirCfgRepeatedTest proof;
  if (!air_cfg_prove_repeated_test(f,head,&proof) || proof.old_result!=condition) return 0;
  if (!air_cfg_commit_repeated_test(f,a,&proof)) return 0;
  air_rule_hit(AIR_RULE_STAT_repeated_test_join);
  return 1;
}
#elif defined(AIR_REWRITE_CFG_BRIDGE_BRANCH)
/* bridge_slot_branch: one preselected source arm, without searching for another. */
static inline bool air_rewrite_bridge_branch(AirFunction *f, AirAllocation *a,
                                             unsigned src, AirCfgEdgeKind arm,
                                             unsigned via, unsigned later) {
  if (!f || !a || !a->last || a->cap<f->nv) return false;
  AirCfgSlotJoinGraph graph;
  AirCfgBridgeBranch proof;
  if (!air_cfg_open_slot_join_graph_mode(f,&graph,true) ||
      !air_cfg_prove_bridge_branch(&graph,src,arm,&proof) ||
      proof.first.to!=via || proof.through.to!=later ||
      !air_cfg_commit_bridge_branch_mode(f,&proof,true)) return false;
  air_rule_hit(AIR_RULE_STAT_bridge_slot_branch);
  air_liveness_block(f,a,&f->block[later]);
  return true;
}
#elif defined(AIR_REWRITE_CFG_PHI_OPERANDS)
/* match_phi_operands: observational match; neither values nor edges are edited. */
static inline bool air_match_phi_operands(const AirFunction *f,unsigned head,unsigned read,
                                           AirCfgPhiOperands *out) {
  if (!air_cfg_query_phi_operands(f,head,read,out)) return false;
  air_rule_hit(AIR_RULE_STAT_match_phi_operands);
  return true;
}
/* match_named_phi_pair: exact named incoming edges, never an array prefix. */
static inline bool air_match_named_phi_pair(const AirFunction *f, unsigned head, unsigned read, unsigned first, unsigned second,
                                             unsigned *first_value, unsigned *second_value) {
  AirCfgPhiOperands operands;
  AirCfgPhiOperand rows[2];
  unsigned preds[2] = {first, second};
  if (!f || !first_value || !second_value ||
      !air_cfg_query_phi_operands(f, head, read, &operands) ||
      !air_cfg_phi_named(&operands, preds, 2, rows)) return false;
  *first_value = rows[0].value;
  *second_value = rows[1].value;
  air_rule_hit(AIR_RULE_STAT_match_named_phi_pair);
  return true;
}
/* match_named_phi_triple: exact named incoming edges, never an array prefix. */
static inline bool air_match_named_phi_triple(const AirFunction *f, unsigned head, unsigned read, unsigned first, unsigned second, unsigned third,
                                             unsigned *first_value, unsigned *second_value, unsigned *third_value) {
  AirCfgPhiOperands operands;
  AirCfgPhiOperand rows[3];
  unsigned preds[3] = {first, second, third};
  if (!f || !first_value || !second_value || !third_value ||
      !air_cfg_query_phi_operands(f, head, read, &operands) ||
      !air_cfg_phi_named(&operands, preds, 3, rows)) return false;
  *first_value = rows[0].value;
  *second_value = rows[1].value;
  *third_value = rows[2].value;
  air_rule_hit(AIR_RULE_STAT_match_named_phi_triple);
  return true;
}
#elif defined(AIR_REWRITE_CFG_PHI_BRANCH)
/* phi_literal_branch: one preselected join, all incoming values checked. */
static inline bool air_rewrite_phi_literal_branch(AirFunction *f,AirAllocation *a,unsigned head) {
  AirCfgPhiTest test;
  AirCfgPhiOperands operands;
  AirCfgPhiBranch proof;
  if (!air_cfg_match_phi_test(f,head,&test) ||
      !air_cfg_query_phi_operands_for_branch(f,head,test.read,&operands) ||
      !air_cfg_prove_phi_outcomes(f,&test,&operands,&proof)) return false;
  if (!air_cfg_commit_phi_branch(f,a,&proof)) return false;
  air_rule_hit(AIR_RULE_STAT_phi_literal_branch);
  return true;
}
#elif defined(AIR_REWRITE_CFG_LOOP_TEST)
/* fold_repeated_loop_test: explicit entry point; every incoming edge is re-proven. */
static inline bool air_rewrite_loop_test(AirFunction *f, AirAllocation *a,
                                        unsigned head) {
  AirCfgLoopTest proof;
  if (!f || !a || !a->last || a->cap < f->nv ||
      !air_cfg_prove_loop_test(f, head, &proof)) return false;
  if (!air_cfg_commit_loop_test(f, a, &proof)) return false;
  air_rule_hit(AIR_RULE_STAT_fold_repeated_loop_test);
  return true;
}
#elif defined(AIR_REWRITE_CFG_EDGE_SPLIT)
/* split_named_edge: explicit entry point; no default-pass caller. */
static inline bool air_rewrite_edge_split(AirFunction *f, unsigned src, unsigned dst) {
  AirCfgEdgeSplit proof;
  if (!air_cfg_prove_edge_split(f, src, dst, &proof)) return false;
  return air_cfg_commit_edge_split(f, &proof);
}
#elif defined(AIR_REWRITE_CFG_PHI_MERGE)
/* merge_identical_phi_edges: explicit entry point; exact rows are re-proven. */
static inline bool air_rewrite_phi_merge(AirFunction *f, unsigned head, unsigned read,
                                        unsigned from, unsigned bridge) {
  AirCfgPhiMerge proof;
  if (!air_cfg_prove_phi_merge(f, head, read, from, bridge, &proof)) return false;
  return air_cfg_commit_phi_merge(f, &proof);
}
#elif defined(AIR_REWRITE_CFG_MEMORY_LOOP)
/* lower_memory_loop: explicit AIR entry point; the exact proof re-runs before edit. */
static inline bool air_rewrite_memory_idiom(AirFunction *f, unsigned head) {
  AirLoopIdiom idiom;
  if (!air_loop_idiom_match(f, head, &idiom)) return false;
  if (!air_loop_idiom_commit(f, &idiom)) return false;
  air_rule_hit(AIR_RULE_STAT_lower_memory_loop);
  return true;
}
#else
/* natural_taken_bypass: explicit entry point; no default-pass caller. */
static inline bool air_rewrite_natural_taken(AirFunction *f, unsigned source) {
  AirCfgTakenEdge edge;
  if (!air_cfg_read_named_taken(f, source, &edge)) return false;
  AirCfg cfg;
  unsigned header;
  if (!air_cfg_prepare_transparent_natural_loop(f, &edge, &cfg, &header)) return false;
  AirCfgEdgeFact incoming, latch;
  if (!air_cfg_query_edge(f, &cfg, edge.src, edge.via, &incoming) ||
      incoming.kind != AIR_CFG_EDGE_TAKEN) return false;
  if (!air_cfg_query_edge(f, &cfg, edge.via, header, &latch) ||
      latch.kind != AIR_CFG_EDGE_JUMP || !latch.backedge) return false;
  if (!air_cfg_commit_checked_loop(f, &edge, &incoming, &latch)) return false;
  air_rule_hit(AIR_RULE_STAT_natural_taken_bypass);
  return true;
}
#endif
