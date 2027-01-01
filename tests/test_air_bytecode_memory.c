#undef NDEBUG
#include "air/air.h"
#include "air/bytecode.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void check(const AirBytecodeProgram *p, const uint64_t *args, size_t argc,
                  uint64_t fuel, AirInterpretStatus expected, uint64_t result) {
  /* Profile 2 must never leak its offset-based IR into the native ABI. */
  assert(!air_bytecode_function(p));
  for (int mode = AIR_BYTECODE_INTERPRET_ONLY; mode <= AIR_BYTECODE_ALLOW_HOST_JIT; ++mode) {
    uint64_t out = UINT64_C(0xbabebaadc001face);
    AirBytecodeRunPath path = AIR_BYTECODE_PATH_NATIVE;
    AirInterpretStatus s = air_bytecode_run(p, args, argc, fuel, (AirBytecodeRunMode)mode, &out, &path);
    assert(s == expected && path == AIR_BYTECODE_PATH_INTERPRETER);
    assert(out == (expected == AIR_INTERPRET_OK ? result : UINT64_C(0xbabebaadc001face)));
  }
}

static AirBytecodeProgram *roundtrip(const AirFunction *f, size_t size) {
  AirBytecodeBuffer b = {0};
  assert(air_bytecode_encode_memory(f, size, &b, NULL) == AIR_BYTECODE_OK);
  AirBytecodeProgram *p = air_bytecode_decode(b.bytes, b.size, NULL);
  air_bytecode_buffer_dispose(&b);
  assert(p);
  return p;
}

