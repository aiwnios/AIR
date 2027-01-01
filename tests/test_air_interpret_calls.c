#undef NDEBUG
#include "air/air.h"
#include "air/bytecode.h"
#include "air/interpret.h"
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const uint64_t SENTINEL = UINT64_C(0xdeadbeefcafebabe);

/* Independent C math oracle for the 3-function nested scalar fixture. */
static uint64_t oracle_leaf(uint64_t x, uint64_t y) {
  uint64_t absx = x >> 63 ? UINT64_C(0) - x : x;
  uint64_t slot0 = absx ^ (y * UINT64_C(3) + UINT64_C(7));
  return slot0 + (y >> 1);
}

static uint64_t oracle_mid(uint64_t a, uint64_t b, int invert) {
  uint64_t ua = a;
  uint64_t slot0 = ua * UINT64_C(5) - UINT64_C(3);
  uint64_t saved_ssa = ua + UINT64_C(11);
  uint64_t r1 = oracle_leaf(a, b);
  uint64_t neg_a = (uint64_t)0 - ua;
  uint64_t r2 = oracle_leaf(neg_a, b ^ r1);
  uint64_t pos = (r1 + r2) + slot0 + saved_ssa;
  uint64_t neg = (r1 - r2) - slot0 + saved_ssa;
  return invert ? neg : pos;
}

static uint64_t oracle_entry(uint64_t x, uint64_t y, int flag) {
  uint64_t ux = x;
  uint64_t slot0 = y ^ UINT64_C(0x55aa55aa55aa55aa);
  uint64_t pre = ux + UINT64_C(19);
  uint64_t m1 = oracle_mid(x, y, flag);
  uint64_t m2 = oracle_mid(m1, y + UINT64_C(1), flag ^ 1);
  return slot0 + pre + m1 + (m2 << 3);
}

