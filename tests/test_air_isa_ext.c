/* Real-execution multi-arch ISA extension verifier for AIR:
 *   - AArch64: ARMv8.0 LL/SC vs ARMv8.1+ LSE (LDADDAL/LDCLRAL/LDSETAL/LDEORAL/CASAL)
 *   - RV64:    RV64GC vs Zba (sh1add/sh2add/sh3add), Zbb (sext.b/h, zext.h), RVV 1.0
 *   - s390x:   z10 vs z196 (AGRK/SGRK/NGRK/OGRK/XGRK + LOCGR) vs z13/z14 (LOCGHI + VX/VXE)
 *
 * Compiles AIR IR directly to executable JIT buffers via mmap+mprotect and
 * runs each function natively (or under qemu-aarch64 / qemu-riscv64 / qemu-s390x),
 * verifying both runtime air_cpu_features() detection AND numerical correctness.
 */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#if defined(__APPLE__) && defined(__aarch64__)
#  include <libkern/OSCacheControl.h>
#  include <pthread.h>
#endif

#include "air/air.h"
#include "air/cross_source.h"
#include "air/tier.h"
#include "air/atomic_rmw.h"
#include "air/cpu.h"
#include "air/isa_features.h"

static void *jit_alloc(const AirMachineCode *mc) {
  size_t sz = (mc->size + 4095u) & ~(size_t)4095u;
  if (!sz) sz = 4096u;
#if defined(__APPLE__) && defined(__aarch64__)
  void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
  assert(p != MAP_FAILED);
  pthread_jit_write_protect_np(0);
  memcpy(p, mc->bytes, mc->size);
  pthread_jit_write_protect_np(1);
  sys_icache_invalidate(p, mc->size);
#else
  void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, mc->bytes, mc->size);
  __builtin___clear_cache((char *)p, (char *)p + mc->size);
  assert(mprotect(p, sz, PROT_READ | PROT_EXEC) == 0);
#endif
  return p;
}

static void jit_free(void *p, size_t len) {
  size_t sz = (len + 4095u) & ~(size_t)4095u;
  if (!sz) sz = 4096u;
  munmap(p, sz);
}

static AirTarget host_target(void) {
#if defined(__aarch64__)
  return AIR_TARGET_AARCH64;
#elif defined(__riscv) && (__riscv_xlen == 64)
  return AIR_TARGET_RV64;
#elif defined(__s390x__)
  return AIR_TARGET_S390X;
#elif defined(__x86_64__)
  return AIR_TARGET_X64_SYSV;
#else
#error unsupported arch
#endif
}

static void *compile_fn(AirFunction *f, AirMachineCode *mc_out) {
  AirCompileError err = {0};
  static uint8_t zero_pf64[16];
  if (f->vcap < f->nv) f->vcap = f->nv;
  if (f->bcap < f->nb) f->bcap = f->nb;
  if (f->argc && !f->param_f64) f->param_f64 = zero_pf64;
  memset(mc_out, 0, sizeof *mc_out);
  int ok = air_compile_detailed(host_target(), f, mc_out, NULL, &err);
  if (!ok) {
    fprintf(stderr, "air_compile failed: %s (line %u)\n",
            err.message ? err.message : "unknown", err.line);
    abort();
  }
  return jit_alloc(mc_out);
}

