#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#undef NDEBUG
#include "air/memory_ops.h"
#include "air/air.h"
#include "air/emitters/s390x.h"
#include "air/text.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <sys/wait.h>
#include <unistd.h>
#endif

static uint16_t be16(const uint8_t *p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | p[3];
}

static int find_bytes(const uint8_t *hay, size_t hlen, const uint8_t *needle,
                      size_t nlen) {
  if (nlen > hlen) return 0;
  for (size_t i = 0; i + nlen <= hlen; i++) {
    if (!memcmp(hay + i, needle, nlen)) return 1;
  }
  return 0;
}

static void test_codegen_and_encoding(void) {
  /* 1. Simple arithmetic + 64-bit literal (iihf + iilf) */
  AirValue v1[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0x123456789abcdef0ULL},
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1},
  };
  AirBlock b1[] = {{.start = 0, .end = 3, .result = 2, .exit = AIR_RET}};
  uint8_t pf1[1] = {0};
  AirFunction f1 = {AIR_LITERAL(v1, b1), .param_f64 = pf1, .argc = 1};
  AirMachineCode mc1 = {0};
  AirCompileError err = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f1, &mc1, NULL, &err));
  assert(mc1.size >= 10);
  /* Verify br %r14 (0x07fe) and iihf/iilf opcode 0xc0 / subop 8,9 appear. */
  const uint8_t ret_insn[2] = {0x07, 0xfe};
  assert(find_bytes(mc1.bytes, mc1.size, ret_insn, 2));
  int found_iihf = 0, found_iilf = 0;
  for (size_t i = 0; i + 6 <= mc1.size; i += 2) {
    if (mc1.bytes[i] == 0xc0 && (mc1.bytes[i + 1] & 0x0f) == 0x8 &&
        be32(mc1.bytes + i + 2) == 0x12345678u)
      found_iihf = 1;
    if (mc1.bytes[i] == 0xc0 && (mc1.bytes[i + 1] & 0x0f) == 0x9 &&
        be32(mc1.bytes + i + 2) == 0x9abcdef0u)
      found_iilf = 1;
  }
  assert(found_iihf && found_iilf);
  air_machine_code_dispose(&mc1);

  /* 2. Relocation emission for AIR_DATA_ADDR */
  AirValue v2[] = {
    {.op = AIR_DATA_ADDR, .type = AIR_I64, .aux = 3, .imm = 8},
    {.op = AIR_LOAD, .type = AIR_I64, .a = 0, .aux = 8 | (1 << 4)},
  };
  AirBlock b2[] = {{.start = 0, .end = 2, .result = 1, .exit = AIR_RET}};
  AirFunction f2 = {AIR_LITERAL(v2, b2)};
  AirMachineCode mc2 = {0};
  AirRelocs rel2 = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f2, &mc2, &rel2, &err));
  assert(rel2.count == 1);
  assert(rel2.items[0].kind == AIR_RELOC_S390X_REL);
  assert(rel2.items[0].id == 3);
  assert(rel2.items[0].addend == 8);
  assert(rel2.items[0].count == 6);
  assert(mc2.bytes[rel2.items[0].site] == 0xc0);
  assert((mc2.bytes[rel2.items[0].site + 1] & 0x0f) == 0x0); /* larl */
  air_relocs_dispose(&rel2);
  air_machine_code_dispose(&mc2);

  /* 3. Text IR compile (sum example equivalent with loop & cmp) */
  const char *src =
      "fn sum_n i64 i64 %n\n"
      "b0:\n"
      "  v0 = imm i64 0\n"
      "  v1 = vset var0 v0\n"
      "  jmp b1\n"
      "b1:\n"
      "  v2 = vget var0\n"
      "  v3 = arg i64 0\n"
      "  v4 = icmp slt v2 v3\n"
      "  jnz v4 b2 b3\n"
      "b2:\n"
      "  v5 = vget var0\n"
      "  v6 = imm i64 1\n"
      "  v7 = add v5 v6\n"
      "  v8 = vset var0 v7\n"
      "  jmp b1\n"
      "b3:\n"
      "  v9 = vget var0\n"
      "  ret v9\n";
  (void)src;
  AirTextProgram *prog = air_text_parse(
      "fn loop_sum i64 (i64)\n"
      "var %acc i64\n"
      "var %i i64\n"
      "entry:\n"
      "  %acc = 0\n"
      "  %i = 0\n"
      "  br loop\n"
      "loop:\n"
      "  br_if slt %i, %0, body, exit\n"
      "body:\n"
      "  %acc = add %acc, %i\n"
      "  %i = add %i, 1\n"
      "  br loop\n"
      "exit:\n"
      "  ret %acc\n", 0, NULL);
  if (prog) {
    AirMachineCode mc3 = {0};
    assert(air_compile(AIR_TARGET_S390X, air_text_function(prog), &mc3));
    assert(mc3.size > 0 && (mc3.size & 1) == 0);
    air_machine_code_dispose(&mc3);
    air_text_free(prog);
  }

  /* 4. Atomics, FP, switch, frame locals, bounds check */
  AirValue v4[] = {
    {.op = AIR_FRAME_ADDR, .type = AIR_I64, .imm = -8},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 10},
    {.op = AIR_STORE, .type = AIR_I64, .a = 0, .b = 1, .aux = 8},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 5},
    {.op = AIR_ATOMIC_RMW, .type = AIR_I64, .a = 0, .b = 3, .aux = 8 | (0 << 4)},
    {.op = AIR_LOAD, .type = AIR_I64, .a = 0, .aux = 8 | (1 << 4)},
    {.op = AIR_ADD, .type = AIR_I64, .a = 4, .b = 5},
  };
  AirBlock b4[] = {{.start = 0, .end = 7, .result = 6, .exit = AIR_RET}};
  AirFunction f4 = {AIR_LITERAL(v4, b4), .frame_size = 16};
  AirMachineCode mc4 = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f4, &mc4, NULL, &err));
  /* Verify csg (0xeb .. 0x30) and stmg (0xeb .. 0x24) were emitted. */
  int found_csg = 0, found_stmg = 0;
  for (size_t i = 0; i + 6 <= mc4.size; i += 2) {
    if (mc4.bytes[i] == 0xeb && mc4.bytes[i + 5] == 0x30) found_csg = 1;
    if (mc4.bytes[i] == 0xeb && mc4.bytes[i + 5] == 0x24) found_stmg = 1;
  }
  assert(found_csg && found_stmg);
  air_machine_code_dispose(&mc4);

  /* 5. Floating point arithmetic & conversions */
  AirValue v5[] = {
    {.op = AIR_ARG, .type = AIR_F64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_F64, .imm = 1},
    {.op = AIR_FADD, .type = AIR_F64, .a = 0, .b = 1},
    {.op = AIR_FMUL, .type = AIR_F64, .a = 2, .b = 0},
    {.op = AIR_F2I, .type = AIR_I64, .a = 3},
  };
  AirBlock b5[] = {{.start = 0, .end = 5, .result = 4, .exit = AIR_RET}};
  uint8_t pf5[2] = {1, 1};
  AirFunction f5 = {AIR_LITERAL(v5, b5), .param_f64 = pf5, .argc = 2};
  AirMachineCode mc5 = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f5, &mc5, NULL, &err));
  assert(be16(mc5.bytes + mc5.size - 2) == 0x07fe || mc5.size > 8);
  air_machine_code_dispose(&mc5);

  /* 6. Regression: AIR_UDIV / AIR_UMOD must copy dividend r12 -> r13 BEFORE
   * lghi r12, 0 (which zeroes the high 64 bits for dlgr r12, b). */
  AirValue v6[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_UDIV, .type = AIR_U64, .a = 0, .b = 1},
    {.op = AIR_UMOD, .type = AIR_U64, .a = 0, .b = 1},
    {.op = AIR_ADD, .type = AIR_U64, .a = 2, .b = 3},
  };
  AirBlock b6[] = {{.start = 0, .end = 5, .result = 4, .exit = AIR_RET}};
  uint8_t pf6[2] = {0, 0};
  AirFunction f6 = {AIR_LITERAL(v6, b6), .param_f64 = pf6, .argc = 2};
  AirMachineCode mc6 = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f6, &mc6, NULL, &err));
  /* Exact byte sequence: lgr r13,r12 (b9 04 00 dc) -> lghi r12,0 (a7 c9 00 00) -> dlgr r12,r1 (b9 87 00 c1) */
  const uint8_t udiv_seq[] = {
    0xb9, 0x04, 0x00, 0xdc,
    0xa7, 0xc9, 0x00, 0x00,
    0xb9, 0x87, 0x00, 0xc1,
  };
  assert(find_bytes(mc6.bytes, mc6.size, udiv_seq, sizeof udiv_seq));
  air_machine_code_dispose(&mc6);
}

#if defined(__linux__)
static void patch_s390x_rel(uint8_t *site, int64_t diff_bytes) {
  assert((diff_bytes & 1) == 0);
  int64_t half = diff_bytes >> 1;
  assert(half >= INT32_MIN && half <= INT32_MAX);
  uint32_t w = (uint32_t)(int32_t)half;
  site[2] = (uint8_t)(w >> 24);
  site[3] = (uint8_t)(w >> 16);
  site[4] = (uint8_t)(w >> 8);
  site[5] = (uint8_t)w;
}

static void write_s_hex_bytes(FILE *fp, const char *sym, const uint8_t *bytes,
                              size_t len) {
  fprintf(fp, "  .globl %s\n  .p2align 2\n%s:\n", sym, sym);
  for (size_t i = 0; i < len; i++) {
    if ((i % 16) == 0) fprintf(fp, "  .byte ");
    fprintf(fp, "0x%02x%s", bytes[i],
            (i + 1 == len || (i % 16) == 15) ? "\n" : ",");
  }
}

