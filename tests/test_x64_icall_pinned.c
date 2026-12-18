#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

static void *alloc_exec(const AirMachineCode *code) {
  void *p = mmap(NULL, code->size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, code->bytes, code->size);
  __builtin___clear_cache(p, (char *)p + code->size);
  assert(mprotect(p, code->size, PROT_READ | PROT_EXEC) == 0);
  return p;
}

static uint64_t cb6_sysv(uint64_t a, uint64_t b, uint64_t c,
                         uint64_t d, uint64_t e, uint64_t f) {
  return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6;
}

static uint64_t __attribute__((ms_abi))
cb6_win(uint64_t a, uint64_t b, uint64_t c,
        uint64_t d, uint64_t e, uint64_t f) {
  return cb6_sysv(a, b, c, d, e, f);
}

static uint64_t cb8_sysv(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                         uint64_t e, uint64_t f, uint64_t g, uint64_t h) {
  return cb6_sysv(a, b, c, d, e, f) + g * 7 + h * 8;
}

static uint64_t __attribute__((ms_abi))
cb8_win(uint64_t a, uint64_t b, uint64_t c, uint64_t d,
        uint64_t e, uint64_t f, uint64_t g, uint64_t h) {
  return cb8_sysv(a, b, c, d, e, f, g, h);
}

static uint64_t cb_vararg6_f64(uint64_t a, uint64_t b, uint64_t c,
                               uint64_t d, uint64_t e, uint64_t f, ...) {
  va_list ap;
  va_start(ap, f);
  double x = va_arg(ap, double);
  uint64_t g = va_arg(ap, uint64_t);
  va_end(ap);
  return cb6_sysv(a, b, c, d, e, f) + (uint64_t)x * 100 + g * 1000;
}

static uint64_t cb6_plus_f64(uint64_t a, uint64_t b, uint64_t c,
                             uint64_t d, uint64_t e, uint64_t f, double x) {
  return cb6_sysv(a, b, c, d, e, f) + (uint64_t)x * 100;
}

static uint64_t bits_f64(double x) {
  uint64_t u = 0;
  memcpy(&u, &x, sizeof u);
  return u;
}

/* Pin r10+r11 (as stdatomic does) and perform a 6-arg or 8-arg indirect call. */
static void test_pinned_icall_n(AirTarget target, unsigned nargs, int ms_abi) {
  uint8_t param_f64[9] = {0};
  AirValue v[16] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0}, /* callee */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1}, /* a */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 2}, /* b */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 3}, /* c */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 4}, /* d */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 5}, /* e */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 6}, /* f */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 7}, /* g */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 8}, /* h */
    {.op = AIR_PIN_SET, .type = AIR_U64, .a = 1, .aux = 10},
    {.op = AIR_PIN_SET, .type = AIR_U64, .a = 2, .aux = 11},
    {.op = AIR_PIN_GET, .type = AIR_U64, .aux = 10},
    {.op = AIR_PIN_GET, .type = AIR_U64, .aux = 11},
    {.op = AIR_CALL, .type = AIR_U64, .a = 0, .aux = 0},
    {.op = AIR_ADD, .type = AIR_U64, .a = 11, .b = 12},
    {.op = AIR_ADD, .type = AIR_U64, .a = 13, .b = 14},
  };
  if (nargs < 8) {
    v[7] = (AirValue){.op = AIR_NOP};
    v[8] = (AirValue){.op = AIR_NOP};
  }
  AirCallArg args[8] = {
    {.val = 1}, {.val = 2}, {.val = 3}, {.val = 4},
    {.val = 5}, {.val = 6}, {.val = 7}, {.val = 8},
  };
  AirCall calls[1] = {{.nargs = nargs, .x64_ms_abi = (uint8_t)ms_abi}};
  AirBlock b[1] = {{.start = 0, .end = 16, .exit = AIR_RET, .result = 15}};
  AirFunction f = {
    .v = v, .nv = 16, .block = b, .nb = 1,
    .argc = 1 + nargs, .param_f64 = param_f64,
    .calls = calls, .ncalls = 1,
    .call_args = args, .ncall_args = nargs,
    .npins = 2, .pin_regs = {10, 11},
  };
  AirMachineCode code = {0};
  assert(air_compile(target, &f, &code));
  void *mem = alloc_exec(&code);
  if (target == AIR_TARGET_X64_WIN64) {
    if (nargs == 6) {
      uint64_t (__attribute__((ms_abi)) *fn)(uintptr_t, uint64_t, uint64_t, uint64_t,
                                             uint64_t, uint64_t, uint64_t) = mem;
      assert(fn((uintptr_t)cb6_win, 10, 20, 30, 40, 50, 60) ==
             cb6_sysv(10, 20, 30, 40, 50, 60) + 30);
    } else {
      uint64_t (__attribute__((ms_abi)) *fn)(uintptr_t, uint64_t, uint64_t, uint64_t,
                                             uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) = mem;
      assert(fn((uintptr_t)cb8_win, 10, 20, 30, 40, 50, 60, 70, 80) ==
             cb8_sysv(10, 20, 30, 40, 50, 60, 70, 80) + 30);
    }
  } else {
    if (nargs == 6) {
      uint64_t (*fn)(uintptr_t, uint64_t, uint64_t, uint64_t,
                     uint64_t, uint64_t, uint64_t) = mem;
      uintptr_t cb = ms_abi ? (uintptr_t)cb6_win : (uintptr_t)cb6_sysv;
      assert(fn(cb, 10, 20, 30, 40, 50, 60) ==
             cb6_sysv(10, 20, 30, 40, 50, 60) + 30);
    } else {
      uint64_t (*fn)(uintptr_t, uint64_t, uint64_t, uint64_t,
                     uint64_t, uint64_t, uint64_t, uint64_t, uint64_t) = mem;
      uintptr_t cb = ms_abi ? (uintptr_t)cb8_win : (uintptr_t)cb8_sysv;
      assert(fn(cb, 10, 20, 30, 40, 50, 60, 70, 80) ==
             cb8_sysv(10, 20, 30, 40, 50, 60, 70, 80) + 30);
    }
  }
  assert(munmap(mem, code.size) == 0);
  air_machine_code_dispose(&code);
}