/* ---- 1. Atomics RMW + CAS across widths 1, 2, 4, 8 (exercises AArch64 LSE!) ---- */
static void test_atomics(uint32_t tf) {
  const unsigned widths[4] = {1, 2, 4, 8};
  const AirRmwOp ops[5] = {AIR_RMW_ADD, AIR_RMW_SUB, AIR_RMW_AND, AIR_RMW_OR, AIR_RMW_XOR};
  for (int wi = 0; wi < 4; wi++) {
    unsigned w = widths[wi];
    for (int oi = 0; oi < 5; oi++) {
      AirValue v[4] = {
        {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
        {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      };
      assert(air_rmw_value(AIR_U64, 0, 1, (AirRmw){ops[oi], w, false}, &v[2]));
      AirBlock b = {.start = 0, .end = 3, .exit = AIR_RET, .result = 2};
      AirFunction f = {.v = v, .nv = 3, .block = &b, .nb = 1, .argc = 2,
                       .target_features = tf, .march_explicit = 1};
      AirMachineCode mc;
      typedef uint64_t (*Fn)(void *, uint64_t);
      Fn fn = (Fn)compile_fn(&f, &mc);
      uint64_t cell = 0;
      uint64_t init = (w == 1) ? 0x5Au : (w == 2) ? 0x1234u : (w == 4) ? 0x12345678u : UINT64_C(0x1122334455667788);
      uint64_t arg  = (w == 1) ? 0x0Fu : (w == 2) ? 0x00FFu : (w == 4) ? 0x00FF00FFu : UINT64_C(0x00FF00FF00FF00FF);
      uint64_t mask = (w == 8) ? ~UINT64_C(0) : ((UINT64_C(1) << (w * 8)) - 1u);
      if (w == 1) *(uint8_t *)&cell = (uint8_t)init;
      else if (w == 2) *(uint16_t *)&cell = (uint16_t)init;
      else if (w == 4) *(uint32_t *)&cell = (uint32_t)init;
      else cell = init;
      uint64_t old = fn(&cell, arg);
      assert((old & mask) == (init & mask));
      uint64_t got = (w == 1) ? *(uint8_t *)&cell : (w == 2) ? *(uint16_t *)&cell :
                     (w == 4) ? *(uint32_t *)&cell : cell;
      uint64_t want = 0;
      if (ops[oi] == AIR_RMW_ADD) want = (init + arg) & mask;
      else if (ops[oi] == AIR_RMW_SUB) want = (init - arg) & mask;
      else if (ops[oi] == AIR_RMW_AND) want = (init & arg) & mask;
      else if (ops[oi] == AIR_RMW_OR)  want = (init | arg) & mask;
      else if (ops[oi] == AIR_RMW_XOR) want = (init ^ arg) & mask;
      assert(got == want);
      jit_free((void *)fn, mc.size);
      air_machine_code_dispose(&mc);
    }
    /* Strong CAS: hit + miss */
    AirValue v[4] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
      {.op = AIR_ATOMIC_CAS, .type = AIR_U64, .a = 0, .b = 1, .c = 2, .aux = w},
    };
    AirBlock b = {.start = 0, .end = 4, .exit = AIR_RET, .result = 3};
    AirFunction f = {.v = v, .nv = 4, .block = &b, .nb = 1, .argc = 3,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef uint64_t (*CasFn)(void *, uint64_t, uint64_t);
    CasFn cas = (CasFn)compile_fn(&f, &mc);
    uint64_t cell = 0;
    uint64_t v1 = (w == 1) ? 0x33u : (w == 2) ? 0x4455u : (w == 4) ? 0x11223344u : UINT64_C(0x1122334455667788);
    uint64_t v2 = (w == 1) ? 0x77u : (w == 2) ? 0x8899u : (w == 4) ? 0x55667788u : UINT64_C(0xAABBCCDDEEFF0011);
    if (w == 1) *(uint8_t *)&cell = (uint8_t)v1;
    else if (w == 2) *(uint16_t *)&cell = (uint16_t)v1;
    else if (w == 4) *(uint32_t *)&cell = (uint32_t)v1;
    else cell = v1;
    /* Miss */
    assert(cas(&cell, v2, 0) == v1);
    /* Hit */
    assert(cas(&cell, v1, v2) == v1);
    uint64_t after = (w == 1) ? *(uint8_t *)&cell : (w == 2) ? *(uint16_t *)&cell :
                     (w == 4) ? *(uint32_t *)&cell : cell;
    assert(after == v2);
    jit_free((void *)cas, mc.size);
    air_machine_code_dispose(&mc);
  }
}

/* ---- 2. Scalar ALU, Zba (sh1/2/3add), Zbb (sext.b/h, zext.h), z196 LOCGR/distinct-ops ---- */
static void test_scalar_ext(uint32_t tf) {
  /* (a + (b << s)) for s = 1, 2, 3 (RV64 Zba sh1add/sh2add/sh3add + s390x z196 AGRK) */
  for (uint64_t sh = 1; sh <= 3; sh++) {
    AirValue v[5] = {
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_I64, .imm = 1},
      {.op = AIR_IMM, .type = AIR_I64, .imm = sh},
      {.op = AIR_SHL, .type = AIR_I64, .a = 1, .b = 2},
      {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 3},
    };
    AirBlock b = {.start = 0, .end = 5, .exit = AIR_RET, .result = 4};
    AirFunction f = {.v = v, .nv = 5, .block = &b, .nb = 1, .argc = 2,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef int64_t (*Fn)(int64_t, int64_t);
    Fn fn = (Fn)compile_fn(&f, &mc);
    assert(fn(100, 7) == (100 + (7 << sh)));
    assert(fn(-50, -3) == (int64_t)(-50 + (int64_t)((uint64_t)-3LL << sh)));
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* sext.b / sext.h / zext.h (RV64 Zbb) */
  {
    AirValue v[5] = {
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
      {.op = AIR_SEXT, .type = AIR_I64, .a = 0, .aux = 1},
      {.op = AIR_SEXT, .type = AIR_I64, .a = 0, .aux = 2},
      {.op = AIR_ZEXT, .type = AIR_U64, .a = 0, .aux = 2},
      {.op = AIR_ADD, .type = AIR_I64, .a = 1, .b = 2},
    };
    AirValue v2[6];
    memcpy(v2, v, sizeof v);
    v2[5] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 4, .b = 3};
    AirBlock b = {.start = 0, .end = 6, .exit = AIR_RET, .result = 5};
    AirFunction f = {.v = v2, .nv = 6, .block = &b, .nb = 1, .argc = 1,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef int64_t (*Fn)(int64_t);
    Fn fn = (Fn)compile_fn(&f, &mc);
    int64_t x = 0x123480FFLL;
    int64_t want = (int64_t)(int8_t)x + (int64_t)(int16_t)x + (int64_t)(uint16_t)x;
    assert(fn(x) == want);
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* Fused ICMP + SELECT + general SELECT + distinct-ops (s390x z196 LOCGR + z13 LOCGHI!) */
  {
    AirValue v[9] = {
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0}, /* a */
      {.op = AIR_ARG, .type = AIR_I64, .imm = 1}, /* b */
      {.op = AIR_ARG, .type = AIR_I64, .imm = 2}, /* c */
      {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 1, .aux = AIR_CC_SLT},
      {.op = AIR_SUB, .type = AIR_I64, .a = 1, .b = 0},  /* b - a (z196 sgrk) */
      {.op = AIR_XOR, .type = AIR_I64, .a = 0, .b = 2},  /* a ^ c (z196 xgrk) */
      {.op = AIR_SELECT, .type = AIR_I64, .a = 3, .b = 4, .c = 5}, /* (a<b) ? (b-a) : (a^c) */
      {.op = AIR_ICMP, .type = AIR_I64, .a = 0, .b = 2, .aux = AIR_CC_EQ}, /* setcc (z13 locghi) */
      {.op = AIR_ADD, .type = AIR_I64, .a = 6, .b = 7},
    };
    AirBlock b = {.start = 0, .end = 9, .exit = AIR_RET, .result = 8};
    AirFunction f = {.v = v, .nv = 9, .block = &b, .nb = 1, .argc = 3,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef int64_t (*Fn)(int64_t, int64_t, int64_t);
    Fn fn = (Fn)compile_fn(&f, &mc);
    assert(fn(3, 10, 3) == (10 - 3) + 1);
    assert(fn(10, 3, 7) == (10 ^ 7) + 0);
    assert(fn(5, 5, 5) == (5 ^ 5) + 1);
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

}

/* ---- 3. 128-bit Vector ops (s390x z13/z14 VX/VXE + RV64 RVV 1.0) ---- */
static void test_vec128(uint32_t tf, int test_f32) {
  /* BIN_MEM: AND / OR / XOR */
  for (unsigned op = 0; op < 3; op++) {
    AirValue v[4] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
      {.op = AIR_V128_BIN_MEM, .type = AIR_U64, .a = 0, .b = 1, .c = 2, .aux = op},
    };
    AirBlock b = {.start = 0, .end = 4, .exit = AIR_RET, .result = 0};
    AirFunction f = {.v = v, .nv = 4, .block = &b, .nb = 1, .argc = 3,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef void (*Fn)(void *, void *, void *);
    Fn fn = (Fn)compile_fn(&f, &mc);
    uint8_t a[16], c[16], d[16];
    for (int i = 0; i < 16; i++) { a[i] = (uint8_t)(i * 13 + 7); c[i] = (uint8_t)(0xA5 ^ (i * 5)); }
    fn(d, a, c);
    for (int i = 0; i < 16; i++) {
      uint8_t w = op == 0 ? (a[i] & c[i]) : op == 1 ? (a[i] | c[i]) : (a[i] ^ c[i]);
      assert(d[i] == w);
    }
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* LANE_MEM: i32 ADD, SUB, MUL, ANDN, MIN_S, MAX_S, SHL, SPLAT + ACCUMULATE */
  {
    const unsigned lanes[] = {
      AIR_LANE_ADD, AIR_LANE_SUB, AIR_LANE_MUL, AIR_LANE_ANDN,
      AIR_LANE_MIN_S, AIR_LANE_MAX_S, AIR_LANE_ADD | AIR_LANE_ACCUMULATE
    };
    for (size_t li = 0; li < sizeof(lanes) / sizeof(lanes[0]); li++) {
      AirValue v[4] = {
        {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
        {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
        {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
        {.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = 0, .b = 1, .c = 2,
         .aux = lanes[li], .imm = 4},
      };
      AirBlock b = {.start = 0, .end = 4, .exit = AIR_RET, .result = 0};
      AirFunction f = {.v = v, .nv = 4, .block = &b, .nb = 1, .argc = 3,
                       .target_features = tf, .march_explicit = 1};
      AirMachineCode mc;
      typedef void (*Fn)(void *, void *, void *);
      Fn fn = (Fn)compile_fn(&f, &mc);
      int32_t x[4] = {10, -20, 30, -40};
      int32_t y[4] = {3, 5, -7, 11};
      int32_t d[4] = {100, 200, 300, 400};
      int acc = (lanes[li] & AIR_LANE_ACCUMULATE) != 0;
      fn(d, x, y);
      for (int i = 0; i < 4; i++) {
        int32_t w = 0;
        switch (lanes[li] & ~(unsigned)AIR_LANE_ACCUMULATE) {
        case AIR_LANE_ADD:   w = acc ? ((int32_t)(100 * (i + 1)) + x[i]) : (x[i] + y[i]); break;
        case AIR_LANE_SUB:   w = x[i] - y[i]; break;
        case AIR_LANE_MUL:   w = x[i] * y[i]; break;
        case AIR_LANE_ANDN:  w = (~x[i]) & y[i]; break;
        case AIR_LANE_MIN_S: w = x[i] < y[i] ? x[i] : y[i]; break;
        case AIR_LANE_MAX_S: w = x[i] > y[i] ? x[i] : y[i]; break;
        }
        assert(d[i] == w);
      }
      jit_free((void *)fn, mc.size);
      air_machine_code_dispose(&mc);
    }
  }

  /* LANE_MEM: SPLAT i32 + SHL i32 */
  {
    AirValue v[4] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
      {.op = AIR_V128_LANE_MEM, .type = AIR_U64, .a = 0, .b = 1, .c = 1,
       .aux = AIR_LANE_SPLAT, .imm = 4},
    };
    AirBlock b = {.start = 0, .end = 4, .exit = AIR_RET, .result = 0};
    AirFunction f = {.v = v, .nv = 4, .block = &b, .nb = 1, .argc = 3,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef void (*Fn)(void *, void *, void *);
    Fn fn = (Fn)compile_fn(&f, &mc);
    int32_t sc = 0x12345678, out[4] = {0};
    fn(out, &sc, &sc);
    for (int i = 0; i < 4; i++) assert(out[i] == sc);
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* FMA_ACCUM_MEM: f64 (and f32 when test_f32) */
  for (int pass = 0; pass < (test_f32 ? 2 : 1); pass++) {
    unsigned w = pass == 0 ? 8u : 4u;
    AirValue v[4] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
      {.op = AIR_V128_FMA_ACCUM_MEM, .type = AIR_U64, .a = 0, .b = 1, .c = 2,
       .aux = w, .imm = 0},
    };
    AirBlock b = {.start = 0, .end = 4, .exit = AIR_RET, .result = 0};
    AirFunction f = {.v = v, .nv = 4, .block = &b, .nb = 1, .argc = 3,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef void (*Fn)(void *, void *, void *);
    Fn fn = (Fn)compile_fn(&f, &mc);
    if (w == 8u) {
      double d[2] = {1.5, 2.5}, a[2] = {3.0, 4.0}, c[2] = {5.0, -2.0};
      fn(d, a, c);
      assert(fabs(d[0] - 16.5) < 1e-12 && fabs(d[1] - (-5.5)) < 1e-12);
    } else {
      float d[4] = {1.0f, 2.0f, 3.0f, 4.0f};
      float a[4] = {2.0f, 3.0f, 4.0f, 5.0f};
      float c[4] = {10.0f, -1.0f, 0.5f, 2.0f};
      fn(d, a, c);
      assert(fabsf(d[0] - 21.0f) < 1e-5f && fabsf(d[1] - (-1.0f)) < 1e-5f &&
             fabsf(d[2] - 5.0f) < 1e-5f && fabsf(d[3] - 14.0f) < 1e-5f);
    }
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

}

/* ---- 4. Live VPlan autovectorization execution (RVV 1.0, z13 VX, NEON, x64) ---- */
static void test_vplan_autovec(uint32_t tf) {
  /* Counted loop: for (i = 0; i < n; i++) dst[i] = a[i] + b[i]; (i32) */
  AirVar vars[5] = {
    {.type = AIR_U64}, /* 0: dst */
    {.type = AIR_U64}, /* 1: a */
    {.type = AIR_U64}, /* 2: b */
    {.type = AIR_I64}, /* 3: n */
    {.type = AIR_I64}, /* 4: i */
  };
  AirValue v[31] = {
    /* B0 (0..11): save args into vars, init i=0 */
    {.op = AIR_ARG,  .type = AIR_U64, .imm = 0},         /* 0: dst */
    {.op = AIR_ARG,  .type = AIR_U64, .imm = 1},         /* 1: a */
    {.op = AIR_ARG,  .type = AIR_U64, .imm = 2},         /* 2: b */
    {.op = AIR_ARG,  .type = AIR_I64, .imm = 3},         /* 3: n */
    {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0}, /* 4 */
    {.op = AIR_VSET, .type = AIR_U64, .a = 1, .imm = 1}, /* 5 */
    {.op = AIR_VSET, .type = AIR_U64, .a = 2, .imm = 2}, /* 6 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 3, .imm = 3}, /* 7 */
    {.op = AIR_IMM,  .type = AIR_I64, .imm = 0},         /* 8 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 8, .imm = 4}, /* 9 */
    /* B1 (10..13): header: if (i < n) goto B3 else fallthrough B2 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 4},         /* 10: i */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 3},         /* 11: n */
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 10, .b = 11, .aux = AIR_CC_SLT}, /* 12 */
    /* B2 (13..14): exit: return 0 */
    {.op = AIR_IMM,  .type = AIR_I64, .imm = 0},         /* 13 */
    /* B3 (14..30): body: dst[i] = a[i] + b[i]; i++ */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 4},         /* 14: i */
    {.op = AIR_IMM,  .type = AIR_I64, .imm = 2},         /* 15: 2 */
    {.op = AIR_SHL,  .type = AIR_I64, .a = 14, .b = 15}, /* 16: i*4 */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},         /* 17: a */
    {.op = AIR_ADD,  .type = AIR_U64, .a = 17, .b = 16}, /* 18: &a[i] */
    {.op = AIR_LOAD, .type = AIR_I64, .a = 18, .aux = 4},/* 19: a[i] */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2},         /* 20: b */
    {.op = AIR_ADD,  .type = AIR_U64, .a = 20, .b = 16}, /* 21: &b[i] */
    {.op = AIR_LOAD, .type = AIR_I64, .a = 21, .aux = 4},/* 22: b[i] */
    {.op = AIR_ADD,  .type = AIR_I64, .a = 19, .b = 22}, /* 23: a[i]+b[i] */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},         /* 24: dst */
    {.op = AIR_ADD,  .type = AIR_U64, .a = 24, .b = 16}, /* 25: &dst[i] */
    {.op = AIR_STORE,.type = AIR_U64, .a = 25, .b = 23, .aux = 4}, /* 26 */
    {.op = AIR_IMM,  .type = AIR_I64, .imm = 1},         /* 27 */
    {.op = AIR_ADD,  .type = AIR_I64, .a = 14, .b = 27}, /* 28: i+1 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 28, .imm = 4},/* 29 */
  };
  AirBlock b2[4] = {
    {.start = 0,  .end = 10, .exit = AIR_NEXT},
    {.start = 10, .end = 13, .exit = AIR_JNZ, .result = 12, .target = 3},
    {.start = 13, .end = 14, .exit = AIR_RET, .result = 13},
    {.start = 14, .end = 30, .exit = AIR_JMP, .target = 1},
  };
  AirFunction f = {.v = v, .nv = 30, .block = b2, .nb = 4, .vars = vars, .nvars = 5,
                   .argc = 4, .loop_vectorize = 1, .target_features = tf, .march_explicit = 1};
  AirMachineCode mc;
  typedef int64_t (*Fn)(int32_t *, const int32_t *, const int32_t *, int64_t);
  Fn fn = (Fn)compile_fn(&f, &mc);
  const int64_t lens[] = {0, 1, 3, 7, 16, 65};
  int32_t a[80], c[80], d[80];
  for (int i = 0; i < 80; i++) { a[i] = i * 7 - 100; c[i] = (i ^ 0x55) * 3; }
  for (size_t li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
    int64_t n = lens[li];
    memset(d, 0xCC, sizeof d);
    assert(fn(d, a, c, n) == 0);
    for (int64_t i = 0; i < n; i++) assert(d[i] == a[i] + c[i]);
    assert((uint32_t)d[n] == 0xCCCCCCCCu); /* no overwrite past n */
  }
  jit_free((void *)fn, mc.size);
  air_machine_code_dispose(&mc);
}

static void test_hw_intrinsics(uint32_t tf) {
  /* 1. WORD_BUILTIN(POPCNT): 64-bit population count */
  {
    AirValue v[2] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_WORD_BUILTIN, .type = AIR_U64, .a = 0, .aux=air_word_builtin_mode(AIR_WORD_OP_POPCNT,8,0)},
    };
    AirBlock b = {.start = 0, .end = 2, .exit = AIR_RET, .result = 1};
    AirFunction f = {.v = v, .nv = 2, .block = &b, .nb = 1, .argc = 1,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef uint64_t (*Fn)(uint64_t);
    Fn fn = (Fn)compile_fn(&f, &mc);
    const uint64_t cases[] = {
      0u, 1u, UINT64_C(0x8000000000000000), UINT64_C(0x8000000000000001),
      UINT64_C(0x5555555555555555), UINT64_C(0x0123456789abcdef), UINT64_MAX
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
      uint64_t want = (uint64_t)__builtin_popcountll(cases[i]);
      assert(fn(cases[i]) == want);
    }
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* 2. AIR_GF2P8AFFINE: 8x8 GF(2) affine bit-matrix transform (GFNI / SW) */
  {
    const uint8_t imms[] = {0x00u, 0x5au, 0xa5u};
    for (size_t ii = 0; ii < sizeof(imms); ii++) {
      AirValue v[3] = {
        {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
        {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
        {.op = AIR_GF2P8AFFINE, .type = AIR_U64, .a = 0, .b = 1, .imm = imms[ii]},
      };
      AirBlock b = {.start = 0, .end = 3, .exit = AIR_RET, .result = 2};
      AirFunction f = {.v = v, .nv = 3, .block = &b, .nb = 1, .argc = 2,
                       .target_features = tf, .march_explicit = 1};
      AirMachineCode mc;
      typedef uint64_t (*Fn)(uint64_t, uint64_t);
      Fn fn = (Fn)compile_fn(&f, &mc);
      uint64_t x = UINT64_C(0x0123456789abcdef);
      uint64_t m_id  = UINT64_C(0x0102040810204080); /* identity */
      uint64_t m_rev = UINT64_C(0x8040201008040201); /* bit-reverse every byte */
      uint64_t xorm = (uint64_t)imms[ii] * UINT64_C(0x0101010101010101);
      assert(fn(x, m_id) == (x ^ xorm));
      uint64_t rev_want = 0;
      for (unsigned k = 0; k < 8u; k++) {
        uint8_t byte = (uint8_t)(x >> (8u * k)), rb = 0;
        for (unsigned j = 0; j < 8u; j++)
          if (byte & (1u << j)) rb |= (uint8_t)(1u << (7u - j));
        rev_want |= (uint64_t)(rb ^ imms[ii]) << (8u * k);
      }
      assert(fn(x, m_rev) == rev_want);
      jit_free((void *)fn, mc.size);
      air_machine_code_dispose(&mc);
    }
  }

  /* 3. AIR_BYTE_XLAT: in-place 256-byte LUT translate (s390x TR / inline loop) */
  {
    AirValue v[4] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
      {.op = AIR_BYTE_XLAT, .type = AIR_U64, .a = 0, .b = 1, .c = 2},
    };
    AirBlock b = {.start = 0, .end = 4, .exit = AIR_RET, .result = 3};
    AirFunction f = {.v = v, .nv = 4, .block = &b, .nb = 1, .argc = 3,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef uint8_t *(*Fn)(uint8_t *, uint64_t, const uint8_t *);
    Fn fn = (Fn)compile_fn(&f, &mc);
    uint8_t lut[256];
    for (unsigned i = 0; i < 256u; i++)
      lut[i] = (i >= 'a' && i <= 'z') ? (uint8_t)(i - 32u) : (uint8_t)i;
    uint8_t buf[320];
    memset(buf, 0xee, sizeof buf);
    for (int i = 0; i < 300; i++) buf[1 + i] = (uint8_t)('a' + (i % 26));
    assert(fn(buf + 1, 0, lut) == buf + 1);
    assert(buf[1] == 'a');
    assert(fn(buf + 1, 300, lut) == buf + 1);
    assert(buf[0] == 0xee && buf[301] == 0xee);
    for (int i = 0; i < 300; i++) assert(buf[1 + i] == (uint8_t)('A' + (i % 26)));
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* 4. AIR_BYTE_SCAN_LUT: 256-byte LUT scan (s390x page-safe EXRL+TRT / inline) */
  {
    AirValue v[3] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_BYTE_SCAN_LUT, .type = AIR_U64, .a = 0, .b = 1},
    };
    AirBlock b = {.start = 0, .end = 3, .exit = AIR_RET, .result = 2};
    AirFunction f = {.v = v, .nv = 3, .block = &b, .nb = 1, .argc = 2,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef const uint8_t *(*Fn)(const uint8_t *, const uint8_t *);
    Fn fn = (Fn)compile_fn(&f, &mc);
    uint8_t lut[256] = {0};
    lut[0] = 1u;
    lut[':'] = 2u;
    lut[';'] = 2u;
    uint8_t buf[320];
    memset(buf, 'x', sizeof buf);
    buf[280] = ':';
    buf[319] = 0;
    assert(fn(buf, lut) == buf + 280);
    buf[280] = 'x';
    assert(fn(buf, lut) == buf + 319);
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* 5. Automatic lowering: 3-stage SWAR byte bit-reverse -> single GF2P8AFFINEQB on GFNI! */
  {
    AirValue v[23] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = UINT64_C(0x5555555555555555)},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
      {.op = AIR_AND, .type = AIR_U64, .a = 0, .b = 1},
      {.op = AIR_SHL, .type = AIR_U64, .a = 3, .b = 2},
      {.op = AIR_SHR, .type = AIR_U64, .a = 0, .b = 2},
      {.op = AIR_AND, .type = AIR_U64, .a = 5, .b = 1},
      {.op = AIR_OR,  .type = AIR_U64, .a = 4, .b = 6}, /* stage 1 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = UINT64_C(0x3333333333333333)},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 2},
      {.op = AIR_AND, .type = AIR_U64, .a = 7, .b = 8},
      {.op = AIR_SHL, .type = AIR_U64, .a = 10, .b = 9},
      {.op = AIR_SHR, .type = AIR_U64, .a = 7, .b = 9},
      {.op = AIR_AND, .type = AIR_U64, .a = 12, .b = 8},
      {.op = AIR_OR,  .type = AIR_U64, .a = 11, .b = 13}, /* stage 2 */
      {.op = AIR_IMM, .type = AIR_U64, .imm = UINT64_C(0x0f0f0f0f0f0f0f0f)},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 4},
      {.op = AIR_AND, .type = AIR_U64, .a = 14, .b = 15},
      {.op = AIR_SHL, .type = AIR_U64, .a = 17, .b = 16},
      {.op = AIR_SHR, .type = AIR_U64, .a = 14, .b = 16},
      {.op = AIR_AND, .type = AIR_U64, .a = 19, .b = 15},
      {.op = AIR_OR,  .type = AIR_U64, .a = 18, .b = 20}, /* stage 3 -> composed GF2P8AFFINE! */
      {.op = AIR_COPY, .type = AIR_U64, .a = 21},
    };
    AirBlock b = {.start = 0, .end = 23, .exit = AIR_RET, .result = 22};
    AirFunction f = {.v = v, .nv = 23, .block = &b, .nb = 1, .argc = 1,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef uint64_t (*Fn)(uint64_t);
    Fn fn = (Fn)compile_fn(&f, &mc);
    uint64_t x = UINT64_C(0x0123456789abcdef);
    uint64_t want = 0;
    for (unsigned k = 0; k < 8u; k++) {
      uint8_t byte = (uint8_t)(x >> (8u * k)), rb = 0;
      for (unsigned j = 0; j < 8u; j++)
        if (byte & (1u << j)) rb |= (uint8_t)(1u << (7u - j));
      want |= (uint64_t)rb << (8u * k);
    }
    assert(fn(x) == want);
#if defined(__x86_64__)
    if (tf & AIR_FEATURE_X64_GFNI) {
      /* Verify the 3-stage SWAR bit-reverse collapsed to hardware GF2P8AFFINEQB (66 0F 3A CE)! */
      int has_gfni = 0;
      for (size_t k = 0; k + 4 <= mc.size; k++)
        if (mc.bytes[k] == 0x66 && mc.bytes[k+1] == 0x0f &&
            mc.bytes[k+2] == 0x3a && mc.bytes[k+3] == 0xce) has_gfni = 1;
      assert(has_gfni);
    }
#endif
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* 6. Automatic loop-idiom lowering: Kernighan popcount loop -> WORD_BUILTIN(POPCNT)! */
  {
    AirVar vars[2] = {{.type = AIR_U64, .uses = 4}, {.type = AIR_U64, .uses = 4}};
    AirValue v[16] = {
      /* b0: x=arg0, cnt=0, jmp b1 */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_VSET, .type = AIR_U64, .a = 2, .imm = 1},
      /* b1 (header/test): if (x != 0) goto b2 else goto b3 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
      {.op = AIR_ICMP, .type = AIR_U64, .a = 4, .b = 5, .aux = AIR_CC_NE},
      /* b2 (body): x = x & (x - 1); cnt = cnt + 1; jmp b1 */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
      {.op = AIR_SUB, .type = AIR_U64, .a = 7, .b = 8},
      {.op = AIR_AND, .type = AIR_U64, .a = 7, .b = 9},
      {.op = AIR_VSET, .type = AIR_U64, .a = 10, .imm = 0},
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
      {.op = AIR_ADD, .type = AIR_U64, .a = 12, .b = 8},
      {.op = AIR_VSET, .type = AIR_U64, .a = 13, .imm = 1},
      /* b3 (exit): ret cnt */
      {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    };
    AirBlock blks[4] = {
      {.start = 0, .end = 4, .exit = AIR_JMP, .target = 1},
      {.start = 4, .end = 7, .exit = AIR_JNZ, .result = 6, .target = 2,
       .target_false = 3, .flags = AIR_BLOCK_EXPLICIT_FALSE},
      {.start = 7, .end = 15, .exit = AIR_JMP, .target = 1},
      {.start = 15, .end = 16, .exit = AIR_RET, .result = 15},
    };
    AirFunction f = {.v = v, .nv = 16, .block = blks, .nb = 4, .vars = vars, .nvars = 2,
                     .argc = 1, .loop_idioms = 1, .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef uint64_t (*Fn)(uint64_t);
    Fn fn = (Fn)compile_fn(&f, &mc);
    assert(fn(0) == 0);
    assert(fn(UINT64_C(0x0123456789abcdef)) == 32);
    assert(fn(UINT64_MAX) == 64);
#if defined(__x86_64__)
    if (tf & AIR_FEATURE_X64_POPCNT) {
      int has_pop = 0;
      for (size_t k = 0; k + 4 <= mc.size; k++)
        if (mc.bytes[k] == 0xf3 && (mc.bytes[k+1] & 0xf0) == 0x40 &&
            mc.bytes[k+2] == 0x0f && mc.bytes[k+3] == 0xb8) has_pop = 1;
      assert(has_pop);
    }
#endif
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* 7. z15 MI3 (SELGR, NOGRK, NCGRK, OCGRK), RISBG(N) bitmask, z17 MI4 LXAG. */
  {
    /* (a & ~b) ^ ((a < b) ? (a | ~b) : (~a & 0x00ffff00ULL)) */
    AirValue v[12] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_BNOT, .type = AIR_U64, .a = 1},
      {.op = AIR_AND, .type = AIR_U64, .a = 0, .b = 2},       /* a & ~b -> NCGRK */
      {.op = AIR_BNOT, .type = AIR_U64, .a = 1},
      {.op = AIR_OR, .type = AIR_U64, .a = 0, .b = 4},        /* a | ~b -> OCGRK */
      {.op = AIR_BNOT, .type = AIR_U64, .a = 0},              /* ~a -> NOGRK */
      {.op = AIR_IMM, .type = AIR_U64, .imm = 0x00ffff00ULL},
      {.op = AIR_AND, .type = AIR_U64, .a = 6, .b = 7},       /* RISBG/RISBGN */
      {.op = AIR_ICMP, .type = AIR_U64, .a = 0, .b = 1, .aux = AIR_CC_ULT},
      {.op = AIR_SELECT, .type = AIR_U64, .a = 9, .b = 5, .c = 8}, /* SELGR */
      {.op = AIR_XOR, .type = AIR_U64, .a = 3, .b = 10},
    };
    AirBlock b = {.start = 0, .end = 12, .exit = AIR_RET, .result = 11};
    AirFunction f = {.v = v, .nv = 12, .block = &b, .nb = 1, .argc = 2,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef uint64_t (*Fn)(uint64_t, uint64_t);
    Fn fn = (Fn)compile_fn(&f, &mc);
    const uint64_t pairs[][2] = {
      {0, 0}, {1, 2}, {2, 1}, {UINT64_C(0xdeadbeefcafebabe), UINT64_C(0x0123456789abcdef)},
      {UINT64_MAX, UINT64_C(0x5555555555555555)},
    };
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
      uint64_t a = pairs[i][0], bb = pairs[i][1];
      uint64_t want = (a & ~bb) ^ ((a < bb) ? (a | ~bb) : ((~a) & UINT64_C(0x00ffff00)));
      assert(fn(a, bb) == want);
    }
#if defined(__s390x__)
    if (tf & AIR_FEATURE_S390_MI3) {
      int has_selgr = 0, has_ncgrk = 0, has_ocgrk = 0, has_nogrk = 0;
      for (size_t k = 0; k + 2 <= mc.size; k += 2) {
        uint16_t op = ((uint16_t)mc.bytes[k] << 8) | mc.bytes[k + 1];
        if (op == 0xb9e3u) has_selgr = 1;
        if (op == 0xb9e5u) has_ncgrk = 1;
        if (op == 0xb965u) has_ocgrk = 1;
        if (op == 0xb966u) has_nogrk = 1;
      }
      assert(has_selgr && has_ncgrk && has_ocgrk && has_nogrk);
    }
#endif
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* 8. z17 (arch15) MI4 scaled-index LEA: (base + (sext32(idx) << 3)) ^ idx -> LXAG. */
  {
    AirValue v[7] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_I64, .imm = 1},
      {.op = AIR_SEXT, .type = AIR_I64, .a = 1, .aux = 4},
      {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
      {.op = AIR_SHL, .type = AIR_U64, .a = 2, .b = 3},
      {.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = 4},
      {.op = AIR_XOR, .type = AIR_U64, .a = 5, .b = 1}, /* keeps idx live, like loop IV */
    };
    AirBlock b = {.start = 0, .end = 7, .exit = AIR_RET, .result = 6};
    AirFunction f = {.v = v, .nv = 7, .block = &b, .nb = 1, .argc = 2,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef uint64_t (*Fn)(uint64_t, int64_t);
    Fn fn = (Fn)compile_fn(&f, &mc);
    assert(fn(0x10000ULL, 0) == (0x10000ULL ^ 0ULL));
    assert(fn(0x10000ULL, 5) == (0x10028ULL ^ 5ULL));
    assert(fn(0x10000ULL, -3) == (0x0ffe8ULL ^ (uint64_t)(int64_t)-3));
    assert(fn(0x10000ULL, (int64_t)0xdeadbeef00000007ULL) ==
           (0x10038ULL ^ UINT64_C(0xdeadbeef00000007)));
#if defined(__s390x__)
    if (tf & AIR_FEATURE_S390_MI4) {
      int has_lxag = 0;
      for (size_t k = 0; k + 6 <= mc.size; k += 2)
        if (mc.bytes[k] == 0xe3u && mc.bytes[k + 5] == 0x66u) has_lxag = 1;
      assert(has_lxag);
    }
#endif
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* 9. AIR_CLMUL: 64x64 carryless multiply (lo & hi; x64 PCLMULQDQ, s390x VX VGFMG). */
  {
    for (int hi = 0; hi <= 1; hi++) {
      AirValue v[3] = {
        {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
        {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
        {.op = AIR_CLMUL, .type = AIR_U64, .a = 0, .b = 1, .aux = (uint16_t)hi},
      };
      AirBlock b = {.start = 0, .end = 3, .exit = AIR_RET, .result = 2};
      AirFunction f = {.v = v, .nv = 3, .block = &b, .nb = 1, .argc = 2,
                       .target_features = tf, .march_explicit = 1};
      AirMachineCode mc;
      typedef uint64_t (*Fn)(uint64_t, uint64_t);
      Fn fn = (Fn)compile_fn(&f, &mc);
      const uint64_t pairs[][2] = {
        {0, 0}, {0x57u, 0x83u}, {UINT64_C(0x8000000000000000), 2u},
        {UINT64_C(0x8000000000000000), UINT64_C(0x8000000000000000)},
        {UINT64_C(0x0123456789abcdef), UINT64_C(0xfedcba9876543210)},
        {UINT64_MAX, UINT64_MAX},
      };
      for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        uint64_t a = pairs[i][0], bb = pairs[i][1], lo = 0, h = 0;
        for (unsigned bi = 0; bi < 64u; bi++) {
          if ((bb >> bi) & 1u) {
            lo ^= (a << bi);
            if (bi) h ^= (a >> (64u - bi));
          }
        }
        assert(fn(a, bb) == (hi ? h : lo));
      }
#if defined(__s390x__)
      if (tf & AIR_FEATURE_S390_VX) {
        int has_vgfm = 0;
        for (size_t k = 0; k + 6 <= mc.size; k += 2)
          if (mc.bytes[k] == 0xe7u && mc.bytes[k + 5] == 0xb4u) has_vgfm = 1;
        assert(has_vgfm);
      }
#elif defined(__x86_64__)
      if (tf & AIR_FEATURE_X64_PCLMUL) {
        int has_pclmul = 0;
        for (size_t k = 0; k + 5 <= mc.size; k++)
          if (mc.bytes[k] == 0x66u && mc.bytes[k + 1] == 0x0fu &&
              mc.bytes[k + 2] == 0x3au && mc.bytes[k + 3] == 0x44u)
            has_pclmul = 1;
        assert(has_pclmul);
      }
#endif
      jit_free((void *)fn, mc.size);
      air_machine_code_dispose(&mc);
    }
  }

  /* 10. AIR_CUSE: Compare Until Substring Equal (s390x CUSE 0xB257 / inline). */
  {
    AirValue v[4] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
      {.op = AIR_CUSE, .type = AIR_U64, .a = 0, .b = 1, .c = 2, .imm = 3},
    };
    AirBlock b = {.start = 0, .end = 4, .exit = AIR_RET, .result = 3};
    AirFunction f = {.v = v, .nv = 4, .block = &b, .nb = 1, .argc = 3,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef uint64_t (*Fn)(const void *, const void *, uint64_t);
    Fn fn = (Fn)compile_fn(&f, &mc);
    assert(fn("abcdefXYZ12345", "xxxxxxXYZ99999", 14) == 6);
    assert(fn("abcdefXYz12345", "xxxxxxXYZ99999", 14) == 14);
    assert(fn("XYZ", "XYZ", 3) == 0);
    assert(fn("ab", "ab", 2) == 2);
#if defined(__s390x__)
    if (tf & AIR_FEATURE_S390_CUSE) {
      int has_cuse = 0;
      for (size_t k = 0; k + 4 <= mc.size; k += 2)
        if (mc.bytes[k] == 0xb2u && mc.bytes[k + 1] == 0x57u) has_cuse = 1;
      assert(has_cuse);
    }
#endif
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* A register-independent read of dst still has to precede the strcpy
   * that overwrites it. FULL list scheduling used to return the new byte. */
  {
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_U64, .imm=0}, {.op=AIR_ARG, .type=AIR_U64, .imm=1},
      {.op=AIR_LOAD, .type=AIR_U64, .a=0, .aux=1},
      {.op=AIR_STRCPY, .type=AIR_U64, .a=0, .b=1},
    };
    AirBlock b = {.end=4, .exit=AIR_RET, .result=2};
    AirFunction f = {.v=v,.block=&b,.argc=2,.nv=4,.nb=1,.is_aot=1,
                     .native_schedule_full=1,.target_features=tf,.march_explicit=1};
    AirMachineCode mc; char dst[8]="old";
    typedef uint64_t (*Fn)(char *,const char *);
    Fn fn=(Fn)compile_fn(&f,&mc);
    assert(fn(dst,"new")=='o' && !strcmp(dst,"new"));
    jit_free((void *)fn,mc.size);
    air_machine_code_dispose(&mc);
  }

  /* 11. AIR_STRCPY: NUL-terminated copy returning NUL ptr (s390x MVST 0xB255). */
  {
    AirValue v[3] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_STRCPY, .type = AIR_U64, .a = 0, .b = 1},
    };
    AirBlock b = {.start = 0, .end = 3, .exit = AIR_RET, .result = 2};
    AirFunction f = {.v = v, .nv = 3, .block = &b, .nb = 1, .argc = 2,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef char *(*Fn)(char *, const char *);
    Fn fn = (Fn)compile_fn(&f, &mc);
    char dst[64];
    memset(dst, 0x55, sizeof dst);
    char *end = fn(dst, "IBM z17 MVST!");
    assert(end == dst + 13);
    assert(strcmp(dst, "IBM z17 MVST!") == 0);
    assert(dst[14] == 0x55);
    assert(fn(dst, "") == dst && dst[0] == 0);
#if defined(__s390x__)
    {
      int has_mvst = 0;
      for (size_t k = 0; k + 4 <= mc.size; k += 2)
        if (mc.bytes[k] == 0xb2u && mc.bytes[k + 1] == 0x55u) has_mvst = 1;
      assert(has_mvst);
    }
#endif
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* 12. Leaf high-pressure spill test: exercises s390x VR %v24..%v31 (VLVGG/VLGVG)
   * and non-VX AR %a6..%a15 (SAR/EAR) zero-memory register banks with 16 live loads
   * held across a volatile store so the scheduler cannot fold or reorder them. */
  {
    AirValue v[96];
    unsigned n = 0;
    v[n++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0}; /* 0: uint64_t *arr */
    unsigned live[16];
    for (unsigned k = 0; k < 16; k++) {
      unsigned c = n;
      v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(k * 8)};
      unsigned addr = n;
      v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = c};
      live[k] = n;
      v[n++] = (AirValue){.op = AIR_LOAD, .type = AIR_U64, .a = addr, .aux = 8};
    }
    /* Volatile store forces all 16 loads to stay live simultaneously across it! */
    unsigned z = n;
    v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = 0};
    v[n++] = (AirValue){.op = AIR_STORE, .type = AIR_U64, .a = 0, .b = z,
                        .aux = 8 | AIR_MEM_VOLATILE};
    unsigned acc = live[0];
    for (unsigned k = 1; k < 16; k++) {
      unsigned nxt = n;
      v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = acc, .b = live[k]};
      acc = nxt;
      unsigned nxt2 = n;
      v[n++] = (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = acc, .b = live[15 - k]};
      acc = nxt2;
    }
    AirBlock b = {.start = 0, .end = n, .exit = AIR_RET, .result = acc};
    AirFunction f = {.v = v, .nv = n, .block = &b, .nb = 1, .argc = 1,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef uint64_t (*Fn)(uint64_t *);
    Fn fn = (Fn)compile_fn(&f, &mc);
    uint64_t arr[16], want;
    for (unsigned k = 0; k < 16; k++) arr[k] = UINT64_C(0x1000000000000007) * (k + 1) ^ (k * 31);
    want = arr[0];
    for (unsigned k = 1; k < 16; k++) want = (want + arr[k]) ^ arr[15 - k];
    assert(fn(arr) == want && arr[0] == 0);
#if defined(__s390x__)
    if (tf & AIR_FEATURE_S390_VX) {
      int has_vlvgg = 0, has_vlgvg = 0;
      for (size_t k = 0; k + 6 <= mc.size; k += 2) {
        if (mc.bytes[k] == 0xe7u && mc.bytes[k + 5] == 0x22u) has_vlvgg = 1;
        if (mc.bytes[k] == 0xe7u && mc.bytes[k + 5] == 0x21u) has_vlgvg = 1;
      }
      assert(has_vlvgg && has_vlgvg);
    } else {
      int has_sar = 0, has_ear = 0;
      for (size_t k = 0; k + 4 <= mc.size; k += 2) {
        if (mc.bytes[k] == 0xb2u && mc.bytes[k + 1] == 0x4eu) has_sar = 1;
        if (mc.bytes[k] == 0xb2u && mc.bytes[k + 1] == 0x4fu) has_ear = 1;
      }
      assert(has_sar && has_ear);
    }
#endif
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }

  /* 13. AIR_BLIT_KEY8: color-keyed 8-bit blit (s390x 32B/16B VX VCEQB+VSEL, x64 SSE2). */
  {
    AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 2},
      {.op = AIR_BLIT_KEY8, .type = AIR_U64, .a = 0, .b = 1, .c = 2, .imm = 0xffu},
    };
    AirBlock b = {.start = 0, .end = 4, .exit = AIR_RET, .result = 3};
    AirFunction f = {.v = v, .nv = 4, .block = &b, .nb = 1, .argc = 3,
                     .target_features = tf, .march_explicit = 1};
    AirMachineCode mc;
    typedef uint8_t *(*Fn)(uint8_t *, const uint8_t *, uint64_t);
    Fn fn = (Fn)compile_fn(&f, &mc);
    static const size_t lens[] = {0, 1, 7, 15, 16, 17, 31, 32, 33, 48, 63, 64, 97};
    for (size_t li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
      size_t n = lens[li];
      uint8_t dst[128], src[128], ref[128];
      for (size_t k = 0; k < 128; k++) {
        dst[k] = ref[k] = (uint8_t)(0x40u + (k & 31u));
        src[k] = ((k % 3u) == 0u || k == n - 1u) ? 0xffu : (uint8_t)(k & 15u);
      }
      for (size_t k = 0; k < n; k++)
        if (src[k] != 0xffu) ref[k] = src[k];
      assert(fn(dst, src, (uint64_t)n) == dst);
      assert(memcmp(dst, ref, 128) == 0);
    }
#if defined(__s390x__)
    if (tf & AIR_FEATURE_S390_VX) {
      int has_vceqb = 0, has_vsel = 0;
      for (size_t k = 0; k + 6 <= mc.size; k += 2) {
        if (mc.bytes[k] == 0xe7u && mc.bytes[k + 5] == 0xf8u) has_vceqb = 1;
        if (mc.bytes[k] == 0xe7u && mc.bytes[k + 5] == 0x8du) has_vsel = 1;
      }
      assert(has_vceqb && has_vsel);
    }
#endif
    jit_free((void *)fn, mc.size);
    air_machine_code_dispose(&mc);
  }
}

static void test_compile_batch(uint32_t tf, int native_mode) {
  /* Compile 40 multi-block, 8-AirVar loop+diamond functions in one
   * air_compile_batch() call (exercises E4=32 wave batching + UPT on IBM z17
   * NNPA, SIMT-1024 on CUDA when AIR_CUDA_COPROC>=1, and precomputed_interf
   * consumption across x86-64 / AArch64 / RV64 / s390x). */
  enum { BCNT = 40 };
  static uint8_t pf[2] = {0, 0};
  AirFunction fns[BCNT];
  AirFunction *ptrs[BCNT];
  AirMachineCode codes[BCNT];
  AirRelocs rels[BCNT];
  AirCompileError errs[BCNT];
  memset(fns, 0, sizeof fns);
  memset(codes, 0, sizeof codes);
  memset(rels, 0, sizeof rels);
  memset(errs, 0, sizeof errs);

  for (unsigned fi = 0; fi < BCNT; fi++) {
    AirValue *v = calloc(24, sizeof *v);
    AirBlock *b = calloc(4, sizeof *b);
    AirVar *vr = calloc(8, sizeof *vr);
    assert(v && b && vr);
    for (unsigned vi = 0; vi < 8u; vi++)
      vr[vi] = (AirVar){.type = AIR_I64, .uses = 4};
    uint64_t k0 = 3u + fi, k1 = 17u + 2u * fi;
    v[0]  = (AirValue){.op = AIR_ARG,  .type = AIR_I64, .imm = 0};
    v[1]  = (AirValue){.op = AIR_ARG,  .type = AIR_I64, .imm = 1};
    v[2]  = (AirValue){.op = AIR_IMM,  .type = AIR_I64, .imm = 0};
    v[3]  = (AirValue){.op = AIR_IMM,  .type = AIR_I64, .imm = k0};
    v[4]  = (AirValue){.op = AIR_IMM,  .type = AIR_I64, .imm = k1};
    v[5]  = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0};
    v[6]  = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = 1, .imm = 1};
    v[7]  = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = 2, .imm = 2};
    v[8]  = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = 3, .imm = 3};
    v[9]  = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = 4, .imm = 4};
    v[10] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 2};
    v[11] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
    v[12] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = 10, .b = 11, .aux = AIR_CC_SGE};
    v[13] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
    v[14] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 3};
    v[15] = (AirValue){.op = AIR_ADD,  .type = AIR_I64, .a = 13, .b = 14};
    v[16] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 4};
    v[17] = (AirValue){.op = AIR_XOR,  .type = AIR_I64, .a = 15, .b = 16};
    v[18] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = 17, .imm = 0};
    v[19] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 2};
    v[20] = (AirValue){.op = AIR_IMM,  .type = AIR_I64, .imm = 1};
    v[21] = (AirValue){.op = AIR_ADD,  .type = AIR_I64, .a = 19, .b = 20};
    v[22] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = 21, .imm = 2};
    v[23] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
    b[0] = (AirBlock){.start = 0,  .end = 10, .exit = AIR_NEXT};
    b[1] = (AirBlock){.start = 10, .end = 13, .exit = AIR_JNZ, .result = 12, .target = 3};
    b[2] = (AirBlock){.start = 13, .end = 23, .exit = AIR_JMP, .target = 1};
    b[3] = (AirBlock){.start = 23, .end = 24, .exit = AIR_RET, .result = 23};
    fns[fi] = (AirFunction){
      .v = v, .nv = 24, .vcap = 24,
      .block = b, .nb = 4, .bcap = 4,
      .vars = vr, .nvars = 8, .varcap = 8,
      .argc = 2, .param_f64 = pf, .is_aot = 1,
      .x64_opt_flags = (host_target() == AIR_TARGET_X64_SYSV) ? AIR_X64_OPT_VAR_HOME_REUSE : 0,
      .target_features = tf, .march_explicit = 1,
    };
    ptrs[fi] = &fns[fi];
  }
  if (!native_mode) {
    assert(air_compile_batch(host_target(), ptrs, NULL, codes, rels, errs, BCNT));
  } else {
    assert(host_target() == AIR_TARGET_X64_SYSV);
    AirBatchNativeRequest modes[BCNT];
    AirCrossSource source[BCNT][8];
    AirCrossRequest req[BCNT], expected_req[BCNT];
    AirMachineCode expected[BCNT] = {0};
    AirRelocs expected_rels[BCNT] = {0};
    for (unsigned i = 0; i < BCNT; ++i) {
      for (unsigned a = 0; a < 8; ++a)
        source[i][a] = (AirCrossSource){.cir=a,.apter=a,.type=AIR_I64,.local=1,.bits=64};
      req[i] = (AirCrossRequest){.source=source[i],.count=8,.gvn=1,.allocate=1};
      expected_req[i] = req[i];
      modes[i] = (AirBatchNativeRequest){.cross=(i%3 != 0 ? &req[i] : NULL),.simd=(i%3 == 2)};
      AirFunction serial;
      assert(air_function_clone(&fns[i], &serial));
      AirCompileError err = {0};
      assert(modes[i].simd ?
             air_compile_cross_simd(&serial,&expected[i],&expected_rels[i],&err,&expected_req[i]) :
             modes[i].cross ?
             air_compile_cross(&serial,&expected[i],&expected_rels[i],&err,&expected_req[i]) :
             air_compile_detailed(host_target(),&serial,&expected[i],&expected_rels[i],&err));
      air_function_free(&serial);
      /* An obsolete borrow can have the same dimensions. The native batch
       * must discard it before any trial or canonical consumer sees it. */
      fns[i].precomputed_ssa = (const void *)(uintptr_t)1;
      fns[i].precomputed_ssa_nb = fns[i].nb;
      fns[i].precomputed_ssa_nv = fns[i].nvars;
      fns[i].precomputed_interf = (const void *)(uintptr_t)1;
      fns[i].precomputed_interf_nv = fns[i].nvars;
    }
    assert(air_compile_batch(host_target(), ptrs, modes, codes, rels, errs, BCNT));
    for (unsigned i = 0; i < BCNT; ++i) {
      assert(codes[i].size == expected[i].size);
      assert(!memcmp(codes[i].bytes,expected[i].bytes,codes[i].size));
      assert(rels[i].count == expected_rels[i].count);
      assert(!rels[i].count); /* This fixture has no external bindings. */
      assert(!fns[i].precomputed_ssa && !fns[i].precomputed_interf);
      assert(!errs[i].message);
      if (modes[i].cross) {
        assert(req[i].applied == expected_req[i].applied);
        assert(req[i].promoted == expected_req[i].promoted);
        assert(req[i].allocated == expected_req[i].allocated);
      }
      air_machine_code_dispose(&expected[i]);
      air_relocs_dispose(&expected_rels[i]);
    }
    /* Failure in one item must not suppress a later ready item. */
    AirFunction *bad_ptrs[] = {NULL, &fns[1]};
    AirBatchNativeRequest bad_modes[] = {{.simd=2}, {0}};
    AirMachineCode bad_codes[2] = {0};
    AirCompileError bad_errs[2] = {0};
    assert(!air_compile_batch(host_target(),bad_ptrs,bad_modes,bad_codes,NULL,bad_errs,2));
    assert(!bad_codes[0].bytes && bad_errs[0].message);
    assert(bad_codes[1].bytes && !bad_errs[1].message);
    air_machine_code_dispose(&bad_codes[1]);
  }
  typedef int64_t (*BatchFn)(int64_t, int64_t);
  for (unsigned fi = 0; fi < BCNT; fi++) {
    assert(codes[fi].bytes && codes[fi].size > 0);
    void *mem = jit_alloc(&codes[fi]);
    BatchFn fn = (BatchFn)mem;
    int64_t acc = 42, k0 = (int64_t)(3u + fi), k1 = (int64_t)(17u + 2u * fi);
    for (int it = 0; it < 19; it++) acc = (acc + k0) ^ k1;
    assert(fn(42, 19) == acc);
    if (native_mode) {
      for (unsigned r = 0; r < 64; ++r) {
        uint64_t seed = (uint64_t)(fi+1) * UINT64_C(2654435761) + r * UINT64_C(2246822519);
        int64_t start = (int64_t)(seed & 0x7fffu)-16384, trips = (int64_t)((seed >> 17) & 63u);
        int64_t want = start;
        for(int64_t it=0;it<trips;it++) want=(want+k0)^k1;
        assert(fn(start,trips)==want);
      }
    }
    jit_free(mem, codes[fi].size);
    air_machine_code_dispose(&codes[fi]);
    air_relocs_dispose(&rels[fi]);
    free(fns[fi].v);
    free(fns[fi].block);
    free(fns[fi].vars);
  }
}

