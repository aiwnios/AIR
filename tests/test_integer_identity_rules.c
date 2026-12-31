/* Check the declarative guards and the real pre-RA e-graph consumer. */
#undef NDEBUG
/* The bootstrap variant runs this same oracle against the checked-in
 * AIRRules snapshot instead of the build-tree generated C. */
#if defined(AIR_FORCE_BOOTSTRAP_RULES) && AIR_FORCE_BOOTSTRAP_RULES
#undef AIR_USE_GENERATED_REWRITE_RULES
#endif
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include "air/air.h"
#include "air/block_sched.h"
#include "air/block_ir.h"
#include "air/interpret.h"
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#endif
#include "../src/rules/integer_identity.h"

/* Low bits observed by an integer type of any legalized width. */
static uint64_t type_mask(AirType ty) {
  unsigned width=air_int_width(ty);
  return width==64?UINT64_MAX:(UINT64_C(1)<<width)-1;
}

/* Test-only instrumented inputs to the actual generated C fragment. The
 * domain guard must skip the operand reads, and either failed proof must
 * leave the edit destination untouched. */
typedef struct {
  volatile unsigned keys, literals;
} XorProofReads;

static int trace_xor_proofs(unsigned width, AirCc cc,
                            uint64_t key_bits, uint64_t literal_bits,
                            uint64_t *adjusted, XorProofReads *reads) {
#define key (++reads->keys, key_bits)
#define literal (++reads->literals, literal_bits)
#define AIR_INTEGER_XOR_LITERAL_COMPARE
#if defined(AIR_USE_GENERATED_REWRITE_RULES) && AIR_USE_GENERATED_REWRITE_RULES
#include <air/rules/rewrite_expr.inc>
#else
#include "air/bootstrap/rewrite_expr.inc"
#endif
#undef AIR_INTEGER_XOR_LITERAL_COMPARE
#undef key
#undef literal
  return 0;
}

static void check_xor_proof_order(void) {
  XorProofReads reads = {0, 0};
  uint64_t result = UINT64_C(0xfedcba9876543210);
  assert(!trace_xor_proofs(0, AIR_CC_EQ, 0x55, 0x78, &result, &reads));
  assert(reads.keys == 0 && reads.literals == 0 && result == UINT64_C(0xfedcba9876543210));
  assert(!trace_xor_proofs(64, AIR_CC_ULT, 0x55, 0x78, &result, &reads));
  assert(reads.keys == 0 && reads.literals == 0 && result == UINT64_C(0xfedcba9876543210));
  assert(!trace_xor_proofs(64, AIR_CC_EQ, 0x55, UINT64_C(0x8000000000000000),
                          &result, &reads));
  assert(reads.keys != 0 && reads.literals != 0 && result == UINT64_C(0xfedcba9876543210));
  reads.keys = reads.literals = 0;
  assert(trace_xor_proofs(32, AIR_CC_NE, UINT64_C(0xfa00000055), 0x78, &result, &reads));
  assert(reads.keys != 0 && reads.literals != 0 && result == 0x2d);
}

static AirIntegerEqualRewrite equal_reference(AirOp op, unsigned a, unsigned w) {
  switch (op) {
  case AIR_AND: case AIR_OR: return a == w ? AIR_EQUAL_LHS : AIR_EQUAL_NO_RULE;
  case AIR_SUB: case AIR_XOR: return AIR_EQUAL_ZERO;
  default: return AIR_EQUAL_NO_RULE;
  }
}

static AirIntegerZeroLhsRewrite zero_reference(AirOp op, unsigned b, unsigned w) {
  if (b == w) {
    switch (op) {
    case AIR_SHL: case AIR_SHR: case AIR_SAR: return AIR_ZERO_LHS_ZERO;
    case AIR_SUB: return AIR_ZERO_LHS_NEG_RHS;
    default: break;
    }
  }
  return AIR_ZERO_LHS_NO_RULE;
}

static void check_guards(void) {
  const unsigned widths[] = {1, 32, 64};
  for (unsigned widx = 0; widx < AIR_ARRAY_COUNT(widths); ++widx) {
    unsigned width = widths[widx];
    assert(air_integer_mul_pow2_shift(0, width) == 0);
    assert(air_integer_mul_pow2_shift(1, width) == 0);
    assert(air_integer_mul_pow2_shift(6, width) == 0);
    assert(air_integer_mul_pow2_shift(UINT64_MAX, width) == 0);
    for (unsigned sh = 1; sh < 64; ++sh)
      assert(air_integer_mul_pow2_shift(UINT64_C(1) << sh, width) == (sh < width ? sh : 0));
  }
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(widths); ++i)
    for (unsigned j = 0; j < AIR_ARRAY_COUNT(widths); ++j)
      for (unsigned k = 0; k < AIR_OP_COUNT; ++k) {
        AirOp op = (AirOp)k;
        unsigned a = widths[i], w = widths[j];
        assert(air_integer_equal_rewrite(op, a, w) == equal_reference(op, a, w));
        assert(air_integer_zero_lhs_rewrite(op, a, w) == zero_reference(op, a, w));
      }
}

/* Use a second live pure instruction to exercise the production region pass.
 * The final add exposes ZERO as x + 0 => x without relying on rewrite counts
 * alone, and makes retaining vs removing the original operation observable. */
static void check_scheduler(AirOp op, AirType operand, AirType result, unsigned lhs,
                            unsigned rhs, uint64_t imm, AirOp expected_inner,
                            int replaced) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=operand, .imm=0},
    {.op=AIR_ARG, .type=result, .imm=1},
    {.op=AIR_IMM, .type=result, .imm=imm},
    {.op=op, .type=result, .a=lhs, .b=rhs},
    {.op=AIR_ADD, .type=result, .a=3, .b=1}
  };
  AirBlock b = {.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=4};
  uint8_t param_f64[] = {0, 0};
  uint32_t counts[] = {100};
  AirFunction f = {
    .v=v, .nv=AIR_ARRAY_COUNT(v), .vcap=AIR_ARRAY_COUNT(v),
    .block=&b, .nb=1, .bcap=1, .param_f64=param_f64, .argc=2, .is_aot=1,
    .block_counts=counts
  };
  AirSchedStats stats = {0};
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(air_valid(&f));
  assert((stats.egraph_rewrites != 0) == replaced);

  const AirValue *ret = &f.v[b.result];
  if (expected_inner == AIR_IMM) {
    /* The only IMM replacement here is zero; the final addition vanishes. */
    assert(ret->op == AIR_ARG && ret->imm == 1);
  } else {
    if (expected_inner == AIR_NEG && ret->op == AIR_SUB) {
      /* The zero-left SUB became NEG, then add_neg_to_sub canonicalized
       * (-x) + y into y - x. The NEG and its source stay evaluated. */
      assert(f.v[ret->a].op == AIR_ARG && f.v[ret->a].imm == 1);
      assert(f.v[ret->b].op == AIR_ARG && f.v[ret->b].imm == 0);
      return;
    }
    assert(ret->op == AIR_ADD);
    const AirValue *inner = &f.v[ret->a], *other = &f.v[ret->b];
    if (inner->op == AIR_ARG && inner->imm == 1) {
      const AirValue *tmp = inner;
      inner = other;
      other = tmp;
    }
    assert(other->op == AIR_ARG && other->imm == 1);
    assert(inner->op == expected_inner);
    if (expected_inner == AIR_ARG) assert(inner->imm == 0);
    if (op == AIR_MUL && expected_inner == AIR_SHL) {
      const AirValue *arg = &f.v[inner->a], *count = &f.v[inner->b];
      assert(inner->type == result && arg->op == AIR_ARG && arg->imm == 0);
      assert(count->op == AIR_IMM && count->type == result);
      assert(count->imm < 64 && (UINT64_C(1) << count->imm) == imm);
    }
    if (expected_inner == AIR_NEG) {
      const AirValue *arg = &f.v[inner->a];
      assert(arg->op == AIR_ARG && arg->imm == 0);
    }
  }
}

/* These identities remove a consumer, never the independent trap in its
 * producer: shifting zero, cancellation and strength reduction keep a division. */
static void check_trapping_producer(AirOp op) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_UDIV, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=op==AIR_MUL?8:0},
    {.op=op, .type=AIR_U64, .a=(op==AIR_XOR||op==AIR_SUB)?2:3, .b=2},
    {.op=AIR_ADD, .type=AIR_U64, .a=4, .b=0},
    {.op=AIR_ADD, .type=AIR_U64, .a=5, .b=1}
  };
  AirBlock b = {.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=6};
  uint8_t param_f64[] = {0, 0};
  uint32_t counts[] = {100};
  AirFunction f = {
    .v=v, .nv=AIR_ARRAY_COUNT(v), .vcap=AIR_ARRAY_COUNT(v),
    .block=&b, .nb=1, .bcap=1, .param_f64=param_f64, .argc=2, .is_aot=1,
    .block_counts=counts
  };
  AirSchedStats stats = {0};
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(stats.egraph_rewrites != 0 && air_valid(&f));
  unsigned divisions = 0;
  for (unsigned i = 0; i < f.nv; ++i) {
    divisions += f.v[i].op == AIR_UDIV;
    assert(f.v[i].op != op);
  }
  assert(divisions == 1);
  if (op == AIR_MUL) {
    unsigned shifts = 0;
    for (unsigned i = 0; i < f.nv; ++i) {
      if (f.v[i].op != AIR_SHL) continue;
      assert(f.v[f.v[i].a].op == AIR_UDIV);
      assert(f.v[f.v[i].b].op == AIR_IMM && f.v[f.v[i].b].imm == 3);
      shifts++;
    }
    assert(shifts == 1);
  }
}

/* Require the actual scheduler to merge exactly the two guarded adds.
 * Keep div opaque (and trapping) while folding uses of its result. */
static void check_nested_add(AirType inner, AirType result, AirType imm_type,
                             uint64_t first, uint64_t second, uint64_t combined,
                             bool folded) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=inner, .imm=0},
    {.op=AIR_ARG, .type=inner, .imm=1},
    {.op=AIR_ARG, .type=result, .imm=2},
    {.op=AIR_UDIV, .type=inner, .a=0, .b=1},
    {.op=AIR_IMM, .type=imm_type, .imm=first},
    {.op=AIR_ADD, .type=inner, .a=3, .b=4},
    {.op=AIR_IMM, .type=result, .imm=second},
    {.op=AIR_ADD, .type=result, .a=5, .b=6},
    {.op=AIR_ADD, .type=result, .a=7, .b=2}
  };
  AirBlock b = {.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=8};
  uint8_t param_f64[] = {0, 0, 0};
  uint32_t counts[] = {100};
  AirFunction f = {
    .v=v, .nv=AIR_ARRAY_COUNT(v), .vcap=AIR_ARRAY_COUNT(v),
    .block=&b, .nb=1, .bcap=1, .param_f64=param_f64, .argc=3, .is_aot=1,
    .block_counts=counts
  };
  AirSchedStats stats = {0};
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  unsigned adds = 0, divisions = 0;
  bool found_combined = false;
  for (unsigned i = 0; i < f.nv; ++i) {
    adds += f.v[i].op == AIR_ADD;
    divisions += f.v[i].op == AIR_UDIV;
    if (f.v[i].op == AIR_ADD && f.v[i].type == result &&
        f.v[f.v[i].a].op == AIR_UDIV && f.v[f.v[i].b].op == AIR_IMM &&
        f.v[f.v[i].b].imm == combined)
      found_combined = true;
  }
  assert(air_valid(&f) && divisions == 1 && adds == (folded ? 2 : 3));
  assert(found_combined == folded);
}

/* Extension is a bitwise homomorphism: op(ext_n x, ext_n y) == ext_n(op(x,y))
 * only when both extensions have the same kind and byte width. The e-graph
 * keeps the original form available, so extraction must pick the one-extension
 * shape exactly when the generated proof admits the pair. */
static void check_extension_pair(AirOp op, AirOp lhs_ext, AirOp rhs_ext,
                                 unsigned lhs_bytes, unsigned rhs_bytes,
                                 AirType rhs_source, int hoisted) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_ARG, .type=rhs_source, .imm=1},
    {.op=lhs_ext, .type=AIR_U64, .a=0, .aux=(int)lhs_bytes},
    {.op=rhs_ext, .type=AIR_U64, .a=1, .aux=(int)rhs_bytes},
    {.op=op, .type=AIR_U64, .a=2, .b=3},
    {.op=AIR_ADD, .type=AIR_U64, .a=4, .b=0}
  };
  AirBlock b = {.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=5};
  uint8_t param_f64[] = {0, 0};
  uint32_t counts[] = {100};
  AirFunction f = {
    .v=v, .nv=AIR_ARRAY_COUNT(v), .vcap=AIR_ARRAY_COUNT(v),
    .block=&b, .nb=1, .bcap=1, .param_f64=param_f64, .argc=2, .is_aot=1,
    .block_counts=counts
  };
  uint64_t args[] = {UINT64_C(0xdeadbeefcafebabe), UINT64_C(0x0123456789abcdef)};
  uint64_t before = 0;
  assert(air_valid(&f));
  assert(air_interpret_scalar(&f, args, 2, 1000, &before) == AIR_INTERPRET_OK);
  AirSchedStats stats = {0};
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(air_valid(&f));
  uint64_t after = 0;
  assert(air_interpret_scalar(&f, args, 2, 1000, &after) == AIR_INTERPRET_OK);
  assert(before == after);
  unsigned extensions = 0, hoisted_shape = 0;
  for (unsigned i = 0; i < f.nv; ++i) {
    if (f.v[i].op != lhs_ext && f.v[i].op != rhs_ext) continue;
    extensions++;
    if (f.v[i].a < f.nv && f.v[f.v[i].a].op == op) hoisted_shape++;
  }
  assert(extensions == (hoisted ? 1u : 2u));
  assert(hoisted_shape == (hoisted ? 1u : 0u));
}

/* Unary cast rules consumed by the e-graph: boolean SEXT and mixed-kind
 * truncation composition. The inner cast must disappear exactly when the
 * generated proof admits it. */
static void check_unary_cast(AirOp outer, AirOp inner, unsigned inner_bytes,
                             unsigned outer_bytes, int expect_inner_gone) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=inner, .type=AIR_U64, .a=0, .aux=(int)inner_bytes},
    {.op=outer, .type=AIR_U64, .a=1, .aux=(int)outer_bytes},
    {.op=AIR_ADD, .type=AIR_U64, .a=2, .b=0},
  };
  AirBlock b = {.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=3};
  uint8_t param_f64[] = {0};
  uint32_t counts[] = {100};
  AirFunction f = {
    .v=v, .nv=AIR_ARRAY_COUNT(v), .vcap=AIR_ARRAY_COUNT(v),
    .block=&b, .nb=1, .bcap=1, .param_f64=param_f64, .argc=1, .is_aot=1,
    .block_counts=counts
  };
  uint64_t arg = UINT64_C(0xdeadbeefcafebabe), before = 0;
  assert(air_valid(&f));
  assert(air_interpret_scalar(&f, &arg, 1, 1000, &before) == AIR_INTERPRET_OK);
  AirSchedStats stats = {0};
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(air_valid(&f));
  uint64_t after = 0;
  assert(air_interpret_scalar(&f, &arg, 1, 1000, &after) == AIR_INTERPRET_OK);
  assert(before == after);
  unsigned inners = 0, outers = 0;
  for (unsigned i = 0; i < f.nv; ++i) {
    inners += f.v[i].op == inner;
    outers += f.v[i].op == outer;
  }
  assert(outers == 1);
  assert(inners == (expect_inner_gone ? 0u : 1u));
}

/* Boolean is 0/1, so a byte extension of it is the boolean itself. */
static void check_boolean_sext(unsigned bytes, int expect_gone) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_IMM, .type=AIR_U64, .imm=0},
    {.op=AIR_ICMP, .type=AIR_U64, .a=0, .b=1, .aux=AIR_CC_EQ},
    {.op=AIR_SEXT, .type=AIR_U64, .a=2, .aux=(int)bytes},
    {.op=AIR_ADD, .type=AIR_U64, .a=3, .b=0},
  };
  AirBlock b = {.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=4};
  uint8_t param_f64[] = {0};
  uint32_t counts[] = {100};
  AirFunction f = {
    .v=v, .nv=AIR_ARRAY_COUNT(v), .vcap=AIR_ARRAY_COUNT(v),
    .block=&b, .nb=1, .bcap=1, .param_f64=param_f64, .argc=1, .is_aot=1,
    .block_counts=counts
  };
  uint64_t arg = UINT64_C(0xdeadbeefcafebabe), before = 0;
  assert(air_valid(&f));
  assert(air_interpret_scalar(&f, &arg, 1, 1000, &before) == AIR_INTERPRET_OK);
  AirSchedStats stats = {0};
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(air_valid(&f));
  uint64_t after = 0;
  assert(air_interpret_scalar(&f, &arg, 1, 1000, &after) == AIR_INTERPRET_OK);
  assert(before == after);
  unsigned extensions = 0;
  for (unsigned i = 0; i < f.nv; ++i) extensions += f.v[i].op == AIR_SEXT;
  assert(extensions == (expect_gone ? 0u : 1u));
}

/* The interpreter cannot represent an 8-byte extension width, so check the
 * generated guard itself: only a common nonzero 1/2/4-byte width that fits
 * the matched word is admitted, and a rejected proof leaves the output
 * untouched. */
static int trace_extension_pair(unsigned width, unsigned lhs_bytes,
                                unsigned rhs_bytes, unsigned *bytes) {
#define AIR_INTEGER_ZEXT_AND_PAIR
#include "air/bootstrap/rewrite_expr.inc"
#undef AIR_INTEGER_ZEXT_AND_PAIR
  return 0;
}

static void check_extension_pair_proofs(void) {
  static const struct { unsigned width, lhs, rhs; int admit; } cases[] = {
    {64, 1, 1, 1}, {64, 2, 2, 1}, {64, 4, 4, 1},
    {32, 4, 4, 1}, {8, 1, 1, 1},
    {0, 1, 1, 0}, {64, 0, 0, 0}, {64, 1, 0, 0}, {64, 1, 2, 0},
    {64, 8, 8, 0}, {32, 8, 8, 0}, {64, 5, 5, 0},
  };
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(cases); ++i) {
    unsigned bytes = 99;
    int admitted = trace_extension_pair(cases[i].width, cases[i].lhs,
                                        cases[i].rhs, &bytes);
    assert(admitted == cases[i].admit);
    assert(bytes == (admitted ? cases[i].lhs : 99u));
  }
}

/* Comparison folding across extensions: ICMP(cc, ext_n(x), ext_n(y)) is
 * ICMP(cc', x, y) when both sources are canonical at n bytes. Signed order
 * normalizes to unsigned when both sources are nonnegative. mode 0 uses raw
 * arguments (not canonical), mode 1 masks them to a nonnegative n-byte range,
 * mode 2 sign-fills them with an arithmetic shift (canonical signed, possibly
 * negative). */
static void check_icmp_extension(AirOp ext, AirOp rhs_ext, AirCc cc, unsigned bytes,
                                unsigned mode, int expect_fold, AirCc expect_cc) {
  uint64_t narrow_mask = (UINT64_C(1) << (bytes * 8 - 1)) - 1;
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=narrow_mask},
    {.op=AIR_IMM, .type=AIR_U64, .imm=63},
    {.op=AIR_AND, .type=AIR_U64, .a=0, .b=2},
    {.op=AIR_AND, .type=AIR_U64, .a=1, .b=2},
    {.op=AIR_SAR, .type=AIR_U64, .a=0, .b=3},
    {.op=AIR_SAR, .type=AIR_U64, .a=1, .b=3},
    {.op=ext, .type=AIR_U64, .a=mode==0?0:mode==1?4:6, .aux=(int)bytes},
    {.op=rhs_ext, .type=AIR_U64, .a=mode==0?1:mode==1?5:7, .aux=(int)bytes},
    {.op=AIR_ICMP, .type=AIR_U64, .a=8, .b=9, .aux=cc},
    {.op=AIR_ADD, .type=AIR_U64, .a=10, .b=0},
  };
  AirBlock b = {.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=11};
  uint8_t param_f64[] = {0, 0};
  uint32_t counts[] = {100};
  AirFunction f = {
    .v=v, .nv=AIR_ARRAY_COUNT(v), .vcap=AIR_ARRAY_COUNT(v),
    .block=&b, .nb=1, .bcap=1, .param_f64=param_f64, .argc=2, .is_aot=1,
    .block_counts=counts
  };
  uint64_t args[] = {UINT64_C(0xdeadbeefcafebabe), UINT64_C(0x0123456789abcdef)};
  uint64_t before = 0;
  assert(air_valid(&f));
  assert(air_interpret_scalar(&f, args, 2, 1000, &before) == AIR_INTERPRET_OK);
  AirSchedStats stats = {0};
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(air_valid(&f));
  uint64_t after = 0;
  assert(air_interpret_scalar(&f, args, 2, 1000, &after) == AIR_INTERPRET_OK);
  assert(before == after);
  AirValue *cmp = NULL;
  for (unsigned i = 0; i < f.nv; ++i) {
    if (f.v[i].op != AIR_ICMP) continue;
    assert(!cmp);
    cmp = &f.v[i];
  }
  assert(cmp && (AirCc)cmp->aux == expect_cc);
  unsigned extensions = 0;
  for (unsigned i = 0; i < f.nv; ++i)
    extensions += f.v[i].op == ext || f.v[i].op == rhs_ext;
  assert(extensions == (expect_fold ? 0u : 2u));
}

/* Compare of two equal truncations: both operands are masked by one full
 * n-byte mask, so the narrow type is unsigned and a signed ordered predicate
 * is the unsigned one. */
static void check_masked_compare(AirCc cc, unsigned bytes, int expect_unsigned) {
  uint64_t m = bytes == 4 ? UINT32_MAX : bytes == 2 ? 0xffff : 0xff;
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=m},
    {.op=AIR_AND, .type=AIR_U64, .a=0, .b=2},
    {.op=AIR_AND, .type=AIR_U64, .a=1, .b=2},
    {.op=AIR_ICMP, .type=AIR_U64, .a=3, .b=4, .aux=cc},
    {.op=AIR_ADD, .type=AIR_U64, .a=5, .b=0},
  };
  AirBlock b = {.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=6};
  uint8_t param_f64[] = {0, 0};
  uint32_t counts[] = {100};
  AirFunction f = {
    .v=v, .nv=AIR_ARRAY_COUNT(v), .vcap=AIR_ARRAY_COUNT(v),
    .block=&b, .nb=1, .bcap=1, .param_f64=param_f64, .argc=2, .is_aot=1,
    .block_counts=counts
  };
  assert(air_valid(&f));
  AirSchedStats stats = {0};
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(air_valid(&f));
  AirValue *cmp = NULL;
  for (unsigned i = 0; i < f.nv; ++i)
    if (f.v[i].op == AIR_ICMP) cmp = &f.v[i];
  assert(cmp);
  assert((AirCc)cmp->aux == (expect_unsigned ? (AirCc)(cc + 4) : cc));
}

/* EQ/NE through a mixed SEXT/ZEXT pair: both extensions drop when the sources
 * are canonical at the shared byte width; raw sources are kept. */
static void check_mixed_extension(AirCc cc, unsigned bytes, int canonical,
                                  int expect_fold) {
  uint64_t m = (UINT64_C(1) << (bytes * 8 - 1)) - 1;
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=m},
    {.op=AIR_AND, .type=AIR_U64, .a=0, .b=2},
    {.op=AIR_AND, .type=AIR_U64, .a=1, .b=2},
    {.op=AIR_SEXT, .type=AIR_U64, .a=canonical?3:0, .aux=(int)bytes},
    {.op=AIR_ZEXT, .type=AIR_U64, .a=canonical?4:1, .aux=(int)bytes},
    {.op=AIR_ICMP, .type=AIR_U64, .a=5, .b=6, .aux=cc},
    {.op=AIR_ADD, .type=AIR_U64, .a=7, .b=0},
  };
  AirBlock b = {.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=8};
  uint8_t param_f64[] = {0, 0};
  uint32_t counts[] = {100};
  AirFunction f = {
    .v=v, .nv=AIR_ARRAY_COUNT(v), .vcap=AIR_ARRAY_COUNT(v),
    .block=&b, .nb=1, .bcap=1, .param_f64=param_f64, .argc=2, .is_aot=1,
    .block_counts=counts
  };
  assert(air_valid(&f));
  AirSchedStats stats = {0};
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(air_valid(&f));
  unsigned extensions = 0;
  for (unsigned i = 0; i < f.nv; ++i)
    extensions += f.v[i].op == AIR_SEXT || f.v[i].op == AIR_ZEXT;
  assert(extensions == (expect_fold ? 0u : 2u));
}

/* Compare of two logical right shifts by one count: the proof reports the
 * byte-bounded narrow type and normalizes signed order to unsigned. Checked
 * directly on the generated fragment because the e-graph may keep the
 * original predicate when both forms have equal cost. */
static int trace_shift_compare(unsigned width, unsigned shift, AirCc cc,
                               AirType *narrow, AirCc *adjusted) {
#define AIR_INTEGER_SHR_COMPARE_TYPE
#include "air/bootstrap/rewrite_expr.inc"
#undef AIR_INTEGER_SHR_COMPARE_TYPE
  return 0;
}