static void test_live_qemu_execution(void) {
  const char *qemu = NULL;
  if (access("/usr/sbin/qemu-s390x", X_OK) == 0)
    qemu = "/usr/sbin/qemu-s390x";
  else if (access("/usr/bin/qemu-s390x", X_OK) == 0)
    qemu = "/usr/bin/qemu-s390x";
  if (!qemu) {
    printf("qemu-s390x not found; skipping live execution check\n");
    return;
  }
  if (system("which clang >/dev/null 2>&1 && which ld.lld >/dev/null 2>&1") != 0) {
    printf("clang/ld.lld not found; skipping live execution check\n");
    return;
  }

  /* Function 1: jit_fib_loop(n) -> iterative sum + bitwise + sdiv/smod + udiv/umod + stack local + atomic CAS */
  AirValue vf1[] = {
    /* 0 */ {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    /* 1 */ {.op = AIR_FRAME_ADDR, .type = AIR_I64, .imm = -8},
    /* 2 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 100},
    /* 3 */ {.op = AIR_STORE, .type = AIR_I64, .a = 1, .b = 2, .aux = 8},
    /* 4 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 23},
    /* 5 */ {.op = AIR_ATOMIC_RMW, .type = AIR_I64, .a = 1, .b = 4, .aux = 8 | (0 << 4)}, /* old=100, mem=123 */
    /* 6 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 123},
    /* 7 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 200},
    /* 8 */ {.op = AIR_ATOMIC_CAS, .type = AIR_U64, .a = 1, .b = 6, .c = 7, .aux = 8}, /* old=123, mem=200 */
    /* 9 */ {.op = AIR_LOAD, .type = AIR_I64, .a = 1, .aux = 8 | (1 << 4)}, /* 200 */
    /* 10 */ {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 9}, /* n + 200 = 210 */
    /* 11 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 7},
    /* 12 */ {.op = AIR_SDIV, .type = AIR_I64, .a = 10, .b = 11}, /* 210/7 = 30 */
    /* 13 */ {.op = AIR_SMOD, .type = AIR_I64, .a = 10, .b = 11}, /* 210%7 = 0 */
    /* 14 */ {.op = AIR_ADD, .type = AIR_I64, .a = 12, .b = 13},  /* 30 */
    /* 15 */ {.op = AIR_SUB, .type = AIR_I64, .a = 5, .b = 8},   /* 100 - 123 = -23 */
    /* 16 */ {.op = AIR_ADD, .type = AIR_I64, .a = 14, .b = 15}, /* 7 */
    /* Regression: AIR_UDIV / AIR_UMOD with dividend in r12 (including high-bit U64).
     * 0x8000000000000005ULL / 0x1000000000000000ULL = 8, rem = 5; 215 / 10 = 21, 215 % 10 = 5.
     * 8 + 5 + 21 + 5 - 39 = 0 so jit_fn1(10) stays 7 iff all 4 unsigned ops are exact. */
    /* 17 */ {.op = AIR_IMM, .type = AIR_U64, .imm = 0x8000000000000005ULL},
    /* 18 */ {.op = AIR_IMM, .type = AIR_U64, .imm = 0x1000000000000000ULL},
    /* 19 */ {.op = AIR_UDIV, .type = AIR_U64, .a = 17, .b = 18}, /* 8 */
    /* 20 */ {.op = AIR_UMOD, .type = AIR_U64, .a = 17, .b = 18}, /* 5 */
    /* 21 */ {.op = AIR_IMM, .type = AIR_U64, .imm = 5},
    /* 22 */ {.op = AIR_ADD, .type = AIR_U64, .a = 10, .b = 21},  /* 215 */
    /* 23 */ {.op = AIR_IMM, .type = AIR_U64, .imm = 10},
    /* 24 */ {.op = AIR_UDIV, .type = AIR_U64, .a = 22, .b = 23}, /* 21 */
    /* 25 */ {.op = AIR_UMOD, .type = AIR_U64, .a = 22, .b = 23}, /* 5 */
    /* 26 */ {.op = AIR_ADD, .type = AIR_I64, .a = 19, .b = 20},  /* 13 */
    /* 27 */ {.op = AIR_ADD, .type = AIR_I64, .a = 24, .b = 25},  /* 26 */
    /* 28 */ {.op = AIR_ADD, .type = AIR_I64, .a = 26, .b = 27},  /* 39 */
    /* 29 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 39},
    /* 30 */ {.op = AIR_SUB, .type = AIR_I64, .a = 28, .b = 29},  /* 0 */
    /* 31 */ {.op = AIR_ADD, .type = AIR_I64, .a = 16, .b = 30},  /* 7 */
  };
  /* For n = 10: (10+200)/7 = 30, (10+200)%7 = 0, 30 + 0 + (-23) + 0 = 7 */
  AirBlock bf1[] = {{.start = 0, .end = 32, .result = 31, .exit = AIR_RET}};
  uint8_t pff1[1] = {0};
  AirFunction fn1 = {AIR_LITERAL(vf1, bf1), .param_f64 = pff1, .argc = 1, .frame_size = 16};
  AirMachineCode mc1 = {0};
  assert(air_compile(AIR_TARGET_S390X, &fn1, &mc1));

  /* Function 2: jit_switch_sum(a0..a6) -> tests 7 int args (5 reg + 2 stack) + switch jump table */
  AirValue vf2[] = {
    /* block 0 (0..8) */
    /* 0 */ {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    /* 1 */ {.op = AIR_ARG, .type = AIR_I64, .imm = 1},
    /* 2 */ {.op = AIR_ARG, .type = AIR_I64, .imm = 2},
    /* 3 */ {.op = AIR_ARG, .type = AIR_I64, .imm = 3},
    /* 4 */ {.op = AIR_ARG, .type = AIR_I64, .imm = 4},
    /* 5 */ {.op = AIR_ARG, .type = AIR_I64, .imm = 5}, /* stack arg0 */
    /* 6 */ {.op = AIR_ARG, .type = AIR_I64, .imm = 6}, /* stack arg1 */
    /* 7 */ {.op = AIR_ADD, .type = AIR_I64, .a = 5, .b = 6},
    /* 8 */ {.op = AIR_VSET, .type = AIR_I64, .a = 7, .imm = 0},
    /* block 1 (9..11): case 0 */
    /* 9 */ {.op = AIR_VGET, .type = AIR_I64, .imm = 0},
    /* 10 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 1},
    /* 11 */ {.op = AIR_ADD, .type = AIR_I64, .a = 9, .b = 10},
    /* block 2 (12..14): case 1 */
    /* 12 */ {.op = AIR_VGET, .type = AIR_I64, .imm = 0},
    /* 13 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 2},
    /* 14 */ {.op = AIR_ADD, .type = AIR_I64, .a = 12, .b = 13},
    /* block 3 (15..17): case 2 */
    /* 15 */ {.op = AIR_VGET, .type = AIR_I64, .imm = 0},
    /* 16 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 3},
    /* 17 */ {.op = AIR_ADD, .type = AIR_I64, .a = 15, .b = 16},
    /* block 4 (18..20): case 3 */
    /* 18 */ {.op = AIR_VGET, .type = AIR_I64, .imm = 0},
    /* 19 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 4},
    /* 20 */ {.op = AIR_ADD, .type = AIR_I64, .a = 18, .b = 19},
    /* block 5 (21..22): default */
    /* 21 */ {.op = AIR_VGET, .type = AIR_I64, .imm = 0},
    /* 22 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 99},
  };
  AirVar vars2[1] = {{.type = AIR_I64}};
  AirSwitchCase sc2[] = {
    {.key = 0, .block = 1, .span = 0},
    {.key = 1, .block = 2, .span = 0},
    {.key = 2, .block = 3, .span = 0},
    {.key = 3, .block = 4, .span = 0},
  };
  AirSwitch sw2[] = {{.start = 0, .count = 4, .default_block = 5}};
  AirBlock bf2[] = {
    {.start = 0, .end = 9, .result = 0, .target = 0, .exit = AIR_SWITCH},
    {.start = 9, .end = 12, .result = 11, .exit = AIR_RET},
    {.start = 12, .end = 15, .result = 14, .exit = AIR_RET},
    {.start = 15, .end = 18, .result = 17, .exit = AIR_RET},
    {.start = 18, .end = 21, .result = 20, .exit = AIR_RET},
    {.start = 21, .end = 23, .result = 22, .exit = AIR_RET},
  };
  uint8_t pff2[7] = {0};
  AirFunction fn2 = {
    AIR_LITERAL(vf2, bf2),
    .switches = sw2, .nswitches = 1,
    .switch_cases = sc2, .nswitch_cases = 4,
    .vars = vars2, .nvars = 1,
    .param_f64 = pff2, .argc = 7,
  };
  AirMachineCode mc2 = {0};
  assert(air_compile(AIR_TARGET_S390X, &fn2, &mc2));

  /* Function 3: jit_fp_test() -> i2f, fadd, fmul, fdiv, f2i */
  AirValue vf3[] = {
    {.op = AIR_IMM, .type = AIR_I64, .imm = 6},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 4},
    {.op = AIR_I2F, .type = AIR_F64, .a = 0},
    {.op = AIR_I2F, .type = AIR_F64, .a = 1},
    {.op = AIR_FADD, .type = AIR_F64, .a = 2, .b = 3}, /* 10.0 */
    {.op = AIR_FMUL, .type = AIR_F64, .a = 4, .b = 2}, /* 60.0 */
    {.op = AIR_FDIV, .type = AIR_F64, .a = 5, .b = 3}, /* 15.0 */
    {.op = AIR_F2I, .type = AIR_I64, .a = 6},          /* 15 */
  };
  AirBlock bf3[] = {{.start = 0, .end = 8, .result = 7, .exit = AIR_RET}};
  AirFunction fn3 = {AIR_LITERAL(vf3, bf3)};
  AirMachineCode mc3 = {0};
  assert(air_compile(AIR_TARGET_S390X, &fn3, &mc3));

  /* Function 4a: jit_helper(i64 a, f64 b, u64 c) -> u2f, fconvert(f64->f32->f64), fadd, f2u */
  AirValue vh[] = {
    /* 0 */ {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    /* 1 */ {.op = AIR_ARG, .type = AIR_F64, .imm = 1},
    /* 2 */ {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
    /* 3 */ {.op = AIR_U2F, .type = AIR_F64, .a = 2},
    /* 4 */ {.op = AIR_FCONVERT, .type = AIR_F32, .a = 1},
    /* 5 */ {.op = AIR_FCONVERT, .type = AIR_F64, .a = 4},
    /* 6 */ {.op = AIR_FADD, .type = AIR_F64, .a = 3, .b = 5},
    /* 7 */ {.op = AIR_F2U, .type = AIR_U64, .a = 6},
    /* 8 */ {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 7},
  };
  AirBlock bh[] = {{.start = 0, .end = 9, .result = 8, .exit = AIR_RET}};
  uint8_t pfh[3] = {0, 1, 0};
  AirFunction fnh = {AIR_LITERAL(vh, bh), .param_f64 = pfh, .argc = 3};
  AirMachineCode mch = {0};
  assert(air_compile(AIR_TARGET_S390X, &fnh, &mch));

  /* Function 4b: jit_fn4(buf) -> CALL, DATA_ADDR (odd addend), narrow load/store, BITOP, 1B/2B atomics */
  AirValue vf4[] = {
    /* 0 */ {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    /* 1 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 5},
    /* 2 */ {.op = AIR_IMM, .type = AIR_F64, .imm = 0x400c000000000000ULL}, /* 3.5 */
    /* 3 */ {.op = AIR_IMM, .type = AIR_U64, .imm = 4},
    /* 4 */ {.op = AIR_DATA_ADDR, .type = AIR_U64, .aux = 1, .imm = 0}, /* jit_helper */
    /* 5 */ {.op = AIR_CALL, .type = AIR_I64, .a = 4, .aux = 0},        /* 12 */
    /* 6 */ {.op = AIR_DATA_ADDR, .type = AIR_U64, .aux = 0, .imm = 1}, /* data0 + 1 (odd) */
    /* 7 */ {.op = AIR_LOAD, .type = AIR_I64, .a = 6, .aux = 1},         /* 0x22 = 34 */
    /* 8 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 3},
    /* 9 */ {.op = AIR_ADD, .type = AIR_I64, .a = 6, .b = 8},           /* data0 + 4 */
    /* 10 */ {.op = AIR_LOAD, .type = AIR_I64, .a = 9, .aux = 1 | (1 << 4)}, /* -128 */
    /* 11 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 0xAB},
    /* 12 */ {.op = AIR_STORE, .type = AIR_I64, .a = 0, .b = 11, .aux = 1},
    /* 13 */ {.op = AIR_LOAD, .type = AIR_I64, .a = 0, .aux = 1},            /* 171 */
    /* 14 */ {.op = AIR_LOAD, .type = AIR_I64, .a = 0, .aux = 1 | (1 << 4)}, /* -85 */
    /* 15 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 2},
    /* 16 */ {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 15},
    /* 17 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 0xFFF0},
    /* 18 */ {.op = AIR_STORE, .type = AIR_I64, .a = 16, .b = 17, .aux = 2},
    /* 19 */ {.op = AIR_LOAD, .type = AIR_I64, .a = 16, .aux = 2 | (1 << 4)}, /* -16 */
    /* 20 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 4},
    /* 21 */ {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 20},
    /* 22 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 0xFFFFFFFAULL},
    /* 23 */ {.op = AIR_STORE, .type = AIR_I64, .a = 21, .b = 22, .aux = 4},
    /* 24 */ {.op = AIR_LOAD, .type = AIR_I64, .a = 21, .aux = 4 | (1 << 4)}, /* -6 */
    /* 25 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 8},
    /* 26 */ {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 25},
    /* 27 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
    /* 28 */ {.op = AIR_STORE, .type = AIR_I64, .a = 26, .b = 27, .aux = 8},
    /* 29 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 3},
    /* 30 */ {.op = AIR_BITOP, .type = AIR_I64, .a = 26, .b = 29, .aux = (1 << 1) | 0}, /* Bts -> 0 */
    /* 31 */ {.op = AIR_BITOP, .type = AIR_I64, .a = 26, .b = 29, .aux = (0 << 1) | 0}, /* Bt  -> 1 */
    /* 32 */ {.op = AIR_BITOP, .type = AIR_I64, .a = 26, .b = 29, .aux = (3 << 1) | 0}, /* Btc -> 1 */
    /* 33 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 5},
    /* 34 */ {.op = AIR_BITOP, .type = AIR_I64, .a = 26, .b = 33, .aux = (1 << 1) | 1}, /* LBts -> 0 */
    /* 35 */ {.op = AIR_BITOP, .type = AIR_I64, .a = 26, .b = 33, .aux = (2 << 1) | 0}, /* Btr -> 1 */
    /* 36 */ {.op = AIR_LOAD, .type = AIR_I64, .a = 26, .aux = 8},            /* 0 */
    /* 37 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 16},
    /* 38 */ {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 37},
    /* 39 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 16},
    /* 40 */ {.op = AIR_STORE, .type = AIR_I64, .a = 38, .b = 39, .aux = 1},
    /* 41 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 5},
    /* 42 */ {.op = AIR_ATOMIC_RMW, .type = AIR_I64, .a = 38, .b = 41, .aux = 1 | (0 << 4)}, /* 16 */
    /* 43 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 21},
    /* 44 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 9},
    /* 45 */ {.op = AIR_ATOMIC_CAS, .type = AIR_U64, .a = 38, .b = 43, .c = 44, .aux = 1},    /* 21 */
    /* 46 */ {.op = AIR_LOAD, .type = AIR_I64, .a = 38, .aux = 1},            /* 9 */
    /* 47 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 18},
    /* 48 */ {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 47},
    /* 49 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 256},
    /* 50 */ {.op = AIR_STORE, .type = AIR_I64, .a = 48, .b = 49, .aux = 2},
    /* 51 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 7},
    /* 52 */ {.op = AIR_ATOMIC_RMW, .type = AIR_I64, .a = 48, .b = 51, .aux = 2 | (0 << 4)}, /* 256 */
    /* 53 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 263},
    /* 54 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 12},
    /* 55 */ {.op = AIR_ATOMIC_CAS, .type = AIR_U64, .a = 48, .b = 53, .c = 54, .aux = 2},    /* 263 */
    /* 56 */ {.op = AIR_LOAD, .type = AIR_I64, .a = 48, .aux = 2},            /* 12 */
    /* Sum checked outputs: 12+34-128+171-85-16-6 + 0+1+1+0+1+0 + 16+21+9+256+263+12 = 562 */
    /* 57 */ {.op = AIR_ADD, .type = AIR_I64, .a = 5, .b = 7},
    /* 58 */ {.op = AIR_ADD, .type = AIR_I64, .a = 57, .b = 10},
    /* 59 */ {.op = AIR_ADD, .type = AIR_I64, .a = 58, .b = 13},
    /* 60 */ {.op = AIR_ADD, .type = AIR_I64, .a = 59, .b = 14},
    /* 61 */ {.op = AIR_ADD, .type = AIR_I64, .a = 60, .b = 19},
    /* 62 */ {.op = AIR_ADD, .type = AIR_I64, .a = 61, .b = 24},
    /* 63 */ {.op = AIR_ADD, .type = AIR_I64, .a = 62, .b = 30},
    /* 64 */ {.op = AIR_ADD, .type = AIR_I64, .a = 63, .b = 31},
    /* 65 */ {.op = AIR_ADD, .type = AIR_I64, .a = 64, .b = 32},
    /* 66 */ {.op = AIR_ADD, .type = AIR_I64, .a = 65, .b = 34},
    /* 67 */ {.op = AIR_ADD, .type = AIR_I64, .a = 66, .b = 35},
    /* 68 */ {.op = AIR_ADD, .type = AIR_I64, .a = 67, .b = 36},
    /* 69 */ {.op = AIR_ADD, .type = AIR_I64, .a = 68, .b = 42},
    /* 70 */ {.op = AIR_ADD, .type = AIR_I64, .a = 69, .b = 45},
    /* 71 */ {.op = AIR_ADD, .type = AIR_I64, .a = 70, .b = 46},
    /* 72 */ {.op = AIR_ADD, .type = AIR_I64, .a = 71, .b = 52},
    /* 73 */ {.op = AIR_ADD, .type = AIR_I64, .a = 72, .b = 55},
    /* 74 */ {.op = AIR_ADD, .type = AIR_I64, .a = 73, .b = 56},
    /* 75 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 562},
    /* 76 */ {.op = AIR_ICMP, .type = AIR_I64, .a = 74, .b = 75, .aux = AIR_CC_EQ},
    /* 77 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 100},
    /* 78 */ {.op = AIR_IMM, .type = AIR_I64, .imm = 1},
    /* 79 */ {.op = AIR_SELECT, .type = AIR_I64, .a = 76, .b = 77, .c = 78},
  };
  AirCallArg cargs4[] = {
    {.val = 1, .is_f64 = 0},
    {.val = 2, .is_f64 = 1},
    {.val = 3, .is_f64 = 0},
  };
  AirCall calls4[] = {{.arg_start = 0, .nargs = 3, .ret_f64 = 0, .is_vararg = 0, .is_short = 0}};
  AirBlock bf4[] = {{.start = 0, .end = 80, .result = 79, .exit = AIR_RET}};
  uint8_t pff4[1] = {0};
  AirFunction fn4 = {
    AIR_LITERAL(vf4, bf4),
    .calls = calls4, .ncalls = 1,
    .call_args = cargs4, .ncall_args = 3,
    .param_f64 = pff4, .argc = 1,
  };
  AirMachineCode mc4 = {0};
  AirRelocs rel4 = {0};
  assert(air_compile_relocatable(AIR_TARGET_S390X, &fn4, &mc4, &rel4));
  assert(rel4.count >= 2);

  /* Pack jit_fn4 | pad-to-8 | jit_helper | pad-to-8 | jit_data0 in one blob
   * so AIR_RELOC_S390X_REL offsets are exact and resolved via patch_s390x_rel. */
  static const uint8_t jit_data0[6] = {0x11, 0x22, 0xff, 0xfe, 0x80, 0x01};
  size_t off_fn4 = 0;
  size_t off_helper = (mc4.size + 7u) & ~(size_t)7u;
  size_t off_data0 = (off_helper + mch.size + 7u) & ~(size_t)7u;
  size_t blob_len = off_data0 + sizeof jit_data0;
  uint8_t *blob = calloc(1, blob_len);
  assert(blob != NULL);
  memcpy(blob + off_fn4, mc4.bytes, mc4.size);
  memcpy(blob + off_helper, mch.bytes, mch.size);
  memcpy(blob + off_data0, jit_data0, sizeof jit_data0);
  for (size_t i = 0; i < rel4.count; i++) {
    assert(rel4.items[i].kind == AIR_RELOC_S390X_REL);
    size_t target = rel4.items[i].id == 0 ? off_data0 : off_helper;
    patch_s390x_rel(blob + rel4.items[i].site,
                    (int64_t)target + rel4.items[i].addend - (int64_t)rel4.items[i].site);
  }

  char dir_tmpl[] = "/tmp/air_s390x_XXXXXX";
  char *dir = mkdtemp(dir_tmpl);
  assert(dir != NULL);
  char spath[256], opath[256], bpath[256];
  snprintf(spath, sizeof spath, "%s/prog.s", dir);
  snprintf(opath, sizeof opath, "%s/prog.o", dir);
  snprintf(bpath, sizeof bpath, "%s/prog", dir);

  FILE *fp = fopen(spath, "w");
  assert(fp != NULL);
  fprintf(fp,
          "  .text\n"
          "  .globl _start\n"
          "_start:\n"
          "  aghi %%r15, -200\n"
          "  # Call jit_fn1(10) -> expect 7\n"
          "  lghi %%r2, 10\n"
          "  brasl %%r14, jit_fn1\n"
          "  lgr %%r7, %%r2\n"
          "  # Call jit_fn2(2, 0, 0, 0, 0, 11, 17) -> switch(2) => 11+17+3 = 31\n"
          "  lghi %%r2, 2\n"
          "  lghi %%r3, 0\n"
          "  lghi %%r4, 0\n"
          "  lghi %%r5, 0\n"
          "  lghi %%r6, 0\n"
          "  lghi %%r1, 11\n"
          "  stg %%r1, 160(%%r15)\n"
          "  lghi %%r1, 17\n"
          "  stg %%r1, 168(%%r15)\n"
          "  brasl %%r14, jit_fn2\n"
          "  agr %%r7, %%r2\n"
          "  # Call jit_fn3() -> expect 15\n"
          "  brasl %%r14, jit_fn3\n"
          "  agr %%r7, %%r2\n"
          "  # Call jit_fn4(sp+160) -> expect 100\n"
          "  la %%r2, 160(%%r15)\n"
          "  brasl %%r14, jit_blob\n"
          "  agr %%r2, %%r7\n"
          "  # Total = 7 + 31 + 15 + 100 = 153\n"
          "  lghi %%r1, 1\n"
          "  svc 0\n");
  write_s_hex_bytes(fp, "jit_fn1", mc1.bytes, mc1.size);
  write_s_hex_bytes(fp, "jit_fn2", mc2.bytes, mc2.size);
  write_s_hex_bytes(fp, "jit_fn3", mc3.bytes, mc3.size);
  write_s_hex_bytes(fp, "jit_blob", blob, blob_len);
  fclose(fp);

  char cmd[2048];
  snprintf(cmd, sizeof cmd,
           "clang --target=s390x-linux-gnu -march=z10 -c %s -o %s && "
           "ld.lld -static -o %s %s",
           spath, opath, bpath, opath);
  assert(system(cmd) == 0);

  snprintf(cmd, sizeof cmd, "%s %s", qemu, bpath);
  int status = system(cmd);
  assert(WIFEXITED(status));
  int rc = WEXITSTATUS(status);
  printf("live qemu-s390x execution returned %d (expected 153)\n", rc);
  assert(rc == 153);

  remove(spath);
  remove(opath);
  remove(bpath);
  rmdir(dir);
  free(blob);
  air_relocs_dispose(&rel4);
  air_machine_code_dispose(&mc4);
  air_machine_code_dispose(&mch);
  air_machine_code_dispose(&mc1);
  air_machine_code_dispose(&mc2);
  air_machine_code_dispose(&mc3);
}

static void test_raw_asm_and_pins(void) {
  /* Verify air_can_schedule() bypasses scheduling for inline asm / pins. */
  AirFunction chk = {0};
  assert(air_can_schedule(&chk) == 1);
  chk.nasms = 1;
  assert(air_can_schedule(&chk) == 0);
  chk.nasms = 0;
  chk.npins = 1;
  assert(air_can_schedule(&chk) == 0);

  /* 1. AIR_RAW_ASM + AIR_PIN_SET / AIR_PIN_GET / AIR_PIN_ADDR on callee-saved %r8.
   * Inline asm: aghi %r8, 7 (0xa7 0x8b 0x00 0x07).
   * Returns PIN_GET(%r8) + *(uint64_t *)PIN_ADDR(0) == 2 * (x + 7). */
  uint8_t asm_bytes[4] = {0xa7, 0x8b, 0x00, 0x07};
  AirRawAsm ra = {.bytes = asm_bytes, .len = 4, .reloc_start = 5, .nrelocs = 1};
  AirValue vp[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_PIN_SET, .type = AIR_I64, .a = 0, .aux = 8},
    {.op = AIR_RAW_ASM, .type = AIR_I64, .aux = 0},
    {.op = AIR_PIN_GET, .type = AIR_I64, .aux = 8},
    {.op = AIR_PIN_ADDR, .type = AIR_I64, .aux = 0},
    {.op = AIR_LOAD, .type = AIR_I64, .a = 4, .aux = 8},
    {.op = AIR_ADD, .type = AIR_I64, .a = 3, .b = 5},
  };
  AirBlock bp[] = {{.start = 0, .end = 7, .result = 6, .exit = AIR_RET}};
  uint8_t pfp[1] = {0};
  AirFunction fp_fn = {
    AIR_LITERAL(vp, bp),
    .asms = &ra, .nasms = 1,
    .param_f64 = pfp, .argc = 1,
    .npins = 1, .pin_regs = {8},
  };
  AirMachineCode mcp = {0};
  AirRelocs relp = {0};
  AirCompileError err = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &fp_fn, &mcp, &relp, &err));
  assert(mcp.size > 0 && (mcp.size & 1u) == 0);
  assert(ra.emit_off < mcp.size);
  assert(memcmp(mcp.bytes + ra.emit_off, asm_bytes, 4) == 0);
  assert(relp.count == 1);
  assert(relp.items[0].kind == AIR_RELOC_RAW);
  assert(relp.items[0].site == ra.emit_off);
  assert(relp.items[0].id == 5);
  assert(relp.items[0].count == 1);
  air_relocs_dispose(&relp);

  /* Reject odd-length (unaligned) s390x inline assembly. */
  ra.len = 3;
  AirMachineCode mc_bad = {0};
  AirRelocs rel_bad = {0};
  assert(!air_compile_detailed(AIR_TARGET_S390X, &fp_fn, &mc_bad, &rel_bad, &err));
  air_machine_code_dispose(&mc_bad);
  air_relocs_dispose(&rel_bad);
  ra.len = 4;

  /* Reject pinning reserved/scratch registers (r0, r1, r11, r12, r13, r14, r15). */
  const int bad_regs[] = {0, 1, 11, 12, 13, 14, 15};
  for (size_t i = 0; i < sizeof bad_regs / sizeof *bad_regs; i++) {
    fp_fn.pin_regs[0] = bad_regs[i];
    assert(!air_compile_detailed(AIR_TARGET_S390X, &fp_fn, &mc_bad, &rel_bad, &err));
    air_machine_code_dispose(&mc_bad);
    air_relocs_dispose(&rel_bad);
  }
  fp_fn.pin_regs[0] = 8;

  /* 2. Callee-saved (%r8) + caller-saved (%r4) pins preserved across AIR_CALL.
   * jit_pin_call(x, clobber_fn):
   *   %r4 = x + 3; %r8 = x + 5; r = clobber_fn(x); return r + %r4 + %r8.
   * For x = 10 and clobber_fn(x) = x + 1 (clobbering %r3/%r4/%r5):
   *   11 + 13 + 15 = 39. */
  AirValue vc[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_I64, .imm = 1},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 3},
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 2},
    {.op = AIR_PIN_SET, .type = AIR_I64, .a = 3, .aux = 4},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 5},
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 5},
    {.op = AIR_PIN_SET, .type = AIR_I64, .a = 6, .aux = 8},
    {.op = AIR_CALL, .type = AIR_I64, .a = 1, .aux = 0},
    {.op = AIR_PIN_GET, .type = AIR_I64, .aux = 4},
    {.op = AIR_PIN_GET, .type = AIR_I64, .aux = 8},
    {.op = AIR_ADD, .type = AIR_I64, .a = 8, .b = 9},
    {.op = AIR_ADD, .type = AIR_I64, .a = 11, .b = 10},
  };
  AirCall callc = {.arg_start = 0, .nargs = 1};
  AirCallArg cargc = {.val = 0, .is_f64 = 0};
  AirBlock bc[] = {{.start = 0, .end = 13, .result = 12, .exit = AIR_RET}};
  uint8_t pfc[2] = {0, 0};
  AirFunction fc = {
    AIR_LITERAL(vc, bc),
    .calls = &callc, .ncalls = 1, .call_args = &cargc, .ncall_args = 1,
    .param_f64 = pfc, .argc = 2,
    .npins = 2, .pin_regs = {8, 4},
  };
  AirMachineCode mcc = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &fc, &mcc, NULL, &err));