/* Build the 3-function nested scalar fixture into an immutable verified bundle. */
static AirScalarBundle *create_three_fn_bundle(void) {
  /* fn 2: leaf(i64 x, u64 y) -> u64 (2 blocks, uses slot 0 of type u64) */
  AirVar leaf_vars[] = {{.type = AIR_U64}};
  AirValue leaf_v[] = {
    /* block 0 */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},                            /* 0: x */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},                            /* 1: y */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},                            /* 2: 0 */
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 2, .aux = AIR_CC_SLT}, /* 3: x < 0 */
    {.op = AIR_NEG, .type = AIR_U64, .a = 0},                              /* 4: -x */
    {.op = AIR_SELECT, .type = AIR_U64, .a = 3, .b = 4, .c = 0},           /* 5: absx */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 3},                            /* 6: 3 */
    {.op = AIR_MUL, .type = AIR_U64, .a = 1, .b = 6},                      /* 7: y * 3 */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 7},                            /* 8: 7 */
    {.op = AIR_ADD, .type = AIR_U64, .a = 7, .b = 8},                      /* 9: y * 3 + 7 */
    {.op = AIR_XOR, .type = AIR_U64, .a = 5, .b = 9},                      /* 10: slot val */
    {.op = AIR_VSET, .type = AIR_U64, .a = 10, .imm = 0},                  /* 11: slot0 = val */
    /* block 1 */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},                           /* 12: slot0 */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},                            /* 13: y */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},                            /* 14: 1 */
    {.op = AIR_SHR, .type = AIR_U64, .a = 13, .b = 14},                    /* 15: y >> 1 */
    {.op = AIR_ADD, .type = AIR_U64, .a = 12, .b = 15},                    /* 16: slot0 + (y >> 1) */
  };
  AirBlock leaf_b[] = {
    {.start = 0, .end = 12, .exit = AIR_NEXT},
    {.start = 12, .end = 17, .exit = AIR_RET, .result = 16},
  };
  AirFunction leaf_fn = {
    .v = leaf_v, .nv = AIR_ARRAY_COUNT(leaf_v),
    .block = leaf_b, .nb = AIR_ARRAY_COUNT(leaf_b),
    .vars = leaf_vars, .nvars = AIR_ARRAY_COUNT(leaf_vars),
    .argc = 2
  };
  AirType leaf_args[] = {AIR_I64, AIR_U64};

  /* fn 1: mid(i64 a, u64 b, bool invert) -> i64
   * Uses slot 0 (type i64, distinct from leaf's u64 slot 0), keeps local SSA
   * values live across two nested direct calls to leaf (fn 2). */
  AirVar mid_vars[] = {{.type = AIR_I64}};
  AirCallArg mid_cargs[] = {
    {.val = 0}, {.val = 1},   /* call 0: leaf(a, b) */
    {.val = 10}, {.val = 11}, /* call 1: leaf(-a, b ^ r1) */
  };
  AirCall mid_calls[] = {
    {.arg_start = 0, .nargs = 2, .is_short = 1, .short_data_idx = 2},
    {.arg_start = 2, .nargs = 2, .is_short = 1, .short_data_idx = 2},
  };
  AirValue mid_v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},                   /* 0: a */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},                   /* 1: b */
    {.op = AIR_ARG, .type = AIR_BOOL, .imm = 2},                  /* 2: invert */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 5},                   /* 3: 5 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 0, .b = 3},             /* 4: a * 5 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 3},                   /* 5: 3 */
    {.op = AIR_SUB, .type = AIR_I64, .a = 4, .b = 5},             /* 6: a * 5 - 3 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 6, .imm = 0},          /* 7: slot0 = a*5 - 3 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 11},                  /* 8: 11 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 8},             /* 9: saved_ssa = a + 11 */
    {.op = AIR_NEG, .type = AIR_I64, .a = 0},                     /* 10: -a */
    {.op = AIR_CALL, .type = AIR_U64, .aux = 0},                  /* 11: r1 = leaf(a, b) -- wait, fix cargs */
    {.op = AIR_XOR, .type = AIR_U64, .a = 1, .b = 11},            /* 12: b ^ r1 */
    {.op = AIR_CALL, .type = AIR_U64, .aux = 1},                  /* 13: r2 = leaf(-a, b ^ r1) */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0},                  /* 14: restored slot0 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 11, .b = 13},           /* 15: r1 + r2 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 15, .b = 14},           /* 16: (r1 + r2) + slot0 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 16, .b = 9},            /* 17: pos = + saved_ssa */
    {.op = AIR_SUB, .type = AIR_I64, .a = 11, .b = 13},           /* 18: r1 - r2 */
    {.op = AIR_SUB, .type = AIR_I64, .a = 18, .b = 14},           /* 19: (r1 - r2) - slot0 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 19, .b = 9},            /* 20: neg = + saved_ssa */
    {.op = AIR_SELECT, .type = AIR_I64, .a = 2, .b = 20, .c = 17},/* 21: invert ? neg : pos */
  };
  mid_cargs[3].val = 12; /* b ^ r1 is value 12 */
  AirBlock mid_b[] = {
    {.start = 0, .end = AIR_ARRAY_COUNT(mid_v), .exit = AIR_RET, .result = 21},
  };
  AirFunction mid_fn = {
    .v = mid_v, .nv = AIR_ARRAY_COUNT(mid_v),
    .block = mid_b, .nb = AIR_ARRAY_COUNT(mid_b),
    .vars = mid_vars, .nvars = AIR_ARRAY_COUNT(mid_vars),
    .calls = mid_calls, .ncalls = AIR_ARRAY_COUNT(mid_calls),
    .call_args = mid_cargs, .ncall_args = AIR_ARRAY_COUNT(mid_cargs),
    .argc = 3
  };
  AirType mid_args[] = {AIR_I64, AIR_U64, AIR_BOOL};

  /* fn 0: entry(i64 x, u64 y, bool flag) -> u64
   * Uses slot 0 (u64), keeps pre=x+19 live across two calls to mid (fn 1). */
  AirVar entry_vars[] = {{.type = AIR_U64}};
  AirCallArg entry_cargs[] = {
    {.val = 0}, {.val = 1}, {.val = 2},   /* call 0: mid(x, y, flag) */
    {.val = 8}, {.val = 10}, {.val = 12}, /* call 1: mid(m1, y + 1, !flag) */
  };
  AirCall entry_calls[] = {
    {.arg_start = 0, .nargs = 3, .is_short = 1, .short_data_idx = 1},
    {.arg_start = 3, .nargs = 3, .is_short = 1, .short_data_idx = 1},
  };
  AirValue entry_v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},                       /* 0: x */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},                       /* 1: y */
    {.op = AIR_ARG, .type = AIR_BOOL, .imm = 2},                      /* 2: flag */
    {.op = AIR_IMM, .type = AIR_U64, .imm = UINT64_C(0x55aa55aa55aa55aa)}, /* 3: mask */
    {.op = AIR_XOR, .type = AIR_U64, .a = 1, .b = 3},                 /* 4: y ^ mask */
    {.op = AIR_VSET, .type = AIR_U64, .a = 4, .imm = 0},              /* 5: slot0 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 19},                      /* 6: 19 */
    {.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = 6},                 /* 7: pre = x + 19 */
    {.op = AIR_CALL, .type = AIR_I64, .aux = 0},                      /* 8: m1 = mid(x, y, flag) */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},                       /* 9: 1 */
    {.op = AIR_ADD, .type = AIR_U64, .a = 1, .b = 9},                 /* 10: y + 1 */
    {.op = AIR_IMM, .type = AIR_BOOL, .imm = 1},                      /* 11: true */
    {.op = AIR_XOR, .type = AIR_BOOL, .a = 2, .b = 11},               /* 12: !flag */
    {.op = AIR_CALL, .type = AIR_I64, .aux = 1},                      /* 13: m2 = mid(m1, y+1, !flag) */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},                      /* 14: restored slot0 */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 3},                       /* 15: 3 */
    {.op = AIR_SHL, .type = AIR_U64, .a = 13, .b = 15},               /* 16: m2 << 3 */
    {.op = AIR_ADD, .type = AIR_U64, .a = 14, .b = 7},                /* 17: slot0 + pre */
    {.op = AIR_ADD, .type = AIR_U64, .a = 17, .b = 8},                /* 18: + m1 */
    {.op = AIR_ADD, .type = AIR_U64, .a = 18, .b = 16},               /* 19: + (m2 << 3) */
  };
  AirBlock entry_b[] = {
    {.start = 0, .end = AIR_ARRAY_COUNT(entry_v), .exit = AIR_RET, .result = 19},
  };
  AirFunction entry_fn = {
    .v = entry_v, .nv = AIR_ARRAY_COUNT(entry_v),
    .block = entry_b, .nb = AIR_ARRAY_COUNT(entry_b),
    .vars = entry_vars, .nvars = AIR_ARRAY_COUNT(entry_vars),
    .calls = entry_calls, .ncalls = AIR_ARRAY_COUNT(entry_calls),
    .call_args = entry_cargs, .ncall_args = AIR_ARRAY_COUNT(entry_cargs),
    .argc = 3
  };
  AirType entry_args[] = {AIR_I64, AIR_U64, AIR_BOOL};

  AirScalarBundleFn fns[] = {
    {.function = &entry_fn, .arg_types = entry_args, .ret_type = AIR_U64},
    {.function = &mid_fn,   .arg_types = mid_args,   .ret_type = AIR_I64},
    {.function = &leaf_fn,  .arg_types = leaf_args,  .ret_type = AIR_U64},
  };

  {
    /* Also verify published v1.0/v1.1 and single-function interpreter reject AIR_CALL. */
    AirBytecodeBuffer buf = {0};
    AirBytecodeError berr = {0};
    assert(air_interpret_scalar(&entry_fn, (uint64_t[]){1, 2, 0}, 3, 1000, &(uint64_t){0})
           == AIR_INTERPRET_UNSUPPORTED);
    assert(air_bytecode_encode(&entry_fn, &buf, &berr) == AIR_BYTECODE_UNSUPPORTED && !buf.bytes);
    assert(air_bytecode_encode_memory(&entry_fn, 64, &buf, &berr) == AIR_BYTECODE_UNSUPPORTED && !buf.bytes);
  }

  AirInterpretStatus err = AIR_INTERPRET_INVALID;
  AirScalarBundle *bundle = air_scalar_bundle_create(fns, AIR_ARRAY_COUNT(fns), &err);
  assert(bundle && err == AIR_INTERPRET_OK);

  /* Mutate caller stack storage aggressively to prove bundle IR immutability. */
  entry_v[0].op = AIR_RAW_ASM;
  entry_calls[0].short_data_idx = 999;
  mid_calls[0].is_short = 0;
  leaf_args[0] = AIR_F64;

  return bundle;
}