static void check_shift_compare_proofs(void) {
  AirType narrow = AIR_I64;
  AirCc adjusted = AIR_CC_EQ;
  assert(trace_shift_compare(64, 56, AIR_CC_SLT, &narrow, &adjusted));
  assert(narrow == AIR_U8 && adjusted == AIR_CC_ULT);
  assert(trace_shift_compare(64, 32, AIR_CC_SGE, &narrow, &adjusted));
  assert(narrow == AIR_U32 && adjusted == AIR_CC_UGE);
  assert(trace_shift_compare(32, 16, AIR_CC_SGT, &narrow, &adjusted));
  assert(narrow == AIR_U16 && adjusted == AIR_CC_UGT);
  assert(!trace_shift_compare(64, 0, AIR_CC_SLT, &narrow, &adjusted));
  assert(!trace_shift_compare(64, 64, AIR_CC_SLT, &narrow, &adjusted));
  assert(!trace_shift_compare(64, 56, AIR_CC_ULT, &narrow, &adjusted));
}

/* (x & M) cmp C == (x | ~M) cmp (C | ~M): only EQ/NE, and the narrow type
 * records how many bytes the masked value can occupy. */
static int trace_mask_compare(AirType word, AirCc cc, uint64_t mask,
                              uint64_t literal, uint64_t *or_mask,
                              uint64_t *or_literal, AirType *narrow) {
#define AIR_INTEGER_MASK_COMPARE_OR
#include "air/bootstrap/rewrite_expr.inc"
#undef AIR_INTEGER_MASK_COMPARE_OR
  return 0;
}

static void check_mask_compare_proofs(void) {
  uint64_t or_mask = 0, or_literal = 0;
  AirType narrow = AIR_I64;
  /* Wide mask: the OR form's mask is the narrow complement. */
  uint64_t wide = ~UINT64_C(0xffff);
  assert(trace_mask_compare(AIR_U64, AIR_CC_EQ, wide, UINT64_C(0x12340000),
                            &or_mask, &or_literal, &narrow));
  assert(or_mask == UINT64_C(0xffff));
  assert(or_literal == (UINT64_C(0x12340000) | UINT64_C(0xffff)));
  assert(narrow == AIR_U16);
  assert(trace_mask_compare(AIR_U64, AIR_CC_NE, ~UINT64_C(0xff), UINT64_C(0x1200),
                            &or_mask, &or_literal, &narrow));
  assert(or_mask == UINT64_C(0xff) && narrow == AIR_U8);
  assert(!trace_mask_compare(AIR_U64, AIR_CC_ULT, wide, 0, &or_mask, &or_literal, &narrow));
  /* A literal with bits outside the mask is not the equivalent OR form. */
  assert(!trace_mask_compare(AIR_U64, AIR_CC_EQ, wide, UINT64_C(0x12),
                             &or_mask, &or_literal, &narrow));
  /* Narrow masks already are the cheap form, so the rule is one-way. */
  assert(!trace_mask_compare(AIR_U64, AIR_CC_EQ, 0x0f, 3, &or_mask, &or_literal, &narrow));
}

/* Dual mask rule: (x | M) cmp C == (x & ~M) cmp (C & ~M), exact when M is
 * already contained in C. */
static int trace_mask_compare_and(AirType word, AirCc cc, uint64_t mask,
                                  uint64_t literal, uint64_t *and_mask,
                                  uint64_t *and_literal, AirType *narrow) {
#define AIR_INTEGER_MASK_COMPARE_AND
#include "air/bootstrap/rewrite_expr.inc"
#undef AIR_INTEGER_MASK_COMPARE_AND
  return 0;
}

static void check_mask_compare_and_proofs(void) {
  uint64_t and_mask = 0, and_literal = 0;
  AirType narrow = AIR_I64;
  uint64_t wide_mask = ~UINT64_C(0xff);
  assert(trace_mask_compare_and(AIR_U64, AIR_CC_EQ, wide_mask,
                                wide_mask | UINT64_C(0x12), &and_mask,
                                &and_literal, &narrow));
  assert(and_mask == UINT64_C(0xff));
  assert(and_literal == UINT64_C(0x12));
  assert(narrow == AIR_U8);
  assert(trace_mask_compare_and(AIR_U64, AIR_CC_NE, ~UINT64_C(0xffff),
                                ~UINT64_C(0xffff) | UINT64_C(0x1234), &and_mask,
                                &and_literal, &narrow));
  assert(and_mask == UINT64_C(0xffff) && and_literal == UINT64_C(0x1234));
  assert(narrow == AIR_U16);
  /* The literal must already contain the mask. */
  assert(!trace_mask_compare_and(AIR_U64, AIR_CC_EQ, wide_mask, UINT64_C(0x12),
                                 &and_mask, &and_literal, &narrow));
  /* Narrow masks already are the cheap form, so the rule is one-way. */
  assert(!trace_mask_compare_and(AIR_U64, AIR_CC_EQ, 0x0f, 0x3f, &and_mask,
                                 &and_literal, &narrow));
  assert(!trace_mask_compare_and(AIR_U64, AIR_CC_ULT, wide_mask,
                                 wide_mask | UINT64_C(0x12), &and_mask,
                                 &and_literal, &narrow));
}

/* The mask rule must be visible in emitted machine code, not only in the
 * differential harness: compile one function before and after the e-graph
 * pass, compare the bytes and execute both. */
static void check_mask_rule_codegen(void) {
  AirValue before_v[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=~UINT64_C(0xff)},
    {.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_C(0xff)},
    {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=~UINT64_C(0xff)},
    {.op=AIR_ICMP,.type=AIR_U64,.a=3,.b=4,.aux=AIR_CC_EQ},
    {.op=AIR_OR,.type=AIR_U64,.a=0,.b=2},
    {.op=AIR_ADD,.type=AIR_U64,.a=5,.b=6},
  };
  AirValue after_v[AIR_ARRAY_COUNT(before_v)];
  memcpy(after_v, before_v, sizeof after_v);
  AirBlock before_b = {.start=0,.end=AIR_ARRAY_COUNT(before_v),.exit=AIR_RET,.result=7};
  AirBlock after_b = before_b;
  uint8_t pf[] = {0};
  uint32_t counts[] = {100};
  AirFunction before = {.v=before_v,.nv=AIR_ARRAY_COUNT(before_v),
                        .vcap=AIR_ARRAY_COUNT(before_v),.block=&before_b,
                        .nb=1,.bcap=1,.argc=1,.param_f64=pf};
  AirFunction after = {.v=after_v,.nv=AIR_ARRAY_COUNT(before_v),
                       .vcap=AIR_ARRAY_COUNT(before_v),.block=&after_b,
                       .nb=1,.bcap=1,.argc=1,.param_f64=pf,.is_aot=1,
                       .block_counts=counts};
  assert(air_valid(&before) && air_valid(&after));
  AirSchedStats stats = {0};
  assert(air_schedule(&after, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(air_valid(&after));
  AirValue *cmp = NULL;
  for (unsigned i = 0; i < after.nv; ++i)
    if (after.v[i].op == AIR_ICMP) cmp = &after.v[i];
  assert(cmp && after.v[cmp->a].op == AIR_OR);
  AirMachineCode mb = {0}, ma = {0};
  AirCompileError error = {0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV, &before, &mb, NULL, &error) && mb.size);
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV, &after, &ma, NULL, &error) && ma.size);
  assert(mb.size != ma.size || memcmp(mb.bytes, ma.bytes, mb.size) != 0);
#if defined(__linux__) && defined(__x86_64__)
  void *pages[2];
  uint64_t (*native[2])(uint64_t);
  AirMachineCode *codes[2] = {&mb, &ma};
  for (unsigned k = 0; k < 2; ++k) {
    pages[k] = mmap(NULL, codes[k]->size, PROT_READ|PROT_WRITE,
                    MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(pages[k] != MAP_FAILED);
    memcpy(pages[k], codes[k]->bytes, codes[k]->size);
    assert(!mprotect(pages[k], codes[k]->size, PROT_READ|PROT_EXEC));
    memcpy(&native[k], &pages[k], sizeof native[k]);
  }
  for (uint64_t x = 0; x < 512; ++x) assert(native[0](x) == native[1](x));
  for (unsigned k = 0; k < 2; ++k) assert(!munmap(pages[k], codes[k]->size));
#endif
  printf("AIR_MASK_RULE_CODEGEN before=%u bytes after=%u bytes\n", mb.size, ma.size);
  air_machine_code_dispose(&mb);
  air_machine_code_dispose(&ma);
}

/* ((x << k) & M) cmp C commutes the shift and the mask. */
static int trace_shl_and(AirType word, unsigned shift, uint64_t mask,
                         uint64_t literal, uint64_t *folded_mask,
                         uint64_t *folded_literal, AirType *narrow) {
#define AIR_INTEGER_SHL_AND_MASK_COMPARE
#include "air/bootstrap/rewrite_expr.inc"
#undef AIR_INTEGER_SHL_AND_MASK_COMPARE
  return 0;
}

static void check_shl_mask_proofs(void) {
  uint64_t fm = 0, fl = 0;
  AirType narrow = AIR_I64;
  assert(trace_shl_and(AIR_U64, 4, 0x0f00, 0x0300, &fm, &fl, &narrow));
  assert(fm == 0x0f0 && fl == 0x30 && narrow == AIR_U8);
  /* The literal must already be inside the mask. */
  assert(!trace_shl_and(AIR_U64, 4, 0x0f00, 0x1000, &fm, &fl, &narrow));
  /* Shifted-out low bits cannot be used by the mask or the literal. */
  assert(!trace_shl_and(AIR_U64, 4, 0x0f01, 0x0301, &fm, &fl, &narrow));
  assert(!trace_shl_and(AIR_U64, 0, 0x0f00, 0x0300, &fm, &fl, &narrow));
}

/* Emitted bytes and termination for the shift/mask commute: the rule removes
 * the shift, and scheduling the result again performs no e-graph rewrite. */
static void check_shl_mask_codegen(void) {
  AirValue before_v[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=4},
    {.op=AIR_SHL,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0x0f00},
    {.op=AIR_AND,.type=AIR_U64,.a=2,.b=3},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0x0300},
    {.op=AIR_ICMP,.type=AIR_U64,.a=4,.b=5,.aux=AIR_CC_EQ},
    {.op=AIR_ADD,.type=AIR_U64,.a=6,.b=0},
  };
  AirValue after_v[AIR_ARRAY_COUNT(before_v)];
  memcpy(after_v, before_v, sizeof after_v);
  AirBlock before_b = {.start=0,.end=AIR_ARRAY_COUNT(before_v),.exit=AIR_RET,.result=7};
  AirBlock after_b = before_b;
  uint8_t pf[] = {0};
  uint32_t counts[] = {100};
  AirFunction before = {.v=before_v,.nv=AIR_ARRAY_COUNT(before_v),
                        .vcap=AIR_ARRAY_COUNT(before_v),.block=&before_b,
                        .nb=1,.bcap=1,.argc=1,.param_f64=pf};
  AirFunction after = {.v=after_v,.nv=AIR_ARRAY_COUNT(before_v),
                       .vcap=AIR_ARRAY_COUNT(before_v),.block=&after_b,
                       .nb=1,.bcap=1,.argc=1,.param_f64=pf,.is_aot=1,
                       .block_counts=counts};
  assert(air_valid(&before) && air_valid(&after));
  AirSchedStats stats = {0};
  assert(air_schedule(&after, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(air_valid(&after));
  unsigned shifts = 0;
  for (unsigned i = 0; i < after.nv; ++i) shifts += after.v[i].op == AIR_SHL;
  assert(shifts == 0);
  /* Termination: the no-shift result cannot match the rule again. */
  AirValue again_v[AIR_ARRAY_COUNT(before_v)];
  memcpy(again_v, after_v, sizeof again_v);
  AirBlock again_b = after_b;
  AirFunction again = {.v=again_v,.nv=after.nv,.vcap=AIR_ARRAY_COUNT(before_v),
                       .block=&again_b,.nb=1,.bcap=1,.argc=1,.param_f64=pf,
                       .is_aot=1,.block_counts=counts};
  assert(air_valid(&again));
  AirSchedStats stats2 = {0};
  assert(air_schedule(&again, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats2));
  assert(stats2.egraph_rewrites == 0);
  AirMachineCode mb = {0}, ma = {0};
  AirCompileError error = {0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV, &before, &mb, NULL, &error) && mb.size);
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV, &after, &ma, NULL, &error) && ma.size);
  assert(mb.size != ma.size || memcmp(mb.bytes, ma.bytes, mb.size) != 0);
#if defined(__linux__) && defined(__x86_64__)
  void *pages[2];
  uint64_t (*native[2])(uint64_t);
  AirMachineCode *codes[2] = {&mb, &ma};
  for (unsigned k = 0; k < 2; ++k) {
    pages[k] = mmap(NULL, codes[k]->size, PROT_READ|PROT_WRITE,
                    MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(pages[k] != MAP_FAILED);
    memcpy(pages[k], codes[k]->bytes, codes[k]->size);
    assert(!mprotect(pages[k], codes[k]->size, PROT_READ|PROT_EXEC));
    memcpy(&native[k], &pages[k], sizeof native[k]);
  }
  for (uint64_t x = 0; x < 512; ++x) assert(native[0](x) == native[1](x));
  for (unsigned k = 0; k < 2; ++k) assert(!munmap(pages[k], codes[k]->size));
#endif
  printf("AIR_SHL_MASK_RULE_CODEGEN before=%u bytes after=%u bytes\n", mb.size, ma.size);
  air_machine_code_dispose(&mb);
  air_machine_code_dispose(&ma);

  /* Mask normalization through a logical right shift. */
  AirValue bv[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=56},
    {.op=AIR_SHR,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_C(0xff000000000000ff)},
    {.op=AIR_AND,.type=AIR_U64,.a=2,.b=3},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0},
    {.op=AIR_ICMP,.type=AIR_U64,.a=4,.b=5,.aux=AIR_CC_EQ},
    {.op=AIR_ADD,.type=AIR_U64,.a=6,.b=0},
  };
  AirValue av[AIR_ARRAY_COUNT(bv)];
  memcpy(av, bv, sizeof av);
  AirBlock bb = {.start=0,.end=AIR_ARRAY_COUNT(bv),.exit=AIR_RET,.result=7}, ab = bb;
  AirFunction bf = {.v=bv,.nv=AIR_ARRAY_COUNT(bv),.vcap=AIR_ARRAY_COUNT(bv),
                    .block=&bb,.nb=1,.bcap=1,.argc=1,.param_f64=pf};
  AirFunction af = {.v=av,.nv=AIR_ARRAY_COUNT(bv),.vcap=AIR_ARRAY_COUNT(bv),
                    .block=&ab,.nb=1,.bcap=1,.argc=1,.param_f64=pf,.is_aot=1,
                    .block_counts=counts};
  assert(air_valid(&bf) && air_valid(&af));
  AirSchedStats st = {0};
  assert(air_schedule(&af, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &st));
  assert(air_valid(&af));
  AirMachineCode cb = {0}, cd = {0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV, &bf, &cb, NULL, &error) && cb.size);
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV, &af, &cd, NULL, &error) && cd.size);
  assert(cb.size != cd.size || memcmp(cb.bytes, cd.bytes, cb.size) != 0);
  printf("AIR_SHR_MASK_RULE_CODEGEN before=%u bytes after=%u bytes\n", cb.size, cd.size);
  air_machine_code_dispose(&cb);
  air_machine_code_dispose(&cd);
}

/* ((x >> k) & M) cmp C drops mask bits a logical right shift can never set. */
static int trace_shr_mask(AirType word, unsigned shift, uint64_t mask,
                          uint64_t *folded_mask, AirType *narrow) {
#define AIR_INTEGER_SHR_MASK_NARROW
#include "air/bootstrap/rewrite_expr.inc"
#undef AIR_INTEGER_SHR_MASK_NARROW
  return 0;
}

static void check_shr_mask_proofs(void) {
  uint64_t fm = 0;
  AirType narrow = AIR_I64;
  assert(trace_shr_mask(AIR_U64, 56, UINT64_C(0xff000000000000ff), &fm, &narrow));
  assert(fm == UINT64_C(0xff) && narrow == AIR_U8);
  /* Already narrow: nothing is dropped, so the rule is one-way. */
  assert(!trace_shr_mask(AIR_U64, 8, UINT64_C(0xff), &fm, &narrow));
  assert(!trace_shr_mask(AIR_U64, 0, UINT64_MAX, &fm, &narrow));
}

/* The mask proofs must run at the compared word width, not at the ICMP
 * result width: AIR_BOOL is one bit in the e-graph while the rewrite
 * materializes constants at the AND/OR operand width. These shapes are only
 * rewritten incorrectly when the two are confused, and the interpreter
 * comparison pins it. */
static void check_mask_result_width(AirOp outer, uint64_t mask, uint64_t literal) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_IMM, .type=AIR_U64, .imm=mask},
    {.op=outer, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=literal},
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=2, .b=3, .aux=AIR_CC_EQ},
  };
  AirValue original[AIR_ARRAY_COUNT(v)];
  memcpy(original, v, sizeof v);
  AirBlock b = {.start=0,.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=4};
  AirBlock past_block = b;
  uint8_t pf[] = {0};
  uint32_t counts[] = {100};
  AirFunction f = {.v=v,.nv=AIR_ARRAY_COUNT(v),.vcap=AIR_ARRAY_COUNT(v),
                   .block=&b,.nb=1,.bcap=1,.argc=1,.param_f64=pf,.is_aot=1,
                   .block_counts=counts};
  AirFunction past = {.v=original,.nv=AIR_ARRAY_COUNT(v),
                      .vcap=AIR_ARRAY_COUNT(v),.block=&past_block,.nb=1,
                      .bcap=1,.argc=1,.param_f64=pf};
  assert(air_valid(&f));
  AirSchedStats stats = {0};
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(air_valid(&f));
  uint64_t inputs[] = {0, 1, 2, 0xf1, 0x101, UINT64_MAX,
                       UINT64_C(0xdeadbeefcafebabe)};
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(inputs); ++i) {
    uint64_t before = 123, after = 456;
    assert(air_interpret_scalar(&past, &inputs[i], 1, 1000, &before) == AIR_INTERPRET_OK);
    assert(air_interpret_scalar(&f, &inputs[i], 1, 1000, &after) == AIR_INTERPRET_OK);
    assert(before == after);
  }
}

/* Mask-shift chains: (x >>u k) << k and (x << k) >>u k are single masks, and
 * ((x << k) & M) >>u k drops the shift when M avoids the low bits. */
static int trace_shr_shl(unsigned width, unsigned shift, uint64_t *mask,
                         AirType *narrow) {
#define AIR_INTEGER_SHR_SHL_ROUNDTRIP
#include "air/bootstrap/rewrite_expr.inc"
#undef AIR_INTEGER_SHR_SHL_ROUNDTRIP
  return 0;
}

static int trace_shl_shr(unsigned width, unsigned shift, uint64_t *mask,
                         AirType *narrow) {
#define AIR_INTEGER_SHL_SHR_ROUNDTRIP
#include "air/bootstrap/rewrite_expr.inc"
#undef AIR_INTEGER_SHL_SHR_ROUNDTRIP
  return 0;
}

static int trace_mask_shift(unsigned width, unsigned shift, uint64_t mask,
                            uint64_t *folded, AirType *narrow) {
#define AIR_INTEGER_MASK_SHIFT_CHAIN
#include "air/bootstrap/rewrite_expr.inc"
#undef AIR_INTEGER_MASK_SHIFT_CHAIN
  return 0;
}

static void check_mask_shift_proofs(void) {
  uint64_t m = 0;
  AirType narrow = AIR_I64;
  assert(trace_shr_shl(64, 8, &m, &narrow));
  assert(m == (UINT64_MAX << 8) && narrow == AIR_U64);
  assert(trace_shl_shr(64, 8, &m, &narrow));
  assert(m == (UINT64_MAX >> 8) && narrow == AIR_U64);
  assert(trace_mask_shift(64, 8, UINT64_C(0xff00), &m, &narrow));
  assert(m == UINT64_C(0xff));
  /* Low bits cannot be used: the final shift would drop them. */
  assert(!trace_mask_shift(64, 8, UINT64_C(0x0ff0), &m, &narrow));
  assert(!trace_shr_shl(64, 0, &m, &narrow));
  assert(!trace_shr_shl(64, 64, &m, &narrow));
}

/* A narrow type alone does not establish a truncating shift in machine
 * code. Also reject high bits of the full shift count before decoding it. */
static void check_mask_shift_schedule(AirType ty, uint64_t count, int folded) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=ty},
    {.op=AIR_ARG, .type=ty, .imm=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=count},
    {.op=AIR_SHL, .type=ty, .a=0, .b=2},
    {.op=AIR_SHR, .type=ty, .a=3, .b=2},
    {.op=AIR_ADD, .type=ty, .a=4, .b=1},
  };
  AirBlock b = {.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=5};
  uint8_t param_f64[] = {0, 0};
  uint32_t counts[] = {100};
  AirFunction f = {
    .v=v, .nv=AIR_ARRAY_COUNT(v), .vcap=AIR_ARRAY_COUNT(v),
    .block=&b, .nb=1, .bcap=1, .param_f64=param_f64, .argc=2, .is_aot=1,
    .block_counts=counts
  };
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, NULL));
  assert(air_valid(&f));
  unsigned shl = 0, shr = 0;
  for (unsigned j = 0; j < f.nv; ++j) {
    shl += f.v[j].op == AIR_SHL;
    shr += f.v[j].op == AIR_SHR;
  }
  assert(shl == !folded && shr == !folded);
}

/* Compare-of-add/sub commutation: (x +- C) cmp D is x cmp (D -+ C) for EQ/NE
 * in the matched width's modular arithmetic. */
static int trace_add_compare(unsigned width, AirCc cc, uint64_t amount,
                             uint64_t literal, uint64_t *adjusted) {
#define AIR_INTEGER_ADD_COMPARE_COMMUTE
#include "air/bootstrap/rewrite_expr.inc"
#undef AIR_INTEGER_ADD_COMPARE_COMMUTE
  return 0;
}

static int trace_sub_compare(unsigned width, AirCc cc, uint64_t amount,
                             uint64_t literal, uint64_t *adjusted) {
#define AIR_INTEGER_SUB_COMPARE_COMMUTE
#include "air/bootstrap/rewrite_expr.inc"
#undef AIR_INTEGER_SUB_COMPARE_COMMUTE
  return 0;
}

static void check_compare_commute_proofs(void) {
  uint64_t adj = 0;
  assert(trace_add_compare(64, AIR_CC_EQ, 3, 10, &adj) && adj == 7);
  assert(trace_add_compare(64, AIR_CC_NE, 10, 3, &adj) && adj == UINT64_MAX - 6);
  assert(trace_add_compare(8, AIR_CC_EQ, 0x10, 3, &adj) && adj == 0xf3);
  assert(trace_sub_compare(64, AIR_CC_EQ, 3, 10, &adj) && adj == 13);
  assert(trace_sub_compare(8, AIR_CC_EQ, 3, 10, &adj) && adj == 13);
  /* Ordered compares are not preserved by a constant step. */
  assert(!trace_add_compare(64, AIR_CC_ULT, 3, 10, &adj));
  assert(!trace_sub_compare(64, AIR_CC_SLT, 3, 10, &adj));
}

/* Emitted bytes for the compare-of-add fold: (x + 3) == 10 becomes x == 7. */
static void check_compare_commute_codegen(void) {
  AirValue before_v[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=3},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=10},
    {.op=AIR_ICMP,.type=AIR_BOOL,.a=2,.b=3,.aux=AIR_CC_EQ},
    {.op=AIR_ADD,.type=AIR_U64,.a=4,.b=0},
  };
  AirValue after_v[AIR_ARRAY_COUNT(before_v)];
  memcpy(after_v, before_v, sizeof after_v);
  AirBlock before_b = {.start=0,.end=AIR_ARRAY_COUNT(before_v),.exit=AIR_RET,.result=5};
  AirBlock after_b = before_b;
  uint8_t pf[] = {0};
  uint32_t counts[] = {100};
  AirFunction before = {.v=before_v,.nv=AIR_ARRAY_COUNT(before_v),
                        .vcap=AIR_ARRAY_COUNT(before_v),.block=&before_b,
                        .nb=1,.bcap=1,.argc=1,.param_f64=pf};
  AirFunction after = {.v=after_v,.nv=AIR_ARRAY_COUNT(before_v),
                       .vcap=AIR_ARRAY_COUNT(before_v),.block=&after_b,
                       .nb=1,.bcap=1,.argc=1,.param_f64=pf,.is_aot=1,
                       .block_counts=counts};
  assert(air_valid(&before) && air_valid(&after));
  AirSchedStats stats = {0};
  assert(air_schedule(&after, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(air_valid(&after));
  /* A Boolean result is not the width of the compared operands. */
  int cmp = 0;
  for (unsigned i = 0; i < after.nv; ++i) {
    if (after.v[i].op != AIR_ICMP) continue;
    const AirValue *cv = &after.v[i];
    const AirValue *left = &after.v[cv->a], *right = &after.v[cv->b];
    if (left->op == AIR_IMM) {
      const AirValue *t = left; left = right; right = t;
    }
    assert(cv->type == AIR_BOOL && left->op == AIR_ARG && right->op == AIR_IMM);
    assert(right->type == AIR_U64 && right->imm == 7);
    ++cmp;
  }
  assert(cmp == 1);
  AirMachineCode mb = {0}, ma = {0};
  AirCompileError error = {0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV, &before, &mb, NULL, &error) && mb.size);
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV, &after, &ma, NULL, &error) && ma.size);
  assert(mb.size != ma.size || memcmp(mb.bytes, ma.bytes, mb.size) != 0);
