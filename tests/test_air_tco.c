#undef NDEBUG
#include "air/air.h"
#include "air/block_tco.h"
#include "air/emitters/risc64.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <sys/mman.h>
#define AIR_TCO_HAS_MMAP 1
#endif

#if defined(__x86_64__) && !defined(_WIN32)
#define AIR_HOST_TARGET AIR_TARGET_X64_SYSV
#define AIR_HAS_HOST_EXEC 1
#elif defined(__aarch64__) && !defined(_WIN32)
#define AIR_HOST_TARGET AIR_TARGET_AARCH64
#define AIR_HAS_HOST_EXEC 1
#elif defined(__riscv) && __riscv_xlen == 64 && !defined(_WIN32)
#define AIR_HOST_TARGET AIR_TARGET_RV64
#define AIR_HAS_HOST_EXEC 1
#else
#define AIR_HAS_HOST_EXEC 0
#endif

static void *copy_heap(const void *src, size_t n, size_t sz) {
  void *p = calloc(n ? n : 1, sz);
  assert(p != NULL);
  if (n && src) memcpy(p, src, n * sz);
  return p;
}

static void free_fn(AirFunction *f) {
  free(f->v);
  free(f->block);
  free(f->vars);
  free(f->calls);
  free(f->call_args);
  free(f->param_f64);
  memset(f, 0, sizeof *f);
}

static unsigned count_calls(const AirFunction *f) {
  unsigned n = 0;
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == AIR_CALL) n++;
  return n;
}

static void compile_all_targets(const AirFunction *f, int include_wasm) {
  const AirTarget targets[] = {
    AIR_TARGET_X64_SYSV,
    AIR_TARGET_X64_WIN64,
    AIR_TARGET_AARCH64,
    AIR_TARGET_RV64,
    AIR_TARGET_S390X,
    AIR_TARGET_WASM64,
    AIR_TARGET_WASM32,
  };
  unsigned count = include_wasm ? 7u : 5u;
  for (unsigned i = 0; i < count; i++) {
    AirMachineCode code = {0};
    AirCompileError err = {0};
    AirFunction copy = *f;
    copy.v = (AirValue *)copy_heap(f->v, f->nv, sizeof *f->v);
    copy.block = (AirBlock *)copy_heap(f->block, f->nb, sizeof *f->block);
    copy.vars = (AirVar *)copy_heap(f->vars, f->nvars, sizeof *f->vars);
    copy.calls = (AirCall *)copy_heap(f->calls, f->ncalls, sizeof *f->calls);
    copy.call_args = (AirCallArg *)copy_heap(f->call_args, f->ncall_args, sizeof *f->call_args);
    int ok = air_compile_detailed(targets[i], &copy, &code, NULL, &err);
    if (!ok || !code.bytes || !code.size) {
      fprintf(stderr, "compile_all_targets failed target=%d msg=%s line=%u\n",
              (int)targets[i], err.message ? err.message : "(null)", err.line);
    }
    assert(ok && code.bytes && code.size > 0);
    air_machine_code_dispose(&code);
    free(copy.v); free(copy.block); free(copy.vars); free(copy.calls); free(copy.call_args);
  }
}

#if AIR_HAS_HOST_EXEC && AIR_TCO_HAS_MMAP
static void *alloc_exec(const AirMachineCode *code, size_t *map_len) {
  size_t sz = (code->size + 4095u) & ~(size_t)4095u;
  if (!sz) sz = 4096u;
  void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, code->bytes, code->size);
#if defined(__aarch64__) || defined(__riscv)
  __builtin___clear_cache((char *)p, (char *)p + code->size);
#endif
  *map_len = sz;
  return p;
}
#endif