static AirScalarBundle *wire_roundtrip(AirScalarBundle *original) {
  AirBytecodeBuffer enc = {0}, reencoded = {0};
  AirBytecodeError error;
  assert(air_bytecode_bundle_encode(original, &enc, &error) == AIR_BYTECODE_OK);
  assert(!error.message);
  assert(!air_bytecode_decode(enc.bytes, enc.size, &error) && error.status == AIR_BYTECODE_VERSION);
  AirScalarBundle *decoded = air_bytecode_bundle_decode(enc.bytes, enc.size, &error);
  assert(decoded && !error.message);
  assert(air_bytecode_bundle_encode(decoded, &reencoded, &error) == AIR_BYTECODE_OK);
  assert(reencoded.size == enc.size && !memcmp(reencoded.bytes, enc.bytes, enc.size));
  air_bytecode_buffer_dispose(&reencoded);
  air_bytecode_buffer_dispose(&enc);
  air_scalar_bundle_free(original);
  return decoded;
}

static void test_three_fn_golden_and_limits(void) {
  AirScalarBundle *bundle = wire_roundtrip(create_three_fn_bundle());

  /* Sweep signed and unsigned edge values against the independent C oracle. */
  const int64_t xs[] = {0, 1, -1, 42, -999999, INT64_MIN, INT64_MAX};
  const uint64_t ys[] = {0, 1, 7, UINT64_C(0x123456789abcdef0), UINT64_MAX};
  for (size_t xi = 0; xi < AIR_ARRAY_COUNT(xs); ++xi) {
    for (size_t yi = 0; yi < AIR_ARRAY_COUNT(ys); ++yi) {
      for (int flag = 0; flag <= 1; ++flag) {
        uint64_t args[] = {(uint64_t)xs[xi], ys[yi], (uint64_t)flag};
        uint64_t out = SENTINEL, used = SENTINEL;
        assert(air_scalar_bundle_run(bundle, 0, args, 3, 500, 3, &out, &used) == AIR_INTERPRET_OK);
        assert(out == oracle_entry(xs[xi], ys[yi], flag));
        assert(used > 0 && used <= 500);
      }
    }
  }

  /* Verify calling mid (fn 1) and leaf (fn 2) directly as entry points too. */
  {
    uint64_t margs[] = {(uint64_t)-17, UINT64_C(99), 1};
    uint64_t out = SENTINEL, used = 0;
    assert(air_scalar_bundle_run(bundle, 1, margs, 3, 200, 2, &out, &used) == AIR_INTERPRET_OK);
    assert(out == (uint64_t)oracle_mid(-17, 99, 1));
    assert(air_scalar_bundle_run(bundle, 1, margs, 3, 200, 1, &out, &used) == AIR_INTERPRET_CALL_DEPTH);

    uint64_t largs[] = {(uint64_t)-17, UINT64_C(99)};
    assert(air_scalar_bundle_run(bundle, 2, largs, 2, 100, 1, &out, &used) == AIR_INTERPRET_OK);
    assert(out == oracle_leaf(-17, 99));
  }

  /* Exact program-wide fuel boundary & depth cap checks on entry (fn 0). */
  uint64_t args[] = {(uint64_t)-123, UINT64_C(456789), 1};
  uint64_t expected = oracle_entry(-123, 456789, 1);
  uint64_t out = SENTINEL, exact_fuel = 0;
  assert(air_scalar_bundle_run(bundle, 0, args, 3, 1000, 3, &out, &exact_fuel) == AIR_INTERPRET_OK);
  assert(out == expected);
  /* Exact fuel math:
   * entry: 20 vals + 1 exit = 21
   * 2 * mid: 2 * (22 vals + 1 exit) = 46
   * 4 * leaf: 4 * (17 vals + 2 exits) = 76
   * total = 21 + 46 + 76 = 143 */
  assert(exact_fuel == 143);

  out = SENTINEL;
  uint64_t used = SENTINEL;
  assert(air_scalar_bundle_run(bundle, 0, args, 3, exact_fuel, 3, &out, &used) == AIR_INTERPRET_OK);
  assert(out == expected && used == exact_fuel);

  out = SENTINEL; used = SENTINEL;
  assert(air_scalar_bundle_run(bundle, 0, args, 3, exact_fuel - 1, 3, &out, &used)
         == AIR_INTERPRET_FUEL_EXHAUSTED);
  assert(out == SENTINEL && used == SENTINEL);

  assert(air_scalar_bundle_run(bundle, 0, args, 3, 0, 3, &out, &used)
         == AIR_INTERPRET_FUEL_EXHAUSTED);
  assert(out == SENTINEL && used == SENTINEL);

  /* Depth caps: needs 3, so 2 and 1 must fail with CALL_DEPTH. */
  assert(air_scalar_bundle_run(bundle, 0, args, 3, 1000, 2, &out, &used)
         == AIR_INTERPRET_CALL_DEPTH);
  assert(out == SENTINEL && used == SENTINEL);
  assert(air_scalar_bundle_run(bundle, 0, args, 3, 1000, 1, &out, &used)
         == AIR_INTERPRET_CALL_DEPTH);
  assert(out == SENTINEL && used == SENTINEL);

  /* Invalid depth caps, entry ID, arity, and non-canonical bool arg. */
  assert(air_scalar_bundle_run(bundle, 0, args, 3, 1000, 0, &out, &used) == AIR_INTERPRET_INVALID);
  assert(air_scalar_bundle_run(bundle, 0, args, 3, 1000, AIR_SCALAR_BUNDLE_MAX_DEPTH + 1, &out, &used)
         == AIR_INTERPRET_INVALID);
  assert(air_scalar_bundle_run(bundle, 3, args, 3, 1000, 3, &out, &used) == AIR_INTERPRET_INVALID);
  assert(air_scalar_bundle_run(bundle, 0, args, 2, 1000, 3, &out, &used) == AIR_INTERPRET_INVALID);
  assert(air_scalar_bundle_run(bundle, 0, args, 3, 1000, 3, &out, &out) == AIR_INTERPRET_INVALID);
  assert(out == SENTINEL);
  uint64_t bad_bool[] = {0, 0, 2};
  assert(air_scalar_bundle_run(bundle, 0, bad_bool, 3, 1000, 3, &out, &used) == AIR_INTERPRET_INVALID);

  air_scalar_bundle_free(bundle);
}