#if defined(__linux__)
  const char *qemu = NULL;
  if (access("/usr/sbin/qemu-s390x", X_OK) == 0) qemu = "/usr/sbin/qemu-s390x";
  else if (access("/usr/bin/qemu-s390x", X_OK) == 0) qemu = "/usr/bin/qemu-s390x";
  if (qemu && system("command -v clang >/dev/null 2>&1 && command -v ld.lld >/dev/null 2>&1") == 0) {
    char dir_tmpl[] = "/tmp/air_s390x_pin_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    assert(dir != NULL);
    char spath[256], opath[256], bpath[256];
    snprintf(spath, sizeof spath, "%s/pin.s", dir);
    snprintf(opath, sizeof opath, "%s/pin.o", dir);
    snprintf(bpath, sizeof bpath, "%s/pin", dir);

    FILE *fp = fopen(spath, "w");
    assert(fp != NULL);
    fprintf(fp,
            "  .text\n"
            "  .globl _start\n"
            "_start:\n"
            "  aghi %%r15, -200\n"
            "  # Save sentinel in callee-saved %%r8 to verify prologue/epilogue preservation\n"
            "  lghi %%r8, 77\n"
            "  lghi %%r2, 10\n"
            "  brasl %%r14, jit_pin_asm\n"
            "  # Expect 2*(10+7) = 34, and %%r8 still 77\n"
            "  lgr %%r7, %%r2\n"
            "  cghi %%r8, 77\n"
            "  je .Lpin_ok1\n"
            "  lghi %%r2, 200\n"
            "  lghi %%r1, 1\n"
            "  svc 0\n"
            ".Lpin_ok1:\n"
            "  lghi %%r2, 10\n"
            "  larl %%r3, clobber_fn\n"
            "  brasl %%r14, jit_pin_call\n"
            "  # Expect 39, and %%r8 still 77; total = 34 + 39 = 73\n"
            "  cghi %%r8, 77\n"
            "  je .Lpin_ok2\n"
            "  lghi %%r2, 201\n"
            "  lghi %%r1, 1\n"
            "  svc 0\n"
            ".Lpin_ok2:\n"
            "  agr %%r2, %%r7\n"
            "  lghi %%r1, 1\n"
            "  svc 0\n"
            "  .p2align 2\n"
            "clobber_fn:\n"
            "  aghi %%r2, 1\n"
            "  lghi %%r3, 999\n"
            "  lghi %%r4, 999\n"
            "  lghi %%r5, 999\n"
            "  br %%r14\n");
    write_s_hex_bytes(fp, "jit_pin_asm", mcp.bytes, mcp.size);
    write_s_hex_bytes(fp, "jit_pin_call", mcc.bytes, mcc.size);
    fclose(fp);

    char cmd[2048];
    snprintf(cmd, sizeof cmd,
             "clang --target=s390x-linux-gnu -march=z10 -c %s -o %s && "
             "ld.lld -static -o %s %s",
             spath, opath, bpath, opath);
    assert(system(cmd) == 0);

    snprintf(cmd, sizeof cmd, "%s %s", qemu, bpath);
    int status = system(cmd);
    assert(WIFEXITED(status));
    int rc = WEXITSTATUS(status);
    printf("live qemu-s390x raw_asm+pins execution returned %d (expected 73)\n", rc);
    assert(rc == 73);

    remove(spath);
    remove(opath);
    remove(bpath);
    rmdir(dir);
  }