int main(void) {
  unsigned cpu = air_cpu_features();
  AirIsaFeatures isa = {0};
  assert(air_isa_features("native", cpu, &isa));
  printf("[ISA-EXT] detected cpu=0x%x target_features=0x%x\n", cpu, isa.target_features);

  /* Always test baseline (tf=0) first, then native detected features! */
  test_atomics(0u);
  test_scalar_ext(0u);
  test_vplan_autovec(0u);
  test_hw_intrinsics(0u);
  test_compile_batch(0u, 0);
  if (host_target() == AIR_TARGET_X64_SYSV) test_compile_batch(0u, 1);
  if (isa.target_features) {
    test_atomics(isa.target_features);
    test_scalar_ext(isa.target_features);
    test_vplan_autovec(isa.target_features);
    test_hw_intrinsics(isa.target_features);
    test_compile_batch(isa.target_features, 0);
    if (host_target() == AIR_TARGET_X64_SYSV) test_compile_batch(isa.target_features, 1);
  }
#if defined(__s390x__)
  if (isa.target_features & AIR_FEATURE_S390_Z196) {
    uint32_t z196_tf = isa.target_features & (AIR_FEATURE_S390_Z196 | AIR_FEATURE_S390_LOC2);
    test_scalar_ext(z196_tf);
    test_vplan_autovec(z196_tf);
    test_hw_intrinsics(z196_tf);
  }
  if (isa.target_features & AIR_FEATURE_S390_VX)
    test_vec128(isa.target_features, (isa.target_features & AIR_FEATURE_S390_VXE) != 0);
#elif defined(__riscv) && (__riscv_xlen == 64)
  if (isa.target_features & AIR_FEATURE_RV_V)
    test_vec128(isa.target_features, 1);
#elif defined(__aarch64__) || defined(__x86_64__)
  test_vec128(isa.target_features, 1);
#endif
  printf("[ISA-EXT] ALL PASSED (cpu=0x%x tf=0x%x)\n", cpu, isa.target_features);
  return 0;
}
