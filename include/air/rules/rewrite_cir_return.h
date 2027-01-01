/* Canonical C optimizer rules. Inventory: docs/optimizer-rules.tsv. */
#include <air/rule_stats.h>
/* C23 source-native terminal diamond. */
static inline bool cir_rewrite_terminal_truth(CirFn *f, CirTerminalFacts *facts,
                                              CirId source) {
  CirCheckedReturn plan;
  if (!cir_match_terminal_branch(f, source, &plan)) return false;
  /* return_terminal_truth: match exactly the proven arm polarity. */
  if (cir_prove_boolean_return_arms(f, facts, &plan, false)) {
    if (!cir_commit_return_truth(f, &plan, false)) return false;
    air_rule_hit(AIR_RULE_STAT_return_terminal_truth);
    return true;
  }
  /* return_terminal_falsehood: match exactly the proven arm polarity. */
  if (cir_prove_boolean_return_arms(f, facts, &plan, true)) {
    if (!cir_commit_return_truth(f, &plan, true)) return false;
    air_rule_hit(AIR_RULE_STAT_return_terminal_falsehood);
    return true;
  }
  return false;
}