/* 1. Self-tail-recursion: countdown(n) -> 0 for n = 1,000,000 in O(1) stack. */
static void test_countdown_tco(void) {
  const uint64_t self_addr = 0x12340000ULL;
  uint8_t pf64[] = {0};
  AirCall calls[] = {{ .arg_start = 0, .nargs = 1, .ret_f64 = 0 }};
  AirCallArg cargs[] = {{ .val = 7, .is_f64 = 0 }};
  AirValue v[] = {
    /* Block 0: if (n <= 0) goto B1 else B2 */
    { .op = AIR_ARG,  .type = AIR_I64, .imm = 0 },                /* 0: n */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 0 },                /* 1: 0 */
    { .op = AIR_ICMP, .type = AIR_I64, .a = 0, .b = 1, .aux = AIR_CC_SLE }, /* 2 */
    /* Block 1: return 0 */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 0 },                /* 3: 0 */
    /* Block 2: return countdown(n - 1) */
    { .op = AIR_ARG,  .type = AIR_I64, .imm = 0 },                /* 4: n */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 1 },                /* 5: 1 */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = self_addr },        /* 6: self */
    { .op = AIR_SUB,  .type = AIR_I64, .a = 4, .b = 5 },          /* 7: n - 1 */
    { .op = AIR_CALL, .type = AIR_I64, .a = 6, .aux = 0 },        /* 8: call */
  };
  AirBlock b[] = {
    { .start = 0, .end = 3, .exit = AIR_JNZ, .result = 2, .target = 1 },
    { .start = 3, .end = 4, .exit = AIR_RET, .result = 3 },
    { .start = 4, .end = 9, .exit = AIR_RET, .result = 8 },
  };
  /* Rewrite Block 0/2 to pass n via AirVar (standard AIR across blocks). */
  (void)v; (void)b;
  AirVar vars[] = {{ .type = AIR_I64, .uses = 3 }};
  AirValue v2[] = {
    /* B0: v0 = arg0; if (arg0 <= 0) goto B1 */
    { .op = AIR_ARG,  .type = AIR_I64, .imm = 0 },                /* 0 */
    { .op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0 },        /* 1 */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 0 },                /* 2 */
    { .op = AIR_ICMP, .type = AIR_I64, .a = 0, .b = 2, .aux = AIR_CC_SGT }, /* 3 */
    /* B1: return 0 */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 0 },                /* 4 */
    /* B2: return countdown(v0 - 1) */
    { .op = AIR_VGET, .type = AIR_I64, .imm = 0 },                /* 5 */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 1 },                /* 6 */
    { .op = AIR_SUB,  .type = AIR_I64, .a = 5, .b = 6 },          /* 7 */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = self_addr },        /* 8 */
    { .op = AIR_CALL, .type = AIR_I64, .a = 8, .aux = 0 },        /* 9 */
  };
  AirBlock b2[] = {
    { .start = 0, .end = 4, .exit = AIR_JNZ, .result = 3, .target = 2 },
    { .start = 4, .end = 5, .exit = AIR_RET, .result = 4 },
    { .start = 5, .end = 10, .exit = AIR_RET, .result = 9 },
  };
  AirFunction f = {
    .v = (AirValue *)copy_heap(v2, 10, sizeof *v2), .nv = 10, .vcap = 10,
    .block = (AirBlock *)copy_heap(b2, 3, sizeof *b2), .nb = 3, .bcap = 3,
    .vars = (AirVar *)copy_heap(vars, 1, sizeof *vars), .nvars = 1, .varcap = 1,
    .calls = (AirCall *)copy_heap(calls, 1, sizeof *calls), .ncalls = 1, .callcap = 1,
    .call_args = (AirCallArg *)copy_heap(cargs, 1, sizeof *cargs), .ncall_args = 1, .call_argcap = 1,
    .param_f64 = (uint8_t *)copy_heap(pf64, 1, 1), .argc = 1, .param_cap = 1,
  };
  assert(air_valid(&f));
  unsigned n = air_optimize_tail_recursion(&f, self_addr);
  assert(n == 1);
  assert(air_valid(&f));
  assert(count_calls(&f) == 0);
  compile_all_targets(&f, 1);

#if AIR_HAS_HOST_EXEC && AIR_TCO_HAS_MMAP
  AirMachineCode code = {0};
  assert(air_compile_copy(AIR_HOST_TARGET, &f, &code));
  size_t mlen = 0;
  int64_t (*fn)(int64_t) = (int64_t (*)(int64_t))alloc_exec(&code, &mlen);
  assert(fn(1000000) == 0);
  munmap((void *)fn, mlen);
  air_machine_code_dispose(&code);
#endif
  free_fn(&f);
}

