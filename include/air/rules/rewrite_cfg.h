/* Canonical C optimizer rules. Inventory: docs/optimizer-rules.tsv. */
#include <air/rule_stats.h>
/* forward_empty_jump: ordinary direct jumps only, inside air_thread_jumps.
 * The caller has validated the function and selected its AIR_JMP arm.
 * Resolve once from the frozen cache. Before commit the caller may refine
 * the destination with its separate, existing bounded pure-value proof. */
static inline unsigned air_rewrite_forward_empty_target(const AirBlock *b,
                                                        const unsigned *empty_next) {
  return air_follow_empty(empty_next, b->target);
}

static inline void air_rewrite_commit_direct_jump(const AirFunction *f, unsigned src,
                                                  AirBlock *b, unsigned dst) {
  air_rule_hit(AIR_RULE_STAT_forward_empty_jump);
  b->target = dst;
  if (dst == src + 1 && src + 1 < f->nb) {
    b->exit = AIR_NEXT;
    b->target = 0;
  }
}