#endif

  air_machine_code_dispose(&mcc);
  air_machine_code_dispose(&mcp);
}
#endif

static void test_scalar_encoding_and_qemu(void) {
  AirCompileError err = {0};
  uint8_t pf2[2] = {0, 0};
  uint8_t pf1[1] = {0};

  /* 1. AIR_MEMORY copy mode (128B): emits MVC (0xd2 0x7f ...) and compact reverse loop. */
  AirValue vc128[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0), .type = AIR_U64, .a = 0, .b = 1, .imm = 128},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
  };
  AirBlock bc128[] = {{.start = 0, .end = 4, .result = 3, .exit = AIR_RET}};
  AirFunction fc128 = {AIR_LITERAL(vc128, bc128), .param_f64 = pf2, .argc = 2};
  AirMachineCode mc_cpy128 = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &fc128, &mc_cpy128, NULL, &err));
  const uint8_t mvc128_hdr[] = {0xd2, 0x7f};
  assert(find_bytes(mc_cpy128.bytes, mc_cpy128.size, mvc128_hdr, 2));
  assert(mc_cpy128.size < 200); /* Was >3000B before MVC! */

  /* Also compile 1-byte and 32-byte MEMCPY_SMALL for live overlap tests. */
  AirValue vc1[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0), .type = AIR_U64, .a = 0, .b = 1, .imm = 1},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
  };
  AirFunction fc1 = {AIR_LITERAL(vc1, bc128), .param_f64 = pf2, .argc = 2};
  AirMachineCode mc_cpy1 = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &fc1, &mc_cpy1, NULL, &err));
  const uint8_t mvc1_hdr[] = {0xd2, 0x00};
  assert(find_bytes(mc_cpy1.bytes, mc_cpy1.size, mvc1_hdr, 2));

  AirValue vc32[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0), .type = AIR_U64, .a = 0, .b = 1, .imm = 32},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
  };
  AirFunction fc32 = {AIR_LITERAL(vc32, bc128), .param_f64 = pf2, .argc = 2};
  AirMachineCode mc_cpy32 = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &fc32, &mc_cpy32, NULL, &err));
  const uint8_t mvc32_hdr[] = {0xd2, 0x1f};
  assert(find_bytes(mc_cpy32.bytes, mc_cpy32.size, mvc32_hdr, 2));

  /* 2. AIR_MEMORY fill mode byte=0 (37B, 128B): emits XC (0xd7). */
  AirValue vz37[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_MEMORY, .type = AIR_U64, .a = 0, .aux = air_memory_aux(AIR_MEM_FILL_BYTE, 0), .imm = 37},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
  };
  AirBlock bz37[] = {{.start = 0, .end = 3, .result = 2, .exit = AIR_RET}};
  AirFunction fz37 = {AIR_LITERAL(vz37, bz37), .param_f64 = pf1, .argc = 1};
  AirMachineCode mc_zero37 = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &fz37, &mc_zero37, NULL, &err));
  const uint8_t xc37_hdr[] = {0xd7, 0x24};
  assert(find_bytes(mc_zero37.bytes, mc_zero37.size, xc37_hdr, 2));
  assert(mc_zero37.size < 120);

  /* 3. AIR_MEMORY fill mode byte=0xa5 (37B and 1B): emits MVI (0x92 0xa5) + overlapping MVC (0xd2 0x23). */
  AirValue vf37[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_MEMORY, .type = AIR_U64, .a = 0, .aux = air_memory_aux(AIR_MEM_FILL_BYTE, 0xa5), .imm = 37},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
  };
  AirFunction ff37 = {AIR_LITERAL(vf37, bz37), .param_f64 = pf1, .argc = 1};
  AirMachineCode mc_fill37 = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &ff37, &mc_fill37, NULL, &err));
  const uint8_t mvi_a5[] = {0x92, 0xa5};
  const uint8_t mvc36_hdr[] = {0xd2, 0x23};
  assert(find_bytes(mc_fill37.bytes, mc_fill37.size, mvi_a5, 2));
  assert(find_bytes(mc_fill37.bytes, mc_fill37.size, mvc36_hdr, 2));
  assert(mc_fill37.size < 120);

  AirValue vf1[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_MEMORY, .type = AIR_U64, .a = 0, .aux = air_memory_aux(AIR_MEM_FILL_BYTE, 0x5a), .imm = 1},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
  };
  AirFunction ff1 = {AIR_LITERAL(vf1, bz37), .param_f64 = pf1, .argc = 1};
  AirMachineCode mc_fill1 = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &ff1, &mc_fill1, NULL, &err));
  const uint8_t mvi_5a[] = {0x92, 0x5a};
  assert(find_bytes(mc_fill1.bytes, mc_fill1.size, mvi_5a, 2));

  /* 4. AIR_MEMORY compare mode (37B, 128B): emits CLC (0xd5). */
  AirValue vm37[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COMPARE_DIFFERENT, 0), .type = AIR_I64, .a = 0, .b = 1, .imm = 37},
  };
  AirBlock bm37[] = {{.start = 0, .end = 3, .result = 2, .exit = AIR_RET}};
  AirFunction fm37 = {AIR_LITERAL(vm37, bm37), .param_f64 = pf2, .argc = 2};
  AirMachineCode mc_cmp37 = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &fm37, &mc_cmp37, NULL, &err));
  const uint8_t clc37_hdr[] = {0xd5, 0x24};
  assert(find_bytes(mc_cmp37.bytes, mc_cmp37.size, clc37_hdr, 2));
  assert(mc_cmp37.size < 120);

  AirValue vm128[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COMPARE_DIFFERENT, 0), .type = AIR_I64, .a = 0, .b = 1, .imm = 128},
  };
  AirFunction fm128 = {AIR_LITERAL(vm128, bm37), .param_f64 = pf2, .argc = 2};
  AirMachineCode mc_cmp128 = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &fm128, &mc_cmp128, NULL, &err));
  const uint8_t clc128_hdr[] = {0xd5, 0x7f};
  assert(find_bytes(mc_cmp128.bytes, mc_cmp128.size, clc128_hdr, 2));
  assert(mc_cmp128.size < 120);

  /* Keep the F32 ABI cases distinct from the conversion threshold. */
  AirValue cast_f32[] = {
    {.op = AIR_ARG, .type = AIR_F32, .imm = 0},
    {.op = AIR_F2U, .type = AIR_U64, .a = 0},
  };
  AirBlock cast_f32_b[] = {{.start = 0, .end = 2, .result = 1, .exit = AIR_RET}};
  uint8_t float_args[5] = {1, 1, 1, 1, 1};
  AirFunction fcast = {AIR_LITERAL(cast_f32, cast_f32_b), .param_f64 = float_args, .argc = 1};
  AirMachineCode mc_f32 = {0}, mc_f32_homed = {0}, mc_f32_stack = {0}, mc_f32_bits = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &fcast, &mc_f32, NULL, &err));
  fcast.is_vararg = 1; /* Force the incoming FPR to be saved to a home. */
  assert(air_compile_detailed(AIR_TARGET_S390X, &fcast, &mc_f32_homed, NULL, &err));
  fcast.is_vararg = 0;
  fcast.argc = 5; /* The fifth short float arrives right-justified on the stack. */
  cast_f32[0].imm = 4;
  assert(air_compile_detailed(AIR_TARGET_S390X, &fcast, &mc_f32_stack, NULL, &err));

  AirValue cast_bits[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_BITCAST_I2F, .type = AIR_F32, .a = 0},
    {.op = AIR_F2U, .type = AIR_U64, .a = 1},
  };
  AirBlock cast_bits_b[] = {{.start = 0, .end = 3, .result = 2, .exit = AIR_RET}};
  AirFunction fbits = {AIR_LITERAL(cast_bits, cast_bits_b), .param_f64 = pf1, .argc = 1};
  assert(air_compile_detailed(AIR_TARGET_S390X, &fbits, &mc_f32_bits, NULL, &err));
  const uint8_t f32_split[] = {0x5f, 0x00, 0x00, 0x00}; /* 2^63 as binary32 */
  assert(find_bytes(mc_f32_bits.bytes, mc_f32_bits.size, f32_split, sizeof f32_split));

