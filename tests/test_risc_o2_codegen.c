/* AArch64 & RV64 O2 codegen encoding, RA, LICM, and native-i32 test suite.
 * Runs encoding/structure assertions on any host; when invoked with
 * `--emit-a64 <file>` and/or `--emit-rv64 <file>`, also writes assembly
 * wrappers for cross-execution under qemu-aarch64 / qemu-riscv64. */
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "air/air.h"
#include "air/tier.h"
#include "air/risc64_layout.h"

static void free_alloc(AirAllocation *a) {
  free(a->last); free(a->reg); free(a->spill);
  free(a->var_reg); free(a->var_slot);
  *a = (AirAllocation){0};
}

static FILE *g_a64_out;
static FILE *g_rv64_out;

static uint32_t read_w(const uint8_t *bytes, unsigned off) {
  return (uint32_t)bytes[off] | ((uint32_t)bytes[off + 1] << 8) |
         ((uint32_t)bytes[off + 2] << 16) | ((uint32_t)bytes[off + 3] << 24);
}

static unsigned count_insn(const uint8_t *bytes, size_t len,
                           uint32_t mask, uint32_t want) {
  unsigned n = 0;
  for (size_t i = 0; i + 4 <= len; i += 4)
    if ((read_w(bytes, (unsigned)i) & mask) == want) n++;
  return n;
}

static void emit_asm(FILE *fp, const char *sym, const uint8_t *bytes, size_t len) {
  if (!fp) return;
  fprintf(fp, ".text\n.balign 4\n.globl %s\n.type %s, %%function\n%s:\n",
          sym, sym, sym);
  for (size_t i = 0; i < len; i += 4)
    fprintf(fp, "  .word 0x%08x\n", read_w(bytes, (unsigned)i));
  fprintf(fp, ".size %s, .-%s\n", sym, sym);
}

/* Emit directly via risc_generate_mode (bypasses integer_lowering so we can
 * verify native AIR_I32 / AIR_U32 codegen ahead of Pillar 3). */
static AirRiscCode emit_direct(int rv, AirFunction *f, int optimize) {
  AirAllocation a = {0};
  AirOffsets off = {0};
  AirRiscCode code = {.rv = rv};
  const char *why = NULL;
  assert(air_valid(f));
  if (optimize) {
    assert(air_optimize(f, &a));
  } else {
    assert(air_reserve_values(f, &a));
    for (unsigned k = 0; k < f->nb; k++)
      air_liveness_block(f, &a, &f->block[k]);
  }
  assert(risc_generate_mode(f, &a, &off, &code, &why, 1, 0));
  assert(code.len > 0);
  free(off.value); free(off.end); free(off.block);
  free(off.labels); free(off.blob_refs);
  free_alloc(&a);
  return code;
}

static AirMachineCode compile_fn(AirTarget target, const AirFunction *input) {
  AirFunction f = {0};
  AirMachineCode mc = {0};
  assert(air_function_clone(input, &f));
  assert(air_compile_detailed(target, &f, &mc, NULL, NULL));
  assert(mc.size > 0);
  air_function_free(&f);
  return mc;
}

/* -------------------------------------------------------------------------
 * 1. Native 32-bit (AIR_I32 / AIR_U32) codegen on AArch64 and RV64
 * ------------------------------------------------------------------------- */
static void test_native_i32_arith(void) {
  /* f(i32 a, i32 b) -> ((a + b) * (a - b)) + (a >> 3) + (b << 2) */
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_I32, .imm=0},
    {.op=AIR_ARG, .type=AIR_I32, .imm=1},
    {.op=AIR_ADD, .type=AIR_I32, .a=0, .b=1},
    {.op=AIR_SUB, .type=AIR_I32, .a=0, .b=1},
    {.op=AIR_MUL, .type=AIR_I32, .a=2, .b=3},
    {.op=AIR_IMM, .type=AIR_I32, .imm=3},
    {.op=AIR_SAR, .type=AIR_I32, .a=0, .b=5},
    {.op=AIR_IMM, .type=AIR_I32, .imm=2},
    {.op=AIR_SHL, .type=AIR_I32, .a=1, .b=7},
    {.op=AIR_ADD, .type=AIR_I32, .a=4, .b=6},
    {.op=AIR_ADD, .type=AIR_I32, .a=9, .b=8},
  };
  AirBlock b = {.start=0, .end=11, .exit=AIR_RET, .result=10};
  uint8_t pf[] = {0, 0};
  AirFunction f = {.v=v, .nv=11, .block=&b, .nb=1, .argc=2, .param_f64=pf};

  /* AArch64: expect true 32-bit w-reg instructions (sf=0). */
  AirRiscCode a64 = emit_direct(0, &f, 0);
  assert(count_insn(a64.bytes, a64.len, 0xffe0fc00u, 0x0b000000u) >= 2); /* add w */
  assert(count_insn(a64.bytes, a64.len, 0xffe0fc00u, 0x4b000000u) >= 1); /* sub w */
  /* madd w or mul w (mul is fused into madd w with sar!) */
  assert(count_insn(a64.bytes, a64.len, 0xffe08000u, 0x1b000000u) >= 1); /* mul/madd w */
  assert(count_insn(a64.bytes, a64.len, 0xffc0fc00u, 0x13007c00u) >= 1); /* asr w, #imm */
  assert(count_insn(a64.bytes, a64.len, 0xffc00000u, 0x53000000u) >= 1); /* lsl w, #imm */
  emit_asm(g_a64_out, "a64_i32_arith", a64.bytes, a64.len);
  free(a64.bytes);

  /* RV64: expect true *w instructions (addw, subw, mulw, sraiw, slliw). */
  AirRiscCode rv = emit_direct(1, &f, 0);
  assert(count_insn(rv.bytes, rv.len, 0xfe00707fu, 0x0000003bu) >= 3); /* addw */
  assert(count_insn(rv.bytes, rv.len, 0xfe00707fu, 0x4000003bu) >= 1); /* subw */
  assert(count_insn(rv.bytes, rv.len, 0xfe00707fu, 0x0200003bu) >= 1); /* mulw */
  assert(count_insn(rv.bytes, rv.len, 0xfe00707fu, 0x4000501bu) >= 1); /* sraiw */
  assert(count_insn(rv.bytes, rv.len, 0xfe00707fu, 0x0000101bu) >= 1); /* slliw */
  emit_asm(g_rv64_out, "rv64_i32_arith", rv.bytes, rv.len);
  free(rv.bytes);
}

