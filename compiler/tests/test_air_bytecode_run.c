#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#undef NDEBUG
#include "air/air.h"
#include "air/bytecode.h"
#include "../src/bytecode_private.h"
#include "air/text.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>

#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__) && \
    !defined(AIR_BYTECODE_DISABLE_NATIVE)
#include <sys/mman.h>
#endif

static AirBytecodeRunPath expected_host_path(void) {
#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__) && \
    !defined(AIR_BYTECODE_DISABLE_NATIVE)
  /* Probe policy independently so an unexpected JIT fallback still fails
   * on machines which permit the same RW-to-RX transition. */
  void *page = mmap(NULL, 64, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (page != MAP_FAILED) {
    int ok = mprotect(page, 64, PROT_READ | PROT_EXEC) == 0;
    assert(munmap(page, 64) == 0);
    if (ok) return AIR_BYTECODE_PATH_NATIVE;
  }
#endif
  return AIR_BYTECODE_PATH_INTERPRETER;
}

static AirBytecodeProgram *roundtrip(const AirFunction *f) {
  AirBytecodeBuffer b = {0};
  assert(air_bytecode_encode(f, &b, NULL) == AIR_BYTECODE_OK);
  AirBytecodeProgram *p = air_bytecode_decode(b.bytes, b.size, NULL);
  air_bytecode_buffer_dispose(&b);
  assert(p);
  return p;
}

static void check(const AirBytecodeProgram *p, const uint64_t *a, size_t n,
                  uint64_t fuel, AirBytecodeRunPath expected_path,
                  AirInterpretStatus expected_status, uint64_t expected_result) {
  const uint64_t sentinel = UINT64_C(0xbabebaadc001face);
  uint64_t ref = sentinel, got = sentinel;
  AirBytecodeRunPath path = AIR_BYTECODE_PATH_NONE;
  assert(air_bytecode_run(p, a, n, fuel, AIR_BYTECODE_INTERPRET_ONLY, &ref, &path)
         == expected_status && path == AIR_BYTECODE_PATH_INTERPRETER);
  assert(air_bytecode_run(p, a, n, fuel, AIR_BYTECODE_ALLOW_HOST_JIT, &got, &path)
         == expected_status && path == expected_path);
  assert(ref == got && got == (expected_status == AIR_INTERPRET_OK ? expected_result : sentinel));
  /* The prevalidated internal entry must match the public interpreter path
   * exactly for every program that decoded successfully. */
  uint64_t fast = sentinel;
  path = AIR_BYTECODE_PATH_NONE;
  assert(air_bytecode_run_validated(p, a, n, fuel, AIR_BYTECODE_INTERPRET_ONLY, &fast, &path)
         == expected_status && path == AIR_BYTECODE_PATH_INTERPRETER);
  assert(fast == ref);
}

static void diamond(AirBytecodeRunPath expected) {
  /* Entry branches on a signed 64-bit condition. False takes a cheaper
   * path, both paths reuse parameter #1 across the control-flow edge. */
  AirValue val[] = {
    {.op=AIR_ARG, .type=AIR_I64},
    {.op=AIR_IMM, .type=AIR_I64},
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=0, .b=1, .aux=AIR_CC_SLT},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=2},
    {.op=AIR_MUL, .type=AIR_U64, .a=4, .b=5},
  };
  AirBlock blk[] = {
    {.end=3, .exit=AIR_JNZ, .result=2, .target=2},
    {.start=3, .end=4, .exit=AIR_RET, .result=3},
    {.start=4, .end=7, .exit=AIR_RET, .result=6},
  };
  AirFunction f = {AIR_LITERAL(val, blk), .argc=2};
  AirBytecodeProgram *p = roundtrip(&f);
  for (int i = -64; i < 64; ++i) {
    uint64_t args[] = {(uint64_t)i, UINT64_MAX - (uint64_t)i};
    check(p, args, 2, 8, expected, AIR_INTERPRET_OK,
          i < 0 ? args[1] * 2u : args[1]);
  }
  uint64_t args[] = {0, 17};
  check(p, args, 2, 6, AIR_BYTECODE_PATH_INTERPRETER, AIR_INTERPRET_OK, 17);
  check(p, args, 2, 5, AIR_BYTECODE_PATH_INTERPRETER, AIR_INTERPRET_FUEL_EXHAUSTED, 0);
  args[0] = UINT64_MAX;
  check(p, args, 2, 7, AIR_BYTECODE_PATH_INTERPRETER, AIR_INTERPRET_FUEL_EXHAUSTED, 0);
  check(p, args, 2, 0, AIR_BYTECODE_PATH_INTERPRETER, AIR_INTERPRET_FUEL_EXHAUSTED, 0);
  AirBytecodeRunPath path = AIR_BYTECODE_PATH_NATIVE;
  uint64_t result = 123;
  assert(air_bytecode_run(p, args, 1, 50, AIR_BYTECODE_ALLOW_HOST_JIT, &result, &path)
         == AIR_INTERPRET_INVALID && path == AIR_BYTECODE_PATH_NONE && result == 123);
  assert(air_bytecode_run(p, args, 2, 50, (AirBytecodeRunMode)2, &result, &path)
         == AIR_INTERPRET_INVALID && path == AIR_BYTECODE_PATH_NONE && result == 123);
  /* Hostile in-process mutation is outside the public contract. Deliberately
   * exercise defense in depth: no cached validation admits a new raw op. */
  AirValue *first = air_bytecode_function(p)->v;
  AirOp save = first->op;
  first->op = AIR_RAW_ASM;
  path = AIR_BYTECODE_PATH_NATIVE;
  assert(air_bytecode_run(p, args, 2, 50, AIR_BYTECODE_ALLOW_HOST_JIT, &result, &path)
         == AIR_INTERPRET_UNSUPPORTED && path != AIR_BYTECODE_PATH_NATIVE && result == 123);
  first->op = save;
  air_bytecode_program_free(p);
}

