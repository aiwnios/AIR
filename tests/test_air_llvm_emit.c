#include "air/llvm_emit.h"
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

int main(void) {
  FILE *f = tmpfile();
  assert(f != NULL);
  fputs("target triple = \"x86_64-unknown-linux-gnu\"\n\n", f);
  air_emit_llvm_intrinsics(f);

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
  assert(strstr(ir, "fmul double") != NULL);
  assert(strstr(ir, "fadd double") != NULL);

  free(ir);
  puts("AIR_LLVM_EMIT_PASS");
  return 0;
}