/* 2. Accumulator tail recursion: sum_tail(n, acc) = acc + n*(n+1)/2. */
static void test_sum_tail_tco(void) {
  uint8_t pf64[] = {0, 0};
  AirVar vars[] = {
    { .type = AIR_I64, .uses = 4 },
    { .type = AIR_I64, .uses = 4 },
  };
  AirCall calls[] = {{ .arg_start = 0, .nargs = 2, .ret_f64 = 0, .is_self_tail = 1 }};
  AirCallArg cargs[] = {
    { .val = 9, .is_f64 = 0 },
    { .val = 11, .is_f64 = 0 },
  };
  AirValue v[] = {
    /* B0: v0=n, v1=acc; if (n <= 0) goto B1 else B2 */
    { .op = AIR_ARG,  .type = AIR_I64, .imm = 0 },                /* 0: n */
    { .op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0 },        /* 1 */
    { .op = AIR_ARG,  .type = AIR_I64, .imm = 1 },                /* 2: acc */
    { .op = AIR_VSET, .type = AIR_I64, .a = 2, .imm = 1 },        /* 3 */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 0 },                /* 4: 0 */
    { .op = AIR_ICMP, .type = AIR_I64, .a = 0, .b = 4, .aux = AIR_CC_SGT }, /* 5 */
    /* B1: return v1 */
    { .op = AIR_VGET, .type = AIR_I64, .imm = 1 },                /* 6 */
    /* B2: return sum_tail(v0 - 1, v1 + v0) */
    { .op = AIR_VGET, .type = AIR_I64, .imm = 0 },                /* 7: n */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 1 },                /* 8: 1 */
    { .op = AIR_SUB,  .type = AIR_I64, .a = 7, .b = 8 },          /* 9: n - 1 */
    { .op = AIR_VGET, .type = AIR_I64, .imm = 1 },                /* 10: acc */
    { .op = AIR_ADD,  .type = AIR_I64, .a = 10, .b = 7 },         /* 11: acc + n */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 0 },                /* 12: dummy callee */
    { .op = AIR_CALL, .type = AIR_I64, .a = 12, .aux = 0 },       /* 13: call */
  };
  AirBlock b[] = {
    { .start = 0, .end = 6, .exit = AIR_JNZ, .result = 5, .target = 2 },
    { .start = 6, .end = 7, .exit = AIR_RET, .result = 6 },
    { .start = 7, .end = 14, .exit = AIR_RET, .result = 13 },
  };
  AirFunction f = {
    .v = (AirValue *)copy_heap(v, 14, sizeof *v), .nv = 14, .vcap = 14,
    .block = (AirBlock *)copy_heap(b, 3, sizeof *b), .nb = 3, .bcap = 3,
    .vars = (AirVar *)copy_heap(vars, 2, sizeof *vars), .nvars = 2, .varcap = 2,
    .calls = (AirCall *)copy_heap(calls, 1, sizeof *calls), .ncalls = 1, .callcap = 1,
    .call_args = (AirCallArg *)copy_heap(cargs, 2, sizeof *cargs), .ncall_args = 2, .call_argcap = 2,
    .param_f64 = (uint8_t *)copy_heap(pf64, 2, 1), .argc = 2, .param_cap = 2,
  };
  assert(air_valid(&f));
  assert(air_optimize_tail_recursion(&f, 0) == 1);
  assert(air_valid(&f));
  assert(count_calls(&f) == 0);
  compile_all_targets(&f, 1);

#if AIR_HAS_HOST_EXEC && AIR_TCO_HAS_MMAP
  AirMachineCode code = {0};
  assert(air_compile_copy(AIR_HOST_TARGET, &f, &code));
  size_t mlen = 0;
  int64_t (*fn)(int64_t, int64_t) = (int64_t (*)(int64_t, int64_t))alloc_exec(&code, &mlen);
  assert(fn(1000000, 0) == 500000500000LL);
  assert(fn(100, 7) == 5057LL);
  munmap((void *)fn, mlen);
  air_machine_code_dispose(&code);
#endif
  free_fn(&f);
}