static void test_native_i32_div_cmp_sel(void) {
  /* f(u32 a, u32 b) -> (a <u b) ? (a /u b) : (a %u b) */
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U32, .imm=0},
    {.op=AIR_ARG, .type=AIR_U32, .imm=1},
    {.op=AIR_UDIV, .type=AIR_U32, .a=0, .b=1},
    {.op=AIR_UMOD, .type=AIR_U32, .a=0, .b=1},
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=0, .b=1, .aux=AIR_CC_ULT},
    {.op=AIR_SELECT, .type=AIR_U32, .a=4, .b=2, .c=3},
  };
  AirBlock b = {.start=0, .end=6, .exit=AIR_RET, .result=5};
  uint8_t pf[] = {0, 0};
  AirFunction f = {.v=v, .nv=6, .block=&b, .nb=1, .argc=2, .param_f64=pf};

  AirRiscCode a64 = emit_direct(0, &f, 0);
  assert(count_insn(a64.bytes, a64.len, 0xffe0fc00u, 0x1ac00800u) >= 2); /* udiv w */
  assert(count_insn(a64.bytes, a64.len, 0xffe08000u, 0x1b008000u) >= 1); /* msub w */
  assert(count_insn(a64.bytes, a64.len, 0xffe0fc1fu, 0x6b00001fu) >= 1); /* cmp w, w */
  assert(count_insn(a64.bytes, a64.len, 0xffe00c00u, 0x1a800000u) >= 1); /* csel w */
  emit_asm(g_a64_out, "a64_u32_div_sel", a64.bytes, a64.len);
  free(a64.bytes);

  AirRiscCode rv = emit_direct(1, &f, 0);
  assert(count_insn(rv.bytes, rv.len, 0xfe00707fu, 0x0200503bu) >= 1); /* divuw */
  assert(count_insn(rv.bytes, rv.len, 0xfe00707fu, 0x0200703bu) >= 1); /* remuw */
  emit_asm(g_rv64_out, "rv64_u32_div_sel", rv.bytes, rv.len);
  free(rv.bytes);
}

static void test_native_u32_rv64_sign_invariant(void) {
  /* f(u32 *p, u32 b) -> (*p + b) (tests native u32 LW sign-extension + addw). */
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0},
    {.op=AIR_ARG, .type=AIR_U32, .imm=1},
    {.op=AIR_LOAD, .type=AIR_U32, .a=0, .aux=4},
    {.op=AIR_ADD, .type=AIR_U32, .a=2, .b=1},
  };
  AirBlock b = {.start=0, .end=4, .exit=AIR_RET, .result=3};
  uint8_t pf[] = {0, 0};
  AirFunction f = {.v=v, .nv=4, .block=&b, .nb=1, .argc=2, .param_f64=pf};

  AirRiscCode rv = emit_direct(1, &f, 0);
  /* Native U32 load uses LW (funct3=2, opcode=0x03) to preserve RV64 sign-ext invariant! */
  assert(count_insn(rv.bytes, rv.len, 0x0000707fu, 0x00002003u) >= 1);
  assert(count_insn(rv.bytes, rv.len, 0xfe00707fu, 0x0000003bu) >= 1); /* addw */
  emit_asm(g_rv64_out, "rv64_u32_load_add", rv.bytes, rv.len);
  free(rv.bytes);

  AirRiscCode a64 = emit_direct(0, &f, 0);
  assert(count_insn(a64.bytes, a64.len, 0xffc00000u, 0xb9400000u) >= 1); /* ldr w */
  assert(count_insn(a64.bytes, a64.len, 0xffe0fc00u, 0x0b000000u) >= 1); /* add w */
  emit_asm(g_a64_out, "a64_u32_load_add", a64.bytes, a64.len);
  free(a64.bytes);
}

/* -------------------------------------------------------------------------
 * 2. 64-bit IR ZEXT(4)/SEXT(4) fusion and redundant extension elision
 * ------------------------------------------------------------------------- */