static void endian_and_reset(const char *artifact, int read_artifact) {
  /* Store 64-bit bits at an unaligned offset, read four interior bytes,
   * and add the preceding 64-bit read (which must be zero on every run). */
  AirValue val[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=1},
    {.op=AIR_LOAD, .type=AIR_U64, .a=1, .aux=8},
    {.op=AIR_STORE, .type=AIR_U64, .a=1, .b=0, .aux=8},
    {.op=AIR_IMM, .type=AIR_U64, .imm=3},
    {.op=AIR_LOAD, .type=AIR_U64, .a=4, .aux=4},
    {.op=AIR_ADD, .type=AIR_U64, .a=2, .b=5},
  };
  AirBlock b[] = {{.end=AIR_ARRAY_COUNT(val), .exit=AIR_RET, .result=6}};
  AirFunction f = {AIR_LITERAL(val,b), .argc=1};
  AirBytecodeBuffer bytes = {0}, again = {0};
  AirBytecodeError e;
  assert(air_bytecode_encode(&f, &bytes, &e) == AIR_BYTECODE_UNSUPPORTED && !bytes.bytes);
  assert(air_bytecode_encode_memory(&f, 9, &bytes, &e) == AIR_BYTECODE_OK && !e.message);
  assert(air_bytecode_encode_memory(&f, 9, &again, NULL) == AIR_BYTECODE_OK);
  assert(bytes.size == again.size && !memcmp(bytes.bytes, again.bytes, bytes.size));
  air_bytecode_buffer_dispose(&again);
  assert(bytes.size == 36 + 13 + 7 * 27);
  assert(!memcmp(bytes.bytes + 8, "\1\0\1\0\2\0\0\0", 8));
  assert(!memcmp(bytes.bytes + 32, "\11\0\0\0", 4));
  assert(bytes.bytes[36 + 13 + 2 * 27] == 23);
  assert(bytes.bytes[36 + 13 + 3 * 27] == 24);
  if (artifact && read_artifact) {
    FILE *in = fopen(artifact, "rb");
    uint8_t input[36 + 13 + 7 * 27];
    assert(in && fread(input, 1, sizeof input, in) == sizeof input);
    assert(fgetc(in) == EOF && !ferror(in) && !fclose(in));
    assert(!memcmp(input, bytes.bytes, sizeof input));
    memcpy(bytes.bytes, input, sizeof input);
  } else if (artifact) {
    FILE *out = fopen(artifact, "wb");
    assert(out && fwrite(bytes.bytes, 1, bytes.size, out) == bytes.size && !fclose(out));
  }
  AirBytecodeProgram *p = air_bytecode_decode(bytes.bytes, bytes.size, &e);
  assert(p && !e.message);
  uint64_t args[] = {UINT64_C(0x0123456789abcdef)};
  for (unsigned i = 0; i < 128; ++i) {
    args[0] += UINT64_C(0x0000010203040506);
    check(p, args, 1, 8, AIR_INTERPRET_OK, (args[0] >> 16) & UINT32_MAX);
  }
  check(p, args, 1, 3, AIR_INTERPRET_FUEL_EXHAUSTED, 0); /* store not visited */
  check(p, args, 1, 7, AIR_INTERPRET_FUEL_EXHAUSTED, 0); /* ret not visited */
  check(p, args, 1, 8, AIR_INTERPRET_OK, (args[0] >> 16) & UINT32_MAX);
  assert(air_interpret_scalar(&f, args, 1, 8, &(uint64_t){0}) == AIR_INTERPRET_UNSUPPORTED);
  air_bytecode_program_free(p);

  for (size_t size = 0; size < bytes.size; ++size)
    assert(!air_bytecode_decode(bytes.bytes, size, &e) && e.status == AIR_BYTECODE_INVALID);
  static const struct { size_t off; uint8_t value; AirBytecodeStatus status; size_t diag; } invalid[] = {
    {10,0,AIR_BYTECODE_UNSUPPORTED,12},       /* v1.0 cannot name profile 2 */
    {12,1,AIR_BYTECODE_UNSUPPORTED,12},       /* v1.1 cannot name profile 1 */
    {14,1,AIR_BYTECODE_INVALID,14},           /* unused udiv feature */
    {14,2,AIR_BYTECODE_INVALID,14},        /* unused sdiv feature */
    {14,4,AIR_BYTECODE_UNSUPPORTED,12},      /* unknown feature bit */
    {32,0,AIR_BYTECODE_LIMIT,32},             /* no guest allocation */
    {34,1,AIR_BYTECODE_LIMIT,32},             /* 65,545 > cap */
    {118,3,AIR_BYTECODE_INVALID,118},         /* load width not 1/2/4/8 */
    {106,2,AIR_BYTECODE_INVALID,106},         /* load self reference */
    {203,1,AIR_BYTECODE_INVALID,203},         /* stray immediate */
  };
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(invalid); ++i) {
    size_t off = invalid[i].off;
    uint8_t saved = bytes.bytes[off];
    bytes.bytes[off] = invalid[i].value;
    assert(!air_bytecode_decode(bytes.bytes, bytes.size, &e));
    assert(e.status == invalid[i].status && e.offset == invalid[i].diag);
    bytes.bytes[off] = saved;
  }
  /* Mode/auxiliary field is validated before mode-dependent operands. */
  bytes.bytes[106] = 2;  /* self reference */
  bytes.bytes[118] = 3;  /* invalid width takes precedence */
  assert(!air_bytecode_decode(bytes.bytes, bytes.size, &e));
  assert(e.status == AIR_BYTECODE_INVALID && e.offset == 118);
  air_bytecode_buffer_dispose(&bytes);
  assert(air_bytecode_encode_memory(&f, 0, &bytes, &e) == AIR_BYTECODE_LIMIT && !bytes.bytes);
  assert(air_bytecode_encode_memory(&f, SIZE_MAX, &bytes, &e) == AIR_BYTECODE_LIMIT && !bytes.bytes);
  b[0].result = 3; /* store has no result */
  assert(air_bytecode_encode_memory(&f, 9, &bytes, &e) == AIR_BYTECODE_INVALID && !bytes.bytes);
  b[0].result = 6;
  val[2].aux = 16;
  assert(air_bytecode_encode_memory(&f, 9, &bytes, &e) == AIR_BYTECODE_INVALID && !bytes.bytes);
}

static void profile_boundary(void) {
  AirValue val[] = {{.op=AIR_IMM, .type=AIR_U64, .imm=9}};
  AirBlock b[] = {{.end=1,.exit=AIR_RET}};
  AirFunction f = {AIR_LITERAL(val,b)};
  AirBytecodeProgram *p = roundtrip(&f, 1);
  check(p, NULL, 0, 2, AIR_INTERPRET_OK, 9); /* pure IR still cannot JIT in profile 2 */
  air_bytecode_program_free(p);

  AirBytecodeBuffer bytes = {0};
  AirBytecodeError e;
  assert(air_bytecode_encode(&f, &bytes, &e) == AIR_BYTECODE_OK);
  bytes.bytes[45] = 23; /* exact-length legacy stream with memory tag */
  assert(!air_bytecode_decode(bytes.bytes, bytes.size, &e));
  assert(e.status == AIR_BYTECODE_INVALID && e.offset == 45);
  air_bytecode_buffer_dispose(&bytes);
}