static uint64_t oracle_fact(uint64_t n) {
  uint64_t r = 1;
  for (uint64_t i = 2; i <= n; ++i) r *= i;
  return r;
}

static void test_bounded_recursion_and_depth(void) {
  /* fn 0: fact(u64 n) -> u64
   *   b0: if (n <= 1) goto b2; else next b1
   *   b1: r = fact(n - 1); return n * r;
   *   b2: return 1;
   */
  AirCallArg cargs[] = {{.val = 5}};
  AirCall calls[] = {{.arg_start = 0, .nargs = 1, .is_short = 1, .short_data_idx = 0}};
  AirValue v[] = {
    /* block 0 */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},                            /* 0: n */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},                            /* 1: 1 */
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 1, .aux = AIR_CC_ULE}, /* 2: n <= 1 */
    /* block 1 */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},                            /* 3: n */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},                            /* 4: 1 */
    {.op = AIR_SUB, .type = AIR_U64, .a = 3, .b = 4},                      /* 5: n - 1 */
    {.op = AIR_CALL, .type = AIR_U64, .aux = 0},                           /* 6: fact(n - 1) */
    {.op = AIR_MUL, .type = AIR_U64, .a = 3, .b = 6},                      /* 7: n * r */
    /* block 2 */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},                            /* 8: 1 */
  };
  AirBlock b[] = {
    {.start = 0, .end = 3, .exit = AIR_JNZ, .result = 2, .target = 2},
    {.start = 3, .end = 8, .exit = AIR_RET, .result = 7},
    {.start = 8, .end = 9, .exit = AIR_RET, .result = 8},
  };
  AirFunction fn = {
    .v = v, .nv = AIR_ARRAY_COUNT(v),
    .block = b, .nb = AIR_ARRAY_COUNT(b),
    .calls = calls, .ncalls = 1,
    .call_args = cargs, .ncall_args = 1,
    .argc = 1
  };
  AirType arg_types[] = {AIR_U64};
  AirScalarBundleFn fns[] = {{.function = &fn, .arg_types = arg_types, .ret_type = AIR_U64}};

  AirInterpretStatus err = AIR_INTERPRET_INVALID;
  AirScalarBundle *bundle = air_scalar_bundle_create(fns, 1, &err);
  assert(bundle && err == AIR_INTERPRET_OK);
  bundle = wire_roundtrip(bundle);

  for (uint64_t n = 0; n <= 20; ++n) {
    uint64_t out = SENTINEL, used = 0;
    unsigned needed_depth = n <= 1 ? 1u : (unsigned)n;
    assert(air_scalar_bundle_run(bundle, 0, &n, 1, 10000, needed_depth, &out, &used)
           == AIR_INTERPRET_OK);
    assert(out == oracle_fact(n));
    if (needed_depth > 1) {
      out = SENTINEL;
      assert(air_scalar_bundle_run(bundle, 0, &n, 1, 10000, needed_depth - 1, &out, NULL)
             == AIR_INTERPRET_CALL_DEPTH);
      assert(out == SENTINEL);
    }
  }

  /* Unbounded recursion attempt (n = 100 > AIR_SCALAR_BUNDLE_MAX_DEPTH = 64)
   * is cleanly stopped by the depth cap with no C stack recursion or leak. */
  uint64_t big = 100, out = SENTINEL;
  assert(air_scalar_bundle_run(bundle, 0, &big, 1, 100000, AIR_SCALAR_BUNDLE_MAX_DEPTH, &out, NULL)
         == AIR_INTERPRET_CALL_DEPTH);
  assert(out == SENTINEL);

  /* Fuel exhaustion mid-recursion also cleans up all frames cleanly. */
  assert(air_scalar_bundle_run(bundle, 0, &big, 1, 25, AIR_SCALAR_BUNDLE_MAX_DEPTH, &out, NULL)
         == AIR_INTERPRET_FUEL_EXHAUSTED);
  assert(out == SENTINEL);

  air_scalar_bundle_free(bundle);
}