#if defined(__linux__) && defined(__x86_64__)
  void *pages[2];
  uint64_t (*native[2])(uint64_t);
  AirMachineCode *codes[2] = {&mb, &ma};
  for (unsigned k = 0; k < 2; ++k) {
    pages[k] = mmap(NULL, codes[k]->size, PROT_READ|PROT_WRITE,
                    MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(pages[k] != MAP_FAILED);
    memcpy(pages[k], codes[k]->bytes, codes[k]->size);
    assert(!mprotect(pages[k], codes[k]->size, PROT_READ|PROT_EXEC));
    memcpy(&native[k], &pages[k], sizeof native[k]);
  }
  for (uint64_t x = 0; x < 512; ++x) {
    const uint64_t expected = x + (x + 3 == 10);
    assert(native[0](x) == expected && native[1](x) == expected);
  }
  for (unsigned i = 0; i < 16; ++i) {
    uint64_t x = UINT64_MAX - i;
    const uint64_t expected = x + (x + 3 == 10);
    assert(native[0](x) == expected && native[1](x) == expected);
  }
  for (unsigned k = 0; k < 2; ++k) assert(!munmap(pages[k], codes[k]->size));
#endif
  printf("AIR_COMPARE_COMMUTE_CODEGEN before=%u bytes after=%u bytes\n", mb.size, ma.size);
  air_machine_code_dispose(&mb);
  air_machine_code_dispose(&ma);
}

/* Compare through a canonicalizing SEXT-of-ZEXT chain: when the inner width
 * is smaller than the outer one, the outer sign-extension is redundant. */
static void check_chain_compare(unsigned inner, unsigned outer, AirCc cc,
                                int expect_fold) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_ZEXT, .type=AIR_U64, .a=0, .aux=(int)inner},
    {.op=AIR_ZEXT, .type=AIR_U64, .a=1, .aux=(int)inner},
    {.op=AIR_SEXT, .type=AIR_U64, .a=2, .aux=(int)outer},
    {.op=AIR_SEXT, .type=AIR_U64, .a=3, .aux=(int)outer},
    {.op=AIR_ICMP, .type=AIR_U64, .a=4, .b=5, .aux=cc},
    {.op=AIR_ADD, .type=AIR_U64, .a=6, .b=0},
  };
  AirBlock b = {.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=7};
  uint8_t param_f64[] = {0, 0};
  uint32_t counts[] = {100};
  AirFunction f = {
    .v=v, .nv=AIR_ARRAY_COUNT(v), .vcap=AIR_ARRAY_COUNT(v),
    .block=&b, .nb=1, .bcap=1, .param_f64=param_f64, .argc=2, .is_aot=1,
    .block_counts=counts
  };
  assert(air_valid(&f));
  AirSchedStats stats = {0};
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(air_valid(&f));
  AirValue *cmp = NULL;
  for (unsigned i = 0; i < f.nv; ++i)
    if (f.v[i].op == AIR_ICMP) cmp = &f.v[i];
  assert(cmp);
  if (expect_fold)
    assert(f.v[cmp->a].op == AIR_ZEXT && f.v[cmp->b].op == AIR_ZEXT);
  else
    assert(f.v[cmp->a].op == AIR_SEXT || f.v[cmp->b].op == AIR_SEXT);
}

/* Check the production combiner's shape and execute the original and emitted
 * result for the comparison's equal/unequal cases and high-bit boundaries. */
static void check_xor_literal_compare(AirType ty, AirCc cc, uint64_t k,
                                      uint64_t c, int reverse, int shared,
                                      int fused) {
  unsigned w = air_int_width(ty);
  AirValue v[] = {
    {.op=AIR_ARG, .type=ty},
    {.op=AIR_IMM, .type=ty, .imm=k},
    {.op=AIR_XOR, .type=ty, .a=reverse?1:0, .b=reverse?0:1, .line=83},
    {.op=AIR_IMM, .type=ty, .imm=c},
    {.op=AIR_ICMP, .type=AIR_U64, .a=2, .b=3, .aux=cc, .line=85},
    {.op=AIR_ADD, .type=AIR_U64, .a=2, .b=4}
  };
  AirBlock b = {.end=shared?6:5, .exit=AIR_RET, .result=shared?5:4};
  uint8_t param_f64[] = {0};
  AirFunction f = {.v=v,.nv=b.end,.vcap=b.end,.block=&b,.nb=1,.bcap=1,
                   .argc=1,.param_f64=param_f64};
  assert(air_valid(&f));
  AirValue before[6];
  memcpy(before,v,sizeof v);
  AirFunction old=f; old.v=before;
  int refs[6];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_local_combine(&f,&b,&local,4)==4 && air_valid(&f));
  assert(v[4].aux==cc && v[4].type==AIR_U64 && v[4].line==85);
  uint64_t mask=type_mask(ty), adjusted=(k^c)&mask;
  if (fused) {
    assert(v[2].op==AIR_IMM && v[2].imm==adjusted && v[2].type==ty && v[2].line==83);
    assert(v[4].a==0 && v[4].b==2);
  } else {
    assert(v[2].op==AIR_XOR && v[4].a==2 && v[4].b==3);
  }
  if (w<32) return;

#if defined(__linux__) && defined(__x86_64__)
  AirMachineCode mc={0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&old,&mc) && mc.size);
  void *page=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page!=MAP_FAILED);
  memcpy(page,mc.bytes,mc.size);
  assert(!mprotect(page,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*native)(uint64_t);
  _Static_assert(sizeof native==sizeof page,"native x64 entry fits a pointer");
  memcpy(&native,&page,sizeof native);
#endif
  const uint64_t inputs[]={adjusted,adjusted^1,0,1,mask,mask>>1,(mask>>1)+1};
  for (unsigned j=0;j<AIR_ARRAY_COUNT(inputs);j++) {
    uint64_t x=inputs[j], y=(x^k)&mask, expect=
      cc==AIR_CC_EQ?y==c:cc==AIR_CC_NE?y!=c:y<c;
    uint64_t got=123;
    if (shared) expect+=y;
    if (w==64) {
      assert(air_interpret_scalar(&old,&x,1,1000,&got)==AIR_INTERPRET_OK && got==expect);
      assert(air_interpret_scalar(&f,&x,1,1000,&got)==AIR_INTERPRET_OK && got==expect);
    }
#if defined(__linux__) && defined(__x86_64__)
    assert(native(x)==expect);
#endif
  }
#if defined(__linux__) && defined(__x86_64__)
  assert(!munmap(page,mc.size));
  air_machine_code_dispose(&mc);
#endif
}

static void check_xor_keeps_trap(void) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_UDIV, .type=AIR_U64, .a=0, .b=1, .line=111},
    {.op=AIR_IMM, .type=AIR_U64, .imm=0x55},
    {.op=AIR_XOR, .type=AIR_U64, .a=2, .b=3},
    {.op=AIR_IMM, .type=AIR_U64, .imm=0x78},
    {.op=AIR_ICMP, .type=AIR_U64, .a=4, .b=5, .aux=AIR_CC_EQ}
  };
  AirBlock b={.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=6};
  AirFunction f={.v=v,.nv=b.end,.block=&b,.nb=1,.argc=2};
  AirValue division=v[2];
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_valid(&f) && air_local_combine(&f,&b,&local,6)==6 && air_valid(&f));
  assert(memcmp(&division,&v[2],sizeof division)==0 && v[6].a==2);
  assert(v[4].op==AIR_IMM && v[4].imm==0x2d && v[6].b==4);
}

static void check_mask_equalities(AirType ty, uint64_t am, uint64_t av,
                                   uint64_t bm, uint64_t bv, int swapped,
                                   int different, int shared, int merge) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=ty},
    {.op=AIR_ARG,.type=ty,.imm=1},
    {.op=AIR_IMM,.type=ty,.imm=am},
    {.op=AIR_AND,.type=ty,.a=swapped?2:0,.b=swapped?0:2},
    {.op=AIR_IMM,.type=ty,.imm=av},
    {.op=AIR_ICMP,.type=AIR_U64,.a=swapped?4:3,.b=swapped?3:4,.aux=AIR_CC_EQ},
    {.op=AIR_IMM,.type=ty,.imm=bm},
    {.op=AIR_AND,.type=ty,.a=different?1:0,.b=6},
    {.op=AIR_IMM,.type=ty,.imm=bv},
    {.op=AIR_ICMP,.type=AIR_U64,.a=7,.b=8,.aux=AIR_CC_EQ},
    {.op=AIR_AND,.type=AIR_U64,.a=swapped?9:5,.b=swapped?5:9},
    {.op=AIR_ADD,.type=AIR_U64,.a=10,.b=shared==2?3:5}
  };
  AirBlock b={.end=shared?12:11,.exit=AIR_RET,.result=shared?11:10};
  uint8_t param_f64[]={0,0};
  AirFunction f={.v=v,.nv=b.end,.vcap=b.end,.block=&b,.nb=1,.bcap=1,
                 .argc=2,.param_f64=param_f64};
  assert(air_valid(&f));
  AirValue before[AIR_ARRAY_COUNT(v)];
  memcpy(before,v,sizeof v);
  AirFunction old=f; old.v=before;
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_local_combine(&f,&b,&local,10)==10 && air_valid(&f));
  if (merge) {
    assert(v[10].op==AIR_ICMP && v[10].aux==AIR_CC_EQ && v[10].a==9 && v[10].b==5);
    assert(v[9].op==AIR_AND && v[9].a==0 && v[9].b==3 && v[9].type==ty);
    assert(v[5].op==AIR_IMM && v[5].imm==(av|bv) && v[5].type==ty);
    assert(v[3].op==AIR_IMM && v[3].imm==(am|bm) && v[3].type==ty);
  } else {
    assert(v[10].op==AIR_AND && v[5].op==AIR_ICMP && v[9].op==AIR_ICMP);
  }
  assert(v[0].op==AIR_ARG && v[1].op==AIR_ARG);
  if (air_int_width(ty)<32) return;

#if defined(__linux__) && defined(__x86_64__)
  AirMachineCode mc={0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&old,&mc) && mc.size);
  void *page=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page!=MAP_FAILED);
  memcpy(page,mc.bytes,mc.size);
  assert(!mprotect(page,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*native)(uint64_t,uint64_t);
  _Static_assert(sizeof native==sizeof page,"native x64 entry fits a pointer");
  memcpy(&native,&page,sizeof native);
#endif
  for (uint64_t x=0;x<128;++x) {
    uint64_t y=x^0x55;
    uint64_t args[]={x,y};
    uint64_t l=x&am,r=(different?y:x)&bm;
    uint64_t want=(l==av)&&(r==bv);
    if(shared) want+=shared==2?l:(uint64_t)(l==av);
    if (ty==AIR_U64) {
      uint64_t got=123;
      assert(air_interpret_scalar(&old,args,2,1000,&got)==AIR_INTERPRET_OK && got==want);
      assert(air_interpret_scalar(&f,args,2,1000,&got)==AIR_INTERPRET_OK && got==want);
    }
#if defined(__linux__) && defined(__x86_64__)
    assert(native(x,y)==want);
#endif
  }
#if defined(__linux__) && defined(__x86_64__)
  assert(!munmap(page,mc.size));
  air_machine_code_dispose(&mc);
#endif
}

/* Same physical address is not same SSA. If both checks read the same
 * value, keep its one volatile evaluation and a live unrelated read. */
static void check_mask_volatile_values(int distinct) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8|AIR_MEM_VOLATILE,.line=150},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8|AIR_MEM_VOLATILE,.line=151},
    {.op=AIR_IMM,.type=AIR_U64,.imm=15},
    {.op=AIR_AND,.type=AIR_U64,.a=1,.b=3},
    {.op=AIR_IMM,.type=AIR_U64,.imm=5},
    {.op=AIR_ICMP,.type=AIR_U64,.a=4,.b=5,.aux=AIR_CC_EQ},
    {.op=AIR_IMM,.type=AIR_U64,.imm=60},
    {.op=AIR_AND,.type=AIR_U64,.a=distinct?2:1,.b=7},
    {.op=AIR_IMM,.type=AIR_U64,.imm=20},
    {.op=AIR_ICMP,.type=AIR_U64,.a=8,.b=9,.aux=AIR_CC_EQ},
    {.op=AIR_AND,.type=AIR_U64,.a=6,.b=10}
  };
  AirBlock b={.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=11};
  AirFunction f={.v=v,.nv=b.end,.block=&b,.nb=1,.argc=1};
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_valid(&f) && air_local_combine(&f,&b,&local,11)==11 && air_valid(&f));
  assert(v[1].op==AIR_LOAD && v[1].aux==(8|AIR_MEM_VOLATILE) && v[1].line==150);
  assert(v[2].op==AIR_LOAD && v[2].aux==(8|AIR_MEM_VOLATILE) && v[2].line==151);
  assert(v[11].op==(distinct?AIR_AND:AIR_ICMP));
  if(!distinct) assert(v[10].op==AIR_AND && v[10].a==1);
}

static void check_common_word_masks(AirType ty, AirOp op, uint64_t lm, uint64_t rm,
                                    int commuted, int separate, int shared, int fold) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty},
    {.op=AIR_ARG,.type=ty,.imm=1},
    {.op=AIR_IMM,.type=ty,.imm=lm},
    {.op=AIR_AND,.type=ty,.a=commuted?2:0,.b=commuted?0:2},
    {.op=AIR_IMM,.type=ty,.imm=rm},
    {.op=AIR_AND,.type=ty,.a=separate?1:0,.b=4,.line=158},
    {.op=op,.type=ty,.a=commuted?5:3,.b=commuted?3:5,.line=159},
    {.op=AIR_ADD,.type=ty,.a=6,.b=3}
  };
  AirBlock b={.end=shared?8:7,.exit=AIR_RET,.result=shared?7:6};
  AirFunction f={.v=v,.nv=b.end,.block=&b,.nb=1,.argc=2};
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_valid(&f) && air_local_combine(&f,&b,&local,6)==6 && air_valid(&f));
  assert(v[2].imm==lm && v[4].imm==rm && v[5].line==158 && v[6].line==159);
  if (fold) {
    assert(v[6].op==AIR_AND && v[6].a==0 && v[6].b==5);
    assert(v[5].op==AIR_IMM && v[5].imm==(op==AIR_OR?(lm|rm):(lm^rm)));
  } else {
    assert(v[5].op==AIR_AND && v[6].op==op);
  }
  for(uint64_t j=0;j<512;j++) {
    const uint64_t x=(j<<58)|j, y=(~x)^15, args[]={x,y};
    uint64_t left=x&lm, right=(separate?y:x)&rm, got=123;
    uint64_t expected=(op==AIR_OR?(left|right):(left^right))+(shared?left:0);
    if (ty!=AIR_U64) continue;
    assert(air_interpret_scalar(&f,args,2,1000,&got)==AIR_INTERPRET_OK && got==expected);
  }
}

static void check_covered_mask(AirType ty, uint64_t keep, uint64_t force,
                               int swapped, int shared, int fold) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty},
    {.op=AIR_IMM,.type=ty,.imm=keep},
    {.op=AIR_AND,.type=ty,.a=swapped?1:0,.b=swapped?0:1},
    {.op=AIR_IMM,.type=ty,.imm=force},
    {.op=AIR_OR,.type=ty,.a=swapped?3:2,.b=swapped?2:3,.line=163},
    {.op=AIR_ADD,.type=ty,.a=2,.b=4}
  };
  AirBlock b={.end=shared?6:5,.exit=AIR_RET,.result=shared?5:4};
  uint8_t param_f64[]={0};
  AirFunction f={.v=v,.nv=b.end,.vcap=b.end,.block=&b,.nb=1,.bcap=1,
                 .argc=1,.param_f64=param_f64};
  assert(air_valid(&f));
  AirValue before[AIR_ARRAY_COUNT(v)];
  memcpy(before,v,sizeof v);
  AirFunction old=f; old.v=before;
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_local_combine(&f,&b,&local,4)==4 && air_valid(&f));
  assert(v[4].op==AIR_OR && v[4].type==ty && v[4].line==163);
  assert(v[3].op==AIR_IMM && v[3].imm==force);
  if (fold) assert(v[4].a==0 && v[4].b==3);
  else assert(v[4].a==(swapped?3u:2u) && v[4].b==(swapped?2u:3u));
  if (air_int_width(ty)<32) return;

#if defined(__linux__) && defined(__x86_64__)
  AirMachineCode mc={0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV,&old,&mc) && mc.size);
  void *page=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page!=MAP_FAILED);
  memcpy(page,mc.bytes,mc.size);
  assert(!mprotect(page,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*native)(uint64_t);
  _Static_assert(sizeof native==sizeof page,"native x64 entry fits a pointer");
  memcpy(&native,&page,sizeof native);
#endif
  const uint64_t xs[]={0,1,0x20,0x40,0x80,UINT64_C(1)<<40,UINT64_MAX};
  uint64_t mask=type_mask(ty);
  for(unsigned j=0;j<AIR_ARRAY_COUNT(xs);++j) {
    uint64_t x=xs[j]&mask, filtered=x&keep;
    uint64_t expect=((filtered|force)+(shared?filtered:0))&mask;
    if (ty==AIR_U64) {
      uint64_t got=123;
      assert(air_interpret_scalar(&old,&x,1,1000,&got)==AIR_INTERPRET_OK && got==expect);
      assert(air_interpret_scalar(&f,&x,1,1000,&got)==AIR_INTERPRET_OK && got==expect);
    }
#if defined(__linux__) && defined(__x86_64__)
    assert((native(x)&mask)==expect);
#endif
  }
#if defined(__linux__) && defined(__x86_64__)
  assert(!munmap(page,mc.size));
  air_machine_code_dispose(&mc);
#endif
}

static void check_covered_mask_keeps_load(void) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8|AIR_MEM_VOLATILE,.line=170},
    {.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_MAX-32},
    {.op=AIR_AND,.type=AIR_U64,.a=1,.b=2},
    {.op=AIR_IMM,.type=AIR_U64,.imm=32},
    {.op=AIR_OR,.type=AIR_U64,.a=3,.b=4}
  };
  AirBlock b={.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=5};
  AirFunction f={.v=v,.nv=b.end,.block=&b,.nb=1,.argc=1};
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_valid(&f) && air_local_combine(&f,&b,&local,5)==5 && air_valid(&f));
  assert(v[1].op==AIR_LOAD && v[1].aux==(8|AIR_MEM_VOLATILE) && v[1].line==170);
  assert(v[5].a==1 && v[5].b==4);
}

static void check_selected_udiv(AirType ty, AirType arm_type, AirOp op,
                                uint64_t yes, uint64_t no, int sharing, int fold) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=arm_type,.imm=yes,.line=180},
    {.op=AIR_IMM,.type=arm_type,.imm=no,.line=181},
    {.op=AIR_SELECT,.type=ty,.a=1,.b=2,.c=3,.line=182},
    {.op=op,.type=ty,.a=0,.b=4,.line=183},
    {.op=AIR_ADD,.type=ty,.a=5,.b=sharing==2?2:4}
  };
  AirBlock b={.end=sharing?7:6,.exit=AIR_RET,.result=sharing?6:5};
  uint8_t param_f64[]={0,0};
  AirFunction f={.v=v,.nv=b.end,.vcap=b.end,.block=&b,.nb=1,.bcap=1,
                 .argc=2,.param_f64=param_f64};
  assert(air_valid(&f));
  AirValue before[AIR_ARRAY_COUNT(v)];
  memcpy(before,v,sizeof v);
  AirFunction old=f; old.v=before;
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_local_combine(&f,&b,&local,5)==5 && air_valid(&f));
  assert(v[5].op==(fold?AIR_SHR:op) && v[5].a==0 && v[5].b==4 && v[5].line==183);
  assert(v[4].op==AIR_SELECT && v[4].a==1 && v[4].b==2 && v[4].c==3 && v[4].line==182);
  assert(v[2].line==180 && v[3].line==181);
  if (fold) {
    assert(v[2].imm==(unsigned)__builtin_ctzll(yes) &&
           v[3].imm==(unsigned)__builtin_ctzll(no));
  } else assert(v[2].imm==yes && v[3].imm==no);
  /* Zero and invalid/wider arms are structural negatives; don't run a
   * generated divide by zero or a mixed-width reference on host hardware. */
  if (!yes || !no || ty!=arm_type) return;
  if (air_int_width(ty)<32) return;

#if defined(__linux__) && defined(__x86_64__)
  AirMachineCode mc={0};
  AirCompileError error={0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&old,&mc,NULL,&error) && mc.size);
  void *page=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page!=MAP_FAILED);
  memcpy(page,mc.bytes,mc.size);
  assert(!mprotect(page,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*native)(uint64_t,uint64_t);
  _Static_assert(sizeof native==sizeof page,"native x64 entry fits a pointer");
  memcpy(&native,&page,sizeof native);
#endif
  const uint64_t xs[]={0,1,7,8,31,32,63,64,UINT64_MAX,UINT64_MAX>>1,
                       UINT64_C(0x8000000000000000),UINT32_MAX};
  uint64_t mask=type_mask(ty);
  for(unsigned j=0;j<AIR_ARRAY_COUNT(xs);++j) for(unsigned c=0;c<3;c++) {
    uint64_t x=xs[j]&mask, d=c?yes:no, args[]={x,c};
    uint64_t quotient=op==AIR_SDIV?(uint64_t)((int64_t)x/(int64_t)d):x/d;
    uint64_t expect=(quotient+(sharing==1?d:sharing==2?yes:0))&mask;
    if (mask==UINT64_MAX && fold) {
      uint64_t got=123;
      assert(air_interpret_scalar(&f,args,2,1000,&got)==AIR_INTERPRET_OK && got==expect);
    }
#if defined(__linux__) && defined(__x86_64__)
    assert((native(x,c)&mask)==expect);
#endif
  }
#if defined(__linux__) && defined(__x86_64__)
  assert(!munmap(page,mc.size));
  air_machine_code_dispose(&mc);
#endif
}

static void check_selected_udiv_keeps_reads(void) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8|AIR_MEM_VOLATILE,.line=192},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8|AIR_MEM_VOLATILE,.line=193},
    {.op=AIR_IMM,.type=AIR_U64,.imm=8},
    {.op=AIR_IMM,.type=AIR_U64,.imm=32},
    {.op=AIR_SELECT,.type=AIR_U64,.a=2,.b=3,.c=4},
    {.op=AIR_UDIV,.type=AIR_U64,.a=1,.b=5}
  };
  AirBlock b={.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=6};
  AirFunction f={.v=v,.nv=b.end,.block=&b,.nb=1,.argc=1};
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  f.npins=1; /* Opaque pinned state is outside this transformation. */
  assert(air_local_combine(&f,&b,&local,6)==6 && v[6].op==AIR_UDIV &&
         v[3].imm==8 && v[4].imm==32);
  f.npins=0;
  assert(air_valid(&f) && air_local_combine(&f,&b,&local,6)==6 && air_valid(&f));
  assert(v[1].op==AIR_LOAD && v[1].aux==(8|AIR_MEM_VOLATILE) && v[1].line==192);
  assert(v[2].op==AIR_LOAD && v[2].aux==(8|AIR_MEM_VOLATILE) && v[2].line==193);
  assert(v[6].op==AIR_SHR && v[6].a==1 && v[6].b==5 && v[5].a==2);
}

static void check_one_hot_compare(AirType ty, AirCc cc, uint64_t bit,
                                  uint64_t literal, int reverse, int shared,
                                  int folded) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty},
    {.op=AIR_IMM,.type=ty,.imm=bit},
    {.op=AIR_AND,.type=ty,.a=reverse?1:0,.b=reverse?0:1},
    {.op=AIR_IMM,.type=ty,.imm=literal},
    {.op=AIR_ICMP,.type=AIR_U64,.a=2,.b=shared?1:3,.aux=cc,.line=199}
  };
  AirBlock b={.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=4};
  uint8_t param_f64[]={0};
  AirFunction f={.v=v,.nv=b.end,.vcap=b.end,.block=&b,.nb=1,.bcap=1,
                 .argc=1,.param_f64=param_f64};
  assert(air_valid(&f));
  AirValue before[AIR_ARRAY_COUNT(v)];
  memcpy(before,v,sizeof v);
  AirFunction old=f; old.v=before;
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_local_combine(&f,&b,&local,4)==4 && air_valid(&f));
  assert(v[1].imm==bit && v[2].op==AIR_AND && v[4].a==2 && v[4].line==199);
  if (!folded) {
    assert(v[4].op==AIR_ICMP && v[4].aux==cc && v[3].imm==literal);
  } else if (cc==AIR_CC_EQ) {
    assert(v[4].op==AIR_ICMP && v[4].aux==AIR_CC_NE && v[3].imm==0 && v[4].b==3);
  } else {
    assert(v[4].op==AIR_ZERO && v[3].imm==literal);
  }
  if (air_int_width(ty)<32) return;

#if defined(__linux__) && defined(__x86_64__)
  AirMachineCode mc={0};
  AirCompileError error={0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&old,&mc,NULL,&error) && mc.size);
  void *page=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page!=MAP_FAILED);
  memcpy(page,mc.bytes,mc.size);
  assert(!mprotect(page,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*native)(uint64_t);
  _Static_assert(sizeof native==sizeof page,"native x64 entry fits a pointer");
  memcpy(&native,&page,sizeof native);
#endif
  const uint64_t xs[]={0,1,bit,bit>>1,bit^1,UINT64_MAX,UINT64_C(1)<<63};
  for(unsigned j=0;j<AIR_ARRAY_COUNT(xs);++j) {
    uint64_t x=xs[j], m=x&bit;
    uint64_t want=cc==AIR_CC_EQ?m==literal:cc==AIR_CC_NE?m!=literal:m<literal;
    if (ty==AIR_U64) {
      uint64_t got=123;
      assert(air_interpret_scalar(&f,&x,1,1000,&got)==AIR_INTERPRET_OK && got==want);
    }
#if defined(__linux__) && defined(__x86_64__)
    assert(native(x)==want);
#endif
  }
#if defined(__linux__) && defined(__x86_64__)
  assert(!munmap(page,mc.size));
  air_machine_code_dispose(&mc);
#endif
}

