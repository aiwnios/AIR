#ifndef AIR_INTERNAL_INTEGER_IDENTITY_RULES_H
#define AIR_INTERNAL_INTEGER_IDENTITY_RULES_H

#include "air/ir.h"
#include "air/rule_stats.h"

#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#define AIR_INTEGER_GENERATED_RULES <air/rules/rewrite_expr.inc>
#else
#define AIR_INTEGER_GENERATED_RULES "air/bootstrap/rewrite_expr.inc"
#endif

typedef enum {
  AIR_EQUAL_NO_RULE, AIR_EQUAL_LHS, AIR_EQUAL_ZERO
} AirIntegerEqualRewrite;

typedef enum {
  AIR_ZERO_LHS_NO_RULE, AIR_ZERO_LHS_ZERO, AIR_ZERO_LHS_NEG_RHS
} AirIntegerZeroLhsRewrite;

/* Guard/replacement pairs form a closed schema. An unlisted pair cannot
 * expand, and a duplicate opcode in a family gives duplicate case labels.
 * In particular, reusing an existing value requires matching its width;
 * cancellation can synthesize a fresh result-width zero. */
static inline AirIntegerEqualRewrite
air_integer_equal_rewrite(AirOp op, unsigned lhs_width, unsigned result_width) {
  switch (op) {
#define AIR_INTEGER_EQUAL_CASES
#include AIR_INTEGER_GENERATED_RULES
#undef AIR_INTEGER_EQUAL_CASES
  default: return AIR_EQUAL_NO_RULE;
  }
}

static inline AirIntegerZeroLhsRewrite
air_integer_zero_lhs_rewrite(AirOp op, unsigned rhs_width, unsigned result_width) {
  if (rhs_width != result_width) return AIR_ZERO_LHS_NO_RULE;
  switch (op) {
#define AIR_INTEGER_ZERO_LHS_CASES
#include AIR_INTEGER_GENERATED_RULES
#undef AIR_INTEGER_ZERO_LHS_CASES
  default: return AIR_ZERO_LHS_NO_RULE;
  }
}

/* Called for AIR_MUL with a width-masked constant RHS after simple RHS
 * rules. A zero return means no reduction: x * 1 is handled earlier. */
static inline unsigned air_integer_mul_pow2_shift(uint64_t rhs, unsigned width) {
  (void)rhs;
  (void)width;
#define AIR_INTEGER_MUL_POW2
#include AIR_INTEGER_GENERATED_RULES
#undef AIR_INTEGER_MUL_POW2
  return 0;
}

#undef AIR_INTEGER_GENERATED_RULES

#endif