static void test_ext32_fusion_and_elision(void) {
  /* AArch64: ZEXT(4, ADD(a, b)) -> single `add wD, wA, wB` without extra UXTW/MOV w. */
  {
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_U64, .imm=0},
      {.op=AIR_ARG, .type=AIR_U64, .imm=1},
      {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=1},
      {.op=AIR_ZEXT, .type=AIR_U64, .a=2, .aux=4},
    };
    AirBlock b = {.start=0, .end=4, .exit=AIR_RET, .result=3};
    uint8_t pf[] = {0, 0};
    AirFunction f = {.v=v, .nv=4, .block=&b, .nb=1, .argc=2, .param_f64=pf};
    AirMachineCode mc = compile_fn(AIR_TARGET_AARCH64, &f);
    assert(count_insn(mc.bytes, mc.size, 0xffe0fc00u, 0x0b000000u) == 1); /* add w */
    assert(count_insn(mc.bytes, mc.size, 0xffe0fc00u, 0x8b000000u) == 0); /* no 64b add */
    assert(count_insn(mc.bytes, mc.size, 0xffe0ffe0u, 0x2a0003e0u) == 0); /* no trailing mov w */
    assert(mc.size <= 20);
    emit_asm(g_a64_out, "a64_zext_add_fused", mc.bytes, mc.size);
    air_machine_code_dispose(&mc);
  }
  /* RV64: SEXT(4, ADD(a, b)) -> single `addw`, no trailing `addiw 0`. */
  {
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_I64, .imm=0},
      {.op=AIR_ARG, .type=AIR_I64, .imm=1},
      {.op=AIR_ADD, .type=AIR_I64, .a=0, .b=1},
      {.op=AIR_SEXT, .type=AIR_I64, .a=2, .aux=4},
    };
    AirBlock b = {.start=0, .end=4, .exit=AIR_RET, .result=3};
    uint8_t pf[] = {0, 0};
    AirFunction f = {.v=v, .nv=4, .block=&b, .nb=1, .argc=2, .param_f64=pf};
    AirMachineCode mc = compile_fn(AIR_TARGET_RV64, &f);
    assert(count_insn(mc.bytes, mc.size, 0xfe00707fu, 0x0000003bu) == 1); /* addw */
    assert(count_insn(mc.bytes, mc.size, 0x0000707fu, 0x0000001bu) == 0); /* no addiw */
    assert(mc.size <= 20);
    emit_asm(g_rv64_out, "rv64_sext_add_fused", mc.bytes, mc.size);
    air_machine_code_dispose(&mc);
  }
  /* Redundant ZEXT(4) after unsigned 32-bit LOAD on both AArch64 and RV64. */
  {
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_U64, .imm=0},
      {.op=AIR_LOAD, .type=AIR_U64, .a=0, .aux=4},
      {.op=AIR_ZEXT, .type=AIR_U64, .a=1, .aux=4},
    };
    AirBlock b = {.start=0, .end=3, .exit=AIR_RET, .result=2};
    uint8_t pf[] = {0};
    AirFunction f = {.v=v, .nv=3, .block=&b, .nb=1, .argc=1, .param_f64=pf};
    AirMachineCode a64 = compile_fn(AIR_TARGET_AARCH64, &f);
    assert(count_insn(a64.bytes, a64.size, 0xffc00000u, 0xb9400000u) == 1); /* ldr w */
    assert(count_insn(a64.bytes, a64.size, 0xfffffc00u, 0xd3407c00u) == 0); /* no ubfm uxtw */
    assert(count_insn(a64.bytes, a64.size, 0xffe0ffe0u, 0x2a0003e0u) == 0); /* no mov w */
    air_machine_code_dispose(&a64);

    AirMachineCode rv = compile_fn(AIR_TARGET_RV64, &f);
    assert(count_insn(rv.bytes, rv.size, 0x0000707fu, 0x00006003u) == 1); /* lwu */
    assert(count_insn(rv.bytes, rv.size, 0xfe00707fu, 0x00001013u) == 0); /* no slli 32 */
    air_machine_code_dispose(&rv);
  }
}

/* -------------------------------------------------------------------------
 * 3. AArch64 FP/NEON indexed addressing, LDP/STP W/Q pairing, MADD,
 *    direct branches, rotate, BIC/ORN/EON, CTZ/BSR
 * ------------------------------------------------------------------------- */