static void check_one_hot_preserves_volatile(void) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8|AIR_MEM_VOLATILE,.line=201},
    {.op=AIR_IMM,.type=AIR_U64,.imm=32},
    {.op=AIR_AND,.type=AIR_U64,.a=1,.b=2},
    {.op=AIR_ICMP,.type=AIR_U64,.a=3,.b=2,.aux=AIR_CC_NE}
  };
  AirBlock b={.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=4};
  AirFunction f={.v=v,.nv=b.end,.block=&b,.nb=1,.argc=1};
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_valid(&f) && air_local_combine(&f,&b,&local,4)==4 && air_valid(&f));
  assert(v[1].op==AIR_LOAD && v[1].aux==(8|AIR_MEM_VOLATILE) && v[1].line==201);
  assert(v[3].op==AIR_AND && v[3].a==1 && v[3].b==2 && v[2].imm==32);
  assert(v[4].op==AIR_ZERO && v[4].a==3);
}

static void check_shift_mask_compare(AirType ty, AirOp shift, AirCc cc, uint64_t count,
                                     uint64_t mask, uint64_t literal, int reuse,
                                     int sharing, int fold) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty},
    {.op=AIR_IMM,.type=ty,.imm=count},
    {.op=shift,.type=ty,.a=0,.b=1,.line=212},
    {.op=AIR_IMM,.type=ty,.imm=mask},
    {.op=AIR_AND,.type=ty,.a=2,.b=3},
    {.op=AIR_IMM,.type=ty,.imm=literal},
    {.op=AIR_ICMP,.type=AIR_U64,.a=4,.b=reuse?3:5,.aux=cc,.line=213},
    {.op=AIR_ADD,.type=AIR_U64,.a=6,.b=sharing==1?2:sharing==2?4:5}
  };
  AirBlock b={.end=sharing?8:7,.exit=AIR_RET,.result=sharing?7:6};
  uint8_t param_f64[]={0};
  AirFunction f={.v=v,.nv=b.end,.vcap=b.end,.block=&b,.nb=1,.bcap=1,
                 .argc=1,.param_f64=param_f64};
  assert(air_valid(&f));
  AirValue before[AIR_ARRAY_COUNT(v)];
  memcpy(before,v,sizeof v);
  AirFunction old=f; old.v=before;
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_local_combine(&f,&b,&local,6)==6 && air_valid(&f));
  assert(v[6].op==AIR_ICMP && v[6].a==4 && v[6].aux==cc && v[6].line==213);
  if (fold) {
    assert(v[2].op==AIR_IMM && v[2].imm==(mask<<count) && v[2].line==212);
    assert(v[4].a==0 && v[4].b==2 && v[v[6].b].imm==(literal<<count));
  } else {
    assert(v[2].op==shift && v[4].a==2 && v[4].b==3 && v[v[6].b].imm==literal);
  }
  if (air_int_width(ty)<32) return;

#if defined(__linux__) && defined(__x86_64__)
  AirMachineCode mc={0};
  AirCompileError error={0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&old,&mc,NULL,&error) && mc.size);
  void *page=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page!=MAP_FAILED);
  memcpy(page,mc.bytes,mc.size);
  assert(!mprotect(page,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*native)(uint64_t);
  _Static_assert(sizeof native==sizeof page,"native x64 entry fits a pointer");
  memcpy(&native,&page,sizeof native);
#endif
  const uint64_t extras[]={UINT64_MAX,UINT64_C(1)<<63,UINT32_MAX};
  for(unsigned j=0;j<128+AIR_ARRAY_COUNT(extras);++j) {
    uint64_t x=j<128?j:extras[j-128];
    x&=type_mask(ty);
    uint64_t sh=x>>count;
    if (shift==AIR_SAR && (x>>63)) sh|=UINT64_MAX<<(64-count);
    uint64_t filtered=sh&mask;
    uint64_t want=cc==AIR_CC_EQ?filtered==literal:cc==AIR_CC_NE?filtered!=literal:filtered<literal;
    if (sharing) want+=sharing==1?sh:sharing==2?filtered:literal;
    if (ty==AIR_U64) {
      uint64_t got=123;
      assert(air_interpret_scalar(&f,&x,1,1000,&got)==AIR_INTERPRET_OK && got==want);
    }
#if defined(__linux__) && defined(__x86_64__)
    assert(native(x)==want);
#endif
  }
#if defined(__linux__) && defined(__x86_64__)
  assert(!munmap(page,mc.size));
  air_machine_code_dispose(&mc);
#endif
}

static void check_shift_mask_keeps_load(void) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8|AIR_MEM_VOLATILE,.line=217},
    {.op=AIR_IMM,.type=AIR_U64,.imm=2},
    {.op=AIR_SHR,.type=AIR_U64,.a=1,.b=2},
    {.op=AIR_IMM,.type=AIR_U64,.imm=7},
    {.op=AIR_AND,.type=AIR_U64,.a=3,.b=4},
    {.op=AIR_IMM,.type=AIR_U64,.imm=5},
    {.op=AIR_ICMP,.type=AIR_U64,.a=5,.b=6,.aux=AIR_CC_EQ}
  };
  AirBlock b={.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=7};
  AirFunction f={.v=v,.nv=b.end,.block=&b,.nb=1,.argc=1};
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_valid(&f) && air_local_combine(&f,&b,&local,7)==7 && air_valid(&f));
  assert(v[1].op==AIR_LOAD && v[1].aux==(8|AIR_MEM_VOLATILE) && v[1].line==217);
  assert(v[3].op==AIR_IMM && v[3].imm==28 && v[5].a==1 && v[5].b==3 && v[6].imm==20);
}

static void check_truth_shift_mask(AirType ty, unsigned count, uint64_t mask,
                                   int consumer, int sharing, int fold) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty},
    {.op=AIR_IMM,.type=ty,.imm=count,.line=230},
    {.op=AIR_SHR,.type=ty,.a=0,.b=1,.line=231},
    {.op=AIR_IMM,.type=ty,.imm=mask},
    {.op=AIR_AND,.type=ty,.a=2,.b=3,.line=232},
    {.op=sharing?AIR_ADD:AIR_IMM,.type=ty,.a=sharing?2:0,.b=0,.imm=0},
    {.op=AIR_IMM,.type=ty,.imm=0}
  };
  unsigned end=sharing?6:5;
  AirBlock blocks[2]={
    {.start=0,.end=end,.exit=consumer?AIR_RET:AIR_JNZ,.result=4,.target=1},
    {.start=end,.end=7,.exit=AIR_RET,.result=6}
  };
  uint8_t param_f64[]={0};
  AirFunction f={.v=v,.nv=7,.vcap=7,.block=blocks,.nb=2,.bcap=2,
                 .argc=1,.param_f64=param_f64};
  assert(air_valid(&f));
  /* The production table has one entry per value plus the branch use. */
  int refs[AIR_ARRAY_COUNT(v)+1];
  AirLocalUses local={.user=refs,.start=0,.end=end};
  assert(air_local_combine(&f,&blocks[0],&local,4)==4 && air_valid(&f));
  assert(v[1].imm==count && v[1].line==230 && v[4].line==232);
  if (fold) {
    assert(v[2].op==AIR_IMM && v[2].imm==(mask<<count) && v[2].line==231);
    assert(v[4].op==AIR_AND && v[4].a==0 && v[4].b==2);
    assert(v[3].op==AIR_IMM && v[3].imm==mask && v[0].op==AIR_ARG);
  } else {
    assert(v[2].op==AIR_SHR && v[2].a==0 && v[2].b==1 && v[2].line==231);
    assert(v[4].op==AIR_AND && v[4].a==2 && v[4].b==3);
  }
  if (consumer || sharing || !fold) return;
  /* The branch sees the same zero/nonzero condition, never the same word. */
  for (uint64_t x=0;x<256;x++) {
    uint64_t old=((x>>count)&mask)!=0, moved=(x&(mask<<count))!=0;
    assert(old==moved);
  }
  /* Documented negative control: x=8, s=1, M=4 has values 4 and 8 while
   * both are true. An integer consumer must keep the original shape. */
  assert((((8u>>1)&4u)==4u) && ((8u&(4u<<1))==8u) && ((4u!=0)==(8u!=0)));
}

/* The branch may observe the AND through COPY (and optionally ZERO).
 * Every spelling tests the same zero/nonzero condition, so the mask moves. */
static void check_truth_shift_copy(int zero, int copy) {
  AirValue v[8]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=8},
    {.op=AIR_SHR,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0xff},
    {.op=AIR_AND,.type=AIR_U64,.a=2,.b=3},
  };
  unsigned n=5, cond=4;
  if (copy) { v[n]=(AirValue){.op=AIR_COPY,.type=AIR_U64,.a=cond}; cond=n++; }
  if (zero) { v[n]=(AirValue){.op=AIR_ZERO,.type=AIR_U64,.a=cond}; cond=n++; }
  v[n]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=0};
  AirBlock blocks[2]={
    {.start=0,.end=n,.exit=AIR_JNZ,.result=cond,.target=1},
    {.start=n,.end=n+1,.exit=AIR_RET,.result=n}
  };
  uint8_t param_f64[]={0};
  AirFunction f={.v=v,.nv=n+1,.vcap=8,.block=blocks,.nb=2,.bcap=2,
                 .argc=1,.param_f64=param_f64};
  assert(air_valid(&f));
  int refs[9];
  AirLocalUses local={.user=refs,.start=0,.end=n};
  assert(air_local_combine(&f,&blocks[0],&local,4)==4 && air_valid(&f));
  assert(v[2].op==AIR_IMM && v[2].imm==(UINT64_C(0xff)<<8));
  assert(v[4].op==AIR_AND && v[4].a==0 && v[4].b==2);
}

/* Truncating to 32 bits observes different bit positions before and after
 * moving the shift: x=1<<32 gives 1 originally and 0 after the bad edit. */
static void check_truth_shift_narrow(int invert, int widen_again) {
  AirValue v[11]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=32},
    {.op=AIR_SHR,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=3},
    {.op=AIR_AND,.type=AIR_U64,.a=2,.b=3},
    {.op=AIR_COPY,.type=AIR_U32,.a=4}
  };
  unsigned n=6, cond=5;
  if (widen_again) { v[n]=(AirValue){.op=AIR_COPY,.type=AIR_U64,.a=cond}; cond=n++; }
  if (invert) { v[n]=(AirValue){.op=AIR_ZERO,.type=AIR_U64,.a=cond}; cond=n++; }
  v[n]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=0};
  v[n+1]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=1};
  AirBlock blocks[3]={
    {.end=n,.exit=AIR_JNZ,.result=cond,.target=2},
    {.start=n,.end=n+1,.exit=AIR_RET,.result=n},
    {.start=n+1,.end=n+2,.exit=AIR_RET,.result=n+1}
  };
  uint8_t params[]={0}; AirFunction f={.v=v,.nv=n+2,.vcap=11,.block=blocks,
      .nb=3,.bcap=3,.argc=1,.param_f64=params};
  int owners[12]; AirLocalUses local={.user=owners,.end=n};
  assert(air_valid(&f) && air_local_combine(&f,blocks,&local,4)==4 && air_valid(&f));
  assert(v[2].op==AIR_SHR && v[4].a==2 && v[4].b==3);
}

/* A value's sole user is not necessarily its sole operand occurrence.
 * Mutating K into a mask/count changes K/K and K%K even when all other
 * occurrences are divisors. Test actual optimized values, not just shape. */
static void check_divisor_occurrences(AirOp op, int form) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64}, {.op=AIR_IMM,.type=AIR_U64,.imm=8},
    {.op=op,.type=AIR_U64,.a=0,.b=1}, {.op=op,.type=AIR_U64,.a=1,.b=1},
    {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=3}
  };
  if (form==0) v[2].a=1;                       /* K op K, sole user */
  if (form==2) {v[2].a=1; v[3].a=0;}           /* aliased user first */
  if (form==3) v[3].a=0;                       /* ordinary shared divisor */
  unsigned n=form==0?3:5;
  AirBlock b={.end=n,.exit=AIR_RET,.result=n-1}; uint8_t params[]={0};
  AirFunction f={.v=v,.nv=n,.vcap=n,.block=&b,.nb=1,.bcap=1,.argc=1,.param_f64=params};
  AirAllocation alloc={0};
  assert(air_valid(&f) && air_optimize(&f,&alloc) && air_valid(&f));
  for (uint64_t x=0;x<32;++x) {
    uint64_t k=op==AIR_UDIV?1:0, part=op==AIR_UDIV?x/8:x%8;
    uint64_t want=form==0?k:form==3?part+part:k+part, got;
    assert(air_interpret_scalar(&f,&x,1,1000,&got)==AIR_INTERPRET_OK && got==want);
  }
  if (form==3) assert(v[2].op==(op==AIR_UDIV?AIR_SHR:AIR_AND));
  free(alloc.last); free(alloc.reg); free(alloc.spill); free(alloc.var_reg); free(alloc.var_slot);
}

/* A same-width mask or ZEXT cannot prove the sign bit clear. Give AND a
 * different (signed) result tag so the all-bits mask is not eliminated
 * as a same-carrier identity before its comparison is reached. */
static void check_compare_sign_bit(AirOp producer, AirCc cc, unsigned bytes) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U32}, {.op=AIR_ARG,.type=AIR_U32,.imm=1},
    {.op=AIR_IMM,.type=AIR_U32,.imm=bytes==4?UINT32_MAX:UINT16_MAX},
    {.op=producer,.type=AIR_I32,.a=0,.b=2}, {.op=producer,.type=AIR_I32,.a=1,.b=2},
    {.op=AIR_ICMP,.type=AIR_U64,.a=3,.b=4,.aux=cc},
    {.op=AIR_IMM,.type=AIR_U64,.imm=7}, {.op=AIR_XOR,.type=AIR_U64,.a=5,.b=6}
  };
  if (producer==AIR_ZEXT) {v[3].b=v[4].b=0; v[3].aux=v[4].aux=bytes;}
  AirBlock b={.end=8,.exit=AIR_RET,.result=7}; uint8_t params[]={0,0}; uint32_t count=100;
  AirFunction f={.v=v,.nv=8,.vcap=8,.block=&b,.nb=1,.bcap=1,.argc=2,
                 .param_f64=params,.is_aot=1,.block_counts=&count};
  AirSchedStats stats={0};
  assert(air_valid(&f) && air_schedule(&f,NULL,AIR_TARGET_X64_SYSV,AIR_SCHED_MODE_EGRAPH,&stats));
  int predicates=0;
  for (unsigned j=0;j<f.nv;j++) if (f.v[j].op==AIR_ICMP) {
    assert(f.v[j].aux==(bytes==4?(int)cc:(int)cc+4)); predicates++;
  }
  assert(predicates==1 && air_valid(&f));
#if defined(__linux__) && defined(__x86_64__)
  AirMachineCode mc={0}; assert(air_compile_copy(AIR_TARGET_X64_SYSV,&f,&mc) && mc.size);
  void *page=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page!=MAP_FAILED); memcpy(page,mc.bytes,mc.size);
  assert(!mprotect(page,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t,uint64_t); memcpy(&fn,&page,sizeof fn);
  const uint32_t words[]={0,1,UINT16_MAX,INT32_MAX,UINT32_C(1)<<31,UINT32_MAX};
  for (unsigned l=0;l<AIR_ARRAY_COUNT(words);l++) for (unsigned r=0;r<AIR_ARRAY_COUNT(words);r++) {
    int32_t x=(int32_t)(words[l] & (bytes==4?UINT32_MAX:UINT16_MAX));
    int32_t y=(int32_t)(words[r] & (bytes==4?UINT32_MAX:UINT16_MAX));
    int expected=cc==AIR_CC_SLT?x<y:cc==AIR_CC_SLE?x<=y:cc==AIR_CC_SGT?x>y:x>=y;
    assert(fn(words[l],words[r])==(uint64_t)(expected^7));
  }
  assert(!munmap(page,mc.size)); air_machine_code_dispose(&mc);
#endif
}

/* Structural identities added on top of the documented scalar queue. Each
 * case also records a control where the same shape must not be rewritten. */
static void check_structural_identities(void) {
  /* x & ~x -> 0. The complement keeps its other user. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_BNOT,.type=AIR_U64,.a=0,.line=240},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1,.line=241},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=1}
    };
    AirBlock b={.end=4,.exit=AIR_RET,.result=3};
    AirFunction f={.v=v,.nv=4,.block=&b,.nb=1,.argc=1};
    int refs[5];
    AirLocalUses local={.user=refs,.start=0,.end=4};
    assert(air_valid(&f) && air_local_combine(&f,&b,&local,2)==2 && air_valid(&f));
    assert(v[2].op==AIR_IMM && v[2].imm==0 && v[1].op==AIR_BNOT && v[3].a==2);
  }
  /* x | ~x and x ^ ~x are all ones; the 8-bit word is only 0xff. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U8},
      {.op=AIR_BNOT,.type=AIR_U8,.a=0},
      {.op=AIR_OR,.type=AIR_U8,.a=1,.b=0}
    };
    AirBlock b={.end=3,.exit=AIR_RET,.result=2};
    AirFunction f={.v=v,.nv=3,.block=&b,.nb=1,.argc=1};
    int refs[4];
    AirLocalUses local={.user=refs,.start=0,.end=3};
    assert(air_valid(&f) && air_local_combine(&f,&b,&local,2)==2 && air_valid(&f));
    assert(v[2].op==AIR_IMM && v[2].imm==UINT8_MAX);
  }
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_BNOT,.type=AIR_U64,.a=0},
      {.op=AIR_XOR,.type=AIR_U64,.a=0,.b=1}
    };
    AirBlock b={.end=3,.exit=AIR_RET,.result=2};
    AirFunction f={.v=v,.nv=3,.block=&b,.nb=1,.argc=1};
    int refs[4];
    AirLocalUses local={.user=refs,.start=0,.end=3};
    assert(air_valid(&f) && air_local_combine(&f,&b,&local,2)==2 && air_valid(&f));
    assert(v[2].op==AIR_IMM && v[2].imm==UINT64_MAX);
  }
  /* An XOR-with-all-ones carrier is the same complement. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_MAX},
      {.op=AIR_XOR,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_AND,.type=AIR_U64,.a=2,.b=0}
    };
    AirBlock b={.end=4,.exit=AIR_RET,.result=3};
    AirFunction f={.v=v,.nv=4,.block=&b,.nb=1,.argc=1};
    int refs[5];
    AirLocalUses local={.user=refs,.start=0,.end=4};
    assert(air_valid(&f) && air_local_combine(&f,&b,&local,3)==3 && air_valid(&f));
    assert(v[3].op==AIR_IMM && v[3].imm==0);
  }
  /* x & ~y is not zero when x and y are independent. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_BNOT,.type=AIR_U64,.a=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=2}
    };
    AirBlock b={.end=4,.exit=AIR_RET,.result=3};
    AirFunction f={.v=v,.nv=4,.block=&b,.nb=1,.argc=2};
    int refs[5];
    AirLocalUses local={.user=refs,.start=0,.end=4};
    assert(air_valid(&f) && air_local_combine(&f,&b,&local,3)==3 && air_valid(&f));
    assert(v[3].op==AIR_AND && v[3].a==0 && v[3].b==2);
  }

  /* (x|y) ^ (x&y) -> x^y, with the AND operands commuted. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_OR,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_AND,.type=AIR_U64,.a=1,.b=0},
      {.op=AIR_XOR,.type=AIR_U64,.a=2,.b=3,.line=245}
    };
    AirBlock b={.end=5,.exit=AIR_RET,.result=4};
    AirFunction f={.v=v,.nv=5,.block=&b,.nb=1,.argc=2};
    int refs[6];
    AirLocalUses local={.user=refs,.start=0,.end=5};
    assert(air_valid(&f) && air_local_combine(&f,&b,&local,4)==4 && air_valid(&f));
    assert(v[4].op==AIR_XOR && v[4].a==0 && v[4].b==1 && v[4].line==245);
  }
  /* A still-live union blocks the edit. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_OR,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_XOR,.type=AIR_U64,.a=2,.b=3},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=0}
    };
    AirBlock b={.end=6,.exit=AIR_RET,.result=4};
    AirFunction f={.v=v,.nv=6,.block=&b,.nb=1,.argc=2};
    int refs[7];
    AirLocalUses local={.user=refs,.start=0,.end=6};
    assert(air_valid(&f) && air_local_combine(&f,&b,&local,4)==4 && air_valid(&f));
    assert(v[4].op==AIR_XOR && v[4].a==2 && v[4].b==3);
  }

  /* (x^y)^y -> x. Only the outer result changes. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_XOR,.type=AIR_U64,.a=0,.b=1,.line=248},
      {.op=AIR_XOR,.type=AIR_U64,.a=2,.b=1,.line=249}
    };
    AirBlock b={.end=4,.exit=AIR_RET,.result=3};
    AirFunction f={.v=v,.nv=4,.block=&b,.nb=1,.argc=2};
    int refs[5];
    AirLocalUses local={.user=refs,.start=0,.end=4};
    assert(air_valid(&f) && air_local_combine(&f,&b,&local,3)==0 && air_valid(&f));
    assert(v[2].op==AIR_XOR && v[2].line==248 && v[3].op==AIR_XOR && v[3].line==249);
  }
  /* A different outer RHS does not cancel. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_ARG,.type=AIR_U64,.imm=2},
      {.op=AIR_XOR,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_XOR,.type=AIR_U64,.a=3,.b=2}
    };
    AirBlock b={.end=5,.exit=AIR_RET,.result=4};
    AirFunction f={.v=v,.nv=5,.block=&b,.nb=1,.argc=3};
    int refs[6];
    AirLocalUses local={.user=refs,.start=0,.end=5};
    assert(air_valid(&f) && air_local_combine(&f,&b,&local,4)==4 && air_valid(&f));
    assert(v[4].op==AIR_XOR && v[4].a==3 && v[4].b==2);
  }

  /* x | (x&y) -> x and x & (x|y) -> x, at an 8-bit width too. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U8},
      {.op=AIR_ARG,.type=AIR_U8,.imm=1},
      {.op=AIR_AND,.type=AIR_U8,.a=0,.b=1},
      {.op=AIR_OR,.type=AIR_U8,.a=0,.b=2,.line=252}
    };
    AirBlock b={.end=4,.exit=AIR_RET,.result=3};
    AirFunction f={.v=v,.nv=4,.block=&b,.nb=1,.argc=2};
    int refs[5];
    AirLocalUses local={.user=refs,.start=0,.end=4};
    assert(air_valid(&f) && air_local_combine(&f,&b,&local,3)==0 && air_valid(&f));
    assert(v[3].op==AIR_OR && v[3].line==252);
  }
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_OR,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=2,.line=253}
    };
    AirBlock b={.end=4,.exit=AIR_RET,.result=3};
    AirFunction f={.v=v,.nv=4,.block=&b,.nb=1,.argc=2};
    int refs[5];
    AirLocalUses local={.user=refs,.start=0,.end=4};
    assert(air_valid(&f) && air_local_combine(&f,&b,&local,3)==0 && air_valid(&f));
    assert(v[3].op==AIR_AND && v[3].line==253);
  }
  /* A disjoint inner operand does not absorb. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_ARG,.type=AIR_U64,.imm=2},
      {.op=AIR_AND,.type=AIR_U64,.a=1,.b=2},
      {.op=AIR_OR,.type=AIR_U64,.a=0,.b=3}
    };
    AirBlock b={.end=5,.exit=AIR_RET,.result=4};
    AirFunction f={.v=v,.nv=5,.block=&b,.nb=1,.argc=3};
    int refs[6];
    AirLocalUses local={.user=refs,.start=0,.end=5};
    assert(air_valid(&f) && air_local_combine(&f,&b,&local,4)==4 && air_valid(&f));
    assert(v[4].op==AIR_OR && v[4].a==0 && v[4].b==3);
  }
}

/* Deterministic word stream for the structural differential below. */
static uint64_t structural_state=UINT64_C(0x243f6a8885a308d3);
static uint64_t structural_next(void) {
  uint64_t x=structural_state;
  x^=x<<13; x^=x>>7; x^=x<<17;
  return structural_state=x;
}

/* Independent evaluator for the small structural functions below. AIR
 * represents a narrow value as the canonical low bits of its carrier, so
 * every result is observed through its type's width mask. */
static uint64_t structural_word(const AirFunction *f, const uint64_t *args,
                                unsigned result) {
  uint64_t word[16]={0};
  assert(f->nv<=AIR_ARRAY_COUNT(word));
  for (unsigned i=0;i<f->nv;i++) {
    const AirValue *v=&f->v[i];
    uint64_t a=word[v->a], b=word[v->b], out=0;
    switch (v->op) {
    case AIR_ARG: out=args[v->imm]; break;
    case AIR_IMM: out=v->imm; break;
    case AIR_BNOT: out=~a; break;
    case AIR_AND: out=a&b; break;
    case AIR_OR: out=a|b; break;
    case AIR_XOR: out=a^b; break;
    case AIR_ADD: out=a+b; break;
    case AIR_SUB: out=a-b; break;
    case AIR_MUL: out=a*b; break;
    case AIR_SHR: out=a>>(b&63); break;
    case AIR_SHL: out=a<<(b&63); break;
    case AIR_NEG: out=(uint64_t)(0-a); break;
    case AIR_ZERO: out=!a; break;
    case AIR_ICMP: out=air_fold_icmp((AirCc)v->aux,a,b); break;
    case AIR_SELECT: out=a?b:word[v->c]; break;
    default: assert(!"unexpected structural op"); break;
    }
    unsigned width=air_int_width(v->type);
    word[i]=width&&width<64?out&((UINT64_C(1)<<width)-1):out;
  }
  return word[result];
}

/* Run the real local combiner on one small function and require the edit to
 * preserve the observed result on random canonical argument words. Admission
 * may stay conservative, but it must never change the value: this is the
 * equivalence check between the handwritten transform and the identity the
 * DSL rule declares. Returns the post-combine result id. */
static unsigned structural_differential(AirValue *values, unsigned nv,
                                        unsigned argc, unsigned target) {
  assert(nv<=16 && argc<=3);
  AirValue original[16];
  memcpy(original,values,nv*sizeof *original);
  AirBlock block={.end=nv,.exit=AIR_RET,.result=target};
  AirFunction f={.v=values,.nv=nv,.block=&block,.nb=1,.argc=argc};
  AirBlock past_block={.end=nv,.exit=AIR_RET,.result=target};
  AirFunction past={.v=original,.nv=nv,.block=&past_block,.nb=1,.argc=argc};
  int refs[17];
  AirLocalUses local={.user=refs,.start=0,.end=nv};
  assert(air_valid(&f));
  unsigned result=air_local_combine(&f,&block,&local,target);
  assert(air_valid(&f));
  for (unsigned round=0;round<32;round++) {
    uint64_t args[3]={structural_next(),structural_next(),structural_next()};
    assert(structural_word(&past,args,target)==structural_word(&f,args,result));
  }
  return result;
}

/* The seven structural DSL identities (complement trio, union/intersection,
 * nested XOR and the two absorptions) compared against their handwritten
 * local-combine transforms at every legal width, with the documented
 * negative controls pinned. */
static void check_structural_differential(void) {
  static const AirType types[]={AIR_U8,AIR_U16,AIR_U32,AIR_U64};
  for (unsigned t=0;t<AIR_ARRAY_COUNT(types);t++) {
    AirType ty=types[t];
    uint64_t all=type_mask(ty);
    for (unsigned outer=0;outer<3;outer++) {
      AirOp op=outer==0?AIR_AND:outer==1?AIR_OR:AIR_XOR;
      uint64_t fill=op==AIR_AND?0:all;
      for (unsigned form=0;form<2;form++) {
        /* A complement is BNOT(x) or x XOR the exact width mask. */
        AirValue v[]={
          {.op=AIR_ARG,.type=ty},
          {.op=AIR_IMM,.type=ty,.imm=all},
          {.op=form?AIR_XOR:AIR_BNOT,.type=ty,.a=0,.b=form?1:0},
          {.op=op,.type=ty,.a=0,.b=2}
        };
        assert(structural_differential(v,4,1,3)==3);
        assert(v[3].op==AIR_IMM && v[3].imm==fill);
      }
      if (all>1) {
        /* Negative control: a mask missing one bit is not a complement.
         * The XOR's other operand is independent, so no other rule applies. */
        AirValue v[]={
          {.op=AIR_ARG,.type=ty},
          {.op=AIR_ARG,.type=ty,.imm=1},
          {.op=AIR_IMM,.type=ty,.imm=all-1},
          {.op=AIR_XOR,.type=ty,.a=1,.b=2},
          {.op=op,.type=ty,.a=0,.b=3}
        };
        assert(structural_differential(v,5,2,4)==4);
        assert(v[4].op==op && v[4].a==0 && v[4].b==3);
      }
      /* Negative control: the complement of an independent value. */
      {
        AirValue v[]={
          {.op=AIR_ARG,.type=ty},
          {.op=AIR_ARG,.type=ty,.imm=1},
          {.op=AIR_BNOT,.type=ty,.a=1},
          {.op=op,.type=ty,.a=0,.b=2}
        };
        assert(structural_differential(v,4,2,3)==3);
        assert(v[3].op==op && v[3].a==0 && v[3].b==2);
      }
    }

    /* (x|y) ^ (x&y) = x^y, both operand orders and both XOR sides. */
    for (unsigned order=0;order<2;order++) {
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_OR,.type=ty,.a=order?1:0,.b=order?0:1},
        {.op=AIR_AND,.type=ty,.a=0,.b=1},
        {.op=AIR_XOR,.type=ty,.a=2,.b=3}
      };
      assert(structural_differential(v,5,2,4)==4);
      assert(v[4].op==AIR_XOR &&
             ((v[4].a==0&&v[4].b==1)||(v[4].a==1&&v[4].b==0)));
    }
    /* Negative control: only one operand is shared. */
    {
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_ARG,.type=ty,.imm=2},
        {.op=AIR_OR,.type=ty,.a=0,.b=1},
        {.op=AIR_AND,.type=ty,.a=0,.b=2},
        {.op=AIR_XOR,.type=ty,.a=3,.b=4}
      };
      assert(structural_differential(v,6,3,5)==5);
      assert(v[5].op==AIR_XOR && v[5].a==3 && v[5].b==4);
    }

    /* (x^y)^y = x with the inner XOR on either side. */
    for (unsigned side=0;side<2;side++) {
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_XOR,.type=ty,.a=0,.b=1},
        {.op=AIR_XOR,.type=ty,.a=side?1:2,.b=side?2:1}
      };
      assert(structural_differential(v,4,2,3)==0);
    }
    /* Negative control: the outer operand is not inside the inner XOR. */
    {
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_ARG,.type=ty,.imm=2},
        {.op=AIR_XOR,.type=ty,.a=0,.b=1},
        {.op=AIR_XOR,.type=ty,.a=3,.b=2}
      };
      assert(structural_differential(v,5,3,4)==4);
      assert(v[4].op==AIR_XOR && v[4].a==3 && v[4].b==2);
    }

    /* x | (x&y) = x and x & (x|y) = x, inner on either side. */
    for (unsigned law=0;law<2;law++) {
      AirOp op=law?AIR_AND:AIR_OR, inner=law?AIR_OR:AIR_AND;
      for (unsigned side=0;side<2;side++) {
        AirValue v[]={
          {.op=AIR_ARG,.type=ty},
          {.op=AIR_ARG,.type=ty,.imm=1},
          {.op=inner,.type=ty,.a=0,.b=1},
          {.op=op,.type=ty,.a=side?2:0,.b=side?0:2}
        };
        assert(structural_differential(v,4,2,3)==0);
      }
    }
    /* Negative control: the survivor is not an inner operand. */
    {
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_ARG,.type=ty,.imm=2},
        {.op=AIR_AND,.type=ty,.a=1,.b=2},
        {.op=AIR_OR,.type=ty,.a=0,.b=3}
      };
      assert(structural_differential(v,5,3,4)==4);
      assert(v[4].op==AIR_OR && v[4].a==0 && v[4].b==3);
    }
  }
}

