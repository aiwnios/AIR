/* Canonical C optimizer rules. Inventory: docs/optimizer-rules.tsv. */
#include <air/rule_stats.h>
/* private_byte_loop_copy: called only by the explicit C23 source-native pilot. */
static inline bool cir_rewrite_private_byte_copy(CirFn *f, const CirCopyFacts *facts,
                                                 CirId head) {
  CirByteCopyRange range;
  if (!cir_match_private_byte_loop(f, facts, head, &range)) return false;
  if (!cir_prove_private_byte_copy(f, facts, &range)) return false;
  cir_commit_private_byte_copy(f, &range);
  air_rule_hit(AIR_RULE_STAT_private_byte_loop_copy);
  return true;
}
/* restrict_byte_loop_copy: source-qualified pair and sealed five-block proof. */
static inline bool cir_rewrite_restrict_byte_copy(CirFn *f, CirId head) {
  CirByteCopyRange range;
  if (!cir_prove_restrict_byte_copy(f, head, &range)) return false;
  cir_commit_restrict_byte_copy(f, &range);
  air_rule_hit(AIR_RULE_STAT_restrict_byte_loop_copy);
  return true;
}
/* fixed_byte_loop_fill: one sealed native C23 byte-fill wrapper. */
static inline bool cir_rewrite_fixed_byte_fill(CirFn *f, CirId head) {
  CirByteFillRange range;
  if (!cir_prove_fixed_byte_fill(f, head, &range)) return false;
  cir_commit_fixed_byte_fill(f, &range);
  air_rule_hit(AIR_RULE_STAT_fixed_byte_loop_fill);
  return true;
}
