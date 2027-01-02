#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_ir.h"
#include "air/bc_vm.h"
#include "air/bytecode.h"
#include "air/interpret.h"
#include "air/text.h"
#include "air/cpu.h"
#include "air/isa_features.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
#include <sys/mman.h>

static void *jit(const AirFunction *f, size_t *size) {
  AirMachineCode mc = {0};
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, f, &mc));
  assert(mc.size);
  void *p = mmap(NULL, mc.size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, mc.bytes, mc.size);
  assert(!mprotect(p, mc.size, PROT_READ | PROT_EXEC));
  *size = mc.size;
  air_machine_code_dispose(&mc);
  return p;
}
#endif

/* Mutate a real multiblock encoding, including every operand, target and
 * count. Every accepted variant must retain its exact canonical bytes. */
static void mutate_loop(AirBytecodeBuffer *original) {
  for (size_t i = 0; i < original->size; ++i) {
    for (unsigned bit = 0; bit < 8; ++bit) {
      uint8_t mask = (uint8_t)(1u << bit);
      original->bytes[i] ^= mask;
      AirBytecodeError e;
      AirBytecodeProgram *p = air_bytecode_decode(original->bytes, original->size, &e);
      if (p) {
        AirBytecodeBuffer b = {0};
        const AirFunction *f = air_bytecode_function(p);
        assert(e.status == AIR_BYTECODE_OK);
        assert(air_bytecode_encode(f, &b, &e) == AIR_BYTECODE_OK);
        assert(b.size == original->size && !memcmp(b.bytes, original->bytes, b.size));
        if (f->argc == 1) {
          uint64_t arg = 2, out = 123;
          AirInterpretStatus s = air_interpret_scalar(f, &arg, 1, 60, &out);
          assert(s == AIR_INTERPRET_OK || out == 123);
        }
        air_bytecode_buffer_dispose(&b);
        air_bytecode_program_free(p);
      } else {
        assert(e.status != AIR_BYTECODE_OK && e.message);
      }
      original->bytes[i] ^= mask;
    }
  }
}

static void loop_text(void) {
  static const char source[] =
    "air 3\n"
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
  AirTextError e = {0};
  AirTextProgram *p = air_text_parse(source, sizeof source - 1, &e);
  if (!p) fprintf(stderr, "line %u: %s\n", e.line, e.message);
  assert(p);
  AirBytecodeError wire_error = {0};
  AirBytecodeBuffer encoded = {0}, reencoded = {0};
  assert(air_bytecode_encode(air_text_function(p), &encoded, &wire_error) == AIR_BYTECODE_OK);
  assert(!wire_error.message);
  air_text_free(p);
  AirBytecodeProgram *decoded = air_bytecode_decode(encoded.bytes, encoded.size, &wire_error);
  assert(decoded && !wire_error.message);
  const AirFunction *f = air_bytecode_function(decoded);
  assert(air_bytecode_encode(f, &reencoded, &wire_error) == AIR_BYTECODE_OK);
  assert(encoded.size == reencoded.size &&
         !memcmp(encoded.bytes, reencoded.bytes, encoded.size));
  mutate_loop(&encoded);
  air_bytecode_buffer_dispose(&encoded);
  air_bytecode_buffer_dispose(&reencoded);
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
  size_t size;
  void *mem = jit(f, &size);
  uint64_t (*fn)(uint64_t) = mem;
#endif
  for (int i = -128; i < 256; ++i) {
    uint64_t arg = (uint64_t)i, out = UINT64_MAX;
    assert(air_interpret_scalar(f, &arg, 1, 5000, &out) == AIR_INTERPRET_OK);
    assert(out == (uint64_t)(i > 0 ? i * (i + 1) / 2 : 0));
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
    assert(out == fn(arg));
#endif
  }
  uint64_t arg = 100, out = UINT64_MAX;
  assert(air_interpret_scalar(f, &arg, 1, 10, &out) == AIR_INTERPRET_FUEL_EXHAUSTED);
  assert(out == UINT64_MAX);
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
  assert(!munmap(mem, size));
#endif
  air_bytecode_program_free(decoded);
}