static void test_a64_addressing_and_idioms(void) {
  /* FP indexed load + store: dst[j] = src[i] + 1.0 -> ldr/str d, [base, idx, lsl #3] */
  {
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_U64, .imm=0}, /* dst */
      {.op=AIR_ARG, .type=AIR_U64, .imm=1}, /* src */
      {.op=AIR_ARG, .type=AIR_U64, .imm=2}, /* idx1 */
      {.op=AIR_ARG, .type=AIR_U64, .imm=3}, /* idx2 */
      {.op=AIR_IMM, .type=AIR_U64, .imm=3},
      {.op=AIR_SHL, .type=AIR_U64, .a=2, .b=4},
      {.op=AIR_ADD, .type=AIR_U64, .a=1, .b=5},
      {.op=AIR_LOAD, .type=AIR_F64, .a=6, .aux=32|8},
      {.op=AIR_IMM, .type=AIR_F64, .imm=UINT64_C(0x3ff0000000000000)},
      {.op=AIR_FADD, .type=AIR_F64, .a=7, .b=8},
      {.op=AIR_SHL, .type=AIR_U64, .a=3, .b=4},
      {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=10},
      {.op=AIR_STORE, .type=AIR_U64, .a=11, .b=9, .aux=32|8},
      {.op=AIR_IMM, .type=AIR_U64, .imm=0},
    };
    AirBlock b = {.start=0, .end=14, .exit=AIR_RET, .result=13};
    uint8_t pf[] = {0, 0, 0, 0};
    AirFunction f = {.v=v, .nv=14, .block=&b, .nb=1, .argc=4, .param_f64=pf};
    AirMachineCode mc = compile_fn(AIR_TARGET_AARCH64, &f);
    assert(count_insn(mc.bytes, mc.size, 0xffe0fc00u, 0xfc607800u) == 1); /* ldr d, [x, x, lsl #3] */
    assert(count_insn(mc.bytes, mc.size, 0xffe0fc00u, 0xfc207800u) == 1); /* str d, [x, x, lsl #3] */
    emit_asm(g_a64_out, "a64_fp_indexed", mc.bytes, mc.size);
    air_machine_code_dispose(&mc);
  }
  /* 32-bit LDP W + STP W pairing */
  {
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_U64, .imm=0}, /* src */
      {.op=AIR_ARG, .type=AIR_U64, .imm=1}, /* dst */
      {.op=AIR_LOAD, .type=AIR_U64, .a=0, .aux=4},
      {.op=AIR_IMM, .type=AIR_U64, .imm=4},
      {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=3},
      {.op=AIR_LOAD, .type=AIR_U64, .a=4, .aux=4},
      {.op=AIR_STORE, .type=AIR_U64, .a=1, .b=2, .aux=4},
      {.op=AIR_ADD, .type=AIR_U64, .a=1, .b=3},
      {.op=AIR_STORE, .type=AIR_U64, .a=7, .b=5, .aux=4},
      {.op=AIR_ADD, .type=AIR_U64, .a=2, .b=5},
    };
    AirBlock b = {.start=0, .end=10, .exit=AIR_RET, .result=9};
    uint8_t pf[] = {0, 0};
    AirFunction f = {.v=v, .nv=10, .block=&b, .nb=1, .argc=2, .param_f64=pf};
    AirMachineCode mc = compile_fn(AIR_TARGET_AARCH64, &f);
    assert(count_insn(mc.bytes, mc.size, 0xffc00000u, 0x29400000u) == 1); /* ldp w */
    assert(count_insn(mc.bytes, mc.size, 0xffc00000u, 0x29000000u) == 1); /* stp w */
    emit_asm(g_a64_out, "a64_ldp_stp_w", mc.bytes, mc.size);
    air_machine_code_dispose(&mc);
  }
  /* 128-bit NEON LDP Q + STP Q pairing + indexed Q load */
  {
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_U64, .imm=0}, /* src */
      {.op=AIR_ARG, .type=AIR_U64, .imm=1}, /* dst */
      {.op=AIR_V128_LOAD, .type=AIR_SVEC, .vec_bytes=16, .a=0},
      {.op=AIR_IMM, .type=AIR_U64, .imm=16},
      {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=3},
      {.op=AIR_V128_LOAD, .type=AIR_SVEC, .vec_bytes=16, .a=4},
      {.op=AIR_V128_STORE, .type=AIR_SVEC, .vec_bytes=16, .a=1, .b=2},
      {.op=AIR_ADD, .type=AIR_U64, .a=1, .b=3},
      {.op=AIR_V128_STORE, .type=AIR_SVEC, .vec_bytes=16, .a=7, .b=5},
      {.op=AIR_IMM, .type=AIR_U64, .imm=0},
    };
    AirBlock b = {.start=0, .end=10, .exit=AIR_RET, .result=9};
    uint8_t pf[] = {0, 0};
    AirFunction f = {.v=v, .nv=10, .block=&b, .nb=1, .argc=2, .param_f64=pf};
    AirRiscCode mc = emit_direct(0, &f, 1);
    assert(count_insn(mc.bytes, mc.len, 0xffc00000u, 0xad400000u) == 1); /* ldp q */
    assert(count_insn(mc.bytes, mc.len, 0xffc00000u, 0xad000000u) == 1); /* stp q */
    emit_asm(g_a64_out, "a64_ldp_stp_q", mc.bytes, mc.len);
    free(mc.bytes);
  }
  /* MADD (a + b*c), ROR (extr), BIC/ORN/EON, CTZ, BSR64 */
  {
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_U64, .imm=0},
      {.op=AIR_ARG, .type=AIR_U64, .imm=1},
      {.op=AIR_ARG, .type=AIR_U64, .imm=2},
      {.op=AIR_MUL, .type=AIR_U64, .a=1, .b=2},
      {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=3}, /* madd */
      {.op=AIR_IMM, .type=AIR_U64, .imm=13},
      {.op=AIR_IMM, .type=AIR_U64, .imm=51},
      {.op=AIR_SHR, .type=AIR_U64, .a=4, .b=5},
      {.op=AIR_SHL, .type=AIR_U64, .a=4, .b=6},
      {.op=AIR_OR, .type=AIR_U64, .a=7, .b=8},  /* ror #13 */
      {.op=AIR_BNOT, .type=AIR_U64, .a=2},
      {.op=AIR_AND, .type=AIR_U64, .a=9, .b=10}, /* bic */
      {.op=AIR_WORD_BUILTIN, .type=AIR_U64, .a=11, .aux=air_word_builtin_mode(AIR_WORD_OP_CTZ,8,0)},
      {.op=AIR_WORD_BUILTIN, .type=AIR_U64, .a=11, .aux=air_word_builtin_mode(AIR_WORD_OP_BSR,8,0)},
      {.op=AIR_ADD, .type=AIR_U64, .a=12, .b=13},
      {.op=AIR_ADD, .type=AIR_U64, .a=11, .b=14},
    };
    AirBlock b = {.start=0, .end=16, .exit=AIR_RET, .result=15};
    uint8_t pf[] = {0, 0, 0};
    AirFunction f = {.v=v, .nv=16, .block=&b, .nb=1, .argc=3, .param_f64=pf};
    AirMachineCode mc = compile_fn(AIR_TARGET_AARCH64, &f);
    assert(count_insn(mc.bytes, mc.size, 0xffe08000u, 0x9b000000u) == 1); /* madd x */
    assert(count_insn(mc.bytes, mc.size, 0xffe00000u, 0x93c00000u) == 1); /* extr/ror x */
    assert(count_insn(mc.bytes, mc.size, 0xffe0fc00u, 0x8a200000u) == 1); /* bic x */
    assert(count_insn(mc.bytes, mc.size, 0xfffffc00u, 0xdac00000u) == 1); /* rbit x */
    assert(count_insn(mc.bytes, mc.size, 0xfffffc00u, 0xdac01000u) == 2); /* clz x (ctz+bsr) */
    emit_asm(g_a64_out, "a64_idioms", mc.bytes, mc.size);
    air_machine_code_dispose(&mc);
  }
  /* Direct relaxed conditional branch + 2-target JNZ fallthrough inversion */
  {
    /* Block 0: if (a < b) goto 1 (fallthrough!) else goto 2 (inverted b.ge 2!) */
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_I64, .imm=0},
      {.op=AIR_ARG, .type=AIR_I64, .imm=1},
      {.op=AIR_ICMP, .type=AIR_BOOL, .a=0, .b=1, .aux=AIR_CC_SLT},
      {.op=AIR_IMM, .type=AIR_I64, .imm=111},
      {.op=AIR_IMM, .type=AIR_I64, .imm=222},
    };
    AirBlock blocks[] = {
      {.start=0, .end=3, .exit=AIR_JNZ, .result=2, .target=1, .target_false=2, .flags=AIR_BLOCK_EXPLICIT_FALSE},
      {.start=3, .end=4, .exit=AIR_RET, .result=3},
      {.start=4, .end=5, .exit=AIR_RET, .result=4},
    };
    uint8_t pf[] = {0, 0};
    AirFunction f = {.v=v, .nv=5, .block=blocks, .nb=3, .argc=2, .param_f64=pf};
    AirMachineCode a64 = compile_fn(AIR_TARGET_AARCH64, &f);
    /* Direct b.ge with ZERO unconditional `b` (0x14000000) instructions! */
    assert(count_insn(a64.bytes, a64.size, 0xff000010u, 0x54000000u) == 1);
    assert(count_insn(a64.bytes, a64.size, 0xfc000000u, 0x14000000u) == 0);
    emit_asm(g_a64_out, "a64_direct_jnz", a64.bytes, a64.size);
    air_machine_code_dispose(&a64);

    AirMachineCode rv = compile_fn(AIR_TARGET_RV64, &f);
    /* Direct bge with ZERO jal/auipc jumps! */
    assert(count_insn(rv.bytes, rv.size, 0x0000707fu, 0x00005063u) == 1); /* bge */
    assert(count_insn(rv.bytes, rv.size, 0x0000007fu, 0x0000006fu) == 0); /* no jal */
    emit_asm(g_rv64_out, "rv64_direct_jnz", rv.bytes, rv.size);
    air_machine_code_dispose(&rv);
  }
}

