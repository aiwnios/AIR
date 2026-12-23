/* Verify DSL admission separately from algebraic correctness. */
#undef NDEBUG
/* The bootstrap variant runs this same oracle against the checked-in
 * AIRRules snapshot instead of the build-tree generated C. */
#if defined(AIR_FORCE_BOOTSTRAP_RULES) && AIR_FORCE_BOOTSTRAP_RULES
#undef AIR_USE_GENERATED_REWRITE_RULES
#endif
#include <assert.h>
#include "../src/rules/integer_rhs.h"

static AirIntegerRhsRewrite reference(AirOp op, uint64_t rhs, uint64_t mask) {
  if (!rhs) {
    switch (op) {
    case AIR_ADD: case AIR_SUB: case AIR_OR: case AIR_XOR:
    case AIR_SHL: case AIR_SHR: case AIR_SAR: return AIR_RHS_LHS;
    case AIR_MUL: case AIR_AND: case AIR_UMULHI: return AIR_RHS_ZERO;
    default: break;
    }
  }
  if (rhs == 1) {
    switch (op) {
    case AIR_MUL: case AIR_UDIV: case AIR_SDIV: return AIR_RHS_LHS;
    case AIR_UMOD: case AIR_SMOD: case AIR_UMULHI: return AIR_RHS_ZERO;
    default: break;
    }
  }
  if (rhs == mask && op == AIR_AND) return AIR_RHS_LHS;
  if (rhs == mask && op == AIR_OR) return AIR_RHS_ALL_BITS;
  if (rhs == mask && op == AIR_XOR) return AIR_RHS_NOT_LHS;
  if (rhs == mask && op == AIR_MUL) return AIR_RHS_NEG_LHS;
  return AIR_RHS_NO_RULE;
}

static uint64_t original(AirOp op, uint64_t x, uint64_t c) {
  switch (op) {
  case AIR_ADD: return x + c;
  case AIR_SUB: return x - c;
  case AIR_MUL: return x * c;
  case AIR_AND: return x & c;
  case AIR_OR: return x | c;
  case AIR_XOR: return x ^ c;
  case AIR_SHL: case AIR_SHR: case AIR_SAR:
    assert(c == 0);
    return x;
  case AIR_UDIV: case AIR_SDIV:
    assert(c == 1);
    return x;
  case AIR_UMOD: case AIR_SMOD:
    assert(c == 1);
    return 0;
  case AIR_UMULHI:
    /* High half of x*c is zero for c in {0,1}. */
    assert(c <= 1);
    return 0;
  default: assert(!"rule should not match"); return 0;
  }
}

int main(void) {
  const uint64_t masks[] = {1, 0xff, 0xffff, UINT32_MAX, UINT64_MAX};
  for (size_t w = 0; w < sizeof masks / sizeof masks[0]; ++w) {
    uint64_t mask = masks[w];
    const uint64_t constants[] = {0, 1, 2, 7, mask - 1, mask};
    for (unsigned opc = 0; opc < AIR_OP_COUNT; ++opc) {
      AirOp op = (AirOp)opc;
      for (size_t i = 0; i < sizeof constants / sizeof constants[0]; ++i) {
        uint64_t c = constants[i] & mask;
        AirIntegerRhsRewrite r = air_integer_rhs_rewrite(op, c, mask);
        assert(r == reference(op, c, mask));
        if (r == AIR_RHS_NO_RULE) continue;
        for (uint64_t k = 0; k < 4096; ++k) {
          uint64_t x = k * UINT64_C(0x9e3779b97f4a7c15) & mask;
          if (k == 4095) x = mask;
          /* Unary aliases are exact modulo the mask: the carrier may keep
           * bits above the type width, which no consumer of this width sees. */
          uint64_t repl = r == AIR_RHS_LHS ? x : r == AIR_RHS_ZERO ? 0 :
                          r == AIR_RHS_NOT_LHS ? (~x & mask) :
                          r == AIR_RHS_NEG_LHS ? ((UINT64_C(0) - x) & mask) : mask;
          assert(repl == (original(op, x, c) & mask));
        }
      }
    }
  }
  /* This target enables AIR_RULES_STATS: the generated matcher counters
   * are real per-rule storage, not a no-op spelling. */
  assert(air_rule_hit_count(AIR_RULE_STAT_add_with_zero_rhs) != 0);
  assert(air_rule_hit_count(AIR_RULE_STAT_mul_with_zero_rhs) != 0);
  assert(air_rule_hit_count(AIR_RULE_STAT_multiply_by_one) != 0);
}