static uint64_t test_word_model(uint64_t a, uint64_t b) {
  unsigned n = (unsigned)b & 63;
  uint64_t sign = a & (UINT64_C(1) << 63);
  uint64_t l = a << n, r = a >> n;
  uint64_t sar = sign && n ? r | (UINT64_MAX << (64 - n)) : r;
  uint64_t byte = b & 255;
  if (byte & 128) byte |= UINT64_MAX - 255u;
  return (a < b ? l : sar) * 3u + byte;
}

static void word_ops(void) {
  AirValue val[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_SHL, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_SAR, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=0, .b=1, .aux=AIR_CC_ULT},
    {.op=AIR_SELECT, .type=AIR_U64, .a=4, .b=2, .c=3},
    {.op=AIR_IMM, .type=AIR_U64, .imm=3},
    {.op=AIR_MUL, .type=AIR_U64, .a=5, .b=6},
    {.op=AIR_SEXT, .type=AIR_U64, .a=1, .aux=1},
    {.op=AIR_ADD, .type=AIR_U64, .a=7, .b=8},
  };
  AirBlock blk[] = {{.end=AIR_ARRAY_COUNT(val), .exit=AIR_RET, .result=9}};
  uint8_t abi[] = {0, 0};
  AirFunction f = {AIR_LITERAL(val, blk), .param_f64=abi, .argc=2};
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
  size_t size;
  void *mem = jit(&f, &size);
  uint64_t (*fn)(uint64_t, uint64_t) = mem;
#endif
  uint64_t values[] = {0, 1, 2, 63, 64, 65, 127, 128, 255, 256, UINT64_MAX,
                       1ULL << 63, (1ULL << 63) - 1};
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(values); ++i) {
    for (unsigned j = 0; j < AIR_ARRAY_COUNT(values); ++j) {
      uint64_t args[] = {values[i], values[j]}, out = UINT64_MAX;
      assert(air_interpret_scalar(&f, args, 2, 11, &out) == AIR_INTERPRET_OK);
      assert(out == test_word_model(args[0], args[1]));
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
      assert(out == fn(args[0], args[1]));
#endif
    }
  }
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
  assert(!munmap(mem, size));
#endif
}

