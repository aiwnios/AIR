/* Canonical C optimizer rules. Inventory: docs/optimizer-rules.tsv. */
#include <air/rule_stats.h>
/* cir_private_popcount_loop: guarded private-cell popcount in source-native C23. */
static inline bool cir_rewrite_popcount_loop(CirFn *f, const CirCopyFacts *facts,
                                              CirId head,bool native_bsr) {
  CirPopcountLoop loop;
  if (!cir_match_popcount_loop(f, facts, head, &loop)) return false;
  if (!cir_prove_popcount_loop(f, facts, &loop)) return false;
  loop.native_bsr=native_bsr;
  cir_commit_popcount_loop(f, &loop);
  if(loop.kind!=PC_BIT_LENGTH)air_rule_hit(AIR_RULE_STAT_cir_private_popcount_loop);
#ifdef AIR_CIR_ARITH_IDIOM_STATS
  fprintf(stderr,"ARITH_IDIOM %s %u %u\n",f->name,(unsigned)loop.kind,loop.bits);
#endif
  return true;
}