/* Pin r10+r11 and call a 6-int + 1-double + 1-stack variadic function indirectly
   with dynamic vargc_val. All non-pinned volatile GPRs are busy, exercising
   x64_call_mem from spill and RAX vargc_val setup after GPR arg loads. */
static void test_sysv_pinned_vararg_mem_callee(void) {
  uint8_t param_f64[2] = {0, 0};
  AirValue v[18] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0}, /* callee */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1}, /* vargc_val */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 2},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 4},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 5},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 6},
    {.op = AIR_IMM, .type = AIR_F64, .imm = bits_f64(7.0)},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 8},
    {.op = AIR_PIN_SET, .type = AIR_U64, .a = 2, .aux = 10},
    {.op = AIR_PIN_SET, .type = AIR_U64, .a = 3, .aux = 11},
    {.op = AIR_PIN_GET, .type = AIR_U64, .aux = 10},
    {.op = AIR_PIN_GET, .type = AIR_U64, .aux = 11},
    {.op = AIR_CALL, .type = AIR_U64, .a = 0, .aux = 0},
    {.op = AIR_ADD, .type = AIR_U64, .a = 12, .b = 13},
    {.op = AIR_ADD, .type = AIR_U64, .a = 14, .b = 15},
  };
  AirCallArg args[8] = {
    {.val = 2}, {.val = 3}, {.val = 4}, {.val = 5},
    {.val = 6}, {.val = 7}, {.val = 8, .is_f64 = 1}, {.val = 9},
  };
  AirCall calls[1] = {{.nargs = 8, .is_vararg = 1, .has_vargc_val = 1, .vargc_val = 1}};
  AirBlock b[1] = {{.start = 0, .end = 17, .exit = AIR_RET, .result = 16}};
  AirFunction f = {
    .v = v, .nv = 17, .block = b, .nb = 1,
    .argc = 2, .param_f64 = param_f64,
    .calls = calls, .ncalls = 1,
    .call_args = args, .ncall_args = 8,
    .npins = 2, .pin_regs = {10, 11},
  };
  AirMachineCode code = {0};
  assert(air_compile(AIR_TARGET_X64_SYSV, &f, &code));
  void *mem = alloc_exec(&code);
  uint64_t (*fn)(uintptr_t, uint64_t) = mem;
  assert(fn((uintptr_t)cb_vararg6_f64, 8) == cb6_sysv(1, 2, 3, 4, 5, 6) + 700 + 8000 + 3);
  assert(munmap(mem, code.size) == 0);
  air_machine_code_dispose(&code);
}

/* Pin rax+r10+r11 and perform a 6-int + 1-imm-f64 indirect call to an
   immediate callee address (exercises call_tmp_disp + XMM-before-GPR).
   Result is written through *out because epilogue restores pinned RAX. */