static void rejects(void) {
  uint64_t out = 123;
  AirValue val[] = {{.op=AIR_IMM, .type=AIR_U64, .imm=7}};
  AirBlock blk[] = {{.end=1, .exit=AIR_RET}};
  AirFunction f = {AIR_LITERAL(val, blk)};
  assert(air_interpret_scalar(&f, NULL, 0, 2, &out) == AIR_INTERPRET_OK && out == 7);
  out = 123;
#define CHECK(status, fuel) \
  do { assert(air_interpret_scalar(&f, NULL, 0, fuel, &out) == AIR_INTERPRET_##status); \
       assert(out == 123); } while (0)
  CHECK(FUEL_EXHAUSTED, 1);          /* ret itself costs fuel */
  blk[0].result = 1;
  CHECK(INVALID, 100);               /* bad SSA value */
  blk[0].result = 0;
  val[0].op = AIR_COPY;
  CHECK(INVALID, 100);               /* self/forward reference */
  val[0].op = AIR_NOP;
  CHECK(INVALID, 100);               /* void result */
  val[0].op = AIR_LOAD;
  CHECK(UNSUPPORTED, 100);
  val[0].op = AIR_CALL;
  CHECK(UNSUPPORTED, 100);
  val[0].op = AIR_RAW_ASM;
  CHECK(UNSUPPORTED, 100);
  val[0].op = AIR_OP_COUNT;
  CHECK(INVALID, 100);
  val[0].op = AIR_IMM;
  val[0].type = AIR_F64;
  CHECK(UNSUPPORTED, 100);
  val[0].type = AIR_BOOL;
  CHECK(INVALID, 100);              /* noncanonical bool */
  val[0].type = AIR_U64;
  AirValue *saved = f.v;
  f.v = NULL;
  CHECK(INVALID, 100);
  f.v = saved;
  blk[0].exit = AIR_JMP;
  blk[0].target = 1;
  CHECK(INVALID, 100);
  blk[0].target = 0;
  CHECK(FUEL_EXHAUSTED, 100);       /* direct self loop */
  blk[0].exit = AIR_TRAP;
  CHECK(TRAP, 100);
  blk[0].exit = AIR_RET;
  val[0].op = AIR_VGET;
  val[0].imm = 0;
  AirVar vars[] = {{.type=AIR_U64}};
  f.vars = vars;
  f.nvars = 1;
  CHECK(UNINITIALIZED, 100);
  f = (AirFunction){AIR_LITERAL(val, blk), .argc=1};
  CHECK(INVALID, 100);               /* argument count mismatch */
  f = (AirFunction){AIR_LITERAL(val, blk)};
  AirValue unreachable[] = {
    {.op=AIR_IMM, .type=AIR_U64},
    {.op=AIR_RAW_ASM, .type=AIR_U64},
  };
  AirBlock two[] = {
    {.end=1, .exit=AIR_RET},
    {.start=1, .end=2, .exit=AIR_TRAP},
  };
  f = (AirFunction){AIR_LITERAL(unreachable, two)};
  CHECK(UNSUPPORTED, 100);          /* strict whole-function profile */
#undef CHECK
}

static const uint8_t golden[] = {
  'A','I','R','B','C',13,10,26, 1,0,0,0, 1,0,0,0,
  0,0,0,0, 0,0,0,0, 1,0,0,0, 1,0,0,0,     /* 0 args/slots, 1 block/value */
  1,0,0,0, 2, 0,0,0,0, 0,0,0,0,          /* block: one instruction, ret %0 */
  3,0, 2, 0,0,0,0, 0,0,0,0, 0,0,0,0,     /* imm u64, no operands */
  0,0,0,0, 8,7,6,5,4,3,2,1,               /* unused aux, u64 literal */
};

static void bytecode_golden(void) {
  AirBytecodeError e;
  AirBytecodeProgram *p = air_bytecode_decode(golden, sizeof golden, &e);
  assert(p && e.status == AIR_BYTECODE_OK && e.offset == SIZE_MAX && !e.message);
  const AirFunction *f = air_bytecode_function(p);
  uint64_t out;
  assert(air_interpret_scalar(f, NULL, 0, 2, &out) == AIR_INTERPRET_OK);
  assert(out == UINT64_C(0x0102030405060708));
  AirBytecodeBuffer b = {0};
  assert(air_bytecode_encode(f, &b, &e) == AIR_BYTECODE_OK);
  assert(b.size == sizeof golden && !memcmp(golden, b.bytes, b.size));
  assert(air_bytecode_encode(f, &b, &e) == AIR_BYTECODE_INVALID);
  assert(b.size == sizeof golden && !memcmp(golden, b.bytes, b.size));
  air_bytecode_buffer_dispose(&b);
  assert(!b.bytes && !b.size);
  air_bytecode_program_free(p);

  AirValue val[] = {{.op=AIR_IMM, .type=AIR_U64, .imm=UINT64_C(0x0102030405060708),
                     .a=42, .b=5, .c=9, .aux=-7, .line=111, .debug_location=56}};
  AirBlock blk[] = {{.end=1, .exit=AIR_RET, .target=67}};
  int blines[] = {121};
  AirFunction literal = {AIR_LITERAL(val, blk), .is_aot=1, .block_lines=blines, .block_line_cap=1};
  assert(air_bytecode_encode(&literal, &b, NULL) == AIR_BYTECODE_OK);
  assert(b.size == sizeof golden && !memcmp(golden, b.bytes, b.size)); /* drops metadata */
  air_bytecode_buffer_dispose(&b);
  val[0].op = AIR_RAW_ASM;
  assert(air_bytecode_encode(&literal, &b, &e) == AIR_BYTECODE_UNSUPPORTED && !b.bytes);
  val[0].op = AIR_IMM;
  literal.nv = AIR_BYTECODE_MAX_VALUES + 1u;
  assert(air_bytecode_encode(&literal, &b, &e) == AIR_BYTECODE_LIMIT && !b.bytes);
  literal.nv = 1;
  blk[0].result = 1;
  assert(air_bytecode_encode(&literal, &b, &e) == AIR_BYTECODE_INVALID && !b.bytes);
}

static void bytecode_rejects(void) {
  AirBytecodeError e;
  for (size_t size = 0; size < sizeof golden; ++size)
    assert(!air_bytecode_decode(golden, size, &e) && e.status == AIR_BYTECODE_INVALID);
  assert(!air_bytecode_decode(NULL, sizeof golden, &e) && e.status == AIR_BYTECODE_INVALID);
  assert(!air_bytecode_decode(golden, AIR_BYTECODE_MAX_BYTES + 1u, &e) &&
         e.status == AIR_BYTECODE_LIMIT);
  uint8_t bytes[sizeof golden + 1] = {0};
  memcpy(bytes, golden, sizeof golden);
  assert(!air_bytecode_decode(bytes, sizeof bytes, &e) && e.offset == sizeof golden);
  static const struct { unsigned off; uint8_t val; AirBytecodeStatus status; size_t diag; } cases[] = {
    {0,0,AIR_BYTECODE_INVALID,0},         /* magic */
    {8,9,AIR_BYTECODE_VERSION,8},         /* major */
    {10,2,AIR_BYTECODE_VERSION,8},        /* minor */
    {12,2,AIR_BYTECODE_UNSUPPORTED,12},   /* profile */
    {14,1,AIR_BYTECODE_INVALID,14},         /* unused udiv feature */
    {14,2,AIR_BYTECODE_INVALID,14},        /* unused sdiv feature */
    {14,4,AIR_BYTECODE_UNSUPPORTED,12},    /* unknown feature bit */
    {19,1,AIR_BYTECODE_LIMIT,16},        /* argument limit */
    {24,0,AIR_BYTECODE_INVALID,24},      /* empty program */
    {31,1,AIR_BYTECODE_LIMIT,16},        /* instruction limit */
    {32,0,AIR_BYTECODE_INVALID,37},      /* ret references absent instruction */
    {32,2,AIR_BYTECODE_INVALID,32},      /* excessive per-block count */
    {36,0,AIR_BYTECODE_INVALID,36},      /* terminator tag */
    {36,1,AIR_BYTECODE_INVALID,36},      /* next at end of function */
    {37,1,AIR_BYTECODE_INVALID,37},      /* ret local operand out of bounds */
    {41,1,AIR_BYTECODE_INVALID,41},      /* unused ret target */
    {45,255,AIR_BYTECODE_INVALID,45},    /* unknown opcode */
    {45,1,AIR_BYTECODE_INVALID,64},      /* nop's immediate must be zero */
    {45,2,AIR_BYTECODE_INVALID,64},      /* arg index out of bounds */
    {45,4,AIR_BYTECODE_INVALID,48},      /* copy self reference */
    {47,0,AIR_BYTECODE_INVALID,47},      /* unknown result type */
    {47,3,AIR_BYTECODE_INVALID,SIZE_MAX},/* noncanonical boolean */
    {48,1,AIR_BYTECODE_INVALID,48},      /* unused operand */
    {60,1,AIR_BYTECODE_INVALID,60},      /* unused aux */
  };
  for (size_t i = 0; i < AIR_ARRAY_COUNT(cases); ++i) {
    memcpy(bytes, golden, sizeof golden);
    bytes[cases[i].off] = cases[i].val;
    assert(!air_bytecode_decode(bytes, sizeof golden, &e));
    assert(e.status == cases[i].status && e.offset == cases[i].diag && e.message);
  }

  /* Binary mutations that still represent valid programs must round-trip
   * byte-identically instead of being silently normalized on input. */
  for (size_t i = 0; i < sizeof golden; ++i) {
    for (unsigned bit = 0; bit < 8; ++bit) {
      memcpy(bytes, golden, sizeof golden);
      bytes[i] ^= (uint8_t)(1u << bit);
      AirBytecodeProgram *p = air_bytecode_decode(bytes, sizeof golden, &e);
      if (p) {
        AirBytecodeBuffer b = {0};
        assert(e.status == AIR_BYTECODE_OK);
        assert(air_bytecode_encode(air_bytecode_function(p), &b, &e) == AIR_BYTECODE_OK);
        assert(b.size == sizeof golden && !memcmp(b.bytes, bytes, b.size));
        air_bytecode_buffer_dispose(&b);
        air_bytecode_program_free(p);
      } else {
        assert(e.status != AIR_BYTECODE_OK && e.message);
      }
    }
  }
}

static void udiv_umod_ops(void) {
  AirValue val[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_UDIV, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_UMOD, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=7},
    {.op=AIR_MUL, .type=AIR_U64, .a=2, .b=4},
    {.op=AIR_XOR, .type=AIR_U64, .a=5, .b=3},
  };
  AirBlock blk[] = {{.end=AIR_ARRAY_COUNT(val), .exit=AIR_RET, .result=6}};
  uint8_t abi[] = {0, 0};
  AirFunction f = {AIR_LITERAL(val, blk), .param_f64=abi, .argc=2};

  AirBytecodeError e = {0};
  AirBytecodeBuffer encoded = {0}, reencoded = {0};
  assert(air_bytecode_encode(&f, &encoded, &e) == AIR_BYTECODE_OK);
  assert(encoded.bytes[14] == AIR_BYTECODE_FEATURE_UDIV && encoded.bytes[15] == 0);
  /* Wire tags 25 (UDIV) and 26 (UMOD) at instruction indices 2 and 3. */
  const size_t inst_base = 32 + 13;
  assert(encoded.bytes[inst_base + 2 * 27] == 25);
  assert(encoded.bytes[inst_base + 3 * 27] == 26);

  /* Clearing feature bit 0 must reject the first udiv instruction. */
  encoded.bytes[14] = 0;
  assert(!air_bytecode_decode(encoded.bytes, encoded.size, &e));
  assert(e.status == AIR_BYTECODE_INVALID && e.offset == inst_base + 2 * 27);
  encoded.bytes[14] = AIR_BYTECODE_FEATURE_UDIV;

  AirBytecodeProgram *p = air_bytecode_decode(encoded.bytes, encoded.size, &e);
  assert(p && !e.message);
  const AirFunction *df = air_bytecode_function(p);
  assert(air_bytecode_encode(df, &reencoded, &e) == AIR_BYTECODE_OK);
  assert(encoded.size == reencoded.size &&
         !memcmp(encoded.bytes, reencoded.bytes, encoded.size));
  mutate_loop(&encoded);
  air_bytecode_buffer_dispose(&encoded);
  air_bytecode_buffer_dispose(&reencoded);

#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
  size_t size;
  void *mem = jit(df, &size);
  uint64_t (*fn)(uint64_t, uint64_t) = mem;
#endif
  const uint64_t values[] = {0, 1, 2, 3, 7, UINT32_MAX, 1ULL << 63,
                             UINT64_MAX - 1u, UINT64_MAX};
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(values); ++i) {
    for (unsigned j = 0; j < AIR_ARRAY_COUNT(values); ++j) {
      uint64_t args[] = {values[i], values[j]}, out = UINT64_C(0x123456789abcdef0);
      if (args[1] == 0) {
        assert(air_interpret_scalar(df, args, 2, 8, &out) == AIR_INTERPRET_DIV_BY_ZERO);
        assert(out == UINT64_C(0x123456789abcdef0));
        assert(air_interpret_scalar(df, args, 2, 2, &out) == AIR_INTERPRET_FUEL_EXHAUSTED);
        assert(out == UINT64_C(0x123456789abcdef0));
      } else {
        uint64_t expected = ((args[0] / args[1]) * 7u) ^ (args[0] % args[1]);
        assert(air_interpret_scalar(df, args, 2, 8, &out) == AIR_INTERPRET_OK);
        assert(out == expected);
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
        assert(out == fn(args[0], args[1]));
#endif
      }
    }
  }
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
  assert(!munmap(mem, size));