/* 3. Multi-arg parallel-copy tail recursion: fib_tail(n, a, b) -> fib(n). */
static void test_fib_multi_arg_tco(void) {
  uint8_t pf64[] = {0, 0, 0};
  AirVar vars[] = {
    { .type = AIR_I64, .uses = 4 },
    { .type = AIR_I64, .uses = 4 },
    { .type = AIR_I64, .uses = 4 },
  };
  AirCall calls[] = {{ .arg_start = 0, .nargs = 3, .ret_f64 = 0, .is_self_tail = 1 }};
  AirCallArg cargs[] = {
    { .val = 11, .is_f64 = 0 }, /* n - 1 */
    { .val = 13, .is_f64 = 0 }, /* b */
    { .val = 14, .is_f64 = 0 }, /* a + b */
  };
  AirValue v[] = {
    /* B0: v0=n, v1=a, v2=b; if (n <= 0) goto B1 else B2 */
    { .op = AIR_ARG,  .type = AIR_I64, .imm = 0 },                /* 0 */
    { .op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0 },        /* 1 */
    { .op = AIR_ARG,  .type = AIR_I64, .imm = 1 },                /* 2 */
    { .op = AIR_VSET, .type = AIR_I64, .a = 2, .imm = 1 },        /* 3 */
    { .op = AIR_ARG,  .type = AIR_I64, .imm = 2 },                /* 4 */
    { .op = AIR_VSET, .type = AIR_I64, .a = 4, .imm = 2 },        /* 5 */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 0 },                /* 6 */
    { .op = AIR_ICMP, .type = AIR_I64, .a = 0, .b = 6, .aux = AIR_CC_SGT }, /* 7 */
    /* B1: return a */
    { .op = AIR_VGET, .type = AIR_I64, .imm = 1 },                /* 8 */
    /* B2: return fib_tail(n - 1, b, a + b) */
    { .op = AIR_VGET, .type = AIR_I64, .imm = 0 },                /* 9: n */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 1 },                /* 10: 1 */
    { .op = AIR_SUB,  .type = AIR_I64, .a = 9, .b = 10 },         /* 11: n - 1 */
    { .op = AIR_VGET, .type = AIR_I64, .imm = 1 },                /* 12: a */
    { .op = AIR_VGET, .type = AIR_I64, .imm = 2 },                /* 13: b */
    { .op = AIR_ADD,  .type = AIR_I64, .a = 12, .b = 13 },        /* 14: a + b */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 0 },                /* 15: callee */
    { .op = AIR_CALL, .type = AIR_I64, .a = 15, .aux = 0 },       /* 16: call */
  };
  AirBlock b[] = {
    { .start = 0, .end = 8, .exit = AIR_JNZ, .result = 7, .target = 2 },
    { .start = 8, .end = 9, .exit = AIR_RET, .result = 8 },
    { .start = 9, .end = 17, .exit = AIR_RET, .result = 16 },
  };
  AirFunction f = {
    .v = (AirValue *)copy_heap(v, 17, sizeof *v), .nv = 17, .vcap = 17,
    .block = (AirBlock *)copy_heap(b, 3, sizeof *b), .nb = 3, .bcap = 3,
    .vars = (AirVar *)copy_heap(vars, 3, sizeof *vars), .nvars = 3, .varcap = 3,
    .calls = (AirCall *)copy_heap(calls, 1, sizeof *calls), .ncalls = 1, .callcap = 1,
    .call_args = (AirCallArg *)copy_heap(cargs, 3, sizeof *cargs), .ncall_args = 3, .call_argcap = 3,
    .param_f64 = (uint8_t *)copy_heap(pf64, 3, 1), .argc = 3, .param_cap = 3,
  };
  assert(air_valid(&f));
  assert(air_optimize_tail_recursion(&f, 0) == 1);
  assert(air_valid(&f));
  assert(count_calls(&f) == 0);
  compile_all_targets(&f, 1);

#if AIR_HAS_HOST_EXEC && AIR_TCO_HAS_MMAP
  AirMachineCode code = {0};
  assert(air_compile_copy(AIR_HOST_TARGET, &f, &code));
  size_t mlen = 0;
  int64_t (*fn)(int64_t, int64_t, int64_t) =
      (int64_t (*)(int64_t, int64_t, int64_t))alloc_exec(&code, &mlen);
  assert(fn(50, 0, 1) == 12586269025LL);
  assert(fn(10, 0, 1) == 55LL);
  munmap((void *)fn, mlen);
  air_machine_code_dispose(&code);
#endif
  free_fn(&f);
}

/* 4. Non-tail call (1 + f(n - 1)) MUST NOT be transformed. */
static void test_non_tail_not_transformed(void) {
  uint8_t pf64[] = {0};
  AirCall calls[] = {{ .arg_start = 0, .nargs = 1, .ret_f64 = 0, .is_self_tail = 1 }};
  AirCallArg cargs[] = {{ .val = 2, .is_f64 = 0 }};
  AirValue v[] = {
    { .op = AIR_ARG,  .type = AIR_I64, .imm = 0 },          /* 0 */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 1 },          /* 1 */
    { .op = AIR_SUB,  .type = AIR_I64, .a = 0, .b = 1 },    /* 2 */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 0x1000 },     /* 3 */
    { .op = AIR_CALL, .type = AIR_I64, .a = 3, .aux = 0 },  /* 4 */
    { .op = AIR_ADD,  .type = AIR_I64, .a = 4, .b = 1 },    /* 5: post-call add! */
  };
  AirBlock b[] = {
    { .start = 0, .end = 6, .exit = AIR_RET, .result = 5 },
  };
  AirFunction f = {
    .v = (AirValue *)copy_heap(v, 6, sizeof *v), .nv = 6, .vcap = 6,
    .block = (AirBlock *)copy_heap(b, 1, sizeof *b), .nb = 1, .bcap = 1,
    .calls = (AirCall *)copy_heap(calls, 1, sizeof *calls), .ncalls = 1, .callcap = 1,
    .call_args = (AirCallArg *)copy_heap(cargs, 1, sizeof *cargs), .ncall_args = 1, .call_argcap = 1,
    .param_f64 = (uint8_t *)copy_heap(pf64, 1, 1), .argc = 1, .param_cap = 1,
  };
  assert(air_valid(&f));
  assert(air_optimize_tail_recursion(&f, 0x1000) == 0);
  assert(count_calls(&f) == 1);
  free_fn(&f);
}