static void test_callee_isolation_and_trap(void) {
  /* Caller initializes slot 0, then calls callee which reads its own slot 0
   * without writing it -> must report UNINITIALIZED (no cross-frame leakage). */
  AirVar vars[] = {{.type = AIR_U64}};
  AirValue callee_v[] = {{.op = AIR_VGET, .type = AIR_U64, .imm = 0}};
  AirBlock callee_b[] = {{.start = 0, .end = 1, .exit = AIR_RET, .result = 0}};
  AirFunction callee_fn = {
    .v = callee_v, .nv = 1, .block = callee_b, .nb = 1, .vars = vars, .nvars = 1
  };

  AirCall calls[] = {{.arg_start = 0, .nargs = 0, .is_short = 1, .short_data_idx = 1}};
  AirValue caller_v[] = {
    {.op = AIR_IMM, .type = AIR_U64, .imm = 42},
    {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
    {.op = AIR_CALL, .type = AIR_U64, .aux = 0},
  };
  AirBlock caller_b[] = {{.start = 0, .end = 3, .exit = AIR_RET, .result = 2}};
  AirFunction caller_fn = {
    .v = caller_v, .nv = 3, .block = caller_b, .nb = 1,
    .vars = vars, .nvars = 1, .calls = calls, .ncalls = 1
  };

  AirScalarBundleFn fns[] = {
    {.function = &caller_fn, .ret_type = AIR_U64},
    {.function = &callee_fn, .ret_type = AIR_U64},
  };
  AirScalarBundle *b = air_scalar_bundle_create(fns, 2, NULL);
  assert(b);
  uint64_t out = SENTINEL;
  assert(air_scalar_bundle_run(b, 0, NULL, 0, 50, 2, &out, NULL) == AIR_INTERPRET_UNINITIALIZED);
  assert(out == SENTINEL);
  air_scalar_bundle_free(b);

  /* Callee TRAP propagates cleanly and leaves *result untouched. */
  AirBlock trap_b[] = {{.start = 0, .end = 0, .exit = AIR_TRAP}};
  AirFunction trap_fn = {.block = trap_b, .nb = 1};
  fns[1].function = &trap_fn;
  b = air_scalar_bundle_create(fns, 2, NULL);
  assert(b);
  assert(air_scalar_bundle_run(b, 0, NULL, 0, 50, 2, &out, NULL) == AIR_INTERPRET_TRAP);
  assert(out == SENTINEL);
  air_scalar_bundle_free(b);
}

static void test_negative_validation(void) {
  /* Baseline valid 2-function bundle: fn0(i64) -> u64 calls fn1(i64) -> u64. */
  AirValue fn1_v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_COPY, .type = AIR_U64, .a = 0},
  };
  AirBlock fn1_b[] = {{.start = 0, .end = 2, .exit = AIR_RET, .result = 1}};
  AirFunction fn1 = {.v = fn1_v, .nv = 2, .block = fn1_b, .nb = 1, .argc = 1};
  AirType fn1_args[] = {AIR_I64};

  AirCallArg cargs[] = {{.val = 0}};
  AirCall calls[] = {{.arg_start = 0, .nargs = 1, .is_short = 1, .short_data_idx = 1}};
  AirValue fn0_v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_CALL, .type = AIR_U64, .aux = 0},
  };
  AirBlock fn0_b[] = {{.start = 0, .end = 2, .exit = AIR_RET, .result = 1}};
  AirFunction fn0 = {
    .v = fn0_v, .nv = 2, .block = fn0_b, .nb = 1,
    .calls = calls, .ncalls = 1, .call_args = cargs, .ncall_args = 1, .argc = 1
  };
  AirType fn0_args[] = {AIR_I64};

  AirScalarBundleFn fns[] = {
    {.function = &fn0, .arg_types = fn0_args, .ret_type = AIR_U64},
    {.function = &fn1, .arg_types = fn1_args, .ret_type = AIR_U64},
  };
  AirInterpretStatus err = AIR_INTERPRET_OK;

  /* Sanity: baseline is valid. */
  AirScalarBundle *ok = air_scalar_bundle_create(fns, 2, &err);
  assert(ok && err == AIR_INTERPRET_OK);
  air_scalar_bundle_free(ok);

  /* Empty / oversized bundle counts. */
  assert(!air_scalar_bundle_create(NULL, 1, &err) && err == AIR_INTERPRET_INVALID);
  assert(!air_scalar_bundle_create(fns, 0, &err) && err == AIR_INTERPRET_INVALID);
  assert(!air_scalar_bundle_create(fns, AIR_SCALAR_BUNDLE_MAX_FUNCS + 1, &err)
         && err == AIR_INTERPRET_INVALID);

  /* Bad function IDs: negative and out-of-range. */
  calls[0].short_data_idx = -1;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_INVALID);
  calls[0].short_data_idx = 2;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_INVALID);
  calls[0].short_data_idx = 1;

  /* Bad call arity (too few and too many). */
  calls[0].nargs = 0;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_INVALID);
  calls[0].nargs = 2;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_INVALID);
  calls[0].nargs = 1;

  /* Typed argument mismatch (caller passes U64, callee expects I64). */
  fn0_args[0] = AIR_U64;
  fn0_v[0].type = AIR_U64;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_INVALID);
  fn0_args[0] = AIR_I64;
  fn0_v[0].type = AIR_I64;

  /* Call return type mismatch (AIR_CALL is I64, callee returns U64). */
  fn0_v[1].type = AIR_I64;
  fns[0].ret_type = AIR_I64;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_INVALID);
  fn0_v[1].type = AIR_U64;
  fns[0].ret_type = AIR_U64;

  /* Callee AIR_RET type mismatch with declared ret_type. */
  fns[1].ret_type = AIR_I64;
  fn0_v[1].type = AIR_I64;
  fns[0].ret_type = AIR_I64;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_INVALID);
  fns[1].ret_type = AIR_U64;
  fn0_v[1].type = AIR_U64;
  fns[0].ret_type = AIR_U64;

  /* Indirect call (is_short = 0) rejected as UNSUPPORTED. */
  calls[0].is_short = 0;
  fn0_v[1].a = 0;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_UNSUPPORTED);
  calls[0].is_short = 2;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_UNSUPPORTED);
  calls[0].is_short = 1;
  fn0_v[1].a = 0;

  /* Stray immediate on AIR_CALL rejected as INVALID. */
  fn0_v[1].imm = 1;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_INVALID);
  fn0_v[1].imm = 0;

  /* Host/ABI flags on AirCall rejected as UNSUPPORTED. */
  calls[0].is_vararg = 1;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_UNSUPPORTED);
  calls[0].is_vararg = 0;
  calls[0].x64_ms_abi = 1;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_UNSUPPORTED);
  calls[0].x64_ms_abi = 0;
  calls[0].is_self_tail = 1;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_UNSUPPORTED);
  calls[0].is_self_tail = 0;

  /* FP/stack call arg flags rejected as UNSUPPORTED. */
  cargs[0].is_f64 = 1;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_UNSUPPORTED);
  cargs[0].is_f64 = 0;
  cargs[0].on_stack = (AirStackArg){.size = 8, .align = 8};
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_UNSUPPORTED);
  cargs[0].on_stack = (AirStackArg){0};

  /* Non-scalar signature type (AIR_F64) rejected as UNSUPPORTED. */
  fn1_args[0] = AIR_F64;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_UNSUPPORTED);
  fn1_args[0] = AIR_I64;

  /* Unreachable block with bad call ID is rejected before execution. */
  AirCall bad_calls[] = {
    {.arg_start = 0, .nargs = 1, .is_short = 1, .short_data_idx = 1},
    {.arg_start = 0, .nargs = 1, .is_short = 1, .short_data_idx = 77},
  };
  AirValue dead_v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_CALL, .type = AIR_U64, .aux = 0},
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_CALL, .type = AIR_U64, .aux = 1},
  };
  AirBlock dead_b[] = {
    {.start = 0, .end = 2, .exit = AIR_RET, .result = 1},
    {.start = 2, .end = 4, .exit = AIR_RET, .result = 3},
  };
  AirFunction dead_fn = {
    .v = dead_v, .nv = 4, .block = dead_b, .nb = 2,
    .calls = bad_calls, .ncalls = 2, .call_args = cargs, .ncall_args = 1, .argc = 1
  };
  fns[0].function = &dead_fn;
  assert(!air_scalar_bundle_create(fns, 2, &err) && err == AIR_INTERPRET_INVALID);
}