#endif
  air_bytecode_program_free(p);

  /* AIR_BOOL operands must be rejected for udiv/umod. */
  AirValue bad_v[] = {
    {.op=AIR_IMM, .type=AIR_BOOL, .imm=1},
    {.op=AIR_UDIV, .type=AIR_BOOL, .a=0, .b=0},
  };
  AirBlock bad_b[] = {{.end=2, .exit=AIR_RET, .result=1}};
  AirFunction bad_f = {AIR_LITERAL(bad_v, bad_b)};
  uint64_t out = 99;
  assert(air_interpret_scalar(&bad_f, NULL, 0, 10, &out) == AIR_INTERPRET_INVALID && out == 99);
  bad_v[1].op = AIR_UMOD;
  assert(air_interpret_scalar(&bad_f, NULL, 0, 10, &out) == AIR_INTERPRET_INVALID && out == 99);

  /* Register text syntax div.u64 / rem.u64 parses and evaluates cleanly. */
  static const char div_text[] =
    "fn qmix u64 u64 %a u64 %b\n"
    "  .reg .u64 %q, %r;\n"
    "  div.u64 %q, %a, %b;\n"
    "  rem.u64 %r, %a, %b;\n"
    "  xor.u64 %q, %q, %r;\n"
    "  ret %q;\n";
  AirTextError te = {0};
  AirTextProgram *tp = air_text_parse(div_text, sizeof div_text - 1, &te);
  assert(tp);
  uint64_t targs[] = {UINT64_MAX, 3}, tout = 0;
  assert(air_interpret_scalar(air_text_function(tp), targs, 2, 100, &tout) == AIR_INTERPRET_OK);
  assert(tout == ((UINT64_MAX / 3u) ^ (UINT64_MAX % 3u)));
  air_text_free(tp);
}

