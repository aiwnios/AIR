#ifndef AIR_INTERNAL_INTEGER_RHS_RULES_H
#define AIR_INTERNAL_INTEGER_RHS_RULES_H

#include "air/ir.h"
#include "air/rule_stats.h"

#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#define AIR_INTEGER_RHS_GENERATED <air/rules/rewrite_expr.inc>
#else
#define AIR_INTEGER_RHS_GENERATED "air/bootstrap/rewrite_expr.inc"
#endif

typedef enum {
  AIR_RHS_NO_RULE, AIR_RHS_LHS, AIR_RHS_ZERO, AIR_RHS_ALL_BITS,
  AIR_RHS_NOT_LHS, AIR_RHS_NEG_LHS
} AirIntegerRhsRewrite;

/* Compile the declarative rule groups into constant-size switch dispatch.
 * There is no runtime rule interpreter or additional bootstrap tool. */
static inline AirIntegerRhsRewrite
air_integer_rhs_rewrite(AirOp op, uint64_t rhs, uint64_t mask) {
  if (!rhs) {
    switch (op) {
#define AIR_INTEGER_RHS_ZERO_CASES
#include AIR_INTEGER_RHS_GENERATED
#undef AIR_INTEGER_RHS_ZERO_CASES
    default: break;
    }
  }
  if (rhs == 1) {
    switch (op) {
#define AIR_INTEGER_RHS_ONE_CASES
#include AIR_INTEGER_RHS_GENERATED
#undef AIR_INTEGER_RHS_ONE_CASES
    default: break;
    }
  }
  /* For a one-bit value ONE and ALL_BITS coincide, but distinct ops
   * can still match the latter group if the former had no rule. */
  if (rhs == mask) {
    switch (op) {
#define AIR_INTEGER_RHS_ALL_BITS_CASES
#include AIR_INTEGER_RHS_GENERATED
#undef AIR_INTEGER_RHS_ALL_BITS_CASES
    default: break;
    }
  }
  return AIR_RHS_NO_RULE;
}

#undef AIR_INTEGER_RHS_GENERATED

#endif