/* -------------------------------------------------------------------------
 * 4. RV64 Zba & Zbb ISA idioms
 * ------------------------------------------------------------------------- */
static void test_rv64_zba_zbb(void) {
  /* sh2add.uw + sh2add (*5) + min/max/minu/maxu + rori + andn + ctz + clz(bsr) + sext.b/h + zext.h */
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_U64, .imm=0}, /* base */
    {.op=AIR_ARG, .type=AIR_U64, .imm=1}, /* idx */
    {.op=AIR_ARG, .type=AIR_U64, .imm=2}, /* y */
    {.op=AIR_ZEXT, .type=AIR_U64, .a=1, .aux=4},
    {.op=AIR_IMM, .type=AIR_U64, .imm=2},
    {.op=AIR_SHL, .type=AIR_U64, .a=3, .b=4},
    {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=5}, /* sh2add.uw */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=6, .b=2, .aux=AIR_CC_SLT},
    {.op=AIR_SELECT, .type=AIR_I64, .a=7, .b=6, .c=2}, /* min */
    {.op=AIR_ICMP, .type=AIR_BOOL, .a=8, .b=1, .aux=AIR_CC_UGT},
    {.op=AIR_SELECT, .type=AIR_U64, .a=9, .b=8, .c=1}, /* maxu */
    {.op=AIR_IMM, .type=AIR_U64, .imm=7},
    {.op=AIR_IMM, .type=AIR_U64, .imm=57},
    {.op=AIR_SHR, .type=AIR_U64, .a=10, .b=11},
    {.op=AIR_SHL, .type=AIR_U64, .a=10, .b=12},
    {.op=AIR_OR, .type=AIR_U64, .a=13, .b=14}, /* rori 7 */
    {.op=AIR_BNOT, .type=AIR_U64, .a=2},
    {.op=AIR_AND, .type=AIR_U64, .a=15, .b=16}, /* andn */
    {.op=AIR_WORD_BUILTIN, .type=AIR_U64, .a=17, .aux=air_word_builtin_mode(AIR_WORD_OP_CTZ,8,0)}, /* ctz */
    {.op=AIR_WORD_BUILTIN, .type=AIR_U64, .a=17, .aux=air_word_builtin_mode(AIR_WORD_OP_BSR,8,0)},        /* clz + xori 63 */
    {.op=AIR_SEXT, .type=AIR_U64, .a=17, .aux=1},     /* sext.b */
    {.op=AIR_ZEXT, .type=AIR_U64, .a=17, .aux=2},     /* zext.h */
    {.op=AIR_ADD, .type=AIR_U64, .a=18, .b=19},
    {.op=AIR_ADD, .type=AIR_U64, .a=20, .b=21},
    {.op=AIR_ADD, .type=AIR_U64, .a=22, .b=23},
  };
  AirBlock b = {.start=0, .end=25, .exit=AIR_RET, .result=24};
  uint8_t pf[] = {0, 0, 0};
  AirFunction f = {
    .v=v, .nv=25, .block=&b, .nb=1, .argc=3, .param_f64=pf,
    .target_features = AIR_FEATURE_RV_ZBA | AIR_FEATURE_RV_ZBB,
  };
  AirMachineCode mc = compile_fn(AIR_TARGET_RV64, &f);
  assert(count_insn(mc.bytes, mc.size, 0xfe00707fu, 0x2000403bu) == 1); /* sh2add.uw */
  assert(count_insn(mc.bytes, mc.size, 0xfe00707fu, 0x0a004033u) == 1); /* min */
  assert(count_insn(mc.bytes, mc.size, 0xfe00707fu, 0x0a007033u) == 1); /* maxu */
  assert(count_insn(mc.bytes, mc.size, 0xfc00707fu, 0x60005013u) == 1); /* rori */
  assert(count_insn(mc.bytes, mc.size, 0xfe00707fu, 0x40007033u) == 1); /* andn */
  assert(count_insn(mc.bytes, mc.size, 0xfff0707fu, 0x60101013u) == 1); /* ctz */
  assert(count_insn(mc.bytes, mc.size, 0xfff0707fu, 0x60001013u) == 1); /* clz */
  assert(count_insn(mc.bytes, mc.size, 0xfff0707fu, 0x60401013u) == 1); /* sext.b */
  assert(count_insn(mc.bytes, mc.size, 0xfff0707fu, 0x0800403bu) == 1); /* zext.h */
  emit_asm(g_rv64_out, "rv64_zba_zbb", mc.bytes, mc.size);
  air_machine_code_dispose(&mc);
}