/* The native opcode is pure, width-correct, and has checked modes even
 * when manually supplied through full AIR IR. Compare all legal immediate
 * counts to an independent bit-by-bit oracle, plus invalid-mode rejection. */
static void rotate_immediate_ops(void) {
  AirValue val[]={
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_WORD_BUILTIN,.type=AIR_U64,.a=0,.aux=air_word_builtin_mode(AIR_WORD_OP_ROR,8,5)},
  };
  AirBlock blk[]={{.end=2,.exit=AIR_RET,.result=1}};
  uint8_t abi[]={0};
  AirFunction f={AIR_LITERAL(val,blk),.param_f64=abi,.argc=1};
  const uint64_t xs[]={0,1,UINT64_MAX,UINT64_C(0x8000000000000000),
                       UINT64_C(0x1234567887654321),UINT64_C(0x80000000)};
  for(unsigned w=32;w<=64;w+=32)for(unsigned n=1;n<w;n++){
    val[1].aux=air_word_builtin_mode(AIR_WORD_OP_ROR,w/8,n);
    assert(air_valid(&f));
    AirBytecodeBuffer bc={0};AirBytecodeError be={0};
    assert(air_bytecode_encode(&f,&bc,&be)!=AIR_BYTECODE_OK);
    air_bytecode_buffer_dispose(&bc);
    AirInterpretStatus err=AIR_INTERPRET_INVALID;
    AirVmConfig cfg={.mode=AIR_VM_MODE_INTERPRET};
    AirBcVm *vm=air_vm_create(&cfg,&err);
    unsigned idx=0;
    assert(vm&&err==AIR_INTERPRET_OK);
    assert(air_vm_add_function(vm,&f,"rotate",NULL,AIR_U64,&idx)==AIR_INTERPRET_OK);
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
    size_t code_size;
    void *mem=jit(&f,&code_size);
    uint64_t (*fn)(uint64_t)=mem;
#endif
    for(unsigned k=0;k<AIR_ARRAY_COUNT(xs);k++){
      uint64_t a=xs[k],out=0,want=0;
      for(unsigned bit=0;bit<w;bit++)want|=((a>>((bit+n)%w))&1u)<<bit;
      assert(air_fold_un(val[1].op,val[1].aux,a,&out)&&out==want);
      assert(air_vm_exec(vm,idx,&a,1,8,&out,NULL)==AIR_INTERPRET_OK&&out==want);
      /* The portable scalar profile deliberately does not admit native opcodes. */
      assert(air_interpret_scalar(&f,&a,1,8,&out)==AIR_INTERPRET_UNSUPPORTED);
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
      assert(fn(a)==want);
#endif
    }
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
    munmap(mem,code_size);
#endif
    air_vm_free(vm);
  }
  int bad[]={0,air_word_builtin_mode(AIR_WORD_OP_ROR,4,0),
    air_word_builtin_mode(AIR_WORD_OP_ROR,4,32),air_word_builtin_mode(AIR_WORD_OP_ROR,8,64),
    air_word_builtin_mode(AIR_WORD_OP_ROR,2,1),-1};
  for(unsigned k=0;k<AIR_ARRAY_COUNT(bad);k++){
    uint64_t a=1,out=99;val[1].aux=bad[k];
    assert(!air_valid(&f));
    assert(!air_fold_un(val[1].op,val[1].aux,a,&out)&&out==99);
  }
}