#if defined(__linux__)
  const char *qemu = NULL;
  if (access("/usr/sbin/qemu-s390x", X_OK) == 0) qemu = "/usr/sbin/qemu-s390x";
  else if (access("/usr/bin/qemu-s390x", X_OK) == 0) qemu = "/usr/bin/qemu-s390x";
  if (qemu && system("command -v clang >/dev/null 2>&1 && command -v ld.lld >/dev/null 2>&1") == 0) {
    char dir_tmpl[] = "/tmp/air_s390x_mem_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    assert(dir != NULL);
    char spath[256], cpath[256], opath[256], copath[256], bpath[256];
    snprintf(spath, sizeof spath, "%s/jits.s", dir);
    snprintf(cpath, sizeof cpath, "%s/driver.c", dir);
    snprintf(opath, sizeof opath, "%s/jits.o", dir);
    snprintf(copath, sizeof copath, "%s/driver.o", dir);
    snprintf(bpath, sizeof bpath, "%s/memops", dir);

    FILE *fs = fopen(spath, "w");
    assert(fs != NULL);
    fprintf(fs, "  .text\n");
    write_s_hex_bytes(fs, "jit_cpy1", mc_cpy1.bytes, mc_cpy1.size);
    write_s_hex_bytes(fs, "jit_cpy32", mc_cpy32.bytes, mc_cpy32.size);
    write_s_hex_bytes(fs, "jit_cpy128", mc_cpy128.bytes, mc_cpy128.size);
    write_s_hex_bytes(fs, "jit_zero37", mc_zero37.bytes, mc_zero37.size);
    write_s_hex_bytes(fs, "jit_fill37", mc_fill37.bytes, mc_fill37.size);
    write_s_hex_bytes(fs, "jit_fill1", mc_fill1.bytes, mc_fill1.size);
    write_s_hex_bytes(fs, "jit_cmp37", mc_cmp37.bytes, mc_cmp37.size);
    write_s_hex_bytes(fs, "jit_cmp128", mc_cmp128.bytes, mc_cmp128.size);
    write_s_hex_bytes(fs, "jit_f32", mc_f32.bytes, mc_f32.size);
    write_s_hex_bytes(fs, "jit_f32_homed", mc_f32_homed.bytes, mc_f32_homed.size);
    write_s_hex_bytes(fs, "jit_f32_stack", mc_f32_stack.bytes, mc_f32_stack.size);
    write_s_hex_bytes(fs, "jit_f32_bits", mc_f32_bits.bytes, mc_f32_bits.size);
    fclose(fs);

    /* Freestanding s390x C driver compiled with clang --target=s390x-linux-gnu
     * invoking Linux exit(rc) syscall directly via svc 0. */
    FILE *fc = fopen(cpath, "w");
    assert(fc != NULL);
    fprintf(fc,
            "#include <stdint.h>\n"
            "extern int64_t jit_cpy1(void *dst, const void *src);\n"
            "extern int64_t jit_cpy32(void *dst, const void *src);\n"
            "extern int64_t jit_cpy128(void *dst, const void *src);\n"
            "extern int64_t jit_zero37(void *dst);\n"
            "extern int64_t jit_fill37(void *dst);\n"
            "extern int64_t jit_fill1(void *dst);\n"
            "extern int64_t jit_cmp37(const void *a, const void *b);\n"
            "extern int64_t jit_cmp128(const void *a, const void *b);\n"
            "extern uint64_t jit_f32(float);\n"
            "extern uint64_t jit_f32_homed(float, ...);\n"
            "extern uint64_t jit_f32_stack(float, float, float, float, float);\n"
            "extern uint64_t jit_f32_bits(uint64_t);\n"
            "static void sys_exit(int code) {\n"
            "  register long r1 __asm__(\"r1\") = 1;\n"
            "  register long r2 __asm__(\"r2\") = code;\n"
            "  __asm__ volatile(\"svc 0\" : : \"r\"(r1), \"r\"(r2) : \"memory\");\n"
            "  for (;;) {}\n"
            "}\n"
            "void _start(void) {\n"
            "  uint8_t a[256], b[256];\n"
            "  /* 1. Non-overlapping MEMCPY_SMALL 128B and 1B */\n"
            "  for (int i = 0; i < 256; i++) { a[i] = (uint8_t)(i * 7 + 3); b[i] = 0xee; }\n"
            "  jit_cpy128(b + 1, a + 1);\n"
            "  if (b[0] != 0xee || b[129] != 0xee) sys_exit(10);\n"
            "  for (int i = 0; i < 128; i++) if (b[1 + i] != a[1 + i]) sys_exit(11);\n"
            "  b[200] = 0x11; a[200] = 0x77; jit_cpy1(b + 200, a + 200);\n"
            "  if (b[200] != 0x77) sys_exit(12);\n"
            "\n"
            "  /* 2. Backward overlap (dst < src): dst=a+2, src=a+5, size=32 */\n"
            "  for (int i = 0; i < 64; i++) a[i] = (uint8_t)(i + 1);\n"
            "  jit_cpy32(a + 2, a + 5);\n"
            "  if (a[1] != 2 || a[34] != 35) sys_exit(20);\n"
            "  for (int i = 0; i < 32; i++) if (a[2 + i] != (uint8_t)(i + 6)) sys_exit(21);\n"
            "\n"
            "  /* 3. Destructive forward overlap (src < dst < src+32): dst=a+5, src=a+2, size=32 */\n"
            "  for (int i = 0; i < 64; i++) a[i] = (uint8_t)(i + 1);\n"
            "  jit_cpy32(a + 5, a + 2);\n"
            "  if (a[4] != 5 || a[37] != 38) sys_exit(30);\n"
            "  for (int i = 0; i < 32; i++) if (a[5 + i] != (uint8_t)(i + 3)) sys_exit(31);\n"
            "\n"
            "  /* 4. Destructive 1-byte shift forward overlap: dst=a+1, src=a+0, size=32 */\n"
            "  for (int i = 0; i < 64; i++) a[i] = (uint8_t)(0x40 + i);\n"
            "  jit_cpy32(a + 1, a);\n"
            "  if (a[0] != 0x40 || a[33] != 0x40 + 33) sys_exit(32);\n"
            "  for (int i = 0; i < 32; i++) if (a[1 + i] != (uint8_t)(0x40 + i)) sys_exit(33);\n"
            "\n"
            "  /* 5. Self-copy (dst == src): size=32 */\n"
            "  for (int i = 0; i < 64; i++) a[i] = (uint8_t)(0x80 + i);\n"
            "  jit_cpy32(a + 4, a + 4);\n"
            "  for (int i = 0; i < 32; i++) if (a[4 + i] != (uint8_t)(0x84 + i)) sys_exit(35);\n"
            "\n"
            "  /* 6. MEMSET_SMALL zero-fill (XC) 37B with canaries */\n"
            "  for (int i = 0; i < 64; i++) a[i] = 0xcc;\n"
            "  jit_zero37(a + 3);\n"
            "  if (a[2] != 0xcc || a[40] != 0xcc) sys_exit(40);\n"
            "  for (int i = 0; i < 37; i++) if (a[3 + i] != 0) sys_exit(41);\n"
            "\n"
            "  /* 7. MEMSET_SMALL non-zero fill (MVI + overlapping MVC) 37B and 1B with canaries */\n"
            "  for (int i = 0; i < 64; i++) a[i] = 0x33;\n"
            "  jit_fill37(a + 5);\n"
            "  if (a[4] != 0x33 || a[42] != 0x33) sys_exit(50);\n"
            "  for (int i = 0; i < 37; i++) if (a[5 + i] != 0xa5) sys_exit(51);\n"
            "  jit_fill1(a + 50);\n"
            "  if (a[49] != 0x33 || a[50] != 0x5a || a[51] != 0x33) sys_exit(52);\n"
            "\n"
            "  /* 8. MEMCMP_SMALL (CLC) 37B & 128B: equal, first-byte diff, last-byte diff, high-bit diff */\n"
            "  for (int i = 0; i < 160; i++) { a[i] = (uint8_t)(i ^ 0x55); b[i] = a[i]; }\n"
            "  if (jit_cmp37(a, b) != 0) sys_exit(60);\n"
            "  if (jit_cmp128(a, b) != 0) sys_exit(61);\n"
            "  b[0] ^= 1; if (jit_cmp37(a, b) != 1) sys_exit(62); b[0] ^= 1;\n"
            "  b[36] ^= 0x80; if (jit_cmp37(a, b) != 1) sys_exit(63); b[36] ^= 0x80;\n"
            "  b[37] ^= 1; if (jit_cmp37(a, b) != 0) sys_exit(64); b[37] ^= 1;\n"
            "  b[127] = (uint8_t)(a[127] ^ 0x80); if (jit_cmp128(a, b) != 1) sys_exit(65);\n"
            "  b[127] = a[127];\n"
            "  if (jit_cmp128(a, b) != 0) sys_exit(66);\n"
            "  /* 9. Use ordinary in-range C casts as the binary32 oracle. */\n"
            "  static const volatile float in[]={0.0f,1.875f,0x1.fffffep30f,0x1p31f,\n"
            "    0x1.000002p31f,0x1p62f,0x1.fffffep62f,0x1p63f,0x1.000002p63f,0x1.fffffep63f};\n"
            "  for (unsigned i=0; i<sizeof in/sizeof in[0]; i++) {\n"
            "    union { float f; uint32_t bits; } x={.f=in[i]};\n"
            "    uint64_t want=(uint64_t)x.f;\n"
            "    if (jit_f32(x.f)!=want) sys_exit(70);\n"
            "    if (jit_f32_homed(x.f)!=want) sys_exit(71);\n"
            "    if (jit_f32_stack(7.0f,8.0f,9.0f,10.0f,x.f)!=want) sys_exit(72);\n"
            "    if (jit_f32_bits(x.bits)!=want) sys_exit(73);\n"
            "  }\n"
            "  /* AIR defines saturation and NaN results beyond the C cast domain. */\n"
            "  if (jit_f32(-1.0f) || jit_f32(__builtin_nanf(\"\")) ||\n"
            "      jit_f32(0x1p64f)!=UINT64_MAX || jit_f32(__builtin_inff())!=UINT64_MAX) sys_exit(74);\n"
            "  sys_exit(0);\n"
            "}\n");
    fclose(fc);

    char cmd[2048];
    snprintf(cmd, sizeof cmd,
             "clang --target=s390x-linux-gnu -march=z10 -O2 -ffreestanding -fno-builtin -c %s -o %s && "
             "clang --target=s390x-linux-gnu -march=z10 -c %s -o %s && "
             "ld.lld -static -e _start -o %s %s %s",
             cpath, copath, spath, opath, bpath, copath, opath);
    assert(system(cmd) == 0);

    snprintf(cmd, sizeof cmd, "%s %s", qemu, bpath);
    int status = system(cmd);
    assert(WIFEXITED(status));
    int rc = WEXITSTATUS(status);
    printf("live qemu-s390x small memory operations and F32 casts returned %d (expected 0)\n", rc);
    assert(rc == 0);

    remove(spath);
    remove(cpath);
    remove(opath);
    remove(copath);
    remove(bpath);
    rmdir(dir);
  }