/* 5. Escaping AIR_FRAME_ADDR passed to self-call MUST NOT be transformed. */
static void test_escaping_frame_not_transformed(void) {
  uint8_t pf64[] = {0};
  AirCall calls[] = {{ .arg_start = 0, .nargs = 1, .ret_f64 = 0, .is_self_tail = 1 }};
  AirCallArg cargs[] = {{ .val = 1, .is_f64 = 0 }};
  AirValue v[] = {
    { .op = AIR_ARG,        .type = AIR_I64, .imm = 0 },
    { .op = AIR_FRAME_ADDR, .type = AIR_I64, .imm = (uint64_t)-8 },
    { .op = AIR_IMM,        .type = AIR_I64, .imm = 0x2000 },
    { .op = AIR_CALL,       .type = AIR_I64, .a = 2, .aux = 0 },
  };
  AirBlock b[] = {
    { .start = 0, .end = 4, .exit = AIR_RET, .result = 3 },
  };
  AirFunction f = {
    .v = (AirValue *)copy_heap(v, 4, sizeof *v), .nv = 4, .vcap = 4,
    .block = (AirBlock *)copy_heap(b, 1, sizeof *b), .nb = 1, .bcap = 1,
    .calls = (AirCall *)copy_heap(calls, 1, sizeof *calls), .ncalls = 1, .callcap = 1,
    .call_args = (AirCallArg *)copy_heap(cargs, 1, sizeof *cargs), .ncall_args = 1, .call_argcap = 1,
    .param_f64 = (uint8_t *)copy_heap(pf64, 1, 1), .argc = 1, .param_cap = 1,
    .frame_size = 16,
  };
  assert(air_valid(&f));
  assert(air_optimize_tail_recursion(&f, 0x2000) == 0);
  assert(count_calls(&f) == 1);
  free_fn(&f);
}

static int64_t sibling_helper(int64_t a, int64_t b) {
  return a * 10 + b;
}

/* 6. Sibling tail-call marking + native tail-jump execution across targets. */
static void test_sibling_tail_call(void) {
  uint8_t pf64[] = {0, 0};
  AirCall calls[] = {{ .arg_start = 0, .nargs = 2, .ret_f64 = 0 }};
  AirCallArg cargs[] = {
    { .val = 3, .is_f64 = 0 },
    { .val = 5, .is_f64 = 0 },
  };
  AirValue v[] = {
    { .op = AIR_ARG,  .type = AIR_I64, .imm = 0 },
    { .op = AIR_ARG,  .type = AIR_I64, .imm = 1 },
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 1 },
    { .op = AIR_ADD,  .type = AIR_I64, .a = 0, .b = 2 },
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 2 },
    { .op = AIR_ADD,  .type = AIR_I64, .a = 1, .b = 4 },
    { .op = AIR_IMM,  .type = AIR_I64, .imm = (uint64_t)(uintptr_t)&sibling_helper },
    { .op = AIR_CALL, .type = AIR_I64, .a = 6, .aux = 0 },
  };
  AirBlock b[] = {
    { .start = 0, .end = 8, .exit = AIR_RET, .result = 7 },
  };
  AirFunction f = {
    .v = (AirValue *)copy_heap(v, 8, sizeof *v), .nv = 8, .vcap = 8,
    .block = (AirBlock *)copy_heap(b, 1, sizeof *b), .nb = 1, .bcap = 1,
    .calls = (AirCall *)copy_heap(calls, 1, sizeof *calls), .ncalls = 1, .callcap = 1,
    .call_args = (AirCallArg *)copy_heap(cargs, 2, sizeof *cargs), .ncall_args = 2, .call_argcap = 2,
    .param_f64 = (uint8_t *)copy_heap(pf64, 2, 1), .argc = 2, .param_cap = 2,
  };
  assert(air_valid(&f));
  assert(air_mark_sibling_tail_calls(&f) == 1);
  assert(f.calls[0].is_sibling_tail == 1);
  compile_all_targets(&f, 0);