/* XOR/AND/OR lattice identities ported from match.pd (1505, 1525, 1594,
 * 1876, 1884). Each positive runs the real combiner and asserts the exact
 * rewritten shape; each negative control keeps the original shape. */
static void check_lattice_identities(void) {
  static const AirType types[]={AIR_U8,AIR_U16,AIR_U32,AIR_U64};
  for (unsigned t=0;t<AIR_ARRAY_COUNT(types);t++) {
    AirType ty=types[t];
    uint64_t all=type_mask(ty);
    /* (x ^ y) | x -> x | y, inner XOR on either side and either operand order. */
    for (unsigned side=0;side<2;side++) {
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_XOR,.type=ty,.a=side?1:0,.b=side?0:1},
        {.op=AIR_OR,.type=ty,.a=side?0:2,.b=side?2:0}
      };
      assert(structural_differential(v,4,2,3)==3);
      assert(v[3].op==AIR_OR &&
             ((v[3].a==0&&v[3].b==1)||(v[3].a==1&&v[3].b==0)));
    }
    { /* Negative: the XOR does not contain the other OR operand. */
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_ARG,.type=ty,.imm=2},
        {.op=AIR_XOR,.type=ty,.a=1,.b=2},
        {.op=AIR_OR,.type=ty,.a=3,.b=0}
      };
      assert(structural_differential(v,5,3,4)==4);
      assert(v[4].op==AIR_OR && v[4].a==3 && v[4].b==0);
    }

    /* (x | y) & ~(x ^ y) -> x & y, with BNOT and XOR-all-ones complements. */
    for (unsigned form=0;form<2;form++) {
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_OR,.type=ty,.a=0,.b=1},
        {.op=AIR_XOR,.type=ty,.a=form?1:0,.b=form?0:1},
        {.op=AIR_IMM,.type=ty,.imm=all},
        {.op=form?AIR_XOR:AIR_BNOT,.type=ty,.a=3,.b=form?4:0},
        {.op=AIR_AND,.type=ty,.a=2,.b=5}
      };
      assert(structural_differential(v,7,2,6)==6);
      assert(v[6].op==AIR_AND &&
             ((v[6].a==0&&v[6].b==1)||(v[6].a==1&&v[6].b==0)));
    }
    { /* Negative: the OR and the XOR do not share both operands. */
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_ARG,.type=ty,.imm=2},
        {.op=AIR_OR,.type=ty,.a=0,.b=1},
        {.op=AIR_XOR,.type=ty,.a=0,.b=2},
        {.op=AIR_BNOT,.type=ty,.a=4},
        {.op=AIR_AND,.type=ty,.a=3,.b=5}
      };
      assert(structural_differential(v,7,3,6)==6);
      assert(v[6].op==AIR_AND && v[6].a==3 && v[6].b==5);
    }

    /* (x | y) | (x & y) -> x | y and (x | y) | (x ^ y) -> x | y. */
    for (unsigned inner=0;inner<2;inner++) {
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_OR,.type=ty,.a=0,.b=1},
        {.op=inner?AIR_XOR:AIR_AND,.type=ty,.a=1,.b=0},
        {.op=AIR_OR,.type=ty,.a=3,.b=2}
      };
      assert(structural_differential(v,5,2,4)==2);
    }
    { /* Negative: the decomposition shares only one OR operand. */
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_ARG,.type=ty,.imm=2},
        {.op=AIR_OR,.type=ty,.a=0,.b=1},
        {.op=AIR_AND,.type=ty,.a=0,.b=2},
        {.op=AIR_OR,.type=ty,.a=4,.b=3}
      };
      assert(structural_differential(v,6,3,5)==5);
      assert(v[5].op==AIR_OR && v[5].a==4 && v[5].b==3);
    }

    /* (x ^ y) ^ (x | y) -> x & y. */
    {
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_XOR,.type=ty,.a=0,.b=1},
        {.op=AIR_OR,.type=ty,.a=1,.b=0},
        {.op=AIR_XOR,.type=ty,.a=3,.b=2}
      };
      assert(structural_differential(v,5,2,4)==4);
      assert(v[4].op==AIR_AND &&
             ((v[4].a==0&&v[4].b==1)||(v[4].a==1&&v[4].b==0)));
    }
    { /* Negative: the OR uses an independent second operand. */
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_ARG,.type=ty,.imm=2},
        {.op=AIR_XOR,.type=ty,.a=0,.b=1},
        {.op=AIR_OR,.type=ty,.a=0,.b=2},
        {.op=AIR_XOR,.type=ty,.a=3,.b=4}
      };
      assert(structural_differential(v,6,3,5)==5);
      assert(v[5].op==AIR_XOR && v[5].a==3 && v[5].b==4);
    }

    /* (x & y) | (x ^ y) -> x | y. */
    {
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_AND,.type=ty,.a=0,.b=1},
        {.op=AIR_XOR,.type=ty,.a=0,.b=1},
        {.op=AIR_OR,.type=ty,.a=2,.b=3}
      };
      assert(structural_differential(v,5,2,4)==4);
      assert(v[4].op==AIR_OR &&
             ((v[4].a==0&&v[4].b==1)||(v[4].a==1&&v[4].b==0)));
    }
    { /* Negative: the AND is not over the XOR's pair. */
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_ARG,.type=ty,.imm=2},
        {.op=AIR_AND,.type=ty,.a=1,.b=2},
        {.op=AIR_XOR,.type=ty,.a=0,.b=1},
        {.op=AIR_OR,.type=ty,.a=3,.b=4}
      };
      assert(structural_differential(v,6,3,5)==5);
      assert(v[5].op==AIR_OR && v[5].a==3 && v[5].b==4);
    }

    /* (x & y) ^ (x ^ y) -> x | y. */
    {
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_AND,.type=ty,.a=1,.b=0},
        {.op=AIR_XOR,.type=ty,.a=0,.b=1},
        {.op=AIR_XOR,.type=ty,.a=2,.b=3}
      };
      assert(structural_differential(v,5,2,4)==4);
      assert(v[4].op==AIR_OR &&
             ((v[4].a==0&&v[4].b==1)||(v[4].a==1&&v[4].b==0)));
    }
    { /* Negative: the two decompositions disagree on one operand. */
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_ARG,.type=ty,.imm=2},
        {.op=AIR_AND,.type=ty,.a=0,.b=1},
        {.op=AIR_XOR,.type=ty,.a=0,.b=2},
        {.op=AIR_XOR,.type=ty,.a=3,.b=4}
      };
      assert(structural_differential(v,6,3,5)==5);
      assert(v[5].op==AIR_XOR && v[5].a==3 && v[5].b==4);
    }

    /* (a & ~b) | (a ^ b) -> a ^ b, complement as BNOT or XOR-all-ones. */
    for (unsigned form=0;form<2;form++) {
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_XOR,.type=ty,.a=0,.b=1},
        {.op=AIR_IMM,.type=ty,.imm=all},
        {.op=form?AIR_XOR:AIR_BNOT,.type=ty,.a=1,.b=form?3:0},
        {.op=AIR_AND,.type=ty,.a=0,.b=4},
        {.op=AIR_OR,.type=ty,.a=5,.b=2}
      };
      assert(structural_differential(v,7,2,6)==2);
    }
    { /* Negative: the AND complements an independent value. */
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_ARG,.type=ty,.imm=2},
        {.op=AIR_IMM,.type=ty,.imm=all},
        {.op=AIR_XOR,.type=ty,.a=2,.b=3},
        {.op=AIR_AND,.type=ty,.a=0,.b=4},
        {.op=AIR_XOR,.type=ty,.a=0,.b=1},
        {.op=AIR_OR,.type=ty,.a=5,.b=6}
      };
      assert(structural_differential(v,8,3,7)==7);
      assert(v[7].op==AIR_OR && v[7].a==5 && v[7].b==6);
    }

    /* ((x >> c) & m) << c -> x & (m << c); the mask slot is recycled. */
    if (all>1) {
      unsigned count=1;
      uint64_t m=all>>2;
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_IMM,.type=ty,.imm=count},
        {.op=AIR_SHR,.type=ty,.a=0,.b=1},
        {.op=AIR_IMM,.type=ty,.imm=m},
        {.op=AIR_AND,.type=ty,.a=2,.b=3},
        {.op=AIR_SHL,.type=ty,.a=4,.b=1}
      };
      assert(structural_differential(v,6,1,5)==5);
      assert(v[5].op==AIR_AND && v[5].a==0 && v[5].b==3);
      assert(v[3].op==AIR_IMM && v[3].imm==((m<<count)&all));
    }
    { /* Negative: the mask immediate still has another observer. */
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_IMM,.type=ty,.imm=1},
        {.op=AIR_SHR,.type=ty,.a=0,.b=1},
        {.op=AIR_IMM,.type=ty,.imm=all},
        {.op=AIR_AND,.type=ty,.a=2,.b=3},
        {.op=AIR_SHL,.type=ty,.a=4,.b=1},
        {.op=AIR_ADD,.type=ty,.a=3,.b=0}
      };
      assert(structural_differential(v,7,1,5)==5);
      assert(v[5].op==AIR_SHL && v[5].a==4 && v[5].b==1 && v[3].imm==all);
    }
    if (all>3) { /* Negative: the two shift counts differ. */
      AirValue v[]={
        {.op=AIR_ARG,.type=ty},
        {.op=AIR_IMM,.type=ty,.imm=1},
        {.op=AIR_IMM,.type=ty,.imm=2},
        {.op=AIR_SHR,.type=ty,.a=0,.b=1},
        {.op=AIR_IMM,.type=ty,.imm=all>>2},
        {.op=AIR_AND,.type=ty,.a=3,.b=4},
        {.op=AIR_SHL,.type=ty,.a=5,.b=2}
      };
      assert(structural_differential(v,7,1,6)==6);
      assert(v[6].op==AIR_SHL && v[6].a==5 && v[6].b==2);
    }
  }
}


static void check_sign_bit_zero(AirType ty, AirCc cc, uint64_t mask,
                                int commuted, int sharing, int fold) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty},
    {.op=AIR_IMM,.type=ty,.imm=mask},
    {.op=AIR_AND,.type=ty,.a=commuted?1:0,.b=commuted?0:1,.line=224},
    {.op=AIR_IMM,.type=commuted?AIR_I64:ty,.imm=0},
    {.op=AIR_ICMP,.type=AIR_U64,.a=2,.b=3,.aux=cc,.line=225},
    {.op=AIR_OR,.type=AIR_U64,.a=4,.b=2}
  };
  AirBlock b={.end=sharing?6:5,.exit=AIR_RET,.result=sharing?5:4};
  uint8_t param_f64[]={0};
  AirFunction f={.v=v,.nv=b.end,.block=&b,.nb=1,.argc=1,.param_f64=param_f64};
#if defined(__linux__) && defined(__x86_64__)
  AirValue original[AIR_ARRAY_COUNT(v)];
  memcpy(original,v,sizeof v);
  AirBlock native_block=b;
  AirFunction native_f=f;
  native_f.v=original;
  native_f.block=&native_block;
  native_f.vcap=native_f.nv;
  native_f.bcap=1;
#endif
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_valid(&f) && air_local_combine(&f,&b,&local,4)==4 && air_valid(&f));
  assert(v[1].op==AIR_IMM && v[1].imm==mask && v[2].op==AIR_AND && v[2].line==224);
  assert(v[4].op==AIR_ICMP && v[4].type==AIR_U64 && v[4].b==3 && v[4].line==225);
  assert(v[4].a==(fold?0:2) && v[4].aux==(fold?(cc==AIR_CC_EQ?AIR_CC_SGE:AIR_CC_SLT):cc));
  if (ty!=AIR_U64) return;
#if defined(__linux__) && defined(__x86_64__)
  AirMachineCode mc={0};
  AirCompileError error={0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&native_f,&mc,NULL,&error) && mc.size);
  void *page=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page!=MAP_FAILED);
  memcpy(page,mc.bytes,mc.size);
  assert(!mprotect(page,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*native)(uint64_t);
  _Static_assert(sizeof native==sizeof page,"native x64 entry fits a pointer");
  memcpy(&native,&page,sizeof native);
#endif
  for (uint64_t x=0;x<512;x++) {
    uint64_t in=((x>>1)<<58)|(x>>1)|((x&1)<<63), word=in&mask, got=123;
    uint64_t want=cc==AIR_CC_NE?word!=0:word==0;
    if (sharing) want|=word;
    assert(air_interpret_scalar(&f,&in,1,1000,&got)==AIR_INTERPRET_OK && got==want);
#if defined(__linux__) && defined(__x86_64__)
    assert(native(in)==want);
#endif
  }
#if defined(__linux__) && defined(__x86_64__)
  assert(!munmap(page,mc.size));
  air_machine_code_dispose(&mc);
#endif
}

static void check_zero32_bit(AirOp origin, int extent, AirCc cc,
                              uint64_t mask, int sharing, int fold) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=origin,.type=AIR_U64,.a=0,.aux=extent},
    {.op=AIR_IMM,.type=AIR_U64,.imm=mask},
    {.op=AIR_AND,.type=AIR_U64,.a=1,.b=2,.line=230},
    {.op=AIR_IMM,.type=AIR_I64,.imm=0},
    {.op=AIR_ICMP,.type=AIR_U64,.a=3,.b=4,.aux=cc,.line=232},
    {.op=AIR_OR,.type=AIR_U64,.a=3,.b=5}
  };
  AirBlock b={.end=sharing?7:6,.exit=AIR_RET,.result=sharing?6:5};
  AirFunction f={.v=v,.nv=b.end,.block=&b,.nb=1,.argc=1};
  int refs[AIR_ARRAY_COUNT(v)];
  AirLocalUses local={.user=refs,.end=b.end};
  assert(air_valid(&f) && air_local_combine(&f,&b,&local,5)==5 && air_valid(&f));
  assert(v[1].op==origin && v[1].aux==extent && v[2].imm==mask &&
         v[3].line==230 && v[4].imm==0 && v[5].line==232);
  if (fold) {
    assert(v[3].op==AIR_IMM && v[3].imm==31 && v[5].op==AIR_SHR && v[5].a==1 && v[5].b==3);
  } else {
    assert(v[3].op==AIR_AND && v[5].op==AIR_ICMP && v[5].a==3 && v[5].b==4 && v[5].aux==cc);
  }
  for(uint64_t j=0;j<512;j++) {
    uint64_t in=(j<<28)|j, extended=in, result=123;
    if (origin==AIR_ZEXT) extended=extent==4?(uint32_t)in:(uint16_t)in;
    if (origin==AIR_SEXT)
      extended=(uint32_t)in|((in&UINT32_C(0x80000000))?UINT64_C(0xffffffff00000000):0);
    uint64_t masked=extended&mask, want=cc==AIR_CC_EQ?masked==0:masked!=0;
    if (sharing) want|=masked;
    assert(air_interpret_scalar(&f,&in,1,1000,&result)==AIR_INTERPRET_OK && result==want);
  }
}

/* Truth-only and select/compare canonicalization: every generated proof
 * fragment and the real local combiner, with one positive and at least one
 * negative control per rule. */
static void check_truth_select_identities(void) {
  /* Proof fragments directly: boundary domains and untouched outputs. */
  {
    uint64_t out=123;
    assert(!air_local_negate_literal_compare(0,AIR_CC_EQ,0,&out) && out==123);
    assert(!air_local_negate_literal_compare(64,AIR_CC_SLT,0,&out) && out==123);
    assert(air_local_negate_literal_compare(8,AIR_CC_EQ,1,&out) && out==UINT8_MAX);
    assert(air_local_negate_literal_compare(64,AIR_CC_NE,UINT64_C(1)<<63,&out) &&
           out==(UINT64_C(1)<<63));
    assert(!air_local_not_zero_compare(64,AIR_CC_EQ,1,&out) && out==(UINT64_C(1)<<63));
    assert(air_local_not_zero_compare(16,AIR_CC_NE,0,&out) && out==UINT16_MAX);
    assert(!air_local_boolean_one_predicate(64,AIR_CC_NE,1));
    assert(!air_local_boolean_one_predicate(64,AIR_CC_EQ,2));
    assert(air_local_boolean_one_predicate(64,AIR_CC_EQ,1));
    assert(!air_local_select_zero_one(0,0,1));
    assert(!air_local_select_zero_one(64,0,2));
    assert(air_local_select_zero_one(64,0,1));
    AirCc cc=AIR_CC_ULT;
    assert(!air_local_select_one_zero(64,1,1,&cc) && cc==AIR_CC_ULT);
    assert(air_local_select_one_zero(8,1,0,&cc) && cc==AIR_CC_NE);
    assert(!air_local_boolean_xor_mask(64,2));
    assert(air_local_boolean_xor_mask(64,1));
    assert(!air_local_mask_one_nonzero_predicate(64,AIR_CC_EQ,1));
    assert(!air_local_mask_one_nonzero_predicate(64,AIR_CC_NE,2));
    assert(air_local_mask_one_nonzero_predicate(64,AIR_CC_NE,1));
  }

  /* -x CMP C -> x CMP -C at a width where the mask matters. */
  for (unsigned form=0;form<2;form++) {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=form?UINT64_C(0x8000000000000005):5},
      {.op=AIR_NEG,.type=AIR_U64,.a=0},
      {.op=AIR_ICMP,.type=AIR_U64,.a=2,.b=1,.aux=form?AIR_CC_NE:AIR_CC_EQ}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_ICMP && v[3].a==0 && v[3].b==2);
    assert(v[2].op==AIR_IMM && v[2].imm==(UINT64_C(0)-v[1].imm));
  }
  /* Both the negation and its literal stay live: keep the compare. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=5},
      {.op=AIR_NEG,.type=AIR_U64,.a=0},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=0},
      {.op=AIR_ADD,.type=AIR_U64,.a=1,.b=0},
      {.op=AIR_ICMP,.type=AIR_U64,.a=2,.b=1,.aux=AIR_CC_EQ}
    };
    assert(structural_differential(v,6,1,5)==5);
    assert(v[5].op==AIR_ICMP && v[5].a==2 && v[5].b==1 && v[2].op==AIR_NEG);
  }
  /* Unsigned order is not preserved by negation. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=5},
      {.op=AIR_NEG,.type=AIR_U64,.a=0},
      {.op=AIR_ICMP,.type=AIR_U64,.a=2,.b=1,.aux=AIR_CC_ULT}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_ICMP && v[3].a==2 && v[3].aux==AIR_CC_ULT);
  }

  /* ~x CMP 0 -> x CMP all-ones. */
  for (unsigned cc=0;cc<2;cc++) {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U16},
      {.op=AIR_BNOT,.type=AIR_U16,.a=0},
      {.op=AIR_IMM,.type=AIR_U16,.imm=0},
      {.op=AIR_ICMP,.type=AIR_U64,.a=1,.b=2,.aux=cc?AIR_CC_NE:AIR_CC_EQ}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_ICMP && v[3].a==0 && v[3].b==1 && v[1].op==AIR_IMM &&
           v[1].imm==UINT16_MAX);
  }
  /* A nonzero literal is not the complement-zero form. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_BNOT,.type=AIR_U64,.a=0},
      {.op=AIR_IMM,.type=AIR_U64,.imm=7},
      {.op=AIR_ICMP,.type=AIR_U64,.a=1,.b=2,.aux=AIR_CC_EQ}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_ICMP && v[3].a==1 && v[3].b==2);
  }

  /* bool == 1 -> bool. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_EQ},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_ICMP,.type=AIR_U64,.a=2,.b=3,.aux=AIR_CC_EQ}
    };
    assert(structural_differential(v,5,1,4)==2);
    assert(v[4].op==AIR_ICMP);
  }
  /* bool < 1 keeps its compare (the 0/1 class only speaks about equal/not
   * against zero/one); so does a non-0/1 word != 1. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=0,.aux=AIR_CC_EQ},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_ICMP,.type=AIR_U64,.a=1,.b=2,.aux=AIR_CC_SLT}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_ICMP && v[3].a==1 && v[3].aux==AIR_CC_SLT);
  }
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ICMP,.type=AIR_U64,.a=2,.b=1,.aux=AIR_CC_NE}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_ICMP && v[3].a==2 && v[3].aux==AIR_CC_NE);
  }
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_EQ}
    };
    assert(structural_differential(v,3,1,2)==2);
    assert(v[2].op==AIR_ICMP && v[2].a==0 && v[2].b==1);
  }

  /* select c, 0, 1 -> !c. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_SELECT,.type=AIR_U64,.a=0,.b=1,.c=2}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_ZERO && v[3].a==0 && v[3].b==0 && v[3].c==0);
  }
  /* select c, 0, 2 is not a boolean inversion. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},
      {.op=AIR_IMM,.type=AIR_U64,.imm=2},
      {.op=AIR_SELECT,.type=AIR_U64,.a=0,.b=1,.c=2}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_SELECT && v[3].b==1 && v[3].c==2);
  }

  /* select c, 1, 0 -> c != 0 for a non-boolean condition. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},
      {.op=AIR_SELECT,.type=AIR_U64,.a=0,.b=1,.c=2}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_ICMP && v[3].aux==AIR_CC_NE && v[3].a==0 && v[3].b==2);
  }
  /* A boolean condition keeps the existing select-to-condition identity. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=0,.aux=AIR_CC_EQ},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},
      {.op=AIR_SELECT,.type=AIR_U64,.a=1,.b=2,.c=3}
    };
    assert(structural_differential(v,5,1,4)==1);
    assert(v[4].op==AIR_SELECT);
  }

  /* boolean ^ 1 -> !boolean. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=0,.aux=AIR_CC_EQ},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_XOR,.type=AIR_U64,.a=1,.b=2}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_ZERO && v[3].a==1);
  }
  /* A non-boolean word and a different mask keep the XOR. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=2},
      {.op=AIR_XOR,.type=AIR_U64,.a=0,.b=1}
    };
    assert(structural_differential(v,3,1,2)==2);
    assert(v[2].op==AIR_XOR);
  }
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_XOR,.type=AIR_U64,.a=0,.b=1}
    };
    assert(structural_differential(v,3,1,2)==2);
    assert(v[2].op==AIR_XOR);
  }

  /* (x & 1) != 0 -> x & 1, only for NE and exactly mask one. */
  for (unsigned form=0;form<3;form++) {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=form==1?2:1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},
      {.op=AIR_ICMP,.type=AIR_U64,.a=2,.b=3,.aux=form?AIR_CC_NE:AIR_CC_EQ}
    };
    unsigned result=structural_differential(v,5,1,4);
    if (form==2) {
      assert(result==2);
    } else if (form==0) {
      /* The general 0/1 class turns (x & 1) == 0 into !(x & 1). */
      assert(result==4 && v[4].op==AIR_ZERO && v[4].a==2);
    } else {
      assert(result==4 && v[4].op==AIR_ICMP && v[4].a==2);
    }
  }
}
/* Run the production e-graph pass on one small pure function. The caller owns
 * the block, parameter array and function storage so nothing dangles after the
 * helper returns; the post-schedule block result is returned. */