#endif

  air_machine_code_dispose(&mc_cpy128);
  air_machine_code_dispose(&mc_cpy1);
  air_machine_code_dispose(&mc_cpy32);
  air_machine_code_dispose(&mc_zero37);
  air_machine_code_dispose(&mc_fill37);
  air_machine_code_dispose(&mc_fill1);
  air_machine_code_dispose(&mc_cmp37);
  air_machine_code_dispose(&mc_cmp128);
  air_machine_code_dispose(&mc_f32);
  air_machine_code_dispose(&mc_f32_homed);
  air_machine_code_dispose(&mc_f32_stack);
  air_machine_code_dispose(&mc_f32_bits);
}

/* The ABI profile view drives s390x argument/result placement and the
 * callee-saved GPR set. Default output stays identical; a custom preset
 * moves the first argument from r2 to r3, the result to r8, and saves only
 * r12/r13. */
static void witness_fill(AirValue v[6], AirBlock b[1], AirFunction *f,
                         uint8_t pf[1]) {
  v[0] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  v[1] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_I64, .imm = (uint64_t)-8};
  v[2] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 5};
  v[3] = (AirValue){.op = AIR_STORE, .type = AIR_I64, .a = 1, .b = 2, .aux = 8};
  v[4] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = 1, .aux = 8};
  v[5] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 4};
  b[0] = (AirBlock){.start = 0, .end = 6, .result = 5, .exit = AIR_RET};
  pf[0] = 0;
  *f = (AirFunction){.v = v, .nv = 6, .block = b, .nb = 1,
                     .param_f64 = pf, .argc = 1, .frame_size = 16};
}