/* Exercise every admitted scan width/mode and the former POPCNT contract.
 * Full VM, direct scalar profile, AIRBC and native code keep distinct gates. */
static void grouped_word_ops(void) {
  AirValue val[]={{.op=AIR_ARG,.type=AIR_U64},
                  {.op=AIR_WORD_BUILTIN,.type=AIR_U64,.a=0}};
  AirBlock blk[]={{.end=2,.exit=AIR_RET,.result=1}};
  uint8_t abi[]={0};
  AirFunction f={AIR_LITERAL(val,blk),.param_f64=abi,.argc=1,.march_explicit=1};
  const uint64_t xs[]={0,1,UINT64_MAX,0x10000,0x100000000ULL,
                       0x8000000000000000ULL,0x8765432187654321ULL};
  unsigned valid_modes=0;
  for(unsigned kind=0;kind<AIR_WORD_OP_COUNT;kind++)
    for(unsigned w=1;w<=8;w++)
      for(unsigned count=0;count<=65;count++)
        for(unsigned bmi=0;bmi<2;bmi++){
          val[1].aux=air_word_builtin_mode((AirWordBuiltinKind)kind,w,count)|
            (bmi?AIR_WORD_BUILTIN_REQUIRE_BMI:0);
          bool expect=(!bmi&&kind==AIR_WORD_OP_POPCNT&&w==8&&!count) ||
            (kind==AIR_WORD_OP_CTZ&&!count&&(w==4||w==8||(bmi&&w==2))) ||
            (!bmi&&kind==AIR_WORD_OP_BSR&&!count&&(w==4||w==8)) ||
            (!bmi&&kind==AIR_WORD_OP_ROR&&(w==4||w==8)&&count&&count<w*8);
          assert(air_word_builtin_mode_valid(val[1].aux)==expect);
          assert(air_valid(&f)==expect);valid_modes+=expect;
        }
  assert(valid_modes==102); /* 94 rotates + 5 CTZ + 2 BSR + 1 POPCNT */
  for(unsigned kind=0;kind<AIR_WORD_OP_ROR;kind++)
    for(unsigned w=2;w<=8;w*=2)
      for(unsigned bmi=0;bmi<2;bmi++){
        val[1].aux=air_word_builtin_mode((AirWordBuiltinKind)kind,w,0)|
          (bmi?AIR_WORD_BUILTIN_REQUIRE_BMI:0);
        if(!air_word_builtin_mode_valid(val[1].aux))continue;
        AirBytecodeBuffer bc={0};AirBytecodeError be={0};
        assert(air_bytecode_encode(&f,&bc,&be)==AIR_BYTECODE_UNSUPPORTED);
        air_bytecode_buffer_dispose(&bc);
        AirInterpretStatus err=AIR_INTERPRET_INVALID;
        AirVmConfig cfg={.mode=AIR_VM_MODE_INTERPRET};
        AirBcVm *vm=air_vm_create(&cfg,&err);
        unsigned idx=0;
        assert(vm&&err==AIR_INTERPRET_OK);
        if(kind!=AIR_WORD_OP_POPCNT)
          assert(air_vm_add_function(vm,&f,"scan",NULL,AIR_U64,&idx)==AIR_INTERPRET_OK);
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
        size_t code_size=0;
        void *mem=NULL;
        if(!bmi||(air_cpu_features()&AIR_CPU_BMI1)){
          f.target_features=bmi?AIR_FEATURE_BMI1:0;
          mem=jit(&f,&code_size);
        }
        uint64_t (*fn)(uint64_t)=mem;
#endif
        for(unsigned k=0;k<AIR_ARRAY_COUNT(xs);k++){
          uint64_t x=xs[k],word=w==8?x:x&((UINT64_C(1)<<(w*8))-1),want=0,out=0;
          if(kind==AIR_WORD_OP_BSR&&!word)continue; /* undefined by contract */
          if(kind==AIR_WORD_OP_POPCNT){
            for(unsigned bit=0;bit<w*8;bit++)want+=(word>>bit)&1u;
          }else if(kind==AIR_WORD_OP_CTZ){
            while(want<w*8&&!((word>>want)&1u))want++;
          }else for(unsigned bit=0;bit<w*8;bit++)if((word>>bit)&1u)want=bit;
          if(kind==AIR_WORD_OP_POPCNT)
            assert(air_interpret_scalar(&f,&x,1,8,&out)==AIR_INTERPRET_OK&&out==want);
          else {
            assert(air_interpret_scalar(&f,&x,1,8,&out)==AIR_INTERPRET_UNSUPPORTED);
            assert(air_vm_exec(vm,idx,&x,1,8,&out,NULL)==AIR_INTERPRET_OK&&out==want);
          }
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
          if(fn)assert(fn(x)==want);
#endif
        }
#if defined(__linux__) && defined(__x86_64__) && !defined(AIR_INTERPRET_TEST_NO_JIT)
        if(mem)munmap(mem,code_size);
#endif
        air_vm_free(vm);
      }
}