static unsigned run_egraph(AirValue *v, unsigned nv, AirBlock *b, unsigned argc,
                           uint8_t *param_f64, AirFunction *f, unsigned result) {
  b->start=0; b->end=nv; b->exit=AIR_RET; b->result=result;
  *f=(AirFunction){.v=v,.nv=nv,.vcap=nv,.block=b,.nb=1,.bcap=1,
                   .argc=argc,.param_f64=param_f64,.is_aot=1};
  AirSchedStats stats={0};
  assert(air_valid(f));
  assert(air_schedule(f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(air_valid(f));
  return b->result;
}

/* Arithmetic reassociation/cancellation/factoring: each positive shape and
 * its near miss run through the real e-graph pass. */
static void check_add_self_shift(AirType ty, int distinct) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty,.imm=0},
    {.op=AIR_ARG,.type=ty,.imm=1},
    {.op=AIR_ADD,.type=ty,.a=0,.b=distinct?1:0,.line=260},
    /* One extra pure value: the e-graph region runs on blocks of >=4. */
    {.op=AIR_XOR,.type=ty,.a=0,.b=1}
  };
  AirBlock b; uint8_t pf[2]={0}; AirFunction f;
  unsigned r=run_egraph(v,4,&b,2,pf,&f,2);
  assert(f.v[r].line==260);
  if (distinct) {
    assert(f.v[r].op==AIR_ADD);
    return;
  }
  assert(f.v[r].op==AIR_SHL);
  assert(f.v[f.v[r].a].op==AIR_ARG && f.v[f.v[r].a].type==ty);
  assert(f.v[f.v[r].b].op==AIR_IMM && f.v[f.v[r].b].imm==1);
}

static void check_cancel_sub_self_add(AirType ty, int shared) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty,.imm=0},
    {.op=AIR_ARG,.type=ty,.imm=1},
    {.op=AIR_ARG,.type=ty,.imm=2},
    {.op=AIR_ADD,.type=ty,.a=shared?0:1,.b=2,.line=270},
    {.op=AIR_SUB,.type=ty,.a=0,.b=3,.line=271}
  };
  AirBlock b; uint8_t pf[3]={0}; AirFunction f;
  unsigned r=run_egraph(v,5,&b,3,pf,&f,4);
  assert(f.v[r].line==271);
  if (!shared) {
    assert(f.v[r].op==AIR_SUB);
    return;
  }
  assert(f.v[r].op==AIR_NEG);
  assert(f.v[f.v[r].a].op==AIR_ARG && f.v[f.v[r].a].imm==2);
}

static void check_cancel_sub_self_sub(AirType ty, int shared) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty,.imm=0},
    {.op=AIR_ARG,.type=ty,.imm=1},
    {.op=AIR_ARG,.type=ty,.imm=2},
    {.op=AIR_SUB,.type=ty,.a=shared?0:1,.b=2,.line=280},
    {.op=AIR_SUB,.type=ty,.a=0,.b=3,.line=281}
  };
  AirBlock b; uint8_t pf[3]={0}; AirFunction f;
  unsigned r=run_egraph(v,5,&b,3,pf,&f,4);
  if (!shared) {
    assert(f.v[r].line==281 && f.v[r].op==AIR_SUB);
    return;
  }
  assert(f.v[r].op==AIR_ARG && f.v[r].imm==2);
}

static void check_add_neg_to_sub(AirType ty, int negated) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty,.imm=0},
    {.op=AIR_ARG,.type=ty,.imm=1},
    {.op=AIR_NEG,.type=ty,.a=1,.line=290},
    {.op=AIR_ADD,.type=ty,.a=0,.b=negated?2:1,.line=291}
  };
  AirBlock b; uint8_t pf[2]={0}; AirFunction f;
  unsigned r=run_egraph(v,4,&b,2,pf,&f,3);
  assert(f.v[r].line==291);
  if (!negated) {
    assert(f.v[r].op==AIR_ADD);
    return;
  }
  assert(f.v[r].op==AIR_SUB);
  assert(f.v[f.v[r].a].op==AIR_ARG && f.v[f.v[r].a].imm==0);
  assert(f.v[f.v[r].b].op==AIR_ARG && f.v[f.v[r].b].imm==1);
}

static void check_sub_neg_to_add(AirType ty, int negated) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty,.imm=0},
    {.op=AIR_ARG,.type=ty,.imm=1},
    {.op=AIR_NEG,.type=ty,.a=1,.line=300},
    {.op=AIR_SUB,.type=ty,.a=0,.b=negated?2:1,.line=301}
  };
  AirBlock b; uint8_t pf[2]={0}; AirFunction f;
  unsigned r=run_egraph(v,4,&b,2,pf,&f,3);
  assert(f.v[r].line==301);
  if (!negated) {
    assert(f.v[r].op==AIR_SUB);
    return;
  }
  assert(f.v[r].op==AIR_ADD);
  assert(f.v[f.v[r].a].op==AIR_ARG && f.v[f.v[r].a].imm==0);
  assert(f.v[f.v[r].b].op==AIR_ARG && f.v[f.v[r].b].imm==1);
}

static void check_factor_mul(AirType ty, AirOp outer, uint64_t first,
                             uint64_t second, int shared) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty,.imm=0},
    {.op=AIR_ARG,.type=ty,.imm=1},
    {.op=AIR_IMM,.type=ty,.imm=first},
    {.op=AIR_IMM,.type=ty,.imm=second},
    {.op=AIR_MUL,.type=ty,.a=0,.b=2,.line=310},
    {.op=AIR_MUL,.type=ty,.a=shared?0:1,.b=3,.line=311},
    {.op=outer,.type=ty,.a=4,.b=5,.line=312}
  };
  AirBlock b; uint8_t pf[3]={0}; AirFunction f;
  unsigned r=run_egraph(v,7,&b,3,pf,&f,6);
  assert(f.v[r].line==312);
  if (!shared) {
    assert(f.v[r].op==outer);
    return;
  }
  uint64_t total=outer==AIR_ADD?first+second:first-second;
  if (total==0) {
    assert(f.v[r].op==AIR_IMM && f.v[r].imm==0);
    return;
  }
  if (!(total&(total-1))) {
    assert(f.v[r].op==AIR_SHL);
    assert(f.v[f.v[r].b].op==AIR_IMM &&
           f.v[f.v[r].b].imm==(uint64_t)__builtin_ctzll(total));
  } else {
    assert(f.v[r].op==AIR_MUL);
    assert(f.v[f.v[r].b].op==AIR_IMM && f.v[f.v[r].b].imm==total);
  }
  assert(f.v[f.v[r].a].op==AIR_ARG && f.v[f.v[r].a].imm==0);
}

static void check_mul_plus_self(AirType ty, int shared) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty,.imm=0},
    {.op=AIR_ARG,.type=ty,.imm=1},
    {.op=AIR_IMM,.type=ty,.imm=5},
    {.op=AIR_MUL,.type=ty,.a=0,.b=2,.line=320},
    {.op=AIR_ADD,.type=ty,.a=3,.b=shared?0:1,.line=321}
  };
  AirBlock b; uint8_t pf[2]={0}; AirFunction f;
  unsigned r=run_egraph(v,5,&b,2,pf,&f,4);
  assert(f.v[r].line==321);
  if (!shared) {
    assert(f.v[r].op==AIR_ADD);
    return;
  }
  assert(f.v[r].op==AIR_MUL);
  assert(f.v[f.v[r].a].op==AIR_ARG && f.v[f.v[r].a].imm==0);
  assert(f.v[f.v[r].b].op==AIR_IMM && f.v[f.v[r].b].imm==6);
}

static void check_mul_double_neg(AirType ty, int both) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty,.imm=0},
    {.op=AIR_ARG,.type=ty,.imm=1},
    {.op=AIR_NEG,.type=ty,.a=0,.line=330},
    {.op=AIR_NEG,.type=ty,.a=1,.line=331},
    {.op=AIR_MUL,.type=ty,.a=2,.b=both?3:1,.line=332}
  };
  AirBlock b; uint8_t pf[2]={0}; AirFunction f;
  unsigned r=run_egraph(v,5,&b,2,pf,&f,4);
  assert(f.v[r].line==332 && f.v[r].op==AIR_MUL);
  if (!both) return;
  assert(f.v[f.v[r].a].op==AIR_ARG && f.v[f.v[r].a].imm==0);
  assert(f.v[f.v[r].b].op==AIR_ARG && f.v[f.v[r].b].imm==1);
}

static void check_shl_sub_factor(AirType ty, int shared) {
  AirValue v[]={
    {.op=AIR_ARG,.type=ty,.imm=0},
    {.op=AIR_ARG,.type=ty,.imm=1},
    {.op=AIR_IMM,.type=ty,.imm=2},
    {.op=AIR_SHL,.type=ty,.a=0,.b=2,.line=340},
    {.op=AIR_IMM,.type=ty,.imm=shared?2:3},
    {.op=AIR_SHL,.type=ty,.a=1,.b=4,.line=341},
    {.op=AIR_SUB,.type=ty,.a=3,.b=5,.line=342}
  };
  AirBlock b; uint8_t pf[2]={0}; AirFunction f;
  unsigned r=run_egraph(v,7,&b,2,pf,&f,6);
  assert(f.v[r].line==342);
  if (!shared) {
    assert(f.v[r].op==AIR_SUB);
    return;
  }
  assert(f.v[r].op==AIR_SHL);
  assert(f.v[f.v[r].b].op==AIR_IMM && f.v[f.v[r].b].imm==2);
  const AirValue *diff=&f.v[f.v[r].a];
  assert(diff->op==AIR_SUB);
  assert(f.v[diff->a].op==AIR_ARG && f.v[diff->a].imm==0);
  assert(f.v[diff->b].op==AIR_ARG && f.v[diff->b].imm==1);
}

static void check_shared_difference(AirType ty, AirOp op, int flip, int distinct) {
  /* Loads remain distinct SSA identities even at the same address.
   * Neither can disappear merely because their result is cancelled. */
  unsigned share = distinct ? 2 : 1;
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_LOAD,.type=ty,.a=0,.aux=(ty==AIR_U64?8:4)|AIR_MEM_VOLATILE,.line=320},
    {.op=AIR_LOAD,.type=ty,.a=0,.aux=(ty==AIR_U64?8:4)|AIR_MEM_VOLATILE,.line=321},
    {.op=AIR_ARG,.type=ty,.imm=1},
    {.op=AIR_ARG,.type=ty,.imm=2},
    {.op=op,.type=ty,.a=flip&1?3:1,.b=flip&1?1:3},
    {.op=op,.type=ty,.a=flip&2?4:share,.b=flip&2?share:4},
    {.op=AIR_SUB,.type=ty,.a=5,.b=6,.line=324}
  };
  AirBlock b; uint8_t pf[3]={0}; AirFunction f;
  unsigned r=run_egraph(v,8,&b,3,pf,&f,7);
  unsigned loads=0, seen=0;
  for (unsigned i=0;i<f.nv;i++) if (f.v[i].op==AIR_LOAD) {
    assert(f.v[i].aux&AIR_MEM_VOLATILE);
    assert(f.v[i].line==320 || f.v[i].line==321);
    seen |= 1u << (f.v[i].line-320);
    loads++;
  }
  assert(loads==2 && seen==3);
  assert(f.v[r].op==AIR_SUB && f.v[r].line==324 && f.v[r].type==ty);
  AirValue *lhs=&f.v[f.v[r].a], *rhs=&f.v[f.v[r].b];
  if (distinct || (op==AIR_SUB && flip)) {
    assert(lhs->op==op && rhs->op==op);
  } else {
    assert(lhs->op==AIR_ARG && lhs->imm==(op==AIR_ADD?1:2));
    assert(rhs->op==AIR_ARG && rhs->imm==(op==AIR_ADD?2:1));
  }
}

static void check_arith_identities(void) {
  check_add_self_shift(AIR_U64,0);  check_add_self_shift(AIR_U32,0);
  check_add_self_shift(AIR_U64,1);
  check_cancel_sub_self_add(AIR_U64,1);
  check_cancel_sub_self_add(AIR_U32,1);
  check_cancel_sub_self_add(AIR_U64,0);
  check_cancel_sub_self_sub(AIR_U64,1);
  check_cancel_sub_self_sub(AIR_U32,1);
  check_cancel_sub_self_sub(AIR_U64,0);
  check_add_neg_to_sub(AIR_U64,1);
  check_add_neg_to_sub(AIR_U32,1);
  check_add_neg_to_sub(AIR_U64,0);
  check_sub_neg_to_add(AIR_U64,1);
  check_sub_neg_to_add(AIR_U32,1);
  check_sub_neg_to_add(AIR_U64,0);
  check_factor_mul(AIR_U64,AIR_ADD,3,5,1);
  check_factor_mul(AIR_U64,AIR_ADD,3,5,0); /* distinct source operands */
  check_factor_mul(AIR_U32,AIR_ADD,7,9,1);
  check_factor_mul(AIR_U64,AIR_SUB,7,3,1);
  check_factor_mul(AIR_U64,AIR_SUB,7,3,0);
  check_factor_mul(AIR_U32,AIR_SUB,11,5,1);
  check_factor_mul(AIR_U64,AIR_SUB,3,3,1); /* zero factor keeps MUL-by-zero path */
  check_mul_plus_self(AIR_U64,1);
  check_mul_plus_self(AIR_U32,1);
  check_mul_plus_self(AIR_U64,0);
  check_mul_double_neg(AIR_U64,1);
  check_mul_double_neg(AIR_U32,1);
  check_mul_double_neg(AIR_U64,0);
  check_shl_sub_factor(AIR_U64,1);
  check_shl_sub_factor(AIR_U32,1);
  check_shl_sub_factor(AIR_U64,0);
  for (int flip=0;flip<4;flip++) {
    check_shared_difference(AIR_U64,AIR_ADD,flip,0);
    check_shared_difference(AIR_U32,AIR_ADD,flip,0);
  }
  check_shared_difference(AIR_U64,AIR_ADD,0,1);
  check_shared_difference(AIR_U64,AIR_SUB,0,0);
  check_shared_difference(AIR_U32,AIR_SUB,0,0);
  check_shared_difference(AIR_U64,AIR_SUB,0,1);
  check_shared_difference(AIR_U64,AIR_SUB,3,0);

}

/* One truth-valued word and its logical inverse: AND annihilates while OR
 * and XOR fill. The classifier is structural, so the real combiner runs. */
static void check_logical_inverse_fold(AirOp outer, AirOp inverse_op,
                                       AirCc inverse_cc, unsigned inverse_rhs,
                                       int swapped) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=1},
    {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_EQ},
    {.op=inverse_op,.type=AIR_U64,.a=3,.b=inverse_rhs,.aux=inverse_cc},
    {.op=outer,.type=AIR_U64,.a=swapped?4:3,.b=swapped?3:4}
  };
  assert(structural_differential(v,6,1,5)==5);
  assert(v[5].op==AIR_IMM && v[5].imm==(outer==AIR_AND?0:1));
}

static void check_logical_inverse_identities(void) {
  /* The two proof fragments directly: 0/1 classification and the inversion
   * classifier's accepted and rejected forms. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=2,.aux=AIR_CC_EQ},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_NE},
      {.op=AIR_XOR,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ZERO,.type=AIR_U64,.a=0},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_EQ},
      {.op=AIR_XOR,.type=AIR_U64,.a=0,.b=2},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ZEXT,.type=AIR_U64,.a=0,.aux=4}
    };
    AirBlock b={.end=11,.exit=AIR_RET,.result=3};
    AirFunction f={.v=v,.nv=11,.block=&b,.nb=1,.argc=1};
    assert(air_valid(&f));
    assert(air_local_truth_valued(&f,3)==3);              /* icmp is 0/1 */
    assert(air_local_truth_valued(&f,9)==9);              /* x & 1 is 0/1 */
    assert(air_local_truth_valued(&f,1)==1);              /* literal 1 */
    assert(air_local_truth_valued(&f,0)==UINT32_MAX);     /* unknown arg */
    assert(air_local_truth_valued(&f,10)==UINT32_MAX);    /* zext(4) is not */
    assert(air_local_logical_inverse_pair(&f,0,3));       /* x == 0 */
    assert(air_local_logical_inverse_pair(&f,0,4));       /* x != 1 */
    assert(air_local_logical_inverse_pair(&f,0,5));       /* x ^ 1 */
    assert(air_local_logical_inverse_pair(&f,0,6));       /* !x */
    assert(!air_local_logical_inverse_pair(&f,0,7));      /* x == 1 */
    assert(!air_local_logical_inverse_pair(&f,0,8));      /* x ^ 0 */
  }

  for (unsigned outer=0;outer<3;outer++) {
    AirOp op=outer==0?AIR_AND:outer==1?AIR_OR:AIR_XOR;
    for (unsigned swapped=0;swapped<2;swapped++) {
      check_logical_inverse_fold(op,AIR_ICMP,AIR_CC_EQ,1,swapped);
      check_logical_inverse_fold(op,AIR_ICMP,AIR_CC_NE,2,swapped);
      check_logical_inverse_fold(op,AIR_XOR,0,2,swapped);
      check_logical_inverse_fold(op,AIR_ZERO,0,0,swapped);
    }
  }
  /* A non-truth-valued word with !x does not fold: the truth fact is absent. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ZERO,.type=AIR_U64,.a=0},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1}
    };
    assert(structural_differential(v,3,1,2)==2);
    assert(v[2].op==AIR_AND && v[2].a==0 && v[2].b==1);
  }
  /* An unrelated word is not the logical inverse of the truth. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=2},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_EQ},
      {.op=AIR_XOR,.type=AIR_U64,.a=1,.b=2},
      {.op=AIR_XOR,.type=AIR_U64,.a=3,.b=4}
    };
    assert(structural_differential(v,6,2,5)==5);
    assert(v[5].op==AIR_XOR && v[5].a==3 && v[5].b==4);
  }
}

/* The general 0/1 value class and its compare/multiply consumers. */
static void check_zero_one_identities(void) {
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},                              /* 0 unknown */
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},                       /* 1 */
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},                       /* 2 */
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_EQ},    /* 3 boolean */
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},                    /* 4 x & 1 */
      {.op=AIR_ZERO,.type=AIR_U64,.a=0},                        /* 5 !x */
      {.op=AIR_XOR,.type=AIR_U64,.a=3,.b=1},                    /* 6 bool ^ 1 */
      {.op=AIR_SELECT,.type=AIR_U64,.a=3,.b=1,.c=2},            /* 7 select 1:0 */
      {.op=AIR_ZEXT,.type=AIR_U64,.a=3,.aux=4},                 /* 8 zext(bool) */
      {.op=AIR_SEXT,.type=AIR_U64,.a=3,.aux=4},                 /* 9 sext(bool) */
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},                    /* 10 x + 1 */
      {.op=AIR_ZEXT,.type=AIR_U64,.a=0,.aux=4},                 /* 11 zext(x) */
      {.op=AIR_SELECT,.type=AIR_U64,.a=0,.b=3,.c=5},            /* 12 0/1 arms */
      {.op=AIR_SELECT,.type=AIR_U64,.a=0,.b=3,.c=11}            /* 13 one arm wide */
    };
    AirBlock b={.end=14,.exit=AIR_RET,.result=3};
    AirFunction f={.v=v,.nv=14,.block=&b,.nb=1,.argc=1};
    assert(air_valid(&f));
    for (unsigned i=1;i<=9;i++) assert(air_local_zero_one_valued(&f,i)==i);
    assert(air_local_zero_one_valued(&f,0)==UINT32_MAX);
    assert(air_local_zero_one_valued(&f,10)==UINT32_MAX);
    assert(air_local_zero_one_valued(&f,11)==UINT32_MAX);
    /* Both arms 0/1 is 0/1 for an arbitrary condition. */
    assert(air_local_zero_one_valued(&f,12)==12);
    assert(air_local_zero_one_valued(&f,13)==UINT32_MAX);
  }
  assert(air_local_zero_one_is_one(AIR_CC_EQ,1));
  assert(air_local_zero_one_is_one(AIR_CC_NE,0));
  assert(!air_local_zero_one_is_one(AIR_CC_EQ,0));
  assert(!air_local_zero_one_is_one(AIR_CC_NE,1));
  assert(!air_local_zero_one_is_one(AIR_CC_ULT,0));
  assert(air_local_zero_one_is_not_one(AIR_CC_EQ,0));
  assert(air_local_zero_one_is_not_one(AIR_CC_NE,1));
  assert(!air_local_zero_one_is_not_one(AIR_CC_EQ,1));
  assert(!air_local_zero_one_is_not_one(AIR_CC_NE,0));

  /* z CMP {0,1}: two forms keep z, two forms replace it with !z. */
  for (unsigned form=0;form<4;form++) {
    AirCc cc=form<2?AIR_CC_EQ:AIR_CC_NE;
    uint64_t lit=(form==0||form==3)?1:0;
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=lit},
      {.op=AIR_ICMP,.type=AIR_U64,.a=2,.b=3,.aux=cc}
    };
    assert(structural_differential(v,5,1,4)==(form==0||form==2?2:4));
    if (form==0||form==2) assert(v[2].op==AIR_AND);
    else assert(v[4].op==AIR_ZERO && v[4].a==2);
  }
  /* A non-0/1 word keeps the comparison. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ICMP,.type=AIR_U64,.a=2,.b=1,.aux=AIR_CC_EQ}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_ICMP);
  }
  /* The product of two 0/1 values is their AND. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_EQ},
      {.op=AIR_MUL,.type=AIR_U64,.a=2,.b=3}
    };
    assert(structural_differential(v,5,1,4)==4);
    assert(v[4].op==AIR_AND && v[4].a==2 && v[4].b==3);
  }
  /* One non-0/1 factor keeps the multiply. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_MUL,.type=AIR_U64,.a=2,.b=3}
    };
    assert(structural_differential(v,5,1,4)==4);
    assert(v[4].op==AIR_MUL && v[4].a==2 && v[4].b==3);
  }

  /* The follow-up scalar proof domains. */
  assert(air_local_select_zero_one_class(64,1,0));
  assert(!air_local_select_zero_one_class(64,0,1));
  assert(!air_local_select_zero_one_class(0,1,0));
  assert(air_local_add_one_compare_keep(64,AIR_CC_EQ,2));
  assert(air_local_add_one_compare_keep(64,AIR_CC_NE,1));
  assert(!air_local_add_one_compare_keep(64,AIR_CC_EQ,1));
  assert(!air_local_add_one_compare_keep(1,AIR_CC_EQ,2));
  assert(air_local_add_one_compare_negate(64,AIR_CC_EQ,1));
  assert(air_local_add_one_compare_negate(64,AIR_CC_NE,2));
  assert(!air_local_add_one_compare_negate(64,AIR_CC_EQ,2));
  assert(!air_local_add_one_compare_negate(64,AIR_CC_ULT,1));

  /* select z, 1, 0 is z for a 0/1 z; an ordinary word keeps the c != 0 form. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},
      {.op=AIR_SELECT,.type=AIR_U64,.a=2,.b=3,.c=4}
    };
    assert(structural_differential(v,6,1,5)==2);
    assert(v[5].op==AIR_SELECT);
  }
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},
      {.op=AIR_SELECT,.type=AIR_U64,.a=0,.b=1,.c=2}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_ICMP && v[3].aux==AIR_CC_NE);
  }

  /* (z + 1) == 2 is z, (z + 1) == 1 is !z. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=2},
      {.op=AIR_ICMP,.type=AIR_U64,.a=3,.b=4,.aux=AIR_CC_EQ}
    };
    assert(structural_differential(v,6,1,5)==2);
    assert(v[5].op==AIR_ICMP);
  }
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_ICMP,.type=AIR_U64,.a=3,.b=4,.aux=AIR_CC_EQ}
    };
    assert(structural_differential(v,6,1,5)==5);
    assert(v[5].op==AIR_ZERO && v[5].a==2);
  }
  /* A non-0/1 addend or an unhandled literal keeps the compare. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=2},
      {.op=AIR_ICMP,.type=AIR_U64,.a=3,.b=4,.aux=AIR_CC_EQ}
    };
    assert(structural_differential(v,6,1,5)==5);
    assert(v[5].op==AIR_ICMP);
  }
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=3},
      {.op=AIR_ICMP,.type=AIR_U64,.a=3,.b=4,.aux=AIR_CC_EQ}
    };
    assert(structural_differential(v,6,1,5)==5);
    assert(v[5].op==AIR_ICMP);
  }

  /* (z1 + z2) - z1*z2 is z1 | z2, with the product either raw or as AND. */
  for (unsigned form=0;form<2;form++) {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_EQ},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=3},
      {.op=form?AIR_AND:AIR_MUL,.type=AIR_U64,.a=2,.b=3},
      {.op=AIR_SUB,.type=AIR_U64,.a=4,.b=5}
    };
    assert(structural_differential(v,7,1,6)==6);
    assert(v[6].op==AIR_OR && v[6].a==2 && v[6].b==3);
  }
  /* A product over a different pair, or a non-0/1 term, keeps the SUB. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_EQ},
      {.op=AIR_ADD,.type=AIR_U64,.a=2,.b=3},
      {.op=AIR_MUL,.type=AIR_U64,.a=2,.b=0},
      {.op=AIR_SUB,.type=AIR_U64,.a=4,.b=5}
    };
    assert(structural_differential(v,7,1,6)==6);
    assert(v[6].op==AIR_SUB);
  }

  /* z ^ 1 is !z for the general 0/1 class; a different mask is a near miss. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_XOR,.type=AIR_U64,.a=2,.b=1}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_ZERO && v[3].a==2);
  }
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=2},
      {.op=AIR_XOR,.type=AIR_U64,.a=2,.b=3}
    };
    assert(structural_differential(v,5,1,4)==4);
    assert(v[4].op==AIR_XOR && v[4].b==3);
  }

  /* 1 - z is !z; 0 - z is negation and must not take this rule. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_SUB,.type=AIR_U64,.a=1,.b=2}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_ZERO && v[3].a==2);
  }
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},
      {.op=AIR_SUB,.type=AIR_U64,.a=3,.b=2}
    };
    assert(structural_differential(v,5,1,4)==4);
    assert(v[4].op==AIR_SUB);
  }
  /* 1 - x for a non-0/1 word is not folded either. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_SUB,.type=AIR_U64,.a=1,.b=2}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_SUB);
  }

  /* z | 1 is one; an arbitrary word OR one stays. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_AND,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_OR,.type=AIR_U64,.a=2,.b=1}
    };
    assert(structural_differential(v,4,1,3)==3);
    assert(v[3].op==AIR_IMM && v[3].imm==1);
  }
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=1},
      {.op=AIR_OR,.type=AIR_U64,.a=0,.b=1}
    };
    assert(structural_differential(v,3,1,2)==2);
    assert(v[2].op==AIR_OR && v[2].a==0 && v[2].b==1);
  }

  /* Equal select arms already collapse for any condition. */
  {
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_SELECT,.type=AIR_U64,.a=0,.b=1,.c=1}
    };
    assert(structural_differential(v,3,2,2)==1);
  }
}