static void test_scalar_parity(void) {
  /* No calls: exercise scalar semantics through both dispatchers.
   * In particular, masked shifts, arithmetic sign fill, extension,
   * slot persistence and bool-produced selects must match legacy. */
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_I64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_SAR,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_SEXT,.type=AIR_U64,.a=2,.aux=2},
    {.op=AIR_VSET,.type=AIR_U64,.a=3,.imm=0},
    {.op=AIR_VGET,.type=AIR_U64,.imm=0},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_ZEXT,.type=AIR_U64,.a=6,.aux=4},
    {.op=AIR_ICMP,.type=AIR_BOOL,.a=5,.b=7,.aux=AIR_CC_UGT},
    {.op=AIR_SELECT,.type=AIR_U64,.a=8,.b=5,.c=7},
  };
  AirVar slots[] = {{.type=AIR_U64}};
  AirBlock b[] = {
    {.end=5,.exit=AIR_NEXT},
    {.start=5,.end=10,.result=9,.exit=AIR_RET},
  };
  AirFunction f = {AIR_LITERAL(v,b),.argc=2,.vars=slots,.nvars=1};
  const AirType args[] = {AIR_I64,AIR_U64};
  AirScalarBundleFn d = {.function=&f,.arg_types=args,.ret_type=AIR_U64};
  AirScalarBundle *p = air_scalar_bundle_create(&d,1,NULL);
  assert(p);
  static const uint64_t cases[] = {0, 1, 31, 63, 64, 65, 127,
    UINT64_C(1)<<63, (UINT64_C(1)<<63)-1, UINT64_MAX};
  for (size_t i = 0; i < AIR_ARRAY_COUNT(cases); ++i) {
    for (size_t j = 0; j < AIR_ARRAY_COUNT(cases); ++j) {
      const uint64_t words[] = {cases[i],cases[j]};
      uint64_t legacy = SENTINEL, bundle = SENTINEL, used = SENTINEL;
      assert(air_interpret_scalar(&f,words,2,12,&legacy) == AIR_INTERPRET_OK);
      assert(air_scalar_bundle_run(p,0,words,2,12,1,&bundle,&used) == AIR_INTERPRET_OK);
      assert(legacy == bundle && used == 12);
      legacy = bundle = used = SENTINEL;
      assert(air_interpret_scalar(&f,words,2,11,&legacy) == AIR_INTERPRET_FUEL_EXHAUSTED);
      assert(air_scalar_bundle_run(p,0,words,2,11,1,&bundle,&used) == AIR_INTERPRET_FUEL_EXHAUSTED);
      assert(legacy == SENTINEL && bundle == SENTINEL && used == SENTINEL);
    }
  }
  air_scalar_bundle_free(p);
}

