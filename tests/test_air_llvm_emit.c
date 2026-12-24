#include "air/llvm_emit.h"
#include "air/block_ir.h"
#include "air/text.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void emit_text_fn(FILE *out, const char *air_src, const char *name, int no_red_zone) {
  AirTextError err = {0};
  AirTextProgram *prog = air_text_parse(air_src, strlen(air_src), &err);
  if (!prog) {
    fprintf(stderr, "parse failed for %s: %s (line %u)\n", name, err.message, err.line);
    exit(1);
  }
  AirLlvmOptions opts = {.fn_name = name, .is_internal = 0, .no_red_zone = no_red_zone};
  const char *why = air_emit_llvm_fn(out, air_text_function(prog), &opts, NULL);
  if (why) {
    fprintf(stderr, "air_emit_llvm_fn failed for %s: %s\n", name, why);
    exit(1);
  }
  air_text_free(prog);
}

/* A fixed offset into the logical frame must remain a pointer, but an
 * ordinary integer address, out-of-frame access, or volatile use must not
 * acquire that representation. The same address can have other users. */
enum { COMMUTE=1, VOL=2, SYMBOL=4, DYNAMIC=8, UNKNOWN_BASE=16 };
static void check_frame_offset(AirOp op, uint64_t delta, int width, unsigned flags,
                               int want_gep) {
  AirValue v[] = {
    {.op=AIR_ARG, .type=AIR_I64},
    {.op=flags & UNKNOWN_BASE ? AIR_ARG : AIR_FRAME_ADDR, .type=AIR_I64, .imm=0},
    {.op=flags & DYNAMIC ? AIR_ARG : AIR_IMM, .type=AIR_U64, .imm=flags & DYNAMIC ? 0 : delta,
     .symbol_kind=flags & SYMBOL ? AIR_SYMBOL_WASM_TABLE : AIR_SYMBOL_NONE},
    {.op=op, .type=AIR_I64, .a=flags & COMMUTE ? 2:1, .b=flags & COMMUTE ? 1:2},
    {.op=AIR_STORE, .type=AIR_I64, .a=3, .b=0, .aux=width|(flags & VOL ? 64 : 0)},
    {.op=AIR_LOAD, .type=AIR_I64, .a=3, .aux=width|(flags & VOL ? 64 : 0)},
    {.op=AIR_XOR, .type=AIR_I64, .a=3, .b=5},
  };
  AirBlock block = {.start=0, .end=7, .result=6, .exit=AIR_RET};
  AirFunction fn = {.v=v, .nv=7, .block=&block, .nb=1, .argc=1, .frame_size=16};
  AirLlvmOptions opts = {.fn_name="offset"};
  char *ir = NULL;
  size_t len = 0;
  assert(!air_emit_llvm_fn_str(&ir, &len, &fn, &opts, NULL));
  assert(!!strstr(ir, "%sp4 = getelementptr i8, ptr %frame") == want_gep);
  assert(!!strstr(ir, "%lp5 = getelementptr i8, ptr %frame") == want_gep);
  assert(strstr(ir, "%v3 = ") && strstr(ir, " = add i64 %v3, 0"));
  free(ir);
}

static void check_f32_ops(void) {
  AirValue v[] = {
    {.op=AIR_IMM, .type=AIR_F32, .imm=0x3f800000u},
    {.op=AIR_IMM, .type=AIR_F32, .imm=0x40000000u},
    {.op=AIR_IMM, .type=AIR_I64, .imm=1},
    {.op=AIR_SELECT, .type=AIR_F32, .a=2, .b=0, .c=1},
    {.op=AIR_BITCAST_I2F, .type=AIR_F32, .a=2},
    {.op=AIR_BITCAST_F2I, .type=AIR_I64, .a=0},
  };
  AirBlock block = {.start=0, .end=6, .result=5, .exit=AIR_RET};
  AirFunction fn = {.v=v, .nv=6, .block=&block, .nb=1};
  AirLlvmOptions opts = {.fn_name="f32ops"};
  assert(air_valid(&fn));
  char *ir = NULL;
  size_t len = 0;
  assert(!air_emit_llvm_fn_str(&ir, &len, &fn, &opts, NULL));
  assert(strstr(ir, "select i1 %sc3, float") != NULL);
  assert(strstr(ir, "trunc i64 %ci4 to i32") != NULL);
  assert(strstr(ir, "bitcast i32 %bf4 to float") != NULL);
  assert(strstr(ir, "bitcast float %v0 to i32") != NULL);
  free(ir);
}