/* Run the whole local pass, not just its individual generated rules: the
 * source of this regression is precisely the order of those two stages. */
static void check_canonical_boolean_result(void) {
  static const AirType types[]={AIR_I8,AIR_U8,AIR_I16,AIR_U16,AIR_I32,AIR_U32,AIR_I64,AIR_U64};
  for(size_t t=0;t<AIR_ARRAY_COUNT(types);++t) for(int cc=AIR_CC_EQ;cc<=AIR_CC_UGE;++cc)
    for(unsigned form=0;form<4;++form) for(unsigned shared=0;shared<2;++shared){
      AirType ty=types[t];
      AirValue v[]={
        {.op=AIR_ARG,.type=ty,.imm=0},{.op=AIR_ARG,.type=ty,.imm=1},
        {.op=AIR_ICMP,.type=ty,.a=0,.b=1,.aux=cc},
        {.op=AIR_IMM,.type=ty,.imm=0},{.op=AIR_IMM,.type=ty,.imm=1},
        {.op=AIR_XOR,.type=ty,.a=2,.b=4,.line=701},
        {.op=AIR_ADD,.type=ty,.a=2,.b=5}
      };
      if(form==1){v[5].a=4;v[5].b=2;}
      if(form==2){v[5].op=AIR_SUB;v[5].a=4;v[5].b=2;}
      if(form==3){v[5].op=AIR_SELECT;v[5].a=2;v[5].b=3;v[5].c=4;}
      AirValue original[AIR_ARRAY_COUNT(v)];memcpy(original,v,sizeof(v));
      AirBlock b={.end=shared?7:6,.exit=AIR_RET,.result=shared?6:5};
      AirFunction f={.v=v,.nv=b.end,.block=&b,.nb=1,.argc=2};
      AirFunction before=f;before.v=original;
      AirAllocation a={0};
      assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
      assert(v[5].line==701);
      if(shared)assert(v[5].op==AIR_ZERO && v[5].a==2);
      else assert(v[5].op==AIR_ICMP && v[5].aux==(int)air_invert_icmp((AirCc)cc) &&
                  v[5].a==0 && v[5].b==1 && !a.last[2]);
      for(unsigned n=0;n<16;++n){
        uint64_t args[]={structural_next(),structural_next()};
        if(n%4==0)args[1]=args[0];
        assert(structural_word(&before,args,b.result)==structural_word(&f,args,b.result));
      }
      free(a.last);free(a.reg);free(a.spill);free(a.var_reg);free(a.var_slot);
    }

  /* A call argument is stored outside the value row. Losing that hidden
   * user would duplicate a compare that was still needed by the call. */
  {
    AirValue v[]={{.op=AIR_ARG,.type=AIR_U64,.imm=0},{.op=AIR_ARG,.type=AIR_U64,.imm=1},
                  {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=AIR_CC_ULT},
                  {.op=AIR_IMM,.type=AIR_U64,.imm=1},{.op=AIR_XOR,.type=AIR_U64,.a=2,.b=3},
                  {.op=AIR_CALL,.type=AIR_U64,.aux=0}};
    AirCallArg arg={.val=2};AirCall call={.arg_start=0,.nargs=1,.is_short=1};
    AirBlock b={.end=6,.exit=AIR_RET,.result=4};AirAllocation a={0};
    AirFunction f={.v=v,.nv=6,.block=&b,.nb=1,.argc=2,.call_args=&arg,.ncall_args=1,
                   .calls=&call,.ncalls=1};
    assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
    assert(v[4].op==AIR_ZERO && v[4].a==2 && arg.val==2 && a.last[2]);
    free(a.last);free(a.reg);free(a.spill);free(a.var_reg);free(a.var_slot);
  }
}

/* Explicit extension observes precisely the typed low bits at the native
 * boundary. Run every 8/16-bit word through signed and unsigned identities,
 * including the high-bit and carry boundaries. The nonconstant XOR gives
 * the production window a second live operation. */
static void check_narrow_native(AirType ty, AirOp op, uint64_t imm) {
  unsigned width = air_int_width(ty);
  AirValue v[] = {
    {.op=AIR_ARG,.type=ty,.imm=0},
    {.op=AIR_IMM,.type=ty,.imm=imm},
    {.op=op,.type=ty,.a=0,.b=1},
    {.op=AIR_ARG,.type=ty,.imm=1},
    {.op=AIR_XOR,.type=ty,.a=2,.b=3},
    {.op=AIR_ZEXT,.type=AIR_U64,.a=4,.aux=(int)(width/8)}
  }, copy[AIR_ARRAY_COUNT(v)];
  memcpy(copy,v,sizeof v);
  AirBlock b = {.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=5}, c = b;
  uint8_t pf[] = {0,0};
  uint32_t counts[] = {100};
  AirFunction f = {.v=v,.nv=AIR_ARRAY_COUNT(v),.vcap=AIR_ARRAY_COUNT(v),
      .block=&b,.nb=1,.bcap=1,.argc=2,.param_f64=pf};
  AirFunction g = f; g.v=copy; g.block=&c; g.is_aot=1; g.block_counts=counts;
  AirSchedStats stats={0};
  assert(air_valid(&f) && air_valid(&g));
  assert(air_schedule(&g,NULL,AIR_TARGET_X64_SYSV,AIR_SCHED_MODE_EGRAPH,&stats));
  assert(stats.egraph_rewrites && air_valid(&g));
  for (unsigned i=0;i<g.nv;i++)
    if (op!=AIR_XOR) assert(g.v[i].op!=op);
#if defined(__linux__) && defined(__x86_64__)
  AirMachineCode code[2]={{0}};
  AirCompileError error={0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&code[0],NULL,&error));
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&g,&code[1],NULL,&error));
  void *page[2]; uint64_t (*fn[2])(uint64_t,uint64_t);
  for(unsigned k=0;k<2;k++){
    page[k]=mmap(NULL,code[k].size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(page[k]!=MAP_FAILED);
    memcpy(page[k],code[k].bytes,code[k].size);
    assert(!mprotect(page[k],code[k].size,PROT_READ|PROT_EXEC));
    memcpy(&fn[k],&page[k],sizeof fn[k]);
  }
  uint64_t m=type_mask(ty), sign=UINT64_C(1)<<(width-1);
  for(uint64_t x=0;x<=m;x++){
    uint64_t y=(x*UINT64_C(31337)+19)&m;
    uint64_t a=air_int_signed(ty)&&(x&sign)?x|~m:x;
    uint64_t d=air_int_signed(ty)&&(y&sign)?y|~m:y;
    uint64_t expected=((op==AIR_AND?0:x)^y)&m;
    assert(fn[0](a,d)==expected);
    assert(fn[1](a,d)==expected);
  }
  for(unsigned k=0;k<2;k++) assert(!munmap(page[k],code[k].size));
#endif
}

static void check_narrow_volatile(AirType ty) {
  unsigned width=air_int_width(ty);
  AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64,.imm=0},
      {.op=AIR_LOAD,.type=ty,.a=0,.aux=(int)(width/8)|AIR_MEM_VOLATILE,.line=101},
      {.op=AIR_LOAD,.type=ty,.a=0,.aux=(int)(width/8)|AIR_MEM_VOLATILE,.line=102},
      {.op=AIR_XOR,.type=ty,.a=1,.b=1},
      {.op=AIR_XOR,.type=ty,.a=2,.b=3},
      {.op=AIR_IMM,.type=ty,.imm=0},
      {.op=AIR_OR,.type=ty,.a=4,.b=5},
      {.op=AIR_ZEXT,.type=AIR_U64,.a=6,.aux=(int)(width/8)}};
  uint8_t pf[]={0}; uint32_t counts[]={100};
  AirBlock b={.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=7};
  AirFunction f={.v=v,.nv=AIR_ARRAY_COUNT(v),.vcap=AIR_ARRAY_COUNT(v),
      .block=&b,.nb=1,.bcap=1,.argc=1,.param_f64=pf,.is_aot=1,
      .block_counts=counts};
  AirSchedStats stats={0};
  assert(air_valid(&f));
  assert(air_schedule(&f,NULL,AIR_TARGET_X64_SYSV,AIR_SCHED_MODE_EGRAPH,&stats));
  assert(stats.egraph_rewrites && air_valid(&f));
  unsigned nload=0;
  for(unsigned i=0;i<f.nv;i++){
    if(f.v[i].op==AIR_LOAD){
      assert(f.v[i].line==(int)(101+nload++));
      assert(f.v[i].aux==((int)(width/8)|AIR_MEM_VOLATILE));
      assert(f.v[i].type==ty);
    }
    assert(f.v[i].op!=AIR_XOR && f.v[i].op!=AIR_OR);
  }
  assert(nload==2);
}

/* Inverse branch spelling keeps the ZERO, target, fall-through and
 * producer effect. Return distinct values from both successors. */
static void check_inverted_truth_shift(unsigned count, uint64_t mask,
    int sharing, AirType truth_ty, int fold) {
  AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=count},
      {.op=AIR_SHR,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_IMM,.type=AIR_U64,.imm=mask},
      {.op=AIR_AND,.type=AIR_U64,.a=2,.b=3},
      {.op=AIR_ZERO,.type=truth_ty,.a=4},
      {.op=sharing==1?AIR_ADD:sharing==2?AIR_XOR:AIR_NOP,.type=AIR_U64,.a=sharing==1?4:5,.b=0},
      {.op=AIR_IMM,.type=AIR_U64,.imm=11},
      {.op=AIR_IMM,.type=AIR_U64,.imm=22}
  }, copy[AIR_ARRAY_COUNT(v)];
  memcpy(copy,v,sizeof v);
  AirBlock b[]={{.end=7,.exit=AIR_JNZ,.result=5,.target=2},
                {.start=7,.end=8,.exit=AIR_RET,.result=7},
                {.start=8,.end=9,.exit=AIR_RET,.result=8}}, c[3];
  memcpy(c,b,sizeof b);
  uint8_t pf[]={0};
  AirFunction f={.v=v,.nv=AIR_ARRAY_COUNT(v),.vcap=AIR_ARRAY_COUNT(v),
      .block=b,.nb=3,.bcap=3,.argc=1,.param_f64=pf};
  AirFunction g=f; g.v=copy; g.block=c;
  int refs[AIR_ARRAY_COUNT(v)+1]; AirLocalUses local={.user=refs,.end=7};
  assert(air_valid(&f) && air_valid(&g));
  assert(air_local_combine(&g,&c[0],&local,4)==4 && air_valid(&g));
  assert(c[0].target==2 && c[0].result==5 && copy[5].op==AIR_ZERO && copy[5].a==4);
  if(!fold){
    assert(copy[2].op==AIR_SHR && copy[4].a==2);
    return;
  }
  assert(copy[2].op==AIR_IMM && copy[2].imm==(mask<<count));
  assert(copy[4].op==AIR_AND && copy[4].a==0 && copy[4].b==2);
#if defined(__linux__) && defined(__x86_64__)
  AirMachineCode code[2]={{0}}; AirCompileError error={0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&code[0],NULL,&error));
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&g,&code[1],NULL,&error));
  printf("INVERSE_SHIFT count=%u mask=%llx base=%u candidate=%u\n",
      count,(unsigned long long)mask,code[0].size,code[1].size);
  void *page[2]; uint64_t (*fn[2])(uint64_t);
  for(unsigned k=0;k<2;k++){
    page[k]=mmap(NULL,code[k].size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(page[k]!=MAP_FAILED); memcpy(page[k],code[k].bytes,code[k].size);
    assert(!mprotect(page[k],code[k].size,PROT_READ|PROT_EXEC));
    memcpy(&fn[k],&page[k],sizeof fn[k]);
  }
  for(uint64_t j=0;j<8192;j++){
    uint64_t x=j<64?UINT64_C(1)<<j:j*UINT64_C(0x9e3779b97f4a7c15);
    uint64_t expected=((x>>count)&mask)?11:22;
    assert(fn[0](x)==expected && fn[1](x)==expected);
  }
  for(unsigned k=0;k<2;k++) assert(!munmap(page[k],code[k].size));
#endif
}

static void check_inverted_truth_volatile(void) {
  AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8|AIR_MEM_VOLATILE,.line=701},
      {.op=AIR_IMM,.type=AIR_U64,.imm=2},
      {.op=AIR_SHR,.type=AIR_U64,.a=1,.b=2},
      {.op=AIR_IMM,.type=AIR_U64,.imm=7},
      {.op=AIR_AND,.type=AIR_U64,.a=3,.b=4},
      {.op=AIR_ZERO,.type=AIR_BOOL,.a=5},
      {.op=AIR_IMM,.type=AIR_U64,.imm=11},
      {.op=AIR_IMM,.type=AIR_U64,.imm=22}};
  AirBlock b[]={{.end=7,.exit=AIR_JNZ,.result=6,.target=2},
                {.start=7,.end=8,.exit=AIR_RET,.result=7},
                {.start=8,.end=9,.exit=AIR_RET,.result=8}};
  uint8_t pf[]={0};
  AirFunction f={.v=v,.nv=AIR_ARRAY_COUNT(v),.vcap=AIR_ARRAY_COUNT(v),
      .block=b,.nb=3,.bcap=3,.argc=1,.param_f64=pf};
  int refs[AIR_ARRAY_COUNT(v)+1]; AirLocalUses local={.user=refs,.end=7};
  assert(air_valid(&f) && air_local_combine(&f,&b[0],&local,5)==5 && air_valid(&f));
  assert(v[1].op==AIR_LOAD && v[1].a==0 && v[1].aux==(8|AIR_MEM_VOLATILE) && v[1].line==701);
  assert(v[3].op==AIR_IMM && v[3].imm==28 && v[5].a==1 && v[5].b==3);
  assert(v[6].op==AIR_ZERO && v[6].a==5 && b[0].result==6 && b[0].target==2);
}

/* Constant extension folds at 32 bits too: ZEXT(4) of a u32 literal is that
 * literal, so the e-graph sees an immediate instead of an opaque node. */
static void check_extension_fold_u32(void) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U32,.imm=0},
    {.op=AIR_ARG,.type=AIR_U32,.imm=1},
    {.op=AIR_IMM,.type=AIR_U32,.imm=0xffffffffu},
    {.op=AIR_ZEXT,.type=AIR_U32,.a=2,.aux=4},
    {.op=AIR_XOR,.type=AIR_U32,.a=0,.b=3},
    {.op=AIR_ADD,.type=AIR_U32,.a=4,.b=1}
  };
  AirBlock b = {.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=5};
  uint8_t param_f64[] = {0, 0};
  uint32_t counts[] = {100};
  AirFunction f = {
    .v=v, .nv=AIR_ARRAY_COUNT(v), .vcap=AIR_ARRAY_COUNT(v),
    .block=&b, .nb=1, .bcap=1, .param_f64=param_f64, .argc=2, .is_aot=1,
    .block_counts=counts
  };
  AirSchedStats stats = {0};
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &stats));
  assert(stats.egraph_rewrites && air_valid(&f));
  for (unsigned i = 0; i < f.nv; i++) assert(f.v[i].op != AIR_ZEXT);
}

/* A value from outside the e-graph window is opaque: it keeps its opcode tag
 * but has no operand payload. Known-bits queries must not read n->a/n->b
 * through it. The early SHR is live at the late ICMP but outside its window. */
static void check_opaque_known_nonnegative(void) {
  enum { N = 400 };
  static AirValue v[N];
  unsigned n = 0;
  v[n++] = (AirValue){.op=AIR_ARG, .type=AIR_U64, .imm=0};
  v[n++] = (AirValue){.op=AIR_ARG, .type=AIR_U64, .imm=1};
  v[n++] = (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=1};
  unsigned shr = n;
  v[n++] = (AirValue){.op=AIR_SHR, .type=AIR_U64, .a=0, .b=2};
  unsigned prev = 0;
  while (n < N - 3) {
    v[n] = (AirValue){.op=AIR_AND, .type=AIR_U64, .a=prev, .b=1};
    prev = n++;
  }
  unsigned cmp = n;
  v[n++] = (AirValue){.op=AIR_ICMP, .type=AIR_U64, .a=shr, .b=1,
                      .aux=AIR_CC_SLT};
  v[n++] = (AirValue){.op=AIR_ADD, .type=AIR_U64, .a=cmp, .b=2};
  AirBlock b = {.end=n, .exit=AIR_RET, .result=n-1};
  uint8_t param_f64[] = {0, 0};
  uint32_t counts[] = {100};
  AirFunction f = {
    .v=v, .nv=n, .vcap=N,
    .block=&b, .nb=1, .bcap=1,
    .param_f64=param_f64, .argc=2, .is_aot=1, .block_counts=counts
  };
  AirSchedStats stats = {0};
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH,
                      &stats));
  assert(air_valid(&f));
}

static void check_label_combine(unsigned variant){
  AirRawAsm ra={.x64_fragment=AIR_X64_FRAGMENT_ELF_LABEL,.nrelocs=1};
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_RAW_ASM,.type=AIR_U64,.imm=AIR_X64_CLOSED_LABEL_MARK},
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=32},
    {.op=AIR_AND,.type=AIR_U64,.a=2,.b=3},
    {.op=AIR_IMM,.type=AIR_U64,.imm=32},
    {.op=AIR_ICMP,.type=AIR_U64,.a=4,.b=5,.aux=AIR_CC_EQ}
  };
  AirBlock b[]={{.end=1,.exit=AIR_JMPI,.result=0},
                {.start=1,.end=7,.exit=AIR_RET,.result=6}};
  AirFunction f={.v=v,.nv=7,.block=b,.nb=2,.argc=1,.asms=&ra,.nasms=1,
    .is_aot=1,.x64_opt_flags=AIR_X64_OPT_LABEL_COMBINE};
  if(variant==1)f.x64_opt_flags=0;
  if(variant==2)v[1].imm=AIR_X64_GRAPH_LABEL_MARK;
  if(variant==3)f.has_setjmp=1;
  AirAllocation a={0};
  assert(air_valid(&f)&&air_optimize(&f,&a)&&air_valid(&f));
  assert(v[1].op==AIR_RAW_ASM);
  assert(v[6].op==AIR_ICMP&&v[6].aux==(variant?AIR_CC_EQ:AIR_CC_NE));
  assert(v[5].imm==(variant?32:0));
  free(a.last);free(a.reg);free(a.spill);
}