static void test_storage_budget(void) {
  /* References are counted per included function even when source arrays
   * alias, since the owned bundle stores separate copies. */
  enum { SLOTS = AIR_SCALAR_BUNDLE_MAX_RECORDS / 2 - 1 };
  AirVar *vars = calloc(SLOTS, sizeof *vars);
  assert(vars);
  AirBlock b = {.exit=AIR_TRAP};
  AirFunction f = {.block=&b, .nb=1, .vars=vars, .nvars=SLOTS};
  AirScalarBundleFn d = {.function=&f, .ret_type=AIR_U64};
  AirScalarBundleFn fns[] = {d, d, d};
  AirInterpretStatus err = AIR_INTERPRET_INVALID;
  AirScalarBundle *bundle = air_scalar_bundle_create(fns, 2, &err);
  assert(bundle && err == AIR_INTERPRET_OK);
  air_scalar_bundle_free(bundle);
  assert(!air_scalar_bundle_create(fns, 3, &err) && err == AIR_INTERPRET_INVALID);
  free(vars);
}

static void test_wire_envelope(void) {
  /* Standalone byte-level fixture: a call to function 1, returning its
   * little-endian 64-bit literal. Not emitted by the encoder under test. */
  static const uint8_t golden[] = {
    'A','I','R','B','C',13,10,26, 1,0,2,0,3,0,0,0, 2,0,0,0,
    0,2,0,0, 1,0,0,0, 1,0,0,0, 0,0,0,0, 1,0,0,0, 0,0,0,0,
    1,0,0,0, 2, 0,0,0,0, 0,0,0,0,
    23,0,2, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,0,0,0,0,
    1,0, 0,0, 0,0,0,0,
    0,2,0,0, 1,0,0,0, 1,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    1,0,0,0, 2, 0,0,0,0, 0,0,0,0,
    3,0,2, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 8,7,6,5,4,3,2,1
  };
  AirBytecodeError e;
  AirScalarBundle *p = air_bytecode_bundle_decode(golden, sizeof golden, &e);
  assert(p && !e.message);
  uint64_t out, used;
  assert(air_scalar_bundle_run(p, 0, NULL, 0, 4, 2, &out, &used) == AIR_INTERPRET_OK);
  assert(out == UINT64_C(0x0102030405060708) && used == 4);
  AirBytecodeBuffer enc = {0};
  assert(air_bytecode_bundle_encode(p, &enc, &e) == AIR_BYTECODE_OK);
  assert(enc.size == sizeof golden && !memcmp(enc.bytes, golden, sizeof golden));
  assert(air_bytecode_bundle_encode(p, &enc, &e) == AIR_BYTECODE_INVALID);
  air_bytecode_buffer_dispose(&enc);
  air_scalar_bundle_free(p);

  for (size_t j = 0; j < sizeof golden; ++j)
    assert(!air_bytecode_bundle_decode(golden,j,&e) && e.status == AIR_BYTECODE_INVALID);
  static const struct { unsigned off; uint8_t val; AirBytecodeStatus status; } rejections[] = {
    {10,0,AIR_BYTECODE_VERSION},        /* 1.0 wire */
    {12,2,AIR_BYTECODE_UNSUPPORTED},    /* memory profile */
    {14,1,AIR_BYTECODE_INVALID},        /* unused udiv feature */
    {14,2,AIR_BYTECODE_INVALID},        /* unused sdiv feature */
    {14,4,AIR_BYTECODE_UNSUPPORTED},    /* unknown required feature */
    {16,65,AIR_BYTECODE_LIMIT},         /* too many functions */
    {18,1,AIR_BYTECODE_INVALID},        /* reserved module field */
    {22,1,AIR_BYTECODE_INVALID},        /* reserved function field */
    {27,1,AIR_BYTECODE_LIMIT},          /* oversized aggregate count */
    {57,24,AIR_BYTECODE_INVALID},       /* unknown bundle opcode */
    {60,1,AIR_BYTECODE_INVALID},        /* unused direct-call operand */
    {72,1,AIR_BYTECODE_INVALID},        /* nonexistent call record */
    {84,2,AIR_BYTECODE_INVALID},        /* nonexistent target */
    {86,1,AIR_BYTECODE_INVALID},        /* invalid argument slice */
    {93,1,AIR_BYTECODE_INVALID},        /* callee declared type differs from result */
  };
  uint8_t bytes[sizeof golden + 1] = {0};
  memcpy(bytes,golden,sizeof golden);
  assert(!air_bytecode_bundle_decode(bytes,sizeof bytes,&e) && e.status == AIR_BYTECODE_INVALID);
  for (size_t j = 0; j < AIR_ARRAY_COUNT(rejections); ++j) {
    memcpy(bytes,golden,sizeof golden);
    bytes[rejections[j].off] = rejections[j].val;
    assert(!air_bytecode_bundle_decode(bytes,sizeof golden,&e));
    assert(e.status == rejections[j].status && e.message);
  }
  memcpy(bytes,golden,sizeof golden);
  bytes[60]=1; /* unused direct-call operand */
  bytes[72]=1; /* invalid call record takes precedence */
  assert(!air_bytecode_bundle_decode(bytes,sizeof golden,&e));
  assert(e.status == AIR_BYTECODE_INVALID && e.offset == 72);
  for (size_t j = 0; j < sizeof golden; ++j) {
    for (unsigned bit = 0; bit < 8; ++bit) {
      memcpy(bytes,golden,sizeof golden);
      bytes[j] ^= (uint8_t)(1u << bit);
      p = air_bytecode_bundle_decode(bytes,sizeof golden,&e);
      if (p) {
        assert(air_bytecode_bundle_encode(p,&enc,NULL) == AIR_BYTECODE_OK);
        assert(enc.size == sizeof golden && !memcmp(enc.bytes,bytes,sizeof golden));
        air_bytecode_buffer_dispose(&enc);
        air_scalar_bundle_free(p);
      } else assert(e.status != AIR_BYTECODE_OK && e.message);
    }
  }
}