#if AIR_HAS_HOST_EXEC && AIR_TCO_HAS_MMAP
  AirMachineCode code = {0};
  assert(air_compile_copy(AIR_HOST_TARGET, &f, &code));
  size_t mlen = 0;
  int64_t (*fn)(int64_t, int64_t) = (int64_t (*)(int64_t, int64_t))alloc_exec(&code, &mlen);
  assert(fn(4, 3) == (4 + 1) * 10 + (3 + 2));
  munmap((void *)fn, mlen);
  air_machine_code_dispose(&code);
#endif
  free_fn(&f);
}

/* 6b. Direct AArch64 short-call relocations (is_short == 2) must still take the
 * tail-jump path when marked sibling-tail: a B instruction (not BL) so the
 * callee's RET returns directly to our caller. */
static void test_direct_short_sibling_tail(void) {
  uint8_t pf64[] = {0};
  AirCall calls[] = {{ .arg_start = 0, .nargs = 1, .ret_f64 = 0,
                       .is_short = 2, .short_data_idx = 0 }};
  AirCallArg cargs[] = {{ .val = 0, .is_f64 = 0 }};
  AirValue v[] = {
    { .op = AIR_ARG, .type = AIR_I64, .imm = 0 },
    { .op = AIR_CALL, .type = AIR_I64, .aux = 0 },
  };
  AirBlock b[] = {{ .start = 0, .end = 2, .exit = AIR_RET, .result = 1 }};
  AirFunction f = {
    .v = v, .nv = 2, .block = b, .nb = 1,
    .calls = calls, .ncalls = 1,
    .call_args = cargs, .ncall_args = 1,
    .param_f64 = pf64, .argc = 1,
  };
  assert(air_valid(&f));
  assert(air_mark_sibling_tail_calls(&f) == 1);
  assert(f.calls[0].is_sibling_tail == 1);
  AirMachineCode code = {0};
  AirRelocs relocs = {0};
  assert(air_compile_relocatable(AIR_TARGET_AARCH64, &f, &code, &relocs));
  assert(relocs.count == 1 && relocs.items[0].kind == AIR_RELOC_AARCH64_REL);
  size_t site = relocs.items[0].site;
  assert(site + 4 <= code.size);
  uint32_t insn = (uint32_t)code.bytes[site] |
                  (uint32_t)code.bytes[site + 1] << 8 |
                  (uint32_t)code.bytes[site + 2] << 16 |
                  (uint32_t)code.bytes[site + 3] << 24;
  assert((insn & 0xfc000000u) == 0x14000000u); /* B, not BL */
  air_machine_code_dispose(&code);
  air_relocs_dispose(&relocs);

  /* RV tail must keep the caller's ra and the relocation's opcode bits.
   * Check exact GNU AUIPC(t1);JALR(zero,t1) before placement, then both
   * the short nonlinking JAL relaxation and an unrelaxed far pair. */
  code=(AirMachineCode){0}; relocs=(AirRelocs){0};
  assert(air_compile_relocatable(AIR_TARGET_RV64,&f,&code,&relocs));
  assert(relocs.count==1 && relocs.items[0].kind==AIR_RELOC_RV64_REL);
  site=relocs.items[0].site; assert(site+8<=code.size);
  const uint8_t want[8]={0x17,0x03,0,0,0x67,0,0x03,0};
  assert(memcmp(code.bytes+site,want,8)==0);
  uint8_t patched[8]; memcpy(patched,want,8);
  assert(risc_patch_relative(patched,1,16));
  assert(risc_read_word(patched)==rv_jal_x0(16) && risc_read_word(patched+4)==0x13);
  memcpy(patched,want,8); assert(risc_patch_relative(patched,1,0x100008));
  assert(risc_read_word(patched)==0x00100317u && risc_read_word(patched+4)==0x00830067u);
  air_machine_code_dispose(&code); air_relocs_dispose(&relocs);

  /* Explicit LP64D lists FP (x8) as saved; it still has exactly the
   * native call convention, unlike the custom profile tested below. */
  AirAbiProfile canonical;
  air_abi_profile_init_preset(AIR_ABI_LP64D,&canonical);
  f.abi_profile=&canonical;
  assert(air_compile_relocatable(AIR_TARGET_RV64,&f,&code,&relocs));
  assert(relocs.count==1 && relocs.items[0].kind==AIR_RELOC_RV64_REL);
  site=relocs.items[0].site; assert(site+8<=code.size);
  assert(memcmp(code.bytes+site,want,8)==0);
  air_machine_code_dispose(&code); air_relocs_dispose(&relocs);

  /* x6 is a legal custom argument register. A marked direct call may not
   * overwrite it with an AUIPC jump target on the way to the callee. */
  AirAbiProfile custom;
  char reason[128]={0};
  assert(air_abi_profile_parse("lp64d,int-args=x6",AIR_ARCH_RV64,0,&custom,reason,sizeof(reason))==0);
  f.abi_profile=&custom;
  assert(air_compile_relocatable(AIR_TARGET_RV64,&f,&code,&relocs));
  assert(relocs.count==1 && relocs.items[0].kind==AIR_RELOC_RV64_REL);
  site=relocs.items[0].site; assert(site+8<=code.size);
  assert(risc_read_word(code.bytes+site)==0x00000097u);
  assert(risc_read_word(code.bytes+site+4)==0x000080e7u);
  air_machine_code_dispose(&code); air_relocs_dispose(&relocs);
}