/* -------------------------------------------------------------------------
 * 5. AirLoopInfo nesting depth weighting in RA + >64-block LICM & cross-SSA
 * ------------------------------------------------------------------------- */
static void test_loop_depth_ra_priority(int rv) {
  /* Build a 2-level nested loop (outer depth=1, inner depth=2) with 18 live
   * AirVars: vars 0..14 used only in outer loop (depth 1), vars 15..17 used
   * inside inner loop (depth 2). Even though outer vars appear first and have
   * equal static use count, AirLoopInfo exponential depth weighting MUST keep
   * all 3 inner-loop vars (15..17) in physical registers! */
  enum { NVARS = 18 };
  AirVar vars[NVARS];
  for (unsigned i = 0; i < NVARS; i++) vars[i] = (AirVar){.type=AIR_U64};
  AirValue v[256];
  AirBlock blocks[6];
  unsigned n = 0;
  /* Block 0: init all 18 vars from arg0 */
  unsigned arg0 = n++; v[arg0] = (AirValue){.op=AIR_ARG, .type=AIR_U64, .imm=0};
  for (unsigned i = 0; i < NVARS; i++)
    v[n++] = (AirValue){.op=AIR_VSET, .type=AIR_U64, .a=arg0, .imm=i};
  blocks[0] = (AirBlock){.start=0, .end=n, .exit=AIR_NEXT};
  /* Block 1: outer loop header (depth 1): touch vars 0..14 */
  unsigned b1s = n;
  unsigned acc = n++; v[acc] = (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=1};
  for (unsigned i = 0; i < 15; i++) {
    unsigned g = n++; v[g] = (AirValue){.op=AIR_VGET, .type=AIR_U64, .imm=i};
    unsigned s = n++; v[s] = (AirValue){.op=AIR_ADD, .type=AIR_U64, .a=g, .b=acc};
    v[n++] = (AirValue){.op=AIR_VSET, .type=AIR_U64, .a=s, .imm=i};
  }
  blocks[1] = (AirBlock){.start=b1s, .end=n, .exit=AIR_NEXT};
  /* Block 2: inner loop (depth 2): touch vars 15..17 */
  unsigned b2s = n;
  unsigned one = n++; v[one] = (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=1};
  unsigned last_cnt = 0;
  for (unsigned i = 15; i < NVARS; i++) {
    unsigned g = n++; v[g] = (AirValue){.op=AIR_VGET, .type=AIR_U64, .imm=i};
    unsigned s = n++; v[s] = (AirValue){.op=AIR_SUB, .type=AIR_U64, .a=g, .b=one};
    v[n++] = (AirValue){.op=AIR_VSET, .type=AIR_U64, .a=s, .imm=i};
    last_cnt = s;
  }
  blocks[2] = (AirBlock){.start=b2s, .end=n, .exit=AIR_JNZ, .result=last_cnt, .target=2};
  /* Block 3: outer latch -> back to block 1 */
  unsigned b3s = n;
  unsigned oc = n++; v[oc] = (AirValue){.op=AIR_VGET, .type=AIR_U64, .imm=0};
  blocks[3] = (AirBlock){.start=b3s, .end=n, .exit=AIR_JNZ, .result=oc, .target=1};
  /* Block 4: return sum of inner vars */
  unsigned b4s = n;
  unsigned r0 = n++; v[r0] = (AirValue){.op=AIR_VGET, .type=AIR_U64, .imm=15};
  unsigned r1 = n++; v[r1] = (AirValue){.op=AIR_VGET, .type=AIR_U64, .imm=16};
  unsigned r2 = n++; v[r2] = (AirValue){.op=AIR_VGET, .type=AIR_U64, .imm=17};
  unsigned s0 = n++; v[s0] = (AirValue){.op=AIR_ADD, .type=AIR_U64, .a=r0, .b=r1};
  unsigned s1 = n++; v[s1] = (AirValue){.op=AIR_ADD, .type=AIR_U64, .a=s0, .b=r2};
  blocks[4] = (AirBlock){.start=b4s, .end=n, .exit=AIR_RET, .result=s1};

  uint8_t pf[] = {0};
  AirFunction f = {.v=v, .nv=n, .block=blocks, .nb=5, .vars=vars, .nvars=NVARS,
                   .argc=1, .param_f64=pf};
  AirAllocation a = {0};
  AirOffsets off = {0};
  AirRiscCode code = {.rv=rv};
  const char *why = NULL;
  assert(air_valid(&f) && air_optimize(&f, &a));
  assert(risc_generate_mode(&f, &a, &off, &code, &why, 1, 0));
  /* All three depth-2 inner-loop vars MUST have physical registers! */
  for (unsigned i = 15; i < NVARS; i++)
    assert(a.var_reg[i] >= 0);
  free(off.value); free(off.end); free(off.block);
  free(off.labels); free(off.blob_refs);
  free(code.bytes);
  free_alloc(&a);
}