static void test_sysv_pinned_rax_r10_r11_imm_callee(void) {
  uint8_t param_f64[2] = {0, 0};
  AirValue v[18] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0}, /* out ptr */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1}, /* x */
    {.op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(uintptr_t)cb6_plus_f64},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 2},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 4},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 5},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 6},
    {.op = AIR_IMM, .type = AIR_F64, .imm = bits_f64(9.0)},
    {.op = AIR_PIN_SET, .type = AIR_U64, .a = 1, .aux = 0},
    {.op = AIR_PIN_SET, .type = AIR_U64, .a = 3, .aux = 10},
    {.op = AIR_PIN_SET, .type = AIR_U64, .a = 4, .aux = 11},
    {.op = AIR_PIN_GET, .type = AIR_U64, .aux = 0},
    {.op = AIR_PIN_GET, .type = AIR_U64, .aux = 10},
    {.op = AIR_PIN_GET, .type = AIR_U64, .aux = 11},
    {.op = AIR_CALL, .type = AIR_U64, .a = 2, .aux = 0},
    {.op = AIR_ADD, .type = AIR_U64, .a = 15, .b = 12},
    {.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = 16},
  };
  AirCallArg args[7] = {
    {.val = 1}, {.val = 3}, {.val = 4}, {.val = 5},
    {.val = 6}, {.val = 7}, {.val = 8, .is_f64 = 1},
  };
  AirCall calls[1] = {{.nargs = 7}};
  AirBlock b[1] = {{.start = 0, .end = 18, .exit = AIR_RET, .result = 16}};
  AirFunction f = {
    .v = v, .nv = 18, .block = b, .nb = 1,
    .argc = 2, .param_f64 = param_f64,
    .calls = calls, .ncalls = 1,
    .call_args = args, .ncall_args = 7,
    .npins = 3, .pin_regs = {0, 10, 11},
  };
  AirMachineCode code = {0};
  assert(air_compile(AIR_TARGET_X64_SYSV, &f, &code));
  void *mem = alloc_exec(&code);
  void (*fn)(uint64_t *, uint64_t) = mem;
  uint64_t out = 0;
  fn(&out, 10);
  assert(out == cb6_plus_f64(10, 2, 3, 4, 5, 6, 9.0) + 10);
  assert(munmap(mem, code.size) == 0);
  air_machine_code_dispose(&code);
}

/* Leaf function with r10+r11 pinned where incoming arg 4 (RCX) is live across
   an AIR_ICMP (which uses L->tmp1 = RCX when r10/r11 are pinned). */
static void test_sysv_pinned_arg4_rcx_live(void) {
  uint8_t param_f64[4] = {0};
  AirValue v[12] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 3}, /* RCX */
    {.op = AIR_PIN_SET, .type = AIR_U64, .a = 0, .aux = 10},
    {.op = AIR_PIN_SET, .type = AIR_U64, .a = 1, .aux = 11},
    {.op = AIR_PIN_GET, .type = AIR_U64, .aux = 10},
    {.op = AIR_PIN_GET, .type = AIR_U64, .aux = 11},
    {.op = AIR_ICMP, .type = AIR_U64, .a = 6, .b = 7, .aux = AIR_CC_EQ},
    {.op = AIR_ADD, .type = AIR_U64, .a = 3, .b = 8},
    {.op = AIR_ADD, .type = AIR_U64, .a = 9, .b = 2},
  };
  AirBlock b[1] = {{.start = 0, .end = 11, .exit = AIR_RET, .result = 10}};
  AirFunction f = {
    .v = v, .nv = 11, .block = b, .nb = 1,
    .argc = 4, .param_f64 = param_f64,
    .npins = 2, .pin_regs = {10, 11},
  };
  AirMachineCode code = {0};
  assert(air_compile(AIR_TARGET_X64_SYSV, &f, &code));
  void *mem = alloc_exec(&code);
  uint64_t (*fn)(uint64_t, uint64_t, uint64_t, uint64_t) = mem;
  assert(fn(5, 5, 100, 42) == 143);
  assert(fn(5, 6, 100, 42) == 142);
  assert(munmap(mem, code.size) == 0);
  air_machine_code_dispose(&code);
}

int main(void) {
  test_pinned_icall_n(AIR_TARGET_X64_SYSV, 6, 0);
  test_pinned_icall_n(AIR_TARGET_X64_SYSV, 8, 0);
  test_pinned_icall_n(AIR_TARGET_X64_SYSV, 6, 1);
  test_pinned_icall_n(AIR_TARGET_X64_SYSV, 8, 1);
  test_pinned_icall_n(AIR_TARGET_X64_WIN64, 6, 0);
  test_pinned_icall_n(AIR_TARGET_X64_WIN64, 8, 0);
  test_sysv_pinned_vararg_mem_callee();
  test_sysv_pinned_rax_r10_r11_imm_callee();
  test_sysv_pinned_arg4_rcx_live();
  return 0;
}