int main(void) {
  for(unsigned i=0;i<4;i++)check_label_combine(i);
  check_opaque_known_nonnegative();
  check_canonical_boolean_result();
  check_extension_fold_u32();
  const uint64_t high32=UINT32_C(0x80000000);
  check_arith_identities();
  check_structural_identities();
  check_structural_differential();
  check_lattice_identities();
  check_truth_select_identities();
  check_logical_inverse_identities();
  check_zero_one_identities();
  check_zero32_bit(AIR_ZEXT,4,AIR_CC_EQ,high32,0,0);
  check_zero32_bit(AIR_ZEXT,4,AIR_CC_NE,high32,0,1);
  check_zero32_bit(AIR_COPY,0,AIR_CC_NE,high32,0,0);
  check_zero32_bit(AIR_SEXT,4,AIR_CC_EQ,high32,0,0);
  check_zero32_bit(AIR_ZEXT,2,AIR_CC_NE,high32>>16,0,0);
  check_zero32_bit(AIR_ZEXT,4,AIR_CC_NE,high32,1,0);
  check_zero32_bit(AIR_ZEXT,4,AIR_CC_NE,high32|1,0,0);
  const uint64_t sign=UINT64_C(1)<<63;
  check_sign_bit_zero(AIR_U64,AIR_CC_EQ,sign,0,0,1);
  check_sign_bit_zero(AIR_U64,AIR_CC_NE,sign,1,0,1);
  check_sign_bit_zero(AIR_U64,AIR_CC_NE,sign,0,1,0);
  check_sign_bit_zero(AIR_U64,AIR_CC_NE,sign|1,0,0,0);
  check_sign_bit_zero(AIR_U64,AIR_CC_EQ,sign>>1,0,0,0);
  check_sign_bit_zero(AIR_U32,AIR_CC_NE,UINT32_C(1)<<31,0,0,0);
  AirCc untouched=AIR_CC_UGT;
  assert(!air_local_sign_bit_zero_predicate(64,AIR_CC_ULT,sign,0,&untouched));
  assert(!air_local_sign_bit_zero_predicate(64,AIR_CC_EQ,sign,1,&untouched));
  assert(untouched==AIR_CC_UGT);
  check_shift_mask_keeps_load();
  check_shift_mask_compare(AIR_U64,AIR_SHR,AIR_CC_EQ,2,7,5,0,0,1);
  check_shift_mask_compare(AIR_U8,AIR_SHR,AIR_CC_EQ,2,7,5,0,0,1);
  check_shift_mask_compare(AIR_U16,AIR_SHR,AIR_CC_NE,2,7,5,0,0,1);
  check_shift_mask_compare(AIR_U32,AIR_SHR,AIR_CC_NE,2,7,5,0,0,1);
  check_shift_mask_compare(AIR_U64,AIR_SHR,AIR_CC_EQ,2,7,7,1,0,1);
  check_shift_mask_compare(AIR_U64,AIR_SHR,AIR_CC_NE,2,7,0,0,0,1);
  check_shift_mask_compare(AIR_U64,AIR_SAR,AIR_CC_EQ,2,7,5,0,0,0);
  check_shift_mask_compare(AIR_U64,AIR_SHR,AIR_CC_EQ,2,UINT64_C(1)<<63|7,5,0,0,0);
  check_shift_mask_compare(AIR_U64,AIR_SHR,AIR_CC_EQ,4,0x15,0x11,0,0,0);
  check_shift_mask_compare(AIR_U64,AIR_SHR,AIR_CC_ULT,2,7,5,0,0,0);
  check_shift_mask_compare(AIR_U64,AIR_SHR,AIR_CC_EQ,2,7,5,0,1,0);
  check_shift_mask_compare(AIR_U64,AIR_SHR,AIR_CC_EQ,2,7,5,0,2,0);
  check_shift_mask_compare(AIR_U64,AIR_SHR,AIR_CC_EQ,2,7,5,0,3,0);
  uint64_t moved_mask=11,moved_value=13;
  assert(!air_local_compact_shifted_mask(64,AIR_CC_EQ,2,7,8,&moved_mask,&moved_value));
  assert(!air_local_compact_shifted_mask(32,AIR_CC_EQ,32,1,1,&moved_mask,&moved_value));
  assert(!air_local_compact_shifted_mask(8,AIR_CC_EQ,1,0x80,0x80,&moved_mask,&moved_value));
  /* Documented counterexample: s=1, M=C=0x80 truncated to 8 bits would
   * compare 0 with 0. At 32 bits the same loss is bit 31. */
  assert(!air_local_compact_shifted_mask(32,AIR_CC_EQ,1,UINT32_C(0x80000000),
                                        UINT32_C(0x80000000),&moved_mask,&moved_value));
  assert(moved_mask==11 && moved_value==13);

  check_truth_shift_mask(AIR_U64,2,7,0,0,1);
  check_truth_shift_mask(AIR_U8,2,7,0,0,1);
  check_truth_shift_mask(AIR_U16,2,7,0,0,1);
  check_truth_shift_mask(AIR_U32,2,7,0,0,1);
  check_truth_shift_mask(AIR_U64,1,UINT64_C(1)<<62,0,0,1);
  check_truth_shift_mask(AIR_U64,2,7,1,0,0); /* integer consumer */
  check_truth_shift_mask(AIR_U64,2,7,0,1,0); /* shift still live */
  check_truth_shift_mask(AIR_U64,0,7,0,0,0); /* zero count */
  for (int form=0; form<4; ++form) {
    check_divisor_occurrences(AIR_UDIV,form); check_divisor_occurrences(AIR_UMOD,form);
  }
  check_truth_shift_copy(0,1);
  check_truth_shift_copy(1,1);
  for (int inv=0; inv<2; ++inv) for (int wide=0; wide<2; ++wide)
    check_truth_shift_narrow(inv,wide);
  uint64_t truth_mask=11;
  assert(air_local_compact_truth_shifted_mask(64,1,4,&truth_mask) && truth_mask==8);
  truth_mask=11;
  assert(!air_local_compact_truth_shifted_mask(32,1,UINT32_C(0x80000000),&truth_mask));
  assert(!air_local_compact_truth_shifted_mask(64,0,1,&truth_mask));
  assert(!air_local_compact_truth_shifted_mask(16,1,0x8000,&truth_mask));
  assert(!air_local_compact_truth_shifted_mask(8,1,0x80,&truth_mask));
  assert(truth_mask==11);

  check_one_hot_compare(AIR_U64,AIR_CC_EQ,32,32,0,0,1);
  check_one_hot_compare(AIR_U8,AIR_CC_EQ,32,32,0,0,1);
  check_one_hot_compare(AIR_U16,AIR_CC_EQ,32,32,0,0,1);
  check_one_hot_compare(AIR_U64,AIR_CC_EQ,UINT64_C(1)<<63,UINT64_C(1)<<63,0,0,1);
  check_one_hot_compare(AIR_U32,AIR_CC_EQ,UINT64_C(1)<<31,UINT64_C(1)<<31,1,0,1);
  check_one_hot_compare(AIR_U64,AIR_CC_NE,32,32,0,1,1);
  check_one_hot_compare(AIR_U64,AIR_CC_EQ,32,32,0,1,0);
  check_one_hot_compare(AIR_U64,AIR_CC_EQ,3,3,0,0,0);
  check_one_hot_compare(AIR_U64,AIR_CC_EQ,32,0,0,0,0);
  check_one_hot_compare(AIR_U64,AIR_CC_ULT,32,32,0,0,0);
  AirCc normalized=AIR_CC_EQ;
  assert(!air_local_one_hot_predicate(32,AIR_CC_EQ,UINT64_C(1)<<32,
                                     UINT64_C(1)<<32,&normalized));
  assert(!air_local_one_hot_predicate(64,AIR_CC_EQ,0,0,&normalized));
  assert(!air_local_one_hot_predicate(8,AIR_CC_EQ,0x100,0x100,&normalized));
  check_one_hot_preserves_volatile();

  check_selected_udiv(AIR_U64,AIR_U64,AIR_UDIV,8,32,0,1);
  check_selected_udiv(AIR_U8,AIR_U8,AIR_UDIV,8,32,0,1);
  check_selected_udiv(AIR_U16,AIR_U16,AIR_UDIV,8,32,0,1);
  check_selected_udiv(AIR_U32,AIR_U32,AIR_UDIV,1,UINT64_C(1)<<31,0,1);
  check_selected_udiv(AIR_U64,AIR_U64,AIR_UDIV,1,UINT64_C(1)<<63,0,1);
  check_selected_udiv(AIR_I64,AIR_I64,AIR_SDIV,8,32,0,0);
  check_selected_udiv(AIR_U64,AIR_U64,AIR_UDIV,8,0,0,0);
  check_selected_udiv(AIR_U64,AIR_U64,AIR_UDIV,8,12,0,0);
  check_selected_udiv(AIR_U64,AIR_U32,AIR_UDIV,8,32,0,0);
  check_selected_udiv(AIR_U64,AIR_U64,AIR_UDIV,8,32,1,0);
  check_selected_udiv(AIR_U64,AIR_U64,AIR_UDIV,8,32,2,0);
  unsigned y=111,n=222;
  assert(!air_local_selected_power_shifts(8,8,256,&y,&n) && y==111 && n==222);
  assert(!air_local_selected_power_shifts(32,8,UINT64_C(1)<<32,&y,&n));
  check_selected_udiv_keeps_reads();

  check_xor_proof_order();
  check_common_word_masks(AIR_U64,AIR_OR,5,10,0,0,0,1);
  check_common_word_masks(AIR_U8,AIR_OR,5,10,0,0,0,1);
  check_common_word_masks(AIR_U16,AIR_XOR,5,15,0,0,0,1);
  check_common_word_masks(AIR_U64,AIR_OR,0x401,2,1,0,0,1); /* portable compact, not one A64 bitmask */
  check_common_word_masks(AIR_U64,AIR_OR,5,10,0,1,0,0); /* distinct materialized inputs */
  check_common_word_masks(AIR_U64,AIR_OR,5,10,0,0,1,0); /* shared AND */
  check_common_word_masks(AIR_U64,AIR_OR,5,UINT64_C(1)<<63,0,0,0,0); /* larger union */
  assert(air_local_candidate(AIR_XOR,AIR_AND,AIR_AND));
  /* z ^ 1 needs a masked-word producer: the general 0/1 class admits AND. */
  assert(air_local_candidate(AIR_XOR,AIR_AND,AIR_IMM));
  assert(air_local_candidate(AIR_AND,AIR_SHR,AIR_IMM));
  check_common_word_masks(AIR_U64,AIR_XOR,5,15,0,0,0,1);
  check_common_word_masks(AIR_U64,AIR_XOR,0x401,3,1,0,0,1);
  check_common_word_masks(AIR_U64,AIR_XOR,5,15,0,1,0,0);
  check_common_word_masks(AIR_U64,AIR_XOR,5,15,0,0,1,0);
  check_common_word_masks(AIR_U64,AIR_XOR,5,5,0,0,0,0); /* existing equal-value rule */
  check_common_word_masks(AIR_U64,AIR_XOR,5,UINT64_C(1)<<63,0,0,0,0);
  /* The same mask identities hold for 32-bit words. */
  check_common_word_masks(AIR_U32,AIR_OR,5,10,0,0,0,1);
  check_common_word_masks(AIR_U32,AIR_XOR,5,15,0,0,0,1);
  check_common_word_masks(AIR_U32,AIR_XOR,5,15,0,1,0,0);
  check_common_word_masks(AIR_U32,AIR_OR,5,10,0,0,1,0);
  /* A 32-bit proof never observes mask bits above its word. */
  check_common_word_masks(AIR_U32,AIR_OR,UINT64_C(0x100000005),10,0,0,0,0);
  check_common_word_masks(AIR_U32,AIR_XOR,UINT64_C(0x100000005),15,0,0,0,0);
  check_covered_mask(AIR_U64,UINT64_MAX-32,32,0,0,1);
  check_covered_mask(AIR_U8,UINT8_MAX-32,32,0,0,1);
  check_covered_mask(AIR_U16,UINT16_MAX-32,32,0,0,1);
  check_covered_mask(AIR_U32,UINT32_MAX-32,32,1,0,1);
  check_covered_mask(AIR_U64,UINT32_MAX-32,32,0,0,0); /* missing upper half */
  check_covered_mask(AIR_U64,UINT64_MAX-96,32,0,0,0); /* uncovered bit 6 */
  check_covered_mask(AIR_U64,UINT64_MAX-32,32,0,1,0); /* still-live AND */
  /* Documented counterexample: M=0x0f, K=0x70 with x=0x80 gives 0x70,
   * while the unsafe x|K rewrite gives 0xf0. */
  check_covered_mask(AIR_U64,0x0f,0x70,0,0,0);
  assert(!air_local_or_covers_word(16,UINT16_MAX-32,31));
  check_covered_mask_keeps_load();

  check_mask_volatile_values(0);
  check_mask_volatile_values(1);
  check_mask_equalities(AIR_U64,0x0f,5,0x3c,0x14,0,0,0,1);
  check_mask_equalities(AIR_U8,0x0f,5,0x30,0x10,0,0,0,1);
  check_mask_equalities(AIR_U16,0x0f,5,0x30,0x10,0,0,0,1);
  check_mask_equalities(AIR_U32,0x0f,5,0x3c,0x14,1,0,0,1);
  check_mask_equalities(AIR_U64,0x0f,5,0x3c,0x10,0,0,0,0); /* disagree on bit 2 */
  check_mask_equalities(AIR_U64,0x0f,0x15,0x3c,0x14,0,0,0,0); /* value outside mask */
  check_mask_equalities(AIR_U64,0x0f,5,0x83c,0x14,0,0,0,0); /* expensive union */
  check_mask_equalities(AIR_U64,0x0f,5,0x3c,0x14,0,1,0,0); /* distinct SSA */
  check_mask_equalities(AIR_U64,0x0f,5,0x3c,0x14,0,0,1,0); /* live predicate */
  check_mask_equalities(AIR_U64,0x0f,5,0x3c,0x14,0,0,2,0); /* live mask */
  /* Documented counterexample: (x&1)==0 and (x&1)==1 never both hold,
   * while a naive union would match x=1. */
  check_mask_equalities(AIR_U64,1,0,1,1,0,0,0,0);

  check_xor_keeps_trap();
  check_xor_literal_compare(AIR_U64,AIR_CC_EQ,0x55,0x78,0,0,1);
  check_xor_literal_compare(AIR_U8,AIR_CC_EQ,0x55,0x78,0,0,1);
  check_xor_literal_compare(AIR_U16,AIR_CC_NE,0x55,0x78,1,0,1);
  check_xor_literal_compare(AIR_U64,AIR_CC_NE,0x55,0x78,1,0,1);
  check_xor_literal_compare(AIR_U32,AIR_CC_EQ,0xfffffabc,0x200,0,0,1);
  check_xor_literal_compare(AIR_U64,AIR_CC_ULT,0x80,1,0,0,0);
  /* Documented counterexample: (0x7f ^ 0x80) < 1 is false while
   * 0x7f < (1 ^ 0x80) is true; XOR does not commute with unsigned order. */
  assert(((0x7fu ^ 0x80u) < 1u) == 0 && (0x7fu < (1u ^ 0x80u)));
  check_xor_literal_compare(AIR_U64,AIR_CC_EQ,0x55,0x78,0,1,0);
  uint64_t adjusted=123;
  assert(!air_local_xor_literal_compare(64,AIR_CC_EQ,0x55,0,&adjusted) && adjusted==123);
  check_xor_literal_compare(AIR_U64,AIR_CC_EQ,1,0x8000000000000000,0,0,0);
  check_guards();
  check_nested_add(AIR_U64, AIR_U64, AIR_U64, UINT64_MAX - 2, 8, 5, true);
  check_nested_add(AIR_U32, AIR_U32, AIR_U32, UINT32_MAX - 2, 8, 5, true);
  check_nested_add(AIR_I32, AIR_I32, AIR_I32, INT32_MAX - 1, 8,
                   UINT64_C(0xffffffff80000006), true);
  check_nested_add(AIR_U32, AIR_U64, AIR_U32, 4, 8, 12, false);
  check_nested_add(AIR_U32, AIR_U32, AIR_U64, UINT64_C(0x100000004), 8, 12, false);
  /* Extension hoisting: all six op/extension pairs, then the controls that
   * must keep both extensions (mixed width, mixed kind, invalid width, and
   * sources of different types). */
  check_extension_pair(AIR_AND, AIR_ZEXT, AIR_ZEXT, 1, 1, AIR_U64, 1);
  check_extension_pair(AIR_OR,  AIR_ZEXT, AIR_ZEXT, 2, 2, AIR_U64, 1);
  check_extension_pair(AIR_XOR, AIR_ZEXT, AIR_ZEXT, 4, 4, AIR_U64, 1);
  check_extension_pair(AIR_AND, AIR_SEXT, AIR_SEXT, 1, 1, AIR_U64, 1);
  check_extension_pair(AIR_OR,  AIR_SEXT, AIR_SEXT, 2, 2, AIR_U64, 1);
  check_extension_pair(AIR_XOR, AIR_SEXT, AIR_SEXT, 4, 4, AIR_U64, 1);
  check_extension_pair(AIR_AND, AIR_ZEXT, AIR_ZEXT, 1, 2, AIR_U64, 0);
  check_extension_pair(AIR_AND, AIR_ZEXT, AIR_ZEXT, 2, 1, AIR_U64, 0);
  check_extension_pair(AIR_OR,  AIR_ZEXT, AIR_SEXT, 1, 1, AIR_U64, 0);
  check_extension_pair(AIR_XOR, AIR_SEXT, AIR_ZEXT, 2, 2, AIR_U64, 0);
  check_extension_pair(AIR_AND, AIR_ZEXT, AIR_ZEXT, 4, 4, AIR_I64, 0);
  check_extension_pair_proofs();
  for (int c=AIR_CC_SLT; c<=AIR_CC_SGE; ++c) for (unsigned w=2; w<=4; w+=2) {
    check_compare_sign_bit(AIR_AND,(AirCc)c,w); check_compare_sign_bit(AIR_ZEXT,(AirCc)c,w);
  }
  check_masked_compare(AIR_CC_SLT, 1, 1);
  check_masked_compare(AIR_CC_SGE, 4, 1);
  check_masked_compare(AIR_CC_ULT, 2, 0); /* already unsigned */
  check_mixed_extension(AIR_CC_EQ, 1, 1, 1);
  check_mixed_extension(AIR_CC_NE, 4, 1, 1);
  check_mixed_extension(AIR_CC_EQ, 2, 0, 0); /* raw sources */
  check_shift_compare_proofs();
  check_mask_compare_proofs();
  check_mask_compare_and_proofs();
  check_mask_rule_codegen();
  check_shl_mask_proofs();
  check_shr_mask_proofs();
  check_mask_result_width(AIR_AND, ~UINT64_C(0xff) | 1, 1);
  check_mask_result_width(AIR_OR, ~UINT64_C(0xff) | 1, ~UINT64_C(0xff) | 1);
  check_mask_shift_proofs();
  check_mask_shift_schedule(AIR_U64, 1, 1);
  check_mask_shift_schedule(AIR_U32, 1, 0);
  check_mask_shift_schedule(AIR_U64, UINT64_C(0x100000001), 0);
  check_compare_commute_proofs();
  check_compare_commute_codegen();
  check_shl_mask_codegen();
  check_chain_compare(1, 4, AIR_CC_EQ, 1);
  check_chain_compare(2, 4, AIR_CC_SLT, 1);
  check_chain_compare(4, 4, AIR_CC_EQ, 0); /* outer not wider */
  check_icmp_extension(AIR_ZEXT, AIR_ZEXT, AIR_CC_EQ, 4, 1, 1, AIR_CC_EQ);
  check_icmp_extension(AIR_ZEXT, AIR_ZEXT, AIR_CC_SLT, 4, 1, 1, AIR_CC_ULT);
  check_icmp_extension(AIR_ZEXT, AIR_ZEXT, AIR_CC_ULT, 2, 1, 1, AIR_CC_ULT);
  check_icmp_extension(AIR_SEXT, AIR_SEXT, AIR_CC_SLT, 4, 1, 1, AIR_CC_ULT);
  check_icmp_extension(AIR_SEXT, AIR_SEXT, AIR_CC_EQ, 2, 1, 1, AIR_CC_EQ);
  check_icmp_extension(AIR_SEXT, AIR_SEXT, AIR_CC_SGT, 1, 1, 1, AIR_CC_UGT);
  /* Canonical signed sources that may be negative keep the signed predicate. */
  check_icmp_extension(AIR_SEXT, AIR_SEXT, AIR_CC_SLT, 1, 2, 1, AIR_CC_SLT);
  /* Controls: raw sources are not canonical; mixed extension kinds differ. */
  check_icmp_extension(AIR_ZEXT, AIR_ZEXT, AIR_CC_EQ, 4, 0, 0, AIR_CC_EQ);
  check_icmp_extension(AIR_SEXT, AIR_SEXT, AIR_CC_SLT, 4, 0, 0, AIR_CC_SLT);
  /* Mixed kinds are folded by narrow_mixed_extension_compare when both
   * sources are canonical at the shared width. */
  check_icmp_extension(AIR_ZEXT, AIR_SEXT, AIR_CC_EQ, 4, 1, 1, AIR_CC_EQ);
  /* A ZEXT operand is nonnegative by construction, so signed order is
   * normalized even when the sources are not canonical; the extensions stay. */
  check_icmp_extension(AIR_ZEXT, AIR_ZEXT, AIR_CC_SLT, 1, 2, 0, AIR_CC_ULT);
  /* Truncation composition across extension kinds (outer no wider than inner). */
  check_unary_cast(AIR_ZEXT, AIR_SEXT, 4, 2, 1);
  check_unary_cast(AIR_ZEXT, AIR_SEXT, 2, 2, 1);
  check_unary_cast(AIR_SEXT, AIR_ZEXT, 4, 2, 1);
  check_unary_cast(AIR_SEXT, AIR_ZEXT, 1, 1, 1);
  /* Control: a wider outer extension is not the truncating case. */
  check_unary_cast(AIR_ZEXT, AIR_SEXT, 2, 4, 0);
  /* Boolean SEXT is the boolean itself. */
  check_boolean_sext(1, 1);
  check_boolean_sext(4, 1);
  check_trapping_producer(AIR_SHL);
  check_trapping_producer(AIR_XOR);
  check_trapping_producer(AIR_SUB);
  check_trapping_producer(AIR_MUL);
  check_scheduler(AIR_MUL, AIR_U32, AIR_U32, 0, 2, UINT64_C(1) << 31, AIR_SHL, 1);
  check_scheduler(AIR_MUL, AIR_U64, AIR_U64, 0, 2, UINT64_C(1) << 63, AIR_SHL, 1);
  check_scheduler(AIR_MUL, AIR_I64, AIR_I64, 2, 0, 8, AIR_SHL, 1);
  check_scheduler(AIR_MUL, AIR_U64, AIR_U64, 0, 2, 6, AIR_MUL, 0);
  check_scheduler(AIR_MUL, AIR_U64, AIR_U64, 0, 1, 0, AIR_MUL, 0);
  check_scheduler(AIR_MUL, AIR_U32, AIR_U64, 0, 2, 8, AIR_MUL, 0);
  check_scheduler(AIR_AND, AIR_U64, AIR_U64, 0, 0, 0, AIR_ARG, 1);
  check_scheduler(AIR_OR,  AIR_I32, AIR_I32, 0, 0, 0, AIR_ARG, 1);
  check_scheduler(AIR_SUB, AIR_I32, AIR_I32, 0, 0, 0, AIR_IMM, 1);
  check_scheduler(AIR_SUB, AIR_U32, AIR_U64, 0, 0, 0, AIR_IMM, 1);
  check_scheduler(AIR_XOR, AIR_U64, AIR_U64, 0, 0, 0, AIR_IMM, 1);
  check_scheduler(AIR_XOR, AIR_U32, AIR_U64, 0, 0, 0, AIR_IMM, 1);
  check_scheduler(AIR_SHL, AIR_U64, AIR_U64, 2, 0, 0, AIR_IMM, 1);
  check_scheduler(AIR_SHR, AIR_U32, AIR_U32, 2, 0, 0, AIR_IMM, 1);
  check_scheduler(AIR_SAR, AIR_I64, AIR_I64, 2, 0, 0, AIR_IMM, 1);
  check_scheduler(AIR_SUB, AIR_I64, AIR_I64, 2, 0, 0, AIR_NEG, 1);
  /* The left constant is not zero, the shift count width differs, and
   * same physical inputs are not interchangeable with different arguments. */
  check_scheduler(AIR_SHL, AIR_U64, AIR_U64, 2, 0, 1, AIR_SHL, 0);
  check_scheduler(AIR_SHL, AIR_U32, AIR_U64, 2, 0, 0, AIR_SHL, 0);
  check_scheduler(AIR_OR, AIR_I32, AIR_I64, 0, 0, 0, AIR_OR, 0);
  check_scheduler(AIR_XOR, AIR_U64, AIR_U64, 0, 1, 0, AIR_XOR, 0);
  /* Narrow width admission is deliberately restricted to identities. */
  const AirType narrow_types[] = {AIR_I8, AIR_U8, AIR_I16, AIR_U16};
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(narrow_types); i++) {
    AirType ty = narrow_types[i];
    check_narrow_volatile(ty);
    check_narrow_native(ty, AIR_SUB, 0);
    check_narrow_native(ty, AIR_MUL, 1);
    check_narrow_native(ty, AIR_AND, 0);
    check_scheduler(AIR_SUB, ty, ty, 0, 2, 0, AIR_ARG, 1);
    check_scheduler(AIR_ADD, ty, ty, 2, 0, 0, AIR_ARG, 1);
    check_scheduler(AIR_ADD, ty, ty, 0, 0, 0, AIR_SHL, 1);
    check_scheduler(AIR_MUL, ty, ty, 0, 2, 1, AIR_ARG, 1);
    check_scheduler(AIR_AND, ty, ty, 0, 0, 0, AIR_ARG, 1);
    check_scheduler(AIR_XOR, ty, ty, 0, 0, 0, AIR_IMM, 1);
    check_scheduler(AIR_MUL, ty, ty, 0, 2, 2, AIR_MUL, 0);
    check_scheduler(AIR_OR, ty, ty, 0, 1, 0, AIR_OR, 0);
    check_scheduler(AIR_AND, ty, ty, 0, 2, type_mask(ty), AIR_AND, 0);
    check_scheduler(AIR_SHL, ty, ty, 0, 2, 0, AIR_SHL, 0);
    check_scheduler(AIR_ADD, AIR_U64, ty, 0, 2, 0, AIR_ADD, 0);
  }
  check_inverted_truth_shift(2,7,0,AIR_U64,1);
  check_inverted_truth_shift(7,3,0,AIR_BOOL,1);
  check_inverted_truth_shift(1,UINT64_C(1)<<62,0,AIR_U64,1);
  check_inverted_truth_shift(16,0x7fffffff,0,AIR_U64,0);
  check_inverted_truth_shift(9,0x7f,0,AIR_U64,1);
  check_inverted_truth_shift(12,0xfff,0,AIR_U64,1);
  check_inverted_truth_shift(40,0xff,0,AIR_U64,0);
  check_inverted_truth_shift(31,1,0,AIR_U64,1);
  check_inverted_truth_shift(4,0xffff,0,AIR_U64,1);
  check_inverted_truth_shift(2,7,1,AIR_U64,0);
  check_inverted_truth_shift(2,7,2,AIR_U64,0);
  check_inverted_truth_shift(0,7,0,AIR_U64,0);
  check_inverted_truth_shift(1,UINT64_C(1)<<63,0,AIR_U64,0);
  check_inverted_truth_volatile();
  return 0;
}