static void test_abi_profile_consumption(void) {
  AirAbiProfile custom;
  char err[256];
  assert(air_abi_profile_parse(
             "s390x,int-args=r3+r4+r5+r6+r7,int-rets=r8,fp-rets=f0,"
             "callee-saved-gpr=r12+r13,callee-saved-fp=f8+f9",
             AIR_ARCH_S390X, 0, &custom, err, sizeof err) == 0);

  AirValue v[6];
  AirBlock b[1];
  uint8_t pf[1];
  AirFunction f;
  AirCompileError e = {0};

  witness_fill(v, b, &f, pf);
  AirMachineCode native = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f, &native, NULL, &e));

  /* An explicit s390x preset reproduces the native object exactly. */
  AirAbiProfile z;
  air_abi_profile_init_preset(AIR_ABI_S390X, &z);
  witness_fill(v, b, &f, pf);
  f.abi_profile = &z;
  AirMachineCode explicit_z = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f, &explicit_z, NULL, &e));
  assert(explicit_z.size == native.size &&
         !memcmp(explicit_z.bytes, native.bytes, native.size));
  air_machine_code_dispose(&explicit_z);

  /* Custom preset: r3 argument, r8 result, r12/r13 saved instead of r6..r15. */
  witness_fill(v, b, &f, pf);
  f.abi_profile = &custom;
  AirMachineCode custom_mc = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f, &custom_mc, NULL, &e));
  assert(custom_mc.size != native.size ||
         memcmp(custom_mc.bytes, native.bytes, native.size));

  AirS390xCode want = {0};
  s390x_rsy(&want, 0xebu, 0x24u, 12, 13, 15, 96); /* stmg r12,r13,96(r15) */
  assert(find_bytes(custom_mc.bytes, custom_mc.size, want.bytes, want.len));
  assert(!find_bytes(native.bytes, native.size, want.bytes, want.len));
  free(want.bytes);
  want = (AirS390xCode){0};
  s390x_rsy(&want, 0xebu, 0x04u, 12, 13, 15, 96); /* lmg r12,r13,96(r15) */
  assert(find_bytes(custom_mc.bytes, custom_mc.size, want.bytes, want.len));
  free(want.bytes);

#if defined(__linux__)
  const char *qemu = NULL;
  if (access("/usr/sbin/qemu-s390x", X_OK) == 0) qemu = "/usr/sbin/qemu-s390x";
  else if (access("/usr/bin/qemu-s390x", X_OK) == 0) qemu = "/usr/bin/qemu-s390x";
  if (qemu && system("command -v clang >/dev/null 2>&1 && command -v ld.lld >/dev/null 2>&1") == 0) {
    char dir_tmpl[] = "/tmp/air_s390x_abi_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    assert(dir != NULL);
    char spath[256], opath[256], bpath[256];
    snprintf(spath, sizeof spath, "%s/abi.s", dir);
    snprintf(opath, sizeof opath, "%s/abi.o", dir);
    snprintf(bpath, sizeof bpath, "%s/abi", dir);
    FILE *fp = fopen(spath, "w");
    assert(fp != NULL);
    fprintf(fp,
            "  .text\n"
            "  .globl _start\n"
            "_start:\n"
            "  aghi %%r15, -200\n"
            "  # native witness: argument in %%r2, result in %%r2\n"
            "  lghi %%r2, 37\n"
            "  brasl %%r14, jit_native\n"
            "  cghi %%r2, 42\n"
            "  jne .Lfail\n"
            "  # custom witness: argument in %%r3, result in %%r8\n"
            "  lghi %%r12, 111\n"
            "  lghi %%r13, 222\n"
            "  lghi %%r3, 37\n"
            "  brasl %%r14, jit_custom\n"
            "  cghi %%r8, 42\n"
            "  jne .Lfail\n"
            "  cghi %%r12, 111\n"
            "  jne .Lfail\n"
            "  cghi %%r13, 222\n"
            "  jne .Lfail\n"
            "  lghi %%r2, 0\n"
            "  lghi %%r1, 1\n"
            "  svc 0\n"
            ".Lfail:\n"
            "  lghi %%r2, 1\n"
            "  lghi %%r1, 1\n"
            "  svc 0\n");
    write_s_hex_bytes(fp, "jit_native", native.bytes, native.size);
    write_s_hex_bytes(fp, "jit_custom", custom_mc.bytes, custom_mc.size);
    fclose(fp);
    char cmd[2048];
    snprintf(cmd, sizeof cmd,
             "clang --target=s390x-linux-gnu -march=z10 -c %s -o %s && "
             "ld.lld -static -o %s %s",
             spath, opath, bpath, opath);
    assert(system(cmd) == 0);
    snprintf(cmd, sizeof cmd, "%s %s", qemu, bpath);
    int status = system(cmd);
    assert(WIFEXITED(status));
    int rc = WEXITSTATUS(status);
    printf("live qemu-s390x abi_profile execution returned %d (expected 0)\n", rc);
    assert(rc == 0);
    remove(spath);
    remove(opath);
    remove(bpath);
    rmdir(dir);
  } else {
    printf("qemu-s390x/clang/ld.lld not found; skipping s390x ABI execution check\n");
  }
#endif

  air_machine_code_dispose(&custom_mc);
  air_machine_code_dispose(&native);
}