/* One memory-profile record for every published single-function opcode tag.
 * This intentionally follows the old wire order, NOT enum order. */
static void historical_wire_tags(void) {
#define WB(symbol) {.op=AIR_##symbol,.type=AIR_U64,.a=1,.b=2}
  AirValue v[]={
    {.op=AIR_NOP,.type=AIR_U64}, {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=1}, {.op=AIR_COPY,.type=AIR_U64,.a=1},
    {.op=AIR_VGET,.type=AIR_U64}, {.op=AIR_VSET,.type=AIR_U64,.a=2},
    {.op=AIR_ZERO,.type=AIR_BOOL,.a=1}, {.op=AIR_NEG,.type=AIR_U64,.a=1},
    {.op=AIR_BNOT,.type=AIR_U64,.a=1},
    {.op=AIR_SEXT,.type=AIR_U64,.a=1,.aux=1},
    {.op=AIR_ZEXT,.type=AIR_U64,.a=1,.aux=1},
    WB(ADD),WB(SUB),WB(MUL),WB(AND),WB(OR),WB(XOR),WB(SHL),WB(SHR),WB(SAR),
    {.op=AIR_ICMP,.type=AIR_BOOL,.a=1,.b=2,.aux=AIR_CC_EQ},
    {.op=AIR_SELECT,.type=AIR_U64,.a=20,.b=1,.c=2},
    {.op=AIR_LOAD,.type=AIR_U64,.a=2,.aux=1},
    {.op=AIR_STORE,.type=AIR_U64,.a=2,.b=1,.aux=1},
    WB(UDIV),WB(UMOD),WB(SDIV),WB(SMOD),
    {.op=AIR_MEMCHR,.type=AIR_U64,.a=2,.b=1,.c=2},
    {.op=AIR_STRLEN,.type=AIR_U64,.a=2}
  };
#undef WB
  AirBlock blk[]={{.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=29}};
  AirVar vars[]={{.type=AIR_U64}};
  uint8_t abi[]={0};
  AirFunction f={AIR_LITERAL(v,blk),.vars=vars,.nvars=1,.argc=1,.param_f64=abi};
  AirBytecodeBuffer b={0};AirBytecodeError e={0};
  assert(AIR_ARRAY_COUNT(v)==30);
  assert(air_bytecode_encode_memory(&f,8,&b,&e)==AIR_BYTECODE_OK);
  size_t records=36+1+13;
  assert(b.size==records+30*27);
  for(unsigned i=0;i<30;i++)
    assert(b.bytes[records+i*27]==i+1&&b.bytes[records+i*27+1]==0);
  AirBytecodeProgram *p=air_bytecode_decode(b.bytes,b.size,&e);
  assert(p&&e.status==AIR_BYTECODE_OK);
  const AirFunction *decoded=air_bytecode_guest_function(p);
  assert(decoded&&decoded->nv==30);
  for(unsigned i=0;i<30;i++)assert(decoded->v[i].op==v[i].op);
  air_bytecode_program_free(p);air_bytecode_buffer_dispose(&b);
}

int main(void) {
  loop_text();
  word_ops();
  rotate_immediate_ops();
  grouped_word_ops();
  historical_wire_tags();
  udiv_umod_ops();
  rejects();
  bytecode_golden();
  bytecode_rejects();
  return 0;
}