static void test_large_cfg_over_64_blocks_licm(void) {
  /* Construct an 80-block function (> AIR_CFG_MAX_BLOCKS=64): a 74-block
   * acyclic chain followed by a counted loop whose header computes an
   * invariant (a * b + 7) * 3 on every iteration. Verify LICM hoists it on
   * both AArch64 and RV64 (lifting the old 64-block cap) and executes cleanly! */
  enum { CHAIN = 74, NB = CHAIN + 4 };
  AirVar vars[4] = {{AIR_U64}, {AIR_U64}, {AIR_U64}, {AIR_U64}}; /* n, a, b, acc */
  AirValue *v = (AirValue *)calloc(512, sizeof *v);
  AirBlock *blocks = (AirBlock *)calloc(NB, sizeof *blocks);
  assert(v && blocks);
  unsigned n = 0;
  /* Block 0: capture args into vars 0..3 */
  unsigned a0 = n++; v[a0] = (AirValue){.op=AIR_ARG, .type=AIR_U64, .imm=0};
  unsigned a1 = n++; v[a1] = (AirValue){.op=AIR_ARG, .type=AIR_U64, .imm=1};
  unsigned a2 = n++; v[a2] = (AirValue){.op=AIR_ARG, .type=AIR_U64, .imm=2};
  unsigned z0 = n++; v[z0] = (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=0};
  v[n++] = (AirValue){.op=AIR_VSET, .type=AIR_U64, .a=a0, .imm=0};
  v[n++] = (AirValue){.op=AIR_VSET, .type=AIR_U64, .a=a1, .imm=1};
  v[n++] = (AirValue){.op=AIR_VSET, .type=AIR_U64, .a=a2, .imm=2};
  v[n++] = (AirValue){.op=AIR_VSET, .type=AIR_U64, .a=z0, .imm=3};
  blocks[0] = (AirBlock){.start=0, .end=n, .exit=AIR_JMP, .target=1};
  for (unsigned k = 1; k < CHAIN; k++) {
    unsigned bs = n;
    unsigned t = n++; v[t] = (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=k};
    unsigned c = n++; v[c] = (AirValue){.op=AIR_ICMP, .type=AIR_BOOL, .a=t, .b=t, .aux=AIR_CC_EQ};
    blocks[k] = (AirBlock){.start=bs, .end=n, .exit=AIR_JNZ, .result=c,
                           .target=k + 1, .target_false=k + 1, .flags=AIR_BLOCK_EXPLICIT_FALSE};
  }
  /* Block CHAIN: dedicated preheader -> loop header CHAIN+1 */
  blocks[CHAIN] = (AirBlock){.start=n, .end=n, .exit=AIR_NEXT};
  /* Block CHAIN+1: loop header with invariant (a * b + 7) */
  unsigned hs = n;
  unsigned gn = n++; v[gn] = (AirValue){.op=AIR_VGET, .type=AIR_U64, .imm=0};
  unsigned ga = n++; v[ga] = (AirValue){.op=AIR_VGET, .type=AIR_U64, .imm=1};
  unsigned gb = n++; v[gb] = (AirValue){.op=AIR_VGET, .type=AIR_U64, .imm=2};
  unsigned gacc = n++; v[gacc] = (AirValue){.op=AIR_VGET, .type=AIR_U64, .imm=3};
  unsigned mul = n++; v[mul] = (AirValue){.op=AIR_MUL, .type=AIR_U64, .a=ga, .b=gb};
  unsigned k7 = n++; v[k7] = (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=7};
  unsigned inv = n++; v[inv] = (AirValue){.op=AIR_ADD, .type=AIR_U64, .a=mul, .b=k7};
  unsigned nacc = n++; v[nacc] = (AirValue){.op=AIR_ADD, .type=AIR_U64, .a=gacc, .b=inv};
  v[n++] = (AirValue){.op=AIR_VSET, .type=AIR_U64, .a=nacc, .imm=3};
  unsigned k1 = n++; v[k1] = (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=1};
  unsigned nn = n++; v[nn] = (AirValue){.op=AIR_SUB, .type=AIR_U64, .a=gn, .b=k1};
  v[n++] = (AirValue){.op=AIR_VSET, .type=AIR_U64, .a=nn, .imm=0};
  blocks[CHAIN + 1] = (AirBlock){.start=hs, .end=n, .exit=AIR_JNZ, .result=nn, .target=CHAIN + 1};
  /* Block CHAIN+2: exit */
  unsigned es = n;
  unsigned out = n++; v[out] = (AirValue){.op=AIR_VGET, .type=AIR_U64, .imm=3};
  blocks[CHAIN + 2] = (AirBlock){.start=es, .end=n, .exit=AIR_RET, .result=out};
  /* Block CHAIN+3: unused return */
  unsigned ds = n;
  unsigned dz = n++; v[dz] = (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=0};
  blocks[CHAIN + 3] = (AirBlock){.start=ds, .end=n, .exit=AIR_RET, .result=dz};

  uint8_t pf[] = {0, 0, 0};
  AirFunction input = {
    .v=v, .nv=n, .vcap=512, .block=blocks, .nb=NB, .bcap=NB,
    .vars=vars, .nvars=4, .varcap=4, .argc=3, .param_f64=pf,
    .is_aot=1, .heavy_opt=1,
  };
  assert(air_valid(&input));

  AirMachineCode a64 = compile_fn(AIR_TARGET_AARCH64, &input);
  emit_asm(g_a64_out, "a64_large_cfg_licm", a64.bytes, a64.size);
  air_machine_code_dispose(&a64);

  AirMachineCode rv = compile_fn(AIR_TARGET_RV64, &input);
  emit_asm(g_rv64_out, "rv64_large_cfg_licm", rv.bytes, rv.size);
  air_machine_code_dispose(&rv);

  free(v);
  free(blocks);
}

int main(int argc, char **argv) {
  for (int i = 1; i + 1 < argc; i += 2) {
    if (!strcmp(argv[i], "--emit-a64")) {
      g_a64_out = fopen(argv[i + 1], "w");
      assert(g_a64_out);
    } else if (!strcmp(argv[i], "--emit-rv64")) {
      g_rv64_out = fopen(argv[i + 1], "w");
      assert(g_rv64_out);
    }
  }
  test_native_i32_arith();
  test_native_i32_div_cmp_sel();
  test_native_u32_rv64_sign_invariant();
  test_ext32_fusion_and_elision();
  test_a64_addressing_and_idioms();
  test_rv64_zba_zbb();
  test_loop_depth_ra_priority(0);
  test_loop_depth_ra_priority(1);
  test_large_cfg_over_64_blocks_licm();
  if (g_a64_out) assert(!fclose(g_a64_out));
  if (g_rv64_out) assert(!fclose(g_rv64_out));
  puts("RISC_O2_CODEGEN_PASS");
  return 0;
}