int main(void) {
  check_frame_offset(AIR_ADD, 7, 8, 0, 1);
  check_f32_ops();
  check_frame_offset(AIR_ADD, (uint64_t)-16, 2, COMMUTE, 1);
  check_frame_offset(AIR_SUB, 16, 8, 0, 1);
  check_frame_offset(AIR_SUB, (uint64_t)-79, 1, 0, 1);
  check_frame_offset(AIR_ADD, 79, 2, 0, 0); /* last byte straddles frame */
  check_frame_offset(AIR_SUB, 17, 1, 0, 0); /* before first byte */
  check_frame_offset(AIR_ADD, UINT64_C(1)<<63, 1, 0, 0);
  check_frame_offset(AIR_SUB, 4, 8, COMMUTE, 0);
  check_frame_offset(AIR_ADD, 7, 8, VOL, 0);
  check_frame_offset(AIR_ADD, 7, 8, SYMBOL, 0);
  check_frame_offset(AIR_ADD, 7, 8, DYNAMIC, 0);
  check_frame_offset(AIR_ADD, 7, 8, UNKNOWN_BASE, 0);
  FILE *f = tmpfile();
  assert(f != NULL);
  fputs("target triple = \"x86_64-unknown-linux-gnu\"\n\n", f);
  air_emit_llvm_intrinsics(f);

  emit_text_fn(f,
      "air 3\nfn r32 u64 u64\nblock 0\n"
      "0 = arg u64 0 0 0 0 0\n"
      "1 = x64_ror_imm u64 0 0 0 8197 0\nret 1\n",
      "air_r32", 0);
  emit_text_fn(f,
      "air 3\nfn r64 u64 u64\nblock 0\n"
      "0 = arg u64 0 0 0 0 0\n"
      "1 = x64_ror_imm u64 0 0 0 16385 0\nret 1\n",
      "air_r64", 0);

  emit_text_fn(f,
      "fn sum i64 i64 %n\n"
      "    .reg .s64 %sum;\n"
      "    .reg .pred %more;\n"
      "    mov.s64 %sum, 0;\n"
      "loop:\n"
      "    setp.lt.s64 %more, 0, %n;\n"
      "    @!%more bra done;\n"
      "    add.s64 %sum, %sum, %n;\n"
      "    sub.s64 %n, %n, 1;\n"
      "    bra loop;\n"
      "done:\n"
      "    ret %sum;\n",
      "air_sum_loop", 1);

  emit_text_fn(f,
      "fn fma_like f64 f64 %a f64 %b f64 %c\n"
      "    .reg .f64 %p;\n"
      "    .reg .f64 %r;\n"
      "    mul.f64 %p, %a, %b;\n"
      "    add.f64 %r, %p, %c;\n"
      "    ret %r;\n",
      "air_fma_like", 0);

  long sz = ftell(f);
  assert(sz > 200);
  rewind(f);
  char *ir = (char *)calloc(1, (size_t)sz + 1);
  assert(ir != NULL);
  assert(fread(ir, 1, (size_t)sz, f) == (size_t)sz);
  fclose(f);

  assert(strstr(ir, "define dso_local i64 @air_sum_loop(i64 %p0) \"frame-pointer\"=\"all\" noredzone {") != NULL);
  assert(strstr(ir, "define dso_local double @air_fma_like(double %p0, double %p1, double %p2) \"frame-pointer\"=\"all\" {") != NULL);
  assert(strstr(ir, "lshr i32 %rotin1, 5") != NULL);
  assert(strstr(ir, "shl i32 %rotin1, 27") != NULL);
  assert(strstr(ir, "zext i32 %rotout1 to i64") != NULL);
  assert(strstr(ir, "shl i64 ") != NULL);
  assert(strstr(ir, "fmul double") != NULL);
  assert(strstr(ir, "fadd double") != NULL);

  free(ir);
  puts("AIR_LLVM_EMIT_PASS");
  return 0;
}