static void test_string_ops(void) {
  uint8_t pf1[1] = {0}, pf3[3] = {0, 0, 0};
  AirCompileError err = {0};

  /* AIR_STRLEN z10 baseline -> SRST (0xB25E) */
  AirValue vs[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_STRLEN, .type = AIR_U64, .a = 0},
  };
  AirBlock bs[] = {{.start = 0, .end = 2, .result = 1, .exit = AIR_RET}};
  AirFunction f_srst = {AIR_LITERAL(vs, bs), .param_f64 = pf1, .argc = 1};
  AirMachineCode mc_srst = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f_srst, &mc_srst, NULL, &err));
  const uint8_t srst_op[] = {0xb2, 0x5e};
  assert(find_bytes(mc_srst.bytes, mc_srst.size, srst_op, sizeof srst_op));

  /* AIR_STRLEN z13+ VX -> VLBB (0xE7..0x07) + LCBB (0xE7..0x27) + VFENEZB (0xE7..0x81) */
  AirFunction f_vx = {AIR_LITERAL(vs, bs), .param_f64 = pf1, .argc = 1,
                      .target_features = AIR_FEATURE_S390_VX};
  AirMachineCode mc_vx = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f_vx, &mc_vx, NULL, &err));
  assert(mc_vx.size > mc_srst.size &&
         !find_bytes(mc_vx.bytes, mc_vx.size, srst_op, sizeof srst_op));

  /* AIR_MEMCHR -> SRST (0xB25E) on z10, VLBB+VFEEB on z13+ VX */
  AirValue vm[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
    {.op = AIR_MEMCHR, .type = AIR_U64, .a = 0, .b = 1, .c = 2},
  };
  AirBlock bm[] = {{.start = 0, .end = 4, .result = 3, .exit = AIR_RET}};
  AirFunction f_mc = {AIR_LITERAL(vm, bm), .param_f64 = pf3, .argc = 3};
  AirMachineCode mc_memchr = {0}, mc_memchr_vx = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f_mc, &mc_memchr, NULL, &err));
  assert(find_bytes(mc_memchr.bytes, mc_memchr.size, srst_op, sizeof srst_op));
  f_mc.target_features = AIR_FEATURE_S390_VX;
  assert(air_compile_detailed(AIR_TARGET_S390X, &f_mc, &mc_memchr_vx, NULL, &err));
  assert(!find_bytes(mc_memchr_vx.bytes, mc_memchr_vx.size, srst_op, sizeof srst_op));

  /* Scalar AIR_FMA -> MADBR (0xB31E) */
  uint8_t pf3f[3] = {1, 1, 1};
  AirValue vf[] = {
    {.op = AIR_ARG, .type = AIR_F64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_F64, .imm = 1},
    {.op = AIR_ARG, .type = AIR_F64, .imm = 2},
    {.op = AIR_FMA, .type = AIR_F64, .a = 0, .b = 1, .c = 2},
  };
  AirFunction f_fma = {AIR_LITERAL(vf, bm), .param_f64 = pf3f, .argc = 3};
  AirMachineCode mc_fma = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f_fma, &mc_fma, NULL, &err));
  const uint8_t madbr_op[] = {0xb3, 0x1e};
  assert(find_bytes(mc_fma.bytes, mc_fma.size, madbr_op, sizeof madbr_op));

  /* z17 arch15 VEF3 2x64b integer vector multiply (VMLG: E7..A2 with M4=3) */
  AirValue vmul[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
    {.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = 0, .b = 1, .c = 2,
     .aux = AIR_LANE_MUL, .imm = 8},
  };
  AirFunction f_vmlg = {AIR_LITERAL(vmul, bm), .param_f64 = pf3, .argc = 3,
                        .target_features = AIR_FEATURE_S390_VX | AIR_FEATURE_S390_VEF3};
  AirMachineCode mc_vmlg = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f_vmlg, &mc_vmlg, NULL, &err));
  /* Without VEF3, 64-bit VML is rejected cleanly. */
  f_vmlg.target_features = AIR_FEATURE_S390_VX;
  AirMachineCode mc_vmlg_fail = {0};
  assert(!air_compile_detailed(AIR_TARGET_S390X, &f_vmlg, &mc_vmlg_fail, NULL, &err));

  /* Zero-memory-load Access Register Fs (a2:a3) via AIR_SEG_LOAD(imm=0) */
  AirValue vseg[] = {{.op = AIR_SEG_LOAD, .type = AIR_U64, .aux = 0, .imm = 0}};
  AirBlock bseg[] = {{.start = 0, .end = 1, .result = 0, .exit = AIR_RET}};
  AirFunction f_seg = {AIR_LITERAL(vseg, bseg)};
  AirMachineCode mc_seg = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f_seg, &mc_seg, NULL, &err));
  const uint8_t ear_op[] = {0xb2, 0x4f};
  assert(find_bytes(mc_seg.bytes, mc_seg.size, ear_op, sizeof ear_op));

  /* z17 arch15 + prefetch + multi-reg/quadword/vector-multi emitter sanity */
  AirS390xCode z17 = {0};
  s390x_veval(&z17, 16, 17, 18, 19, 0x17);
  s390x_vstrs(&z17, 19, 16, 17, 18, 0, 2);
  s390x_mvpg(&z17, 2, 3);
  s390x_stckf(&z17, 2, 0);
  s390x_lpdg(&z17, 2, 4, 0, 5, 8);
  s390x_bpp(&z17, 5, 1, 0, 4);
  s390x_niai(&z17, 1, 2);
  s390x_pfd(&z17, 1, 0, 2, 64);
  s390x_pfdrl(&z17, 2, 8);
  s390x_lpq(&z17, 2, 0, 4, 0);
  s390x_stpq(&z17, 2, 0, 4, 16);
  s390x_vlm(&z17, 16, 19, 2, 0);
  s390x_vstm(&z17, 16, 19, 3, 0);
  s390x_tr(&z17, 16, 2, 0, 3, 0);
  s390x_trt(&z17, 256, 2, 0, 3, 0);
  s390x_trte(&z17, 2, 4, 0);
  assert(!z17.failed && z17.len == 88);
  const uint8_t want_veval[6] = {0xe7, 0x01, 0x20, 0x17, 0x3f, 0x88};
  const uint8_t want_vstrs[6] = {0xe7, 0x30, 0x10, 0x20, 0x2f, 0x8b};
  const uint8_t want_mvpg[4]  = {0xb2, 0x54, 0x00, 0x23};
  const uint8_t want_stckf[4] = {0xb2, 0x7c, 0x20, 0x00};
  const uint8_t want_lpdg[6]  = {0xc8, 0x25, 0x40, 0x00, 0x50, 0x08};
  const uint8_t want_bpp[6]   = {0xc7, 0x50, 0x10, 0x00, 0x00, 0x04};
  const uint8_t want_niai[4]  = {0xb2, 0xfa, 0x00, 0x12};
  const uint8_t want_pfd[6]   = {0xe3, 0x10, 0x20, 0x40, 0x00, 0x36};
  const uint8_t want_pfdrl[6] = {0xc6, 0x22, 0x00, 0x00, 0x00, 0x08};
  const uint8_t want_lpq[6]   = {0xe3, 0x20, 0x40, 0x00, 0x00, 0x8f};
  const uint8_t want_stpq[6]  = {0xe3, 0x20, 0x40, 0x10, 0x00, 0x8e};
  const uint8_t want_vlm[6]   = {0xe7, 0x03, 0x20, 0x00, 0x0c, 0x36};
  const uint8_t want_vstm[6]  = {0xe7, 0x03, 0x30, 0x00, 0x0c, 0x3e};
  const uint8_t want_tr[6]    = {0xdc, 0x0f, 0x20, 0x00, 0x30, 0x00};
  const uint8_t want_trt[6]   = {0xdd, 0xff, 0x20, 0x00, 0x30, 0x00};
  const uint8_t want_trte[4]  = {0xb9, 0xbf, 0x00, 0x24};
  assert(memcmp(z17.bytes, want_veval, 6) == 0);
  assert(memcmp(z17.bytes + 6, want_vstrs, 6) == 0);
  assert(memcmp(z17.bytes + 12, want_mvpg, 4) == 0);
  assert(memcmp(z17.bytes + 16, want_stckf, 4) == 0);
  assert(memcmp(z17.bytes + 20, want_lpdg, 6) == 0);
  assert(memcmp(z17.bytes + 26, want_bpp, 6) == 0);
  assert(memcmp(z17.bytes + 32, want_niai, 4) == 0);
  assert(memcmp(z17.bytes + 36, want_pfd, 6) == 0);
  assert(memcmp(z17.bytes + 42, want_pfdrl, 6) == 0);
  assert(memcmp(z17.bytes + 48, want_lpq, 6) == 0);
  assert(memcmp(z17.bytes + 54, want_stpq, 6) == 0);
  assert(memcmp(z17.bytes + 60, want_vlm, 6) == 0);
  assert(memcmp(z17.bytes + 66, want_vstm, 6) == 0);
  assert(memcmp(z17.bytes + 72, want_tr, 6) == 0);
  assert(memcmp(z17.bytes + 78, want_trt, 6) == 0);
  assert(memcmp(z17.bytes + 84, want_trte, 4) == 0);
  free(z17.bytes);

  /* AIR_PREFETCH lowers to PFD (0xE3..0x36) with address-mode folding. */
  AirValue vpf[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 64},
    {.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = 1},
    {.op = AIR_PREFETCH, .type = AIR_U64, .a = 2, .aux = 3},
    {.op = AIR_PREFETCH, .type = AIR_U64, .a = 0, .aux = 4},
  };
  AirBlock bpf[] = {{.start = 0, .end = 5, .result = 0, .exit = AIR_RET}};
  AirFunction f_pf = {AIR_LITERAL(vpf, bpf), .param_f64 = pf3, .argc = 1};
  AirMachineCode mc_pf = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f_pf, &mc_pf, NULL, &err));
  const uint8_t pfd_rd[] = {0xe3, 0x10};
  const uint8_t pfd_wr[] = {0xe3, 0x20};
  assert(find_bytes(mc_pf.bytes, mc_pf.size, pfd_rd, sizeof pfd_rd));
  assert(find_bytes(mc_pf.bytes, mc_pf.size, pfd_wr, sizeof pfd_wr));
  air_machine_code_dispose(&mc_pf);

  /* VX AIR_MEMORY copy mode (64B) emits branchless overlap-safe VLM/VSTM. */
  AirValue vcp[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_MEMORY, .aux = air_memory_aux(AIR_MEM_COPY_SNAPSHOT, 0), .type = AIR_U64, .a = 0, .b = 1, .imm = 64},
  };
  AirBlock bcp[] = {{.start = 0, .end = 3, .result = 0, .exit = AIR_RET}};
  AirFunction f_cp = {AIR_LITERAL(vcp, bcp), .param_f64 = pf3, .argc = 2,
                      .target_features = AIR_FEATURE_S390_VX};
  AirMachineCode mc_cp = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f_cp, &mc_cp, NULL, &err));
  const uint8_t vlm_tag[] = {0xe7, 0x03};
  assert(find_bytes(mc_cp.bytes, mc_cp.size, vlm_tag, sizeof vlm_tag));
  air_machine_code_dispose(&mc_cp);

  /* Consecutive 64-bit loads into consecutive GPRs coalesce into LMG (0xEB..0x04). */
  AirValue vml[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_LOAD, .type = AIR_U64, .a = 0, .aux = 8},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 8},
    {.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = 2},
    {.op = AIR_LOAD, .type = AIR_U64, .a = 3, .aux = 8},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 16},
    {.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = 5},
    {.op = AIR_LOAD, .type = AIR_U64, .a = 6, .aux = 8},
    {.op = AIR_ADD, .type = AIR_U64, .a = 1, .b = 4},
    {.op = AIR_ADD, .type = AIR_U64, .a = 8, .b = 7},
  };
  AirBlock bml[] = {{.start = 0, .end = 10, .result = 9, .exit = AIR_RET}};
  AirFunction f_ml = {AIR_LITERAL(vml, bml), .param_f64 = pf3, .argc = 1};
  AirMachineCode mc_ml = {0};
  assert(air_compile_detailed(AIR_TARGET_S390X, &f_ml, &mc_ml, NULL, &err));
  int found_lmg = 0;
  for (size_t k = 0; k + 6 <= mc_ml.size; k += 2) {
    if (mc_ml.bytes[k] == 0xeb && mc_ml.bytes[k + 5] == 0x04) {
      unsigned r1 = (mc_ml.bytes[k + 1] >> 4) & 15u;
      unsigned r3 = mc_ml.bytes[k + 1] & 15u;
      if (r1 >= 2u && r3 >= r1 + 1u && r3 <= 10u) found_lmg = 1;
    }
  }
  assert(found_lmg);
  air_machine_code_dispose(&mc_ml);

  air_machine_code_dispose(&mc_srst);
  air_machine_code_dispose(&mc_vx);
  air_machine_code_dispose(&mc_memchr);
  air_machine_code_dispose(&mc_memchr_vx);
  air_machine_code_dispose(&mc_fma);
  air_machine_code_dispose(&mc_vmlg);
  air_machine_code_dispose(&mc_vmlg_fail);
  air_machine_code_dispose(&mc_seg);
}

int main(void) {
  test_codegen_and_encoding();
  test_scalar_encoding_and_qemu();
  test_abi_profile_consumption();
  test_string_ops();
#if defined(__linux__)
  test_live_qemu_execution();
  test_raw_asm_and_pins();
#endif
  printf("test_s390x passed\n");
  return 0;
}