static void arities(AirBytecodeRunPath expected_path) {
  /* Exercise every route, especially RCX/R8/R9. The seven-argument program
   * is valid bytecode and must keep interpreter semantics without native. */
  const uint64_t args[] = {3, 5, 7, 11, 13, UINT64_MAX, 19};
  for (unsigned n = 0; n <= 7; ++n) {
    AirValue v[15] = {{.op=AIR_IMM, .type=AIR_U64, .imm=91}};
    uint64_t expected = 91;
    for (unsigned i = 0; i < n; ++i) {
      v[i * 2 + 1] = (AirValue){.op=AIR_ARG, .type=AIR_U64, .imm=i};
      v[i * 2 + 2] = (AirValue){.op=AIR_ADD, .type=AIR_U64, .a=i * 2, .b=i * 2 + 1};
      expected += args[i];
    }
    AirBlock block = {.end=n * 2 + 1, .result=n * 2, .exit=AIR_RET};
    AirFunction f = {.v=v, .nv=n * 2 + 1, .block=&block, .nb=1, .argc=n};
    AirBytecodeProgram *p = roundtrip(&f);
    check(p, n ? args : NULL, n, n * 2 + 2, n < 7 ? expected_path : AIR_BYTECODE_PATH_INTERPRETER,
          AIR_INTERPRET_OK, expected);
    air_bytecode_program_free(p);
  }
}

static void fallbacks(void) {
  static const char loop[] =
    "fn sum i64 i64 %n\n"
    ".reg .s64 %sum;\n"
    ".reg .pred %more;\n"
    "mov.s64 %sum, 0;\n"
    "loop:\n"
    "setp.lt.s64 %more, 0, %n;\n"
    "@!%more bra done;\n"
    "add.s64 %sum, %sum, %n;\n"
    "sub.s64 %n, %n, 1;\n"
    "bra loop;\n"
    "done:\n"
    "ret %sum;\n";
  AirTextProgram *src = air_text_parse(loop, sizeof loop - 1, NULL);
  assert(src);
  AirBytecodeProgram *p = roundtrip(air_text_function(src));
  air_text_free(src);
  uint64_t arg = 10;
  check(p, &arg, 1, 300, AIR_BYTECODE_PATH_INTERPRETER, AIR_INTERPRET_OK, 55);
  check(p, &arg, 1, 10, AIR_BYTECODE_PATH_INTERPRETER, AIR_INTERPRET_FUEL_EXHAUSTED, 0);
  air_bytecode_program_free(p);

  AirBlock b = {.exit=AIR_JMP};
  AirFunction f = {.block=&b, .nb=1};
  p = roundtrip(&f);
  check(p, NULL, 0, 9, AIR_BYTECODE_PATH_INTERPRETER, AIR_INTERPRET_FUEL_EXHAUSTED, 0);
  air_bytecode_program_free(p); /* no slots: fallback was solely a non-forward edge */

  b.exit = AIR_TRAP;
  p = roundtrip(&f);
  check(p, NULL, 0, 1, AIR_BYTECODE_PATH_INTERPRETER, AIR_INTERPRET_TRAP, 0);
  air_bytecode_program_free(p);

  AirVar slots[] = {{.type=AIR_U64}};
  AirValue val[] = {
    {.op=AIR_VGET, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=2},
    {.op=AIR_SHL, .type=AIR_U64, .a=0, .b=1},
  };
  b = (AirBlock){.exit=AIR_RET, .end=3, .result=2};
  f = (AirFunction){.block=&b, .nb=1, .v=val, .nv=3, .nvars=1, .vars=slots};
  p = roundtrip(&f);
  check(p, NULL, 0, 8, AIR_BYTECODE_PATH_INTERPRETER, AIR_INTERPRET_UNINITIALIZED, 0);
  air_bytecode_program_free(p);

  f.nvars = 0;
  val[0] = (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=7};
  p = roundtrip(&f);
  check(p, NULL, 0, 8, AIR_BYTECODE_PATH_INTERPRETER, AIR_INTERPRET_OK, 28);
  air_bytecode_program_free(p);
}