/* 7. Functions marked has_setjmp MUST NOT undergo self or sibling TCO. */
static void test_setjmp_blocks_tco(void) {
  uint8_t pf64[] = {0};
  AirCall calls[] = {{ .arg_start = 0, .nargs = 1, .ret_f64 = 0, .is_self_tail = 1 }};
  AirCallArg cargs[] = {{ .val = 0, .is_f64 = 0 }};
  AirValue v[] = {
    { .op = AIR_ARG,  .type = AIR_I64, .imm = 0 },
    { .op = AIR_IMM,  .type = AIR_I64, .imm = (uint64_t)(uintptr_t)&sibling_helper },
    { .op = AIR_CALL, .type = AIR_I64, .a = 1, .aux = 0 },
  };
  AirBlock b[] = {
    { .start = 0, .end = 3, .exit = AIR_RET, .result = 2 },
  };
  AirFunction f = {
    .v = (AirValue *)copy_heap(v, 3, sizeof *v), .nv = 3, .vcap = 3,
    .block = (AirBlock *)copy_heap(b, 1, sizeof *b), .nb = 1, .bcap = 1,
    .calls = (AirCall *)copy_heap(calls, 1, sizeof *calls), .ncalls = 1, .callcap = 1,
    .call_args = (AirCallArg *)copy_heap(cargs, 1, sizeof *cargs), .ncall_args = 1, .call_argcap = 1,
    .param_f64 = (uint8_t *)copy_heap(pf64, 1, 1), .argc = 1, .param_cap = 1,
    .has_setjmp = 1,
  };
  assert(air_valid(&f));
  assert(air_optimize_tail_recursion(&f, (uint64_t)(uintptr_t)&sibling_helper) == 0);
  assert(air_mark_sibling_tail_calls(&f) == 0);
  assert(f.calls[0].is_sibling_tail == 0);
  compile_all_targets(&f, 0);
  free_fn(&f);
}

/* 8. Regression: self-tail-recursion with an AIR_F32 parameter & return value
 * must preserve AIR_F32 (not collapse !param_f64[j] to I64 or F32 to F64). */