static void test_bundle_division(int signed_ops) {
  AirCallArg cargs[] = {{.val=0}, {.val=1}};
  AirCall calls[] = {{.arg_start=0, .nargs=2, .is_short=1, .short_data_idx=1}};
  AirValue entry_v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_CALL, .type=AIR_U64, .aux=0},
  };
  AirBlock entry_b[] = {{.start=0, .end=3, .exit=AIR_RET, .result=2}};
  AirFunction entry_fn = {
    .v=entry_v, .nv=3, .block=entry_b, .nb=1,
    .calls=calls, .ncalls=1, .call_args=cargs, .ncall_args=2, .argc=2
  };
  AirValue callee_v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_UDIV, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_UMOD, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_XOR, .type=AIR_U64, .a=2, .b=3},
  };
  AirBlock callee_b[] = {{.start=0, .end=5, .exit=AIR_RET, .result=4}};
  AirFunction callee_fn = {.v=callee_v, .nv=5, .block=callee_b, .nb=1, .argc=2};
  AirType t = signed_ops ? AIR_I64 : AIR_U64;
  unsigned feature = signed_ops ? AIR_BYTECODE_FEATURE_SDIV : AIR_BYTECODE_FEATURE_UDIV;
  AirType arg_types[] = {t, t};
  if (signed_ops) {
    callee_v[2].op = AIR_SDIV;
    callee_v[3].op = AIR_SMOD;
    for (unsigned i = 0; i < entry_fn.nv; ++i) entry_v[i].type = t;
    for (unsigned i = 0; i < callee_fn.nv; ++i) callee_v[i].type = t;
  }
  AirScalarBundleFn fns[] = {
    {.function=&entry_fn, .arg_types=arg_types, .ret_type=t},
    {.function=&callee_fn, .arg_types=arg_types, .ret_type=t},
  };
  AirInterpretStatus ist = AIR_INTERPRET_OK;
  AirScalarBundle *b = air_scalar_bundle_create(fns, 2, &ist);
  assert(b && ist == AIR_INTERPRET_OK);

  AirBytecodeBuffer enc = {0};
  AirBytecodeError e = {0};
  assert(air_bytecode_bundle_encode(b, &enc, &e) == AIR_BYTECODE_OK);
  assert(enc.bytes[14] == feature && enc.bytes[15] == 0);
  air_scalar_bundle_free(b);

  /* Missing feature bit must reject. */
  enc.bytes[14] = 0;
  assert(!air_bytecode_bundle_decode(enc.bytes, enc.size, &e) &&
         e.status == AIR_BYTECODE_INVALID);
  enc.bytes[14] = (uint8_t)feature;

  b = air_bytecode_bundle_decode(enc.bytes, enc.size, &e);
  assert(b && !e.message);
  AirBytecodeBuffer reenc = {0};
  assert(air_bytecode_bundle_encode(b, &reenc, &e) == AIR_BYTECODE_OK);
  assert(enc.size == reenc.size && !memcmp(enc.bytes, reenc.bytes, enc.size));
  air_bytecode_buffer_dispose(&enc);
  air_bytecode_buffer_dispose(&reenc);

  uint64_t args[] = {signed_ops ? (uint64_t)-17 : UINT64_MAX, 5};
  uint64_t out = SENTINEL, used = SENTINEL;
  assert(air_scalar_bundle_run(b, 0, args, 2, 20, 2, &out, &used) == AIR_INTERPRET_OK);
  assert(out == (signed_ops ? ((uint64_t)-3 ^ (uint64_t)-2)
                            : ((UINT64_MAX / 5u) ^ (UINT64_MAX % 5u))));
  assert(used == 10);

  out = SENTINEL; used = SENTINEL;
  args[1] = 0;
  assert(air_scalar_bundle_run(b, 0, args, 2, 20, 2, &out, &used) == AIR_INTERPRET_DIV_BY_ZERO);
  assert(out == SENTINEL && used == SENTINEL);
  air_scalar_bundle_free(b);
}

int main(void) {
  test_three_fn_golden_and_limits();
  test_bounded_recursion_and_depth();
  test_callee_isolation_and_trap();
  test_negative_validation();
  test_scalar_parity();
  test_storage_budget();
  test_wire_envelope();
  test_bundle_division(0);
  test_bundle_division(1);
  return 0;
}