static void bounds(void) {
  const uint64_t val = UINT64_C(0xfedcbaff87654321);
  const unsigned widths[] = {1, 2, 4, 8};
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(widths); ++i) {
    unsigned width = widths[i];
    AirValue v[] = {
      {.op=AIR_ARG,.type=AIR_I64},
      {.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_STORE,.type=AIR_U64,.a=0,.b=1,.aux=(int)width},
      {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=(int)width},
    };
    AirBlock b[] = {{.end=4,.exit=AIR_RET,.result=3}};
    AirFunction f = {AIR_LITERAL(v,b),.argc=2};
    AirBytecodeProgram *p = roundtrip(&f, AIR_BYTECODE_MAX_GUEST_BYTES);
    uint64_t args[] = {AIR_BYTECODE_MAX_GUEST_BYTES - width, val};
    uint64_t expected = width == 8 ? val : val & ((UINT64_C(1) << (width * 8)) - 1);
    check(p, args, 2, 5, AIR_INTERPRET_OK, expected);
    ++args[0];
    check(p, args, 2, 5, AIR_INTERPRET_MEMORY_BOUNDS, 0);
    args[0] = UINT64_MAX;
    check(p, args, 2, 2, AIR_INTERPRET_FUEL_EXHAUSTED, 0);
    check(p, args, 2, 3, AIR_INTERPRET_MEMORY_BOUNDS, 0);
    air_bytecode_program_free(p);
    if (width > 1) {
      p = roundtrip(&f, width - 1);
      args[0] = 0;
      check(p, args, 2, 5, AIR_INTERPRET_MEMORY_BOUNDS, 0);
      air_bytecode_program_free(p);
    }
    v[2].op = AIR_NOP; /* now the load can fault independently */
    p = roundtrip(&f, 9);
    args[0] = 9;
    check(p, args, 2, 5, AIR_INTERPRET_MEMORY_BOUNDS, 0);
    args[0] = 0;
    check(p, args, 2, 5, AIR_INTERPRET_OK, 0);
    air_bytecode_program_free(p);
  }
}

static void memory_udiv(void) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_ARG, .type=AIR_U64, .imm=1},
    {.op=AIR_IMM, .type=AIR_U64, .imm=0},
    {.op=AIR_UDIV, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_UMOD, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_STORE, .type=AIR_U64, .a=2, .b=3, .aux=8},
    {.op=AIR_LOAD, .type=AIR_U64, .a=2, .aux=8},
    {.op=AIR_ADD, .type=AIR_U64, .a=6, .b=4},
  };
  AirBlock b[] = {{.end=AIR_ARRAY_COUNT(v), .exit=AIR_RET, .result=7}};
  AirFunction f = {AIR_LITERAL(v, b), .argc=2};
  AirBytecodeBuffer enc = {0}, reenc = {0};
  AirBytecodeError e = {0};
  assert(air_bytecode_encode_memory(&f, 8, &enc, &e) == AIR_BYTECODE_OK);
  assert(enc.bytes[14] == AIR_BYTECODE_FEATURE_UDIV && enc.bytes[15] == 0);
  const size_t inst = 36 + 13;
  assert(enc.bytes[inst + 3 * 27] == 25);
  assert(enc.bytes[inst + 4 * 27] == 26);
  assert(enc.bytes[inst + 5 * 27] == 24);
  assert(enc.bytes[inst + 6 * 27] == 23);
  AirBytecodeProgram *p = air_bytecode_decode(enc.bytes, enc.size, &e);
  assert(p && !e.message);
  uint64_t args[] = {100, 7};
  check(p, args, 2, 9, AIR_INTERPRET_OK, (100u / 7u) + (100u % 7u));
  args[1] = 0;
  check(p, args, 2, 9, AIR_INTERPRET_DIV_BY_ZERO, 0);
  air_bytecode_program_free(p);
  /* Missing feature bit must fail at the first udiv instruction. */
  enc.bytes[14] = 0;
  assert(!air_bytecode_decode(enc.bytes, enc.size, &e));
  assert(e.status == AIR_BYTECODE_INVALID && e.offset == inst + 3 * 27);
  air_bytecode_buffer_dispose(&enc);
  air_bytecode_buffer_dispose(&reenc);
  /* Out-of-bounds store after valid udiv reports MEMORY_BOUNDS. */
  v[2].imm = 1;
  p = roundtrip(&f, 8);
  args[1] = 7;
  check(p, args, 2, 9, AIR_INTERPRET_MEMORY_BOUNDS, 0);
  air_bytecode_program_free(p);
}

int main(int argc, char **argv) {
  assert(argc == 1 || argc == 2 || (argc == 3 && !strcmp(argv[1], "--read")));
  endian_and_reset(argc > 1 ? argv[argc - 1] : NULL, argc == 3);
  bounds();
  profile_boundary();
  memory_udiv();
  return 0;
}