static void test_f32_param_tco(void) {
  /* sum_f32(n, acc, step): if (n <= 0) return acc; return sum_f32(n - 1, acc + step, step); */
  uint8_t pf64[] = {0, 1, 1};
  AirVar vars[] = {
    { .type = AIR_I64, .uses = 4 },
    { .type = AIR_F32, .uses = 4 },
    { .type = AIR_F32, .uses = 4 },
  };
  AirCall calls[] = {{ .arg_start = 0, .nargs = 3, .ret_f64 = 1, .is_self_tail = 1 }};
  AirCallArg cargs[] = {
    { .val = 11, .is_f64 = 0 }, /* n - 1 */
    { .val = 14, .is_f64 = 1 }, /* acc + step (AIR_F32) */
    { .val = 13, .is_f64 = 1 }, /* step (AIR_F32) */
  };
  AirValue v[] = {
    /* B0 */
    { .op = AIR_ARG,  .type = AIR_I64, .imm = 0 },                 /* 0: n */
    { .op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0 },         /* 1 */
    { .op = AIR_ARG,  .type = AIR_F32, .imm = 1 },                 /* 2: acc (F32) */
    { .op = AIR_VSET, .type = AIR_F32, .a = 2, .imm = 1 },         /* 3 */
    { .op = AIR_ARG,  .type = AIR_F32, .imm = 2 },                 /* 4: step (F32) */
    { .op = AIR_VSET, .type = AIR_F32, .a = 4, .imm = 2 },         /* 5 */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 0 },                 /* 6: 0 */
    { .op = AIR_ICMP, .type = AIR_I64, .a = 0, .b = 6, .aux = AIR_CC_SGT }, /* 7 */
    /* B1: return acc */
    { .op = AIR_VGET, .type = AIR_F32, .imm = 1 },                 /* 8 */
    /* B2: return sum_f32(n - 1, acc + step, step) */
    { .op = AIR_VGET, .type = AIR_I64, .imm = 0 },                 /* 9: n */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 1 },                 /* 10: 1 */
    { .op = AIR_SUB,  .type = AIR_I64, .a = 9, .b = 10 },          /* 11: n - 1 */
    { .op = AIR_VGET, .type = AIR_F32, .imm = 1 },                 /* 12: acc */
    { .op = AIR_VGET, .type = AIR_F32, .imm = 2 },                 /* 13: step */
    { .op = AIR_FADD, .type = AIR_F32, .a = 12, .b = 13 },         /* 14: acc + step */
    { .op = AIR_IMM,  .type = AIR_I64, .imm = 0 },                 /* 15: dummy callee */
    { .op = AIR_CALL, .type = AIR_F32, .a = 15, .aux = 0 },        /* 16: self tail call */
  };
  AirBlock b[] = {
    { .start = 0, .end = 8, .exit = AIR_JNZ, .result = 7, .target = 2 },
    { .start = 8, .end = 9, .exit = AIR_RET, .result = 8 },
    { .start = 9, .end = 17, .exit = AIR_RET, .result = 16 },
  };
  AirFunction f = {
    .v = (AirValue *)copy_heap(v, 17, sizeof *v), .nv = 17, .vcap = 17,
    .block = (AirBlock *)copy_heap(b, 3, sizeof *b), .nb = 3, .bcap = 3,
    .vars = (AirVar *)copy_heap(vars, 3, sizeof *vars), .nvars = 3, .varcap = 3,
    .calls = (AirCall *)copy_heap(calls, 1, sizeof *calls), .ncalls = 1, .callcap = 1,
    .call_args = (AirCallArg *)copy_heap(cargs, 3, sizeof *cargs), .ncall_args = 3, .call_argcap = 3,
    .param_f64 = (uint8_t *)copy_heap(pf64, 3, 1), .argc = 3, .param_cap = 3,
    .ret_f64 = 1,
  };
  assert(air_valid(&f));
  assert(air_optimize_tail_recursion(&f, 0) == 1);
  assert(air_valid(&f));
  assert(count_calls(&f) == 0);
  /* Newly synthesized parameter AirVars must preserve AIR_F32 types. */
  assert(f.nvars == 6);
  assert(f.vars[3].type == AIR_I64);
  assert(f.vars[4].type == AIR_F32);
  assert(f.vars[5].type == AIR_F32);
  compile_all_targets(&f, 1);

#if AIR_HAS_HOST_EXEC && AIR_TCO_HAS_MMAP
  AirMachineCode code = {0};
  assert(air_compile_copy(AIR_HOST_TARGET, &f, &code));
  size_t mlen = 0;
  float (*fn)(int64_t, float, float) = (float (*)(int64_t, float, float))alloc_exec(&code, &mlen);
  assert(fn(0, 1.25f, 0.5f) == 1.25f);
  assert(fn(1000, 0.5f, 0.25f) == 250.5f);
  /* Verify true F32 rounding semantics: 16777216.0f + 1.0f == 16777216.0f in IEEE-754 binary32. */
  assert(fn(10, 16777216.0f, 1.0f) == 16777216.0f);
  munmap((void *)fn, mlen);
  air_machine_code_dispose(&code);
#endif
  free_fn(&f);
}

int main(void) {
  test_countdown_tco();
  test_sum_tail_tco();
  test_fib_multi_arg_tco();
  test_non_tail_not_transformed();
  test_escaping_frame_not_transformed();
  test_sibling_tail_call();
  test_direct_short_sibling_tail();
  test_setjmp_blocks_tco();
  test_f32_param_tco();
  puts("test_air_tco: PASS");
  return 0;
}