static void malformed(void) {
  const char bad[] = "AIRBC";
  AirBytecodeError e;
  AirBytecodeProgram *p = air_bytecode_decode(bad, sizeof bad - 1, &e);
  assert(!p && e.status == AIR_BYTECODE_INVALID);
  AirBytecodeRunPath path = AIR_BYTECODE_PATH_NATIVE;
  uint64_t out = 123;
  assert(air_bytecode_run(p, NULL, 0, 50, AIR_BYTECODE_ALLOW_HOST_JIT, &out, &path)
         == AIR_INTERPRET_INVALID && path == AIR_BYTECODE_PATH_NONE && out == 123);
}

static void udiv_fallback(void) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_UDIV, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_UMOD, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_ADD, .type=AIR_U64, .a=2, .b=3},
  };
  AirBlock b = {.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=4};
  AirFunction f = {.v=v, .nv=AIR_ARRAY_COUNT(v), .block=&b, .nb=1, .argc=2};
  AirBytecodeProgram *p = roundtrip(&f);
  uint64_t args[] = {UINT64_MAX, 7};
  check(p, args, 2, 6, AIR_BYTECODE_PATH_INTERPRETER, AIR_INTERPRET_OK,
        (UINT64_MAX / 7u) + (UINT64_MAX % 7u));
  args[1] = 0;
  check(p, args, 2, 6, AIR_BYTECODE_PATH_INTERPRETER, AIR_INTERPRET_DIV_BY_ZERO, 0);
  check(p, args, 2, 2, AIR_BYTECODE_PATH_INTERPRETER, AIR_INTERPRET_FUEL_EXHAUSTED, 0);
  air_bytecode_program_free(p);
}

static void sdiv_fallback(void) {
  AirValue val[] = {
    {.op=AIR_ARG, .type=AIR_I64},
    {.op=AIR_ARG, .type=AIR_I64, .imm=1},
    {.op=AIR_SDIV, .type=AIR_I64, .a=0, .b=1},
  };
  AirBlock blk[] = {{.end=3, .exit=AIR_RET, .result=2}};
  AirFunction f = {AIR_LITERAL(val, blk), .argc=2};
  for (int rem = 0; rem <= 1; ++rem) {
    val[2].op = rem ? AIR_SMOD : AIR_SDIV;
    AirBytecodeProgram *p = roundtrip(&f);
    uint64_t args[] = {(uint64_t)-8, 3};
    check(p,args,2,4,AIR_BYTECODE_PATH_INTERPRETER,AIR_INTERPRET_OK,(uint64_t)-2);
    args[0] = UINT64_C(1) << 63;
    args[1] = UINT64_MAX;
    check(p,args,2,4,AIR_BYTECODE_PATH_INTERPRETER,AIR_INTERPRET_OK,rem ? 0 : args[0]);
    args[1] = 0;
    check(p,args,2,2,AIR_BYTECODE_PATH_INTERPRETER,AIR_INTERPRET_FUEL_EXHAUSTED,0);
    check(p,args,2,3,AIR_BYTECODE_PATH_INTERPRETER,AIR_INTERPRET_DIV_BY_ZERO,0);
    air_bytecode_program_free(p);
  }
}

static void prevalidated_contract(void) {
  AirValue val[] = {
    {.op=AIR_IMM, .type=AIR_U64, .imm=5},
    {.op=AIR_COPY, .type=AIR_U64, .a=0},
  };
  AirBlock b = {.end=2, .exit=AIR_RET, .result=1};
  AirFunction f = {.v=val, .nv=2, .block=&b, .nb=1};
  AirBytecodeProgram *p = roundtrip(&f);
  assert(p->validated == 1);
  uint64_t out = 0;
  assert(air_bytecode_run_validated(p, NULL, 0, 4, AIR_BYTECODE_INTERPRET_ONLY, &out, NULL)
         == AIR_INTERPRET_OK && out == 5);
  /* Without the decode-time proof the internal entry refuses to run. */
  p->validated = 0;
  out = 0;
  assert(air_bytecode_run_validated(p, NULL, 0, 4, AIR_BYTECODE_INTERPRET_ONLY, &out, NULL)
         == AIR_INTERPRET_INVALID && out == 0);
  p->validated = 1;
  air_bytecode_program_free(p);
}

int main(void) {
  AirBytecodeRunPath expected = expected_host_path();
  diamond(expected);
  arities(expected);
  fallbacks();
  udiv_fallback();
  sdiv_fallback();
  malformed();
  prevalidated_contract();
  return 0;
}
