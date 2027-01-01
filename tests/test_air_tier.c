#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/block_ir.h"
#include "air/tier.h"

#if defined(__linux__)
#  include <pthread.h>
#  include <sys/mman.h>
#  include <unistd.h>
#endif

#define TEST_CAST_FN(dst, src)                                                 \
  do {                                                                         \
    void *ptr_ = (src);                                                        \
    assert(sizeof(dst) == sizeof ptr_);                                        \
    memcpy(&(dst), &ptr_, sizeof(dst));                                        \
  } while (0)

typedef struct {
  void *ptr;
  size_t size;
  int is_mmap;
} TestAllocHandle;

typedef struct {
  unsigned alloc_count;
  unsigned free_count;
  unsigned flush_count;
  unsigned inline_count;
  unsigned promote_count;
  uint8_t promote_from[8];
  uint8_t promote_to[8];
  void *promote_exec[8];
  AirTierPromoteStats promote_stats[8];
  unsigned reloc_attempts;
  int force_veneer_retry;
  int fail_alloc_after;
  size_t last_alloc_align;
  AirTarget target;
  int live_exec;
} TestHostState;

static size_t round_up_page(size_t sz) {
#if defined(__linux__)
  long ps = sysconf(_SC_PAGESIZE);
  size_t p = ps > 0 ? (size_t)ps : 4096u;
  return (sz + p - 1u) & ~(p - 1u);
#else
  return (sz + 4095u) & ~4095u;
#endif
}

static void *test_alloc_code(void *ctx, size_t size, size_t align,
                             uint8_t **rw_out, void **exec_out) {
  TestHostState *st = (TestHostState *)ctx;
  st->last_alloc_align = align;
  if (st->fail_alloc_after > 0 && (int)st->alloc_count >= st->fail_alloc_after)
    return NULL;
  TestAllocHandle *h = (TestAllocHandle *)calloc(1, sizeof *h);
  assert(h != NULL);
#if defined(__linux__)
  if (st->live_exec) {
    size_t map_sz = round_up_page(size);
    void *mem = mmap(NULL, map_sz, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(mem != MAP_FAILED);
    h->ptr = mem;
    h->size = map_sz;
    h->is_mmap = 1;
    *rw_out = (uint8_t *)mem;
    *exec_out = mem;
    __atomic_fetch_add(&st->alloc_count, 1, __ATOMIC_RELAXED);
    return h;
  }
#endif
  size_t req_align = align > 16u ? align : 16u;
  void *buf = NULL;
  assert(posix_memalign(&buf, req_align, size ? size : 16) == 0);
  memset(buf, 0, size ? size : 16);
  h->ptr = buf;
  h->size = size;
  h->is_mmap = 0;
  *rw_out = (uint8_t *)buf;
  *exec_out = buf;
  __atomic_fetch_add(&st->alloc_count, 1, __ATOMIC_RELAXED);
  return h;
}

static void test_free_code(void *ctx, void *handle) {
  TestHostState *st = (TestHostState *)ctx;
  TestAllocHandle *h = (TestAllocHandle *)handle;
  if (!h) return;
#if defined(__linux__)
  if (h->is_mmap) {
    assert(munmap(h->ptr, h->size) == 0);
    free(h);
    __atomic_fetch_add(&st->free_count, 1, __ATOMIC_RELAXED);
    return;
  }
#endif
  free(h->ptr);
  free(h);
  __atomic_fetch_add(&st->free_count, 1, __ATOMIC_RELAXED);
}

static void test_flush_code(void *ctx, uint8_t *rw, void *exec, size_t size) {
  TestHostState *st = (TestHostState *)ctx;
  (void)size;
#if defined(__linux__)
  if (st->live_exec) {
    size_t map_sz = round_up_page(size);
    /* Strictly enforce W^X: pages transition RW -> RX and are never written again. */
    assert(mprotect(rw, map_sz, PROT_READ | PROT_EXEC) == 0);
    __builtin___clear_cache((char *)exec, (char *)exec + size);
  }
#else
  (void)rw;
  (void)exec;
#endif
  __atomic_fetch_add(&st->flush_count, 1, __ATOMIC_RELAXED);
}

static void test_on_promote(void *ctx, const char *name, uint8_t from_tier,
                            uint8_t to_tier, void *exec,
                            const AirTierPromoteStats *stats) {
  (void)name;
  TestHostState *st = (TestHostState *)ctx;
  unsigned idx = __atomic_fetch_add(&st->promote_count, 1, __ATOMIC_RELAXED);
  if (idx < 8) {
    st->promote_from[idx] = from_tier;
    st->promote_to[idx] = to_tier;
    st->promote_exec[idx] = exec;
    st->promote_stats[idx] = *stats;
  }
}

static void test_tier_supported_targets(void) {
  assert(air_tier_supported(AIR_TARGET_X64_SYSV) == 1);
  assert(air_tier_supported(AIR_TARGET_X64_WIN64) == 1);
  assert(air_tier_supported(AIR_TARGET_AARCH64) == 1);
  assert(air_tier_supported(AIR_TARGET_RV64) == 1);
  assert(air_tier_supported(AIR_TARGET_S390X) == 1);

  assert(air_tier_supported(AIR_TARGET_WASM64) == 0);
  assert(air_tier_supported(AIR_TARGET_WASM32) == 0);
  assert(air_tier_supported(AIR_TARGET_WASM64_AUX) == 0);
  assert(air_tier_supported(AIR_TARGET_E2K) == 0);

  AirValue v[] = {{.op = AIR_IMM, .type = AIR_I64, .imm = 42}};
  AirBlock b[] = {{.start = 0, .end = 1, .exit = AIR_RET, .result = 0}};
  AirFunction f = {AIR_LITERAL(v, b)};
  TestHostState st = {.target = AIR_TARGET_WASM64};
  AirTierHost host = {
    .ctx = &st,
    .alloc_code = test_alloc_code,
    .free_code = test_free_code,
    .flush_code = test_flush_code,
  };
  AirCompileError err = {0};
  assert(air_tier_compile(AIR_TARGET_WASM64, &f, NULL, 0, NULL, &host, &err) == NULL);
  assert(err.message != NULL);
  assert(st.alloc_count == 0);
}

static void clone_cfi_unused(void *ctx,size_t off,int reg,int delta) {
  (void)ctx;(void)off;(void)reg;(void)delta;assert(!"deferred clone ran CFI");
}
static void clone_debug_unused(void *ctx,size_t off,unsigned id) {
  (void)ctx;(void)off;(void)id;assert(!"deferred clone ran debug callback");
}
static void clone_raw_unused(void *ctx,unsigned index,size_t off,AirRawAsm *a) {
  (void)ctx;(void)index;(void)off;(void)a;assert(!"deferred clone ran raw callback");
}
static void test_function_clone_and_free(void) {
  AirValue v[2] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 9},
  };
  AirBlock blk[2] = {
    {.start = 0, .end = 1, .exit = AIR_SWITCH, .result = 0, .target = 0},
    {.start = 1, .end = 2, .exit = AIR_RET, .result = 1},
  };
  AirSwitch sw[1] = {{.start = 0, .count = 1, .default_block = 1}};
  AirSwitchCase sc[1] = {{.key = 1, .block = 1, .span = 0}};
  AirVar vars[1] = {{.type = AIR_I64, .uses = 2}};
  AirCall calls[1] = {{.arg_start = 0, .nargs = 1}};
  AirCallArg cargs[1] = {{.val = 0, .is_f64 = 0}};
  uint8_t raw_bytes[2] = {0x90, 0xc3};
  AirRawAsm asms[1] = {{.bytes = raw_bytes, .len = 2}};
  uint8_t pf64[1] = {0};
  AirStackArg pstack[1] = {{.size = 16, .align = 8}};
  uint32_t bcounts[2] = {10, 20};
  uint16_t bprob[2] = {32768, 0};
  AirX64OptStats opt_st = {0};
  uint8_t restrict_args[1]={1};
  AirObjFact facts[1]={{.offset=-16,.size=8}};
  AirCallEffect effects[1]={{.flags=AIR_CALL_EFF_READONLY}};
  AirAbiProfile abi;air_abi_profile_init_preset(AIR_ABI_SYSV,&abi);
  AirSourceHints hints={0};
  AirCirHazardCertificate cert={0};
  uint64_t interf[1][4]={{0}},ssa[3][4]={{0}};

  AirFunction src = {
    .v = v, .nv = 2, .vcap = 2,
    .block = blk, .nb = 2, .bcap = 2,
    .switches = sw, .nswitches = 1, .switchcap = 1,
    .switch_cases = sc, .nswitch_cases = 1, .switch_casecap = 1,
    .vars = vars, .nvars = 1, .varcap = 1,
    .calls = calls, .ncalls = 1, .callcap = 1,
    .call_args = cargs, .ncall_args = 1, .call_argcap = 1,
    .asms = asms, .nasms = 1, .asmcap = 1,
    .param_f64 = pf64, .param_stack = pstack, .argc = 1, .param_cap = 1,
    .block_counts = bcounts, .branch_prob = bprob,
    .x64_opt_stats = &opt_st,
    .param_restrict=restrict_args,
    .obj_facts=facts,.nobj_facts=1,
    .call_effects=effects,.ncall_effects=1,
    .abi_profile=&abi,.source_hints=&hints,
    .cir_hazard_certs=&cert,.ncir_hazard_certs=1,
    .x64_cfi=clone_cfi_unused,.x64_cfi_context=&opt_st,
    .x64_debug=clone_debug_unused,.x64_debug_context=&opt_st,
    .x64_place_raw=clone_raw_unused,.x64_place_raw_context=&opt_st,
    .precomputed_interf=interf,.precomputed_interf_nv=1,
    .precomputed_ssa=ssa,.precomputed_ssa_nb=2,.precomputed_ssa_nv=1,
  };

  AirFunction dst = {0};
  assert(!air_function_clone(&src,&src));
  assert(src.v==v && src.asms==asms && src.precomputed_ssa==ssa);
  assert(air_function_clone(&src, &dst) == 1);
  assert(dst.v != src.v && dst.block != src.block);
  assert(dst.switches != src.switches && dst.switch_cases != src.switch_cases);
  assert(dst.vars != src.vars && dst.calls != src.calls && dst.call_args != src.call_args);
  assert(dst.asms != src.asms && dst.param_f64 != src.param_f64);
  assert(dst.asms[0].bytes != src.asms[0].bytes);
  assert(dst.param_stack != src.param_stack);
  assert(dst.block_counts == NULL && dst.branch_prob == NULL && dst.x64_opt_stats == NULL);
  assert(dst.param_restrict!=restrict_args && *dst.param_restrict==1);
  assert(dst.obj_facts!=facts && dst.obj_facts[0].size==8 && dst.obj_fact_cap==1);
  assert(dst.call_effects!=effects && dst.call_effects[0].flags==AIR_CALL_EFF_READONLY && dst.call_effect_cap==1);
  assert(dst.abi_profile==&abi && !dst.source_hints && !dst.cir_hazard_certs && !dst.ncir_hazard_certs);
  assert(!dst.x64_cfi&&!dst.x64_cfi_context&&!dst.x64_debug&&!dst.x64_debug_context);
  assert(!dst.x64_place_raw&&!dst.x64_place_raw_context);
  assert(!dst.precomputed_interf&&!dst.precomputed_interf_nv&&!dst.precomputed_ssa&&!dst.precomputed_ssa_nb&&!dst.precomputed_ssa_nv);
  assert(src.precomputed_interf==interf && src.precomputed_ssa==ssa);

  v[1].imm = 777;
  sc[0].key = 999;
  vars[0].uses = 888;
  raw_bytes[0] = 0xcc;
  pf64[0] = 1;
  pstack[0].size = 64;
  assert(dst.v[1].imm == 9);
  assert(dst.switch_cases[0].key == 1);
  assert(dst.vars[0].uses == 2);
  assert(dst.asms[0].bytes[0] == 0x90);
  assert(dst.param_f64[0] == 0);
  assert(dst.param_stack[0].size == 16);

  air_function_free(&dst);
  assert(dst.v == NULL && dst.nv == 0 && dst.block == NULL && dst.param_f64 == NULL);
}

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__) || defined(__riscv) || defined(__s390x__))

static AirTarget host_air_target(void) {
#if defined(__x86_64__)
  return AIR_TARGET_X64_SYSV;
#elif defined(__aarch64__)
  return AIR_TARGET_AARCH64;
#elif defined(__riscv)
  return AIR_TARGET_RV64;
#elif defined(__s390x__)
  return AIR_TARGET_S390X;
#endif
}

/* Build f(g0..g5, f0..f5) -> I64 or F64 computing weighted sum across all 12
 * argument registers so any clobbered GPR or FPR register immediately fails. */
static void build_12arg_fn(AirFunction *f, AirValue *v, AirBlock *blk,
                           uint8_t *pf64, int ret_f64) {
  unsigned nv = 0;
  for (unsigned i = 0; i < 6; i++) {
    pf64[i] = 0;
    v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = i};
  }
  for (unsigned i = 6; i < 12; i++) {
    pf64[i] = 1;
    v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_F64, .imm = i};
  }
  /* Weighted GPR sum: sum_{i=0..5} g[i] * (i + 1) */
  unsigned gacc = 0;
  for (unsigned i = 1; i < 6; i++) {
    unsigned w = nv;
    v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = i + 1};
    unsigned mul = nv;
    v[nv++] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = i, .b = w};
    unsigned next = nv;
    v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = gacc, .b = mul};
    gacc = next;
  }
  /* Weighted F64 sum: sum_{j=0..5} f[j] * (j + 1.0) */
  unsigned facc = 6;
  for (unsigned j = 1; j < 6; j++) {
    unsigned c_i = nv;
    v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = j + 1};
    unsigned c_f = nv;
    v[nv++] = (AirValue){.op = AIR_I2F, .type = AIR_F64, .a = c_i};
    unsigned prod = nv;
    v[nv++] = (AirValue){.op = AIR_FMUL, .type = AIR_F64, .a = 6 + j, .b = c_f};
    unsigned next = nv;
    v[nv++] = (AirValue){.op = AIR_FADD, .type = AIR_F64, .a = facc, .b = prod};
    facc = next;
  }
  unsigned res;
  if (ret_f64) {
    unsigned gf = nv;
    v[nv++] = (AirValue){.op = AIR_I2F, .type = AIR_F64, .a = gacc};
    res = nv;
    v[nv++] = (AirValue){.op = AIR_FADD, .type = AIR_F64, .a = gf, .b = facc};
  } else {
    unsigned fi = nv;
    v[nv++] = (AirValue){.op = AIR_F2I, .type = AIR_I64, .a = facc};
    res = nv;
    v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = gacc, .b = fi};
  }
  blk[0] = (AirBlock){.start = 0, .end = nv, .exit = AIR_RET, .result = res};
  *f = (AirFunction){
    .v = v, .nv = nv, .vcap = 128,
    .block = blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 12, .param_cap = 12,
    .ret_f64 = ret_f64,
  };
}

static int64_t expected_12arg_i64(int64_t g0, int64_t g1, int64_t g2, int64_t g3,
                                  int64_t g4, int64_t g5, double f0, double f1,
                                  double f2, double f3, double f4, double f5) {
  int64_t gsum = g0 + g1 * 2 + g2 * 3 + g3 * 4 + g4 * 5 + g5 * 6;
  double fsum = f0 + f1 * 2.0 + f2 * 3.0 + f3 * 4.0 + f4 * 5.0 + f5 * 6.0;
  return gsum + (int64_t)fsum;
}

static double expected_12arg_f64(int64_t g0, int64_t g1, int64_t g2, int64_t g3,
                                 int64_t g4, int64_t g5, double f0, double f1,
                                 double f2, double f3, double f4, double f5) {
  int64_t gsum = g0 + g1 * 2 + g2 * 3 + g3 * 4 + g4 * 5 + g5 * 6;
  double fsum = f0 + f1 * 2.0 + f2 * 3.0 + f3 * 4.0 + f4 * 5.0 + f5 * 6.0;
  return (double)gsum + fsum;
}

static void test_live_exact_arg_preservation(void) {
  AirTarget tgt = host_air_target();
  AirValue v[128];
  AirBlock blk[1];
  uint8_t pf64[12];
  AirFunction f;

  /* 1. I64-returning 12-arg function (6 GPR + 6 F64) across T0 -> T1 -> T2 */
  build_12arg_fn(&f, v, blk, pf64, 0);

  TestHostState st = {.target = tgt, .live_exec = 1};
  AirTierHost host = {
    .ctx = &st,
    .alloc_code = test_alloc_code,
    .free_code = test_free_code,
    .flush_code = test_flush_code,
    .on_promote = test_on_promote,
  };
  AirTierConfig cfg = {
    .t0_threshold = 3,
    .t1_threshold = 4,
    .name = "arg12_i64",
  };
  AirCompileError err = {0};
  AirTierEntry *te = air_tier_compile(tgt, &f, NULL, 0, &cfg, &host, &err);
  assert(te != NULL);
  assert(air_tier_entry_level(te) == 0);

  typedef int64_t (*Fn12I)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                           double, double, double, double, double, double);
  Fn12I fn;
  TEST_CAST_FN(fn, air_tier_entry_code(te));
  for (int call = 1; call <= 12; call++) {
    int64_t g0 = 10 + call, g1 = -20 + call, g2 = 30 + call,
            g3 = 40 + call, g4 = -50 + call, g5 = 60 + call;
    double d0 = 1.5 + call, d1 = 2.25 + call, d2 = 3.5 + call,
           d3 = -4.25 + call, d4 = 5.5 + call, d5 = 6.75 + call;
    int64_t got = fn(g0, g1, g2, g3, g4, g5, d0, d1, d2, d3, d4, d5);
    int64_t exp = expected_12arg_i64(g0, g1, g2, g3, g4, g5, d0, d1, d2, d3, d4, d5);
    assert(got == exp);
    if (call < 3) assert(air_tier_entry_level(te) == 0);
    else if (call < 7) assert(air_tier_entry_level(te) == 1);
    else assert(air_tier_entry_level(te) == 2);
  }
  assert(st.promote_count == 2);
  assert(st.promote_from[0] == 0 && st.promote_to[0] == 1);
  assert(st.promote_from[1] == 1 && st.promote_to[1] == 2);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  /* 2. F64-returning 12-arg function (6 GPR + 6 F64) across T0 -> T1 -> T2 */
  build_12arg_fn(&f, v, blk, pf64, 1);
  memset(&st, 0, sizeof st);
  st.target = tgt;
  st.live_exec = 1;
  cfg.name = "arg12_f64";
  te = air_tier_compile(tgt, &f, NULL, 0, &cfg, &host, &err);
  assert(te != NULL);

  typedef double (*Fn12F)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                          double, double, double, double, double, double);
  Fn12F fnf;
  TEST_CAST_FN(fnf, air_tier_entry_code(te));
  for (int call = 1; call <= 12; call++) {
    int64_t g0 = 3 + call, g1 = 7 + call, g2 = -11 + call,
            g3 = 13 + call, g4 = 17 + call, g5 = -19 + call;
    double d0 = 0.5 + call, d1 = 1.25 + call, d2 = 2.5 + call,
           d3 = 3.75 + call, d4 = -4.5 + call, d5 = 5.125 + call;
    double got = fnf(g0, g1, g2, g3, g4, g5, d0, d1, d2, d3, d4, d5);
    double exp = expected_12arg_f64(g0, g1, g2, g3, g4, g5, d0, d1, d2, d3, d4, d5);
    assert(fabs(got - exp) < 1e-9);
    if (call < 3) assert(air_tier_entry_level(te) == 0);
    else if (call < 7) assert(air_tier_entry_level(te) == 1);
    else assert(air_tier_entry_level(te) == 2);
  }
  assert(st.promote_count == 2);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  /* 3. Stack-argument preservation (8 GPR args: args 6 & 7 passed on stack on SysV) */
  AirValue sv[64];
  unsigned snv = 0;
  for (unsigned i = 0; i < 8; i++)
    sv[snv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = i};
  unsigned acc = 0;
  for (unsigned i = 1; i < 8; i++) {
    unsigned mul_c = snv;
    sv[snv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = i + 1};
    unsigned mul = snv;
    sv[snv++] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = i, .b = mul_c};
    unsigned next = snv;
    sv[snv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc, .b = mul};
    acc = next;
  }
  AirBlock sblk = {.start = 0, .end = snv, .exit = AIR_RET, .result = acc};
  uint8_t spf64[8] = {0};
  AirFunction sf = {
    .v = sv, .nv = snv, .vcap = 64,
    .block = &sblk, .nb = 1, .bcap = 1,
    .param_f64 = spf64, .argc = 8, .param_cap = 8,
  };
  memset(&st, 0, sizeof st);
  st.target = tgt;
  st.live_exec = 1;
  cfg.t0_threshold = 2;
  cfg.t1_threshold = 3;
  cfg.name = "arg8_stack";
  te = air_tier_compile(tgt, &sf, NULL, 0, &cfg, &host, &err);
  assert(te != NULL);
  typedef int64_t (*Fn8I)(int64_t, int64_t, int64_t, int64_t,
                          int64_t, int64_t, int64_t, int64_t);
  Fn8I fn8;
  TEST_CAST_FN(fn8, air_tier_entry_code(te));
  for (int call = 1; call <= 8; call++) {
    int64_t got = fn8(call, 2, 3, 4, 5, 6, 100 + call, 200 + call);
    int64_t exp = call + 2*2 + 3*3 + 4*4 + 5*5 + 6*6 + (100 + call)*7 + (200 + call)*8;
    assert(got == exp);
  }
  assert(air_tier_entry_level(te) == 2);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);
}

static void test_live_loop_and_pgo(void) {
  /* Loop + branch + AirVar: sum_{i=0..n-1} (i & 1 ? i * 3 : i + k) */
  AirValue v[64];
  unsigned nv = 0;
  /* b0: init acc=0, i=0, n=arg0, k=arg1 */
  unsigned b0_s = nv;
  v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 1};
  unsigned a0 = nv; v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a0, .imm = 2};
  unsigned a1 = nv; v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a1, .imm = 3};
  unsigned b0_e = nv;
  /* b1 (loop header): i >= n -> exit */
  unsigned b1_s = nv;
  unsigned vi = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
  unsigned vn = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 2};
  unsigned cmp = nv; v[nv++] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = vi, .b = vn, .aux = AIR_CC_SGE};
  unsigned b1_e = nv;
  /* b2 (loop body): acc += ((i & 1) ? i * 3 : i + k); i += 1 */
  unsigned b2_s = nv;
  unsigned bi = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
  unsigned bk = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 3};
  unsigned one = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1};
  unsigned odd = nv; v[nv++] = (AirValue){.op = AIR_AND, .type = AIR_I64, .a = bi, .b = one};
  unsigned three = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 3};
  unsigned m3 = nv; v[nv++] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = bi, .b = three};
  unsigned pk = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = bi, .b = bk};
  unsigned term = nv; v[nv++] = (AirValue){.op = AIR_SELECT, .type = AIR_I64, .a = odd, .b = m3, .c = pk};
  unsigned bacc = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned nacc = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = bacc, .b = term};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = nacc, .imm = 0};
  unsigned ni = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = bi, .b = one};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = ni, .imm = 1};
  unsigned b2_e = nv;
  /* b3 (exit): return acc */
  unsigned b3_s = nv;
  unsigned r = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned b3_e = nv;

  AirBlock blk[4] = {
    {.start = b0_s, .end = b0_e, .exit = AIR_JMP, .target = 1},
    {.start = b1_s, .end = b1_e, .exit = AIR_JNZ, .result = cmp, .target = 3},
    {.start = b2_s, .end = b2_e, .exit = AIR_JMP, .target = 1},
    {.start = b3_s, .end = b3_e, .exit = AIR_RET, .result = r},
  };

  AirVar vars[4] = {
    {.type = AIR_I64, .uses = 4},
    {.type = AIR_I64, .uses = 6},
    {.type = AIR_I64, .uses = 2},
    {.type = AIR_I64, .uses = 2},
  };
  uint8_t pf64[2] = {0, 0};
  AirFunction f = {
    .v = v, .nv = nv, .vcap = 64,
    .block = blk, .nb = 4, .bcap = 4,
    .vars = vars, .nvars = 4, .varcap = 4,
    .param_f64 = pf64, .argc = 2, .param_cap = 2,
  };

  TestHostState st = {.target = host_air_target(), .live_exec = 1};
  AirTierHost host = {
    .ctx = &st,
    .alloc_code = test_alloc_code,
    .free_code = test_free_code,
    .flush_code = test_flush_code,
    .on_promote = test_on_promote,
  };
  AirTierConfig cfg = {.t0_threshold = 2, .t1_threshold = 3, .name = "loop_pgo"};
  AirTierEntry *te = air_tier_compile(host_air_target(), &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);

  typedef int64_t (*LoopFn)(int64_t, int64_t);
  LoopFn fn;
  TEST_CAST_FN(fn, air_tier_entry_code(te));
  for (int call = 1; call <= 10; call++) {
    int64_t n = 15 + call, k = 7;
    int64_t exp = 0;
    for (int64_t i = 0; i < n; i++) exp += (i & 1) ? i * 3 : i + k;
    assert(fn(n, k) == exp);
  }
  assert(air_tier_entry_level(te) == 2);
  assert(st.promote_count == 2);
  assert(st.promote_stats[1].sched.blocks_considered > 0);
  assert(st.promote_stats[1].sched.blocks_hot > 0);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);
}

static int64_t external_callee_helper(int64_t a, int64_t b) {
  return a * 100 + b;
}

static int test_patch_relocs_veneer(void *ctx, uint8_t *base_rw, const void *exec,
                                    size_t code_off, size_t veneer_off, size_t data_off,
                                    const AirReloc *relocs, size_t nrelocs,
                                    AirTierDataBlob *blobs, size_t nblobs,
                                    size_t *extra_veneer_bytes, int *need_retry_out) {
  TestHostState *st = (TestHostState *)ctx;
  (void)exec;
  (void)nblobs;
  st->reloc_attempts++;

  size_t needed = 0;
  for (size_t i = 0; i < nrelocs; i++) {
    if (relocs[i].kind == AIR_RELOC_X64_SHORT_CALL ||
        (blobs[relocs[i].id].len == 0 && blobs[relocs[i].id].bytes == NULL)) {
      needed += 16;
    }
  }
  if (needed && st->force_veneer_retry && (data_off - veneer_off) < needed) {
    *extra_veneer_bytes = needed;
    *need_retry_out = 1;
    return 0;
  }

  size_t vcur = veneer_off;
  for (size_t i = 0; i < nrelocs; i++) {
    const AirReloc *r = &relocs[i];
    if (r->kind == AIR_RELOC_X64_SHORT_CALL) {
      uint64_t dst = (uint64_t)(uintptr_t)blobs[r->id].user;
      size_t site = code_off + r->site;
      int64_t disp = (int64_t)dst - (int64_t)(uintptr_t)((const uint8_t *)exec + site + 4);
      if (st->force_veneer_retry || disp < INT32_MIN || disp > INT32_MAX) {
        assert(vcur + 14 <= data_off);
        /* jmp [rip+0]; .quad dst */
        static const uint8_t jmp_rip0[6] = {0xff, 0x25, 0, 0, 0, 0};
        memcpy(base_rw + vcur, jmp_rip0, 6);
        memcpy(base_rw + vcur + 6, &dst, 8);
        disp = (int64_t)vcur - (int64_t)site - 4;
        vcur += 16;
      }
      int32_t d32 = (int32_t)disp;
      memcpy(base_rw + site, &d32, 4);
    } else if (blobs[r->id].len == 0 && blobs[r->id].bytes == NULL) {
      uint64_t dst = (uint64_t)(uintptr_t)blobs[r->id].user;
      size_t site = code_off + r->site;
      assert(vcur + 16 <= data_off);
      if (r->kind == AIR_RELOC_AARCH64_REL) {
        uint32_t insn = 0;
        memcpy(&insn, base_rw + site, 4);
        int64_t delta = (int64_t)vcur - (int64_t)site;
        if ((insn & 0xfc000000u) == 0x94000000u) {
          uint32_t v_insns[2] = {0x58000051u, 0xd61f0220u};
          memcpy(base_rw + vcur, v_insns, 8);
          memcpy(base_rw + vcur + 8, &dst, 8);
          uint32_t bl = 0x94000000u | ((uint32_t)(delta >> 2) & 0x3ffffffu);
          memcpy(base_rw + site, &bl, 4);
        } else {
          memcpy(base_rw + vcur, &dst, 8);
          uint32_t imm = (uint32_t)delta & 0x1fffffu;
          uint32_t adr = insn | ((imm & 3u) << 29) | ((imm >> 2) << 5);
          memcpy(base_rw + site, &adr, 4);
        }
      } else if (r->kind == AIR_RELOC_RV64_REL) {
        memcpy(base_rw + vcur, &dst, 8);
        int64_t delta = (int64_t)vcur - (int64_t)site;
        uint32_t w0 = 0, w1 = 0;
        memcpy(&w0, base_rw + site, 4);
        memcpy(&w1, base_rw + site + 4, 4);
        uint32_t hi = (uint32_t)delta + 2048u;
        uint32_t lo = (uint32_t)delta & 4095u;
        w0 |= (hi & 0xfffff000u);
        w1 |= (lo << 20);
        memcpy(base_rw + site, &w0, 4);
        memcpy(base_rw + site + 4, &w1, 4);
      }
      vcur += 16;
    }
  }
  *need_retry_out = 0;
  return 1;
}

static void test_live_blobs_and_veneer_retry(void) {
  static const uint64_t magic_const = 0x1122334455ULL;
  typedef int64_t (*Helper2Fn)(int64_t, int64_t);
  Helper2Fn helper_ptr = external_callee_helper;
  void *helper_user = NULL;
  assert(sizeof helper_user == sizeof helper_ptr);
  memcpy(&helper_user, &helper_ptr, sizeof helper_user);
  AirTierDataBlob blobs[2] = {
    {.kind = 1, .len = sizeof magic_const, .align = 8, .bytes = (const uint8_t *)&magic_const},
    {.kind = 2, .len = 0, .align = 0, .bytes = NULL, .user = helper_user},
  };
  AirValue v[6] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_I64, .imm = 1},
    {.op = AIR_CALL, .type = AIR_I64, .aux = 0},
    {.op = AIR_DATA_ADDR, .type = AIR_I64, .aux = 0, .imm = 0},
    {.op = AIR_LOAD, .type = AIR_I64, .a = 3, .aux = 8},
    {.op = AIR_ADD, .type = AIR_I64, .a = 2, .b = 4},
  };
  AirCall calls[1] = {{.arg_start = 0, .nargs = 2, .is_short = 1, .short_data_idx = 1}};
  AirCallArg cargs[2] = {{.val = 0}, {.val = 1}};
  AirBlock blk[1] = {{.start = 0, .end = 6, .exit = AIR_RET, .result = 5}};
  uint8_t pf64[2] = {0, 0};
  AirFunction f = {
    .v = v, .nv = 6, .vcap = 6,
    .block = blk, .nb = 1, .bcap = 1,
    .calls = calls, .ncalls = 1, .callcap = 1,
    .call_args = cargs, .ncall_args = 2, .call_argcap = 2,
    .param_f64 = pf64, .argc = 2, .param_cap = 2,
  };

  TestHostState st = {
    .target = host_air_target(),
    .live_exec = 1,
    .force_veneer_retry = 1,
  };
  AirTierHost host = {
    .ctx = &st,
    .alloc_code = test_alloc_code,
    .free_code = test_free_code,
    .flush_code = test_flush_code,
    .patch_relocs = test_patch_relocs_veneer,
  };
  AirTierConfig cfg = {.t0_threshold = 2, .t1_threshold = 2, .name = "blob_veneer"};
  AirTierEntry *te = air_tier_compile(host_air_target(), &f, blobs, 2, &cfg, &host, NULL);
  assert(te != NULL);
  /* Tier-0 compilation should have retried once (2 patch_relocs attempts). */
  assert(st.reloc_attempts == 2);

  typedef int64_t (*Fn2)(int64_t, int64_t);
  Fn2 fn;
  TEST_CAST_FN(fn, air_tier_entry_code(te));
  for (int i = 1; i <= 8; i++) {
    assert(fn(i, i + 3) == external_callee_helper(i, i + 3) + (int64_t)magic_const);
  }
  assert(air_tier_entry_level(te) == 2);
  /* 3 published tiers x 2 attempts = 6 patch_relocs invocations total. */
  assert(st.reloc_attempts == 6);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);
}

static unsigned test_inline_hook(void *ctx, AirFunction *f) {
  TestHostState *st = (TestHostState *)ctx;
  __atomic_fetch_add(&st->inline_count, 1, __ATOMIC_RELAXED);
  /* Transform constant imm 10 -> 100 on promoted tiers to prove hook runs! */
  for (unsigned i = 0; i < f->nv; i++) {
    if (f->v[i].op == AIR_IMM && f->v[i].imm == 10) {
      f->v[i].imm = 100;
      return 1;
    }
  }
  return 0;
}

static void test_live_hooks_direct_patch_and_skip_t1(void) {
  AirValue v[3] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 10},
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1},
  };
  AirBlock blk[1] = {{.start = 0, .end = 3, .exit = AIR_RET, .result = 2}};
  uint8_t pf64[1] = {0};
  AirFunction f = {
    .v = v, .nv = 3, .vcap = 3,
    .block = blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 1, .param_cap = 1,
  };

  void *volatile slot = NULL;
  TestHostState st = {.target = host_air_target(), .live_exec = 1};
  AirTierHost host = {
    .ctx = &st,
    .alloc_code = test_alloc_code,
    .free_code = test_free_code,
    .flush_code = test_flush_code,
    .inline_fn = test_inline_hook,
    .on_promote = test_on_promote,
  };
  AirTierConfig cfg = {
    .t0_threshold = 2,
    .t1_threshold = 3,
    .direct_patch = 1,
    .dispatch_slot = &slot,
    .name = "direct_patch_fn",
  };
  AirTierEntry *te = air_tier_compile(host_air_target(), &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);
  assert(slot == air_tier_entry_target(te));
  assert(air_tier_entry_code(te) == air_tier_entry_stub(te));

  typedef int64_t (*Fn1)(int64_t);
  Fn1 stub_fn;
  TEST_CAST_FN(stub_fn, air_tier_entry_stub(te));
  assert(stub_fn(5) == 15);
  assert(stub_fn(5) == 15); /* Triggers T0 -> T1! */
  assert(air_tier_entry_level(te) == 1);
  assert(slot == air_tier_entry_target(te));
  assert(stub_fn(5) == 15);
  assert(stub_fn(5) == 15);
  assert(stub_fn(5) == 15); /* Triggers T1 -> T2! */
  assert(air_tier_entry_level(te) == 2);
  /* direct_patch: air_tier_entry_code now returns direct Tier-2 body, bypassing stub! */
  void *direct_t2 = air_tier_entry_code(te);
  assert(direct_t2 != air_tier_entry_stub(te));
  assert(direct_t2 == air_tier_entry_target(te));
  assert(slot == direct_t2);
  Fn1 direct_fn;
  TEST_CAST_FN(direct_fn, direct_t2);
  assert(direct_fn(5) == 15);
  assert(stub_fn(5) == 15);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  /* skip_t1: T0 -> T2 directly */
  memset(&st, 0, sizeof st);
  st.target = host_air_target();
  st.live_exec = 1;
  AirTierConfig skip_cfg = {
    .t0_threshold = 2,
    .skip_t1 = 1,
    .name = "skip_t1_fn",
  };
  te = air_tier_compile(host_air_target(), &f, NULL, 0, &skip_cfg, &host, NULL);
  assert(te != NULL);
  TEST_CAST_FN(stub_fn, air_tier_entry_code(te));
  assert(stub_fn(7) == 17);
  assert(air_tier_entry_level(te) == 0);
  assert(stub_fn(7) == 17);
  assert(air_tier_entry_level(te) == 2);
  assert(st.promote_count == 1);
  assert(st.promote_from[0] == 0 && st.promote_to[0] == 2);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);
}

typedef struct {
  AirTierEntry *te;
  int tid;
  int iters;
} ThreadHammerArg;

static void build_skewed_branch_fn(AirFunction *f, AirValue *v, AirBlock *blk,
                                   uint8_t *pf64) {
  /* int64_t fn(int64_t x):
   *   b0: if (x != 0) goto b2 else b1
   *   b1 (cold arm): return-val = x * 5 + 11; jmp b3
   *   b2 (hot arm):  return-val = x * 3 + 7;  next b3
   *   b3: return vget(res) */
  unsigned nv = 0;
  unsigned b0_s = nv;
  unsigned a0 = nv; v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a0, .imm = 0};
  unsigned b0_e = nv;

  unsigned b1_s = nv;
  unsigned b1_x = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned c5 = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 5};
  unsigned p1 = nv; v[nv++] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = b1_x, .b = c5};
  unsigned c11 = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 11};
  unsigned r1 = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = p1, .b = c11};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = r1, .imm = 1};
  unsigned b1_e = nv;

  unsigned b2_s = nv;
  unsigned b2_x = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned c3 = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 3};
  unsigned p2 = nv; v[nv++] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = b2_x, .b = c3};
  unsigned c7 = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 7};
  unsigned r2 = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = p2, .b = c7};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = r2, .imm = 1};
  unsigned b2_e = nv;

  unsigned b3_s = nv;
  unsigned res = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
  unsigned b3_e = nv;

  blk[0] = (AirBlock){.start = b0_s, .end = b0_e, .exit = AIR_JNZ, .result = a0, .target = 2};
  blk[1] = (AirBlock){.start = b1_s, .end = b1_e, .exit = AIR_JMP, .target = 3};
  blk[2] = (AirBlock){.start = b2_s, .end = b2_e, .exit = AIR_NEXT};
  blk[3] = (AirBlock){.start = b3_s, .end = b3_e, .exit = AIR_RET, .result = res};

  static AirVar vars_init[2] = {{.type = AIR_I64, .uses = 3}, {.type = AIR_I64, .uses = 3}};
  pf64[0] = 0;
  AirVar *vars = (AirVar *)malloc(sizeof vars_init);
  assert(vars != NULL);
  memcpy(vars, vars_init, sizeof vars_init);
  *f = (AirFunction){
    .v = v, .nv = nv, .vcap = 0,
    .block = blk, .nb = 4, .bcap = 0,
    .vars = vars, .nvars = 2, .varcap = 2,
    .param_f64 = pf64, .argc = 1, .param_cap = 0,
  };
}

static void test_live_t1_to_t2_measured_pgo(void) {
  AirTarget tgt = host_air_target();
  AirValue v[64];
  AirBlock blk[4];
  uint8_t pf64[1];
  AirFunction f;
  build_skewed_branch_fn(&f, v, blk, pf64);

  AirPgoProfile prof;
  air_pgo_profile_init(&prof);


  TestHostState st = {.target = tgt, .live_exec = 1};
  AirTierHost host = {
    .ctx = &st,
    .alloc_code = test_alloc_code,
    .free_code = test_free_code,
    .flush_code = test_flush_code,
    .on_promote = test_on_promote,
  };
  /* Default enable_live_pgo == 0 means live Tier-1 PGO is enabled automatically. */
  AirTierConfig cfg = {
    .t0_threshold = 4,
    .t1_threshold = 20,
    .name = "skewed_branch",
    .pgo_profile = &prof,
  };
  AirTierEntry *te = air_tier_compile(tgt, &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);

  typedef int64_t (*SkewFn)(int64_t);
  SkewFn fn;
  TEST_CAST_FN(fn, air_tier_entry_code(te));

  /* 4 calls in Tier 0 (call 4 promotes T0 -> T1 and runs T1 body once). */
  for (int i = 1; i <= 4; i++) {
    int64_t x = (int64_t)i;
    assert(fn(x) == x * 3 + 7);
  }
  assert(air_tier_entry_level(te) == 1);

  /* Remaining 19 calls in Tier 1 before T1->T2 triggers (total 20 T1 execs:
   * 19 with x != 0 (taken -> b2), 1 with x == 0 (fallthrough -> b1) = 95%!). */
  for (int i = 1; i <= 19; i++) {
    int64_t x = (i == 10) ? 0 : (int64_t)i;
    int64_t exp = (x != 0) ? (x * 3 + 7) : (x * 5 + 11);
    assert(fn(x) == exp);
  }
  assert(air_tier_entry_level(te) == 1);

  /* 20th T1 countdown triggers T1 -> T2 promotion! */
  assert(fn(100) == 307);
  assert(air_tier_entry_level(te) == 2);
  assert(st.promote_count == 2);
  assert(st.promote_stats[1].pgo_source == AIR_TIER_PGO_LIVE);

  unsigned pgo_nb = 0;
  const uint64_t *ctrs = air_tier_entry_pgo_counters(te, &pgo_nb);
  assert(ctrs != NULL && pgo_nb == 4);
  assert(ctrs[0] == 20u && ctrs[1] == 1u && ctrs[2] == 19u && ctrs[3] == 20u);

  const AirPgoHints *hints = air_tier_entry_pgo_hints(te);
  assert(hints != NULL && hints->nb == 4);
  assert(hints->block_counts[0] == 20u && hints->block_counts[1] == 1u &&
         hints->block_counts[2] == 19u && hints->block_counts[3] == 20u);
  /* 19 / 20 = 95% -> Q16 = 62258 (not neutral 32768!). */
  assert(hints->branch_prob[0] > 62000u && hints->branch_prob[0] != AIR_PGO_PROB_NEUTRAL);

  uint64_t prof_cnt[4] = {0};
  assert(air_pgo_profile_find(&prof, "skewed_branch", 4, prof_cnt));
  assert(prof_cnt[0] == 20u && prof_cnt[1] == 1u && prof_cnt[2] == 19u);

  /* Tier-2 calls remain exact and no longer increment Tier-1 counters. */
  assert(fn(0) == 11);
  assert(fn(7) == 28);
  assert(ctrs[0] == 20u);

  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  /* Now test skip_t1 + enable_live_pgo = -1 consuming the pre-seeded AirPgoProfile! */
  memset(&st, 0, sizeof st);
  st.target = tgt;
  st.live_exec = 1;
  AirTierConfig seeded_cfg = {
    .t0_threshold = 2,
    .skip_t1 = 1,
    .enable_live_pgo = -1,
    .name = "skewed_branch",
    .pgo_profile = &prof,
  };
  te = air_tier_compile(tgt, &f, NULL, 0, &seeded_cfg, &host, NULL);
  assert(te != NULL);
  TEST_CAST_FN(fn, air_tier_entry_code(te));
  assert(fn(2) == 13);
  assert(fn(0) == 11);
  assert(air_tier_entry_level(te) == 2);
  assert(st.promote_stats[0].pgo_source == AIR_TIER_PGO_PROFILE);
  assert(air_tier_entry_pgo_counters(te, NULL) == NULL);
  hints = air_tier_entry_pgo_hints(te);
  assert(hints != NULL && hints->branch_prob[0] > 62000u);

  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);
  air_pgo_profile_free(&prof);
  free(f.vars);
}

static void *branch_hammer_worker(void *arg) {
  ThreadHammerArg *ha = (ThreadHammerArg *)arg;
  typedef int64_t (*SkewFn)(int64_t);
  SkewFn fn;
  TEST_CAST_FN(fn, air_tier_entry_stub(ha->te));
  for (int i = 0; i < ha->iters; i++) {
    int64_t x = ((i % 20) == 0) ? 0 : (int64_t)(ha->tid + i + 1);
    int64_t exp = (x != 0) ? (x * 3 + 7) : (x * 5 + 11);
    assert(fn(x) == exp);
  }
  return NULL;
}

static void test_live_multithread_pgo_concurrent_tsan(void) {
  AirTarget tgt = host_air_target();
  AirPgoProfile shared_prof;
  air_pgo_profile_init(&shared_prof);

  enum { NFNS = 4, NTHREADS = 8, ITERS = 1000 };
  AirValue v[NFNS][64];
  AirBlock blk[NFNS][4];
  uint8_t pf64[NFNS][1];
  AirFunction f[NFNS];
  TestHostState st[NFNS];
  AirTierEntry *tes[NFNS];
  char names[NFNS][32];

  for (int k = 0; k < NFNS; k++) {
    build_skewed_branch_fn(&f[k], v[k], blk[k], pf64[k]);
    memset(&st[k], 0, sizeof st[k]);
    st[k].target = tgt;
    st[k].live_exec = 1;
    snprintf(names[k], sizeof names[k], "mt_pgo_%d", k);
    AirTierHost host = {
      .ctx = &st[k],
      .alloc_code = test_alloc_code,
      .free_code = test_free_code,
      .flush_code = test_flush_code,
      .on_promote = test_on_promote,
    };
    AirTierConfig cfg = {
      .t0_threshold = 4,
      .t1_threshold = 64,
      .name = names[k],
      .pgo_profile = &shared_prof,
    };
    tes[k] = air_tier_compile(tgt, &f[k], NULL, 0, &cfg, &host, NULL);
    assert(tes[k] != NULL);
  }

  pthread_t tids[NTHREADS];
  ThreadHammerArg args[NTHREADS];
  for (int t = 0; t < NTHREADS; t++) {
    args[t] = (ThreadHammerArg){.te = tes[t % NFNS], .tid = t, .iters = ITERS};
    assert(pthread_create(&tids[t], NULL, branch_hammer_worker, &args[t]) == 0);
  }
  for (int t = 0; t < NTHREADS; t++)
    assert(pthread_join(tids[t], NULL) == 0);

  for (int k = 0; k < NFNS; k++) {
    assert(air_tier_entry_level(tes[k]) == 2);
    assert(st[k].promote_stats[1].pgo_source == AIR_TIER_PGO_LIVE);
    const AirPgoHints *h = air_tier_entry_pgo_hints(tes[k]);
    assert(h != NULL && h->block_counts[0] > 0);
    assert(air_pgo_profile_find(&shared_prof, names[k], 4, NULL));
    air_tier_entry_free(tes[k]);
    assert(st[k].alloc_count == st[k].free_count);
    free(f[k].vars);
  }
  air_pgo_profile_free(&shared_prof);
}

static unsigned test_inline_block_split_hook(void *ctx, AirFunction *f) {
  TestHostState *st = (TestHostState *)ctx;
  __atomic_fetch_add(&st->inline_count, 1, __ATOMIC_RELAXED);
  /* Simulate an inliner that expands a 1-block call site into a 2-block CFG
   * during Tier-2 PGO promotion (when f->block_counts is already attached). */
  if (!f->block_counts || f->nb != 1 || f->ncalls != 1)
    return 0;

  AirValue *nv = (AirValue *)malloc(8 * sizeof *nv);
  AirBlock *nb = (AirBlock *)malloc(2 * sizeof *nb);
  AirVar *nvars = (AirVar *)malloc(1 * sizeof *nvars);
  assert(nv && nb && nvars);

  /* b0: var0 = arg0 * 100 + 1; AIR_NEXT -> b1: return var0 */
  nv[0] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  nv[1] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 100};
  nv[2] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = 0, .b = 1};
  nv[3] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1};
  nv[4] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 2, .b = 3};
  nv[5] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = 4, .imm = 0};
  nv[6] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};

  nb[0] = (AirBlock){.start = 0, .end = 6, .exit = AIR_NEXT};
  nb[1] = (AirBlock){.start = 6, .end = 7, .exit = AIR_RET, .result = 6};
  nvars[0] = (AirVar){.type = AIR_I64, .uses = 2};

  if (f->vcap > 0) free(f->v);
  if (f->bcap > 0) free(f->block);
  if (f->varcap > 0) free(f->vars);
  f->v = nv; f->nv = 7; f->vcap = 8;
  f->block = nb; f->nb = 2; f->bcap = 2;
  f->vars = nvars; f->nvars = 1; f->varcap = 1;
  f->ncalls = 0;
  f->ncall_args = 0;
  assert(air_valid(f));
  return 1;
}

static void test_live_pgo_inline_block_split(void) {
  AirTarget tgt = host_air_target();
  typedef int64_t (*Helper2Fn)(int64_t, int64_t);
  Helper2Fn helper_ptr = external_callee_helper;
  uint64_t helper_addr = 0;
  memcpy(&helper_addr, &helper_ptr, sizeof helper_addr);

  AirValue v[4] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1},
    {.op = AIR_IMM, .type = AIR_U64, .imm = helper_addr},
    {.op = AIR_CALL, .type = AIR_I64, .a = 2, .aux = 0},
  };
  AirCall calls[1] = {{.arg_start = 0, .nargs = 2}};
  AirCallArg cargs[2] = {{.val = 0}, {.val = 1}};
  AirBlock blk[1] = {{.start = 0, .end = 4, .exit = AIR_RET, .result = 3}};
  uint8_t pf64[1] = {0};
  AirFunction f = {
    .v = v, .nv = 4, .vcap = 0,
    .block = blk, .nb = 1, .bcap = 0,
    .calls = calls, .ncalls = 1, .callcap = 0,
    .call_args = cargs, .ncall_args = 2, .call_argcap = 0,
    .param_f64 = pf64, .argc = 1, .param_cap = 0,
  };


  TestHostState st = {.target = tgt, .live_exec = 1};
  AirTierHost host = {
    .ctx = &st,
    .alloc_code = test_alloc_code,
    .free_code = test_free_code,
    .flush_code = test_flush_code,
    .inline_fn = test_inline_block_split_hook,
    .on_promote = test_on_promote,
  };
  AirTierConfig cfg = {.t0_threshold = 2, .t1_threshold = 3, .name = "inline_split"};
  AirTierEntry *te = air_tier_compile(tgt, &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);

  typedef int64_t (*Fn1)(int64_t);
  Fn1 fn;
  TEST_CAST_FN(fn, air_tier_entry_code(te));
  for (int i = 1; i <= 8; i++)
    assert(fn(i) == (int64_t)i * 100 + 1);

  assert(air_tier_entry_level(te) == 2);
  assert(st.promote_count == 2);
  /* Tier 2 dropped stale 1-block live_hints after inline_fn grew f->nb to 2. */
  assert(st.promote_stats[1].pgo_source == AIR_TIER_PGO_STATIC);
  assert(air_tier_entry_pgo_hints(te) == NULL);
  assert(st.inline_count == 2);

  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);
}

static void *hammer_worker(void *arg) {
  ThreadHammerArg *ha = (ThreadHammerArg *)arg;
  typedef int64_t (*Fn12I)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                           double, double, double, double, double, double);
  Fn12I fn;
  TEST_CAST_FN(fn, air_tier_entry_stub(ha->te));
  for (int i = 0; i < ha->iters; i++) {
    int64_t base = (int64_t)ha->tid * 100 + i;
    int64_t g0 = base, g1 = base + 1, g2 = base - 2,
            g3 = base + 3, g4 = base - 4, g5 = base + 5;
    double d0 = (double)(i % 17) + 0.5, d1 = 1.5, d2 = 2.5,
           d3 = 3.5, d4 = 4.5, d5 = 5.5;
    int64_t got = fn(g0, g1, g2, g3, g4, g5, d0, d1, d2, d3, d4, d5);
    int64_t exp = expected_12arg_i64(g0, g1, g2, g3, g4, g5, d0, d1, d2, d3, d4, d5);
    assert(got == exp);
  }
  return NULL;
}

static void test_live_multithread_concurrent_hammer(void) {
  AirValue v[128];
  AirBlock blk[1];
  uint8_t pf64[12];
  AirFunction f;
  build_12arg_fn(&f, v, blk, pf64, 0);

  TestHostState st = {.target = host_air_target(), .live_exec = 1};
  AirTierHost host = {
    .ctx = &st,
    .alloc_code = test_alloc_code,
    .free_code = test_free_code,
    .flush_code = test_flush_code,
    .on_promote = test_on_promote,
  };
  AirTierConfig cfg = {.t0_threshold = 4, .t1_threshold = 16, .name = "mt_hammer"};
  AirTierEntry *te = air_tier_compile(host_air_target(), &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);

  enum { NTHREADS = 8, ITERS = 2000 };
  pthread_t tids[NTHREADS];
  ThreadHammerArg args[NTHREADS];
  for (int t = 0; t < NTHREADS; t++) {
    args[t] = (ThreadHammerArg){.te = te, .tid = t, .iters = ITERS};
    assert(pthread_create(&tids[t], NULL, hammer_worker, &args[t]) == 0);
  }
  for (int t = 0; t < NTHREADS; t++)
    assert(pthread_join(tids[t], NULL) == 0);

  assert(air_tier_entry_level(te) == 2);
  assert(st.promote_count == 2);
  assert(st.promote_from[0] == 0 && st.promote_to[0] == 1);
  assert(st.promote_from[1] == 1 && st.promote_to[1] == 2);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);
}

#endif /* Linux native live exec */

static int test_cross_inspect_relocs(void *ctx, uint8_t *base_rw, const void *exec,
                                     size_t code_off, size_t veneer_off, size_t data_off,
                                     const AirReloc *relocs, size_t nrelocs,
                                     AirTierDataBlob *blobs, size_t nblobs,
                                     size_t *extra_veneer_bytes, int *need_retry_out) {
  TestHostState *st = (TestHostState *)ctx;
  st->reloc_attempts++;
  assert((veneer_off & 15u) == 0);
  assert((data_off & 31u) == 0);
  assert((((uintptr_t)exec + data_off) & 31u) == 0);
  assert(nblobs >= 1 && nrelocs >= 1);
  assert(blobs[0].off == 0 && blobs[0].len == 8);
  assert((((uintptr_t)exec + data_off + blobs[0].off) & 31u) == 0);

  if (st->force_veneer_retry && (data_off - veneer_off) < 32) {
    *extra_veneer_bytes = 32;
    *need_retry_out = 1;
    return 0;
  }

  AirRelocKind exp_kind =
    (st->target == AIR_TARGET_X64_SYSV || st->target == AIR_TARGET_X64_WIN64)
      ? AIR_RELOC_X64_DATA
    : (st->target == AIR_TARGET_AARCH64) ? AIR_RELOC_AARCH64_REL
    : (st->target == AIR_TARGET_RV64)    ? AIR_RELOC_RV64_REL
                                         : AIR_RELOC_S390X_REL;
  int saw_data_reloc = 0;
  for (size_t i = 0; i < nrelocs; i++) {
    if (relocs[i].kind == exp_kind && relocs[i].id == 0) {
      saw_data_reloc = 1;
      assert(code_off + relocs[i].site < veneer_off);
    }
  }
  assert(saw_data_reloc);
  *need_retry_out = 0;
  (void)base_rw;
  return 1;
}

static void test_cross_target_all_five(void) {
  static const AirTarget targets[5] = {
    AIR_TARGET_X64_SYSV,
    AIR_TARGET_X64_WIN64,
    AIR_TARGET_AARCH64,
    AIR_TARGET_RV64,
    AIR_TARGET_S390X,
  };
  static const uint64_t magic = 0xdeadbeefcafebabeULL;

  for (size_t ti = 0; ti < 5; ti++) {
    AirTarget tgt = targets[ti];
    /* Loop + AIR_DATA_ADDR (align=32) + AirVar function compiled across T0 -> T1 -> T2 */
    AirTierDataBlob blobs[1] = {
      {.kind = 1, .len = sizeof magic, .align = 32, .bytes = (const uint8_t *)&magic},
    };
    AirValue v[32];
    unsigned nv = 0;
    unsigned b0_s = nv;
    v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0};
    v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = 0, .imm = 0};
    unsigned a0 = nv;
    v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
    v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a0, .imm = 1};
    unsigned b0_e = nv;

    unsigned b1_s = nv;
    unsigned vi = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
    unsigned vn = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
    unsigned cmp = nv; v[nv++] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = vi, .b = vn, .aux = AIR_CC_SGE};
    unsigned b1_e = nv;

    unsigned b2_s = nv;
    unsigned bi = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
    unsigned da = nv; v[nv++] = (AirValue){.op = AIR_DATA_ADDR, .type = AIR_I64, .aux = 0};
    unsigned lv = nv; v[nv++] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = da, .aux = 8};
    unsigned one = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1};
    unsigned add1 = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = bi, .b = one};
    unsigned add2 = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = add1, .b = lv};
    v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = add2, .imm = 0};
    unsigned b2_e = nv;

    unsigned b3_s = nv;
    unsigned retv = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
    unsigned b3_e = nv;

    AirBlock blk[4] = {
      {.start = b0_s, .end = b0_e, .exit = AIR_JMP, .target = 1},
      {.start = b1_s, .end = b1_e, .exit = AIR_JNZ, .result = cmp, .target = 3},
      {.start = b2_s, .end = b2_e, .exit = AIR_JMP, .target = 1},
      {.start = b3_s, .end = b3_e, .exit = AIR_RET, .result = retv},
    };
    AirVar vars[2] = {{.type = AIR_I64, .uses = 4}, {.type = AIR_I64, .uses = 2}};
    uint8_t pf64[1] = {0};
    AirFunction f = {
      .v = v, .nv = nv, .vcap = 32,
      .block = blk, .nb = 4, .bcap = 4,
      .vars = vars, .nvars = 2, .varcap = 2,
      .param_f64 = pf64, .argc = 1, .param_cap = 1,
    };

    TestHostState st = {.target = tgt, .live_exec = 0, .force_veneer_retry = 1};
    AirTierHost host = {
      .ctx = &st,
      .alloc_code = test_alloc_code,
      .free_code = test_free_code,
      .flush_code = test_flush_code,
      .patch_relocs = test_cross_inspect_relocs,
      .on_promote = test_on_promote,
    };
    AirTierConfig cfg = {.t0_threshold = 4, .t1_threshold = 8, .name = "cross"};
    AirCompileError err = {0};
    AirTierEntry *te = air_tier_compile(tgt, &f, blobs, 1, &cfg, &host, &err);
    assert(te != NULL);
    assert(st.last_alloc_align >= 32u);
    assert(air_tier_entry_level(te) == 0);
    assert(air_tier_entry_stub(te) != NULL);
    assert(air_tier_entry_target(te) != air_tier_entry_stub(te));
    assert(st.flush_count == 1);
    assert(st.reloc_attempts == 2);

    void *t0_tgt = air_tier_entry_target(te);
    assert(air_tier_promote(te, 1) == 1);
    assert(air_tier_entry_level(te) == 1);
    assert(st.promote_count == 1);
    assert(st.promote_from[0] == 0 && st.promote_to[0] == 1);
    assert(st.promote_stats[0].code_bytes > 0);
    assert((st.promote_stats[0].total_bytes & 15u) == 0);
    assert(air_tier_entry_target(te) != t0_tgt);
    assert(st.reloc_attempts == 4);

    void *t1_tgt = air_tier_entry_target(te);
    assert(air_tier_promote(te, 2) == 1);
    assert(air_tier_entry_level(te) == 2);
    assert(st.promote_count == 2);
    assert(st.promote_from[1] == 1 && st.promote_to[1] == 2);
    assert(st.promote_stats[1].code_bytes > 0);
    assert((st.promote_stats[1].total_bytes & 15u) == 0);
    assert(air_tier_entry_target(te) != t1_tgt);
    assert(st.flush_count == 3);
    assert(st.reloc_attempts == 6);

    air_tier_entry_free(te);
    assert(st.alloc_count == 6 && st.free_count == 6);
  }
}

static void test_failed_promotion_active_tier(void) {
  AirValue v[3] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 41},
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1},
  };
  AirBlock blk[1] = {{.start = 0, .end = 3, .exit = AIR_RET, .result = 2}};
  uint8_t pf64[1] = {0};
  AirFunction f = {
    .v = v, .nv = 3, .vcap = 3,
    .block = blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 1, .param_cap = 1,
  };

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__) || defined(__riscv) || defined(__s390x__))
  AirTarget tgt = host_air_target();
  int live = 1;
#else
  AirTarget tgt = AIR_TARGET_X64_SYSV;
  int live = 0;
#endif

  /* 1. T0 -> T1 alloc_code fails: active tier remains 0, air_tier_promote returns 0 */
  TestHostState st = {.target = tgt, .live_exec = live, .fail_alloc_after = 1};
  AirTierHost host = {
    .ctx = &st,
    .alloc_code = test_alloc_code,
    .free_code = test_free_code,
    .flush_code = test_flush_code,
    .on_promote = test_on_promote,
  };
  AirTierConfig cfg = {.t0_threshold = 2, .t1_threshold = 2, .name = "fail_t1"};
  AirTierEntry *te = air_tier_compile(tgt, &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);
  assert(air_tier_entry_level(te) == 0);
  assert(air_tier_promote(te, 1) == 0);
  assert(air_tier_entry_level(te) == 0);
  assert(air_tier_promote(te, 2) == 0);
  assert(air_tier_entry_level(te) == 0);
  assert(st.promote_count == 0);
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__) || defined(__riscv) || defined(__s390x__))
  typedef int64_t (*Fn1)(int64_t);
  Fn1 fn;
  TEST_CAST_FN(fn, air_tier_entry_code(te));
  assert(fn(1) == 42);
#endif
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  /* 2. T0 -> T1 succeeds, T1 -> T2 fails: active tier remains 1, air_tier_promote(te, 2) returns 0 */
  memset(&st, 0, sizeof st);
  st.target = tgt;
  st.live_exec = live;
  st.fail_alloc_after = 2;
  cfg.name = "fail_t2";
  te = air_tier_compile(tgt, &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);
  assert(air_tier_promote(te, 1) == 1);
  assert(air_tier_entry_level(te) == 1);
  assert(air_tier_promote(te, 2) == 0);
  assert(air_tier_entry_level(te) == 1);
  assert(st.promote_count == 1);
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__) || defined(__riscv) || defined(__s390x__))
  TEST_CAST_FN(fn, air_tier_entry_code(te));
  assert(fn(2) == 43);
#endif
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);
}

struct AirSlpCertificate { unsigned magic; };

static unsigned slp_calls;

static unsigned test_slp_hook(void *ctx, AirFunction *f, const AirSlpCaps *caps,
                              const AirSlpCertificate *cert) {
  (void)ctx;
  assert(f && f->nb);
  assert(cert && cert->magic == 0x5eedu);
  assert(caps && caps->max_growth_values && !caps->max_growth_blocks);
  slp_calls++;
  return 1;
}

static unsigned test_jump_thread_hook(void *ctx, AirFunction *f) {
  (void)ctx;
  assert(f && f->nb);
  return 2;
}

static unsigned test_remat_hook(void *ctx, AirFunction *f) {
  (void)ctx;
  assert(f && f->nb);
  return 3;
}

static void test_unroll_and_slp_policy(void) {
  /* sum = arg0; for (i = 0; i >= 5; i++) sum += i; return sum; */
  AirValue v[32];
  unsigned n = 0;
  unsigned a = n; v[n++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a, .imm = 1};
  unsigned z = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 0};
  unsigned b0e = n;
  unsigned iv = n; v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned lim = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 5};
  unsigned cmp = n; v[n++] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = iv,
                                       .b = lim, .aux = AIR_CC_SGE};
  unsigned b1e = n;
  unsigned s = n; v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
  unsigned i2 = n; v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned add = n; v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = s, .b = i2};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = add, .imm = 1};
  unsigned b2e = n;
  unsigned j = n; v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned one = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1};
  unsigned inc = n; v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = j, .b = one};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = inc, .imm = 0};
  unsigned b3e = n;
  unsigned r = n; v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
  unsigned b4e = n;

  AirBlock blk[5] = {
    {.start = 0, .end = b0e, .exit = AIR_JMP, .target = 1},
    {.start = b0e, .end = b1e, .exit = AIR_JNZ, .result = cmp, .target = 4},
    {.start = b1e, .end = b2e, .exit = AIR_JMP, .target = 3},
    {.start = b2e, .end = b3e, .exit = AIR_JMP, .target = 1},
    {.start = b3e, .end = b4e, .exit = AIR_RET, .result = r},
  };
  AirVar vars[2] = {{.type = AIR_I64, .uses = 6}, {.type = AIR_I64, .uses = 4}};
  uint8_t pf64[1] = {0};
  AirFunction f = {.v = v, .nv = n, .vcap = sizeof v / sizeof v[0], .block = blk, .nb = 5,
                   .bcap = 5, .vars = vars, .nvars = 2, .varcap = 2,
                   .param_f64 = pf64, .argc = 1, .param_cap = 1};
  assert(air_valid(&f));

  TestHostState st = {.target = host_air_target(), .live_exec = 1};
  AirTierHost host = {.ctx = &st, .alloc_code = test_alloc_code,
                      .free_code = test_free_code, .flush_code = test_flush_code,
                      .on_promote = test_on_promote};
  AirTierConfig cfg = {.t0_threshold = 1, .t1_threshold = 1, .name = "unroll_slp"};
  AirTierEntry *te = air_tier_compile(host_air_target(), &f, NULL, 0, &cfg,
                                     &host, NULL);
  assert(te != NULL);
  assert(air_tier_promote(te, 1));
  assert(st.promote_stats[0].unrolled_loops == 1);
  assert(st.promote_stats[0].unroll_added_values > 0);
  typedef int64_t (*LoopFn)(int64_t);
  LoopFn fn;
  TEST_CAST_FN(fn, air_tier_entry_code(te));
  assert(fn(7) == 17);
  assert(air_tier_promote(te, 2));
  assert(st.promote_stats[1].unrolled_loops == 1);
  TEST_CAST_FN(fn, air_tier_entry_code(te));
  assert(fn(9) == 19);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  /* SLP runs at Tier 1+ only with both the host hook and a certificate. */
  assert(slp_calls == 0);
  memset(&st, 0, sizeof st);
  st.target = host_air_target();
  st.live_exec = 1;
  host.slp_fn = test_slp_hook;
  struct AirSlpCertificate cert = {.magic = 0x5eedu};
  cfg.slp_certificate = &cert;
  te = air_tier_compile(host_air_target(), &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);
  assert(air_tier_promote(te, 1));
  assert(slp_calls == 1);
  assert(st.promote_stats[0].slp_widenings == 1);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  cfg.slp_certificate = NULL;
  memset(&st, 0, sizeof st);
  st.target = host_air_target();
  st.live_exec = 1;
  te = air_tier_compile(host_air_target(), &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);
  assert(air_tier_promote(te, 1));
  assert(slp_calls == 1); /* No certificate: strict no-op. */
  assert(st.promote_stats[0].slp_widenings == 0);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  /* Tier 3 is disabled by default: promotion to 3 is refused. */
  cfg.enable_t3 = 0;
  memset(&st, 0, sizeof st);
  st.target = host_air_target();
  st.live_exec = 1;
  te = air_tier_compile(host_air_target(), &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);
  assert(air_tier_promote(te, 2));
  assert(!air_tier_promote(te, 3));
  assert(air_tier_entry_level(te) == 2);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  /* Explicit Tier 3: T2 -> T3 runs the aggressive bucket and hooks. */
  host.jump_thread_fn = test_jump_thread_hook;
  host.remat_fn = test_remat_hook;
  cfg.enable_t3 = 1;
  cfg.t2_threshold = 1;
  memset(&st, 0, sizeof st);
  st.target = host_air_target();
  st.live_exec = 1;
  te = air_tier_compile(host_air_target(), &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);
  assert(air_tier_promote(te, 1));
  assert(air_tier_promote(te, 2));
  assert(air_tier_promote(te, 3));
  assert(air_tier_entry_level(te) == 3);
  assert(air_tier_entry_state(te) == AIR_TIER_STATE_T3);
  assert(st.promote_count == 3);
  assert(st.promote_from[0] == 0 && st.promote_to[0] == 1);
  assert(st.promote_from[1] == 1 && st.promote_to[1] == 2);
  assert(st.promote_from[2] == 2 && st.promote_to[2] == 3);
  assert(st.promote_stats[2].unrolled_loops >= 1);
  assert(st.promote_stats[2].jump_threads == 2);
  assert(st.promote_stats[2].remats == 3);
  TEST_CAST_FN(fn, air_tier_entry_code(te));
  assert(fn(11) == 21);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  /* TP-2 telemetry: record every transition, dump CSV, and prove the
   * generated Tier-3 body is byte-identical with telemetry on or off. */
  AirTierTelemetry tel;
  air_tier_telemetry_init(&tel);
  cfg.telemetry = &tel;
  cfg.t2_threshold = 7;
  cfg.enable_t3 = 1;
  memset(&st, 0, sizeof st);
  st.target = host_air_target();
  st.live_exec = 1;
  te = air_tier_compile(host_air_target(), &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);
  assert(air_tier_promote(te, 3));
  assert(tel.promotions == 3);
  for (unsigned k = 1; k < 4; k++) {
    assert(tel.tier[k].published == 1);
    assert(tel.tier[k].reason == AIR_TIER_REASON_EXPLICIT);
    assert(tel.tier[k].compile_ns > 0);
  }
  assert(tel.tier[1].threshold == cfg.t0_threshold);
  assert(tel.tier[2].threshold == cfg.t1_threshold);
  assert(tel.tier[3].threshold == cfg.t2_threshold);
  assert(tel.t3_enabled == 1 && tel.t3_threshold == cfg.t2_threshold);
  assert(tel.t3_counter_left == (int32_t)cfg.t2_threshold);
  char csv[2048];
  size_t csv_len = air_tier_telemetry_csv(&tel, "unroll_slp", csv, sizeof csv);
  assert(csv_len > 0 && csv_len < sizeof csv);
  assert(strstr(csv, "name,tier,compile_ns,entry_count"));
  assert(strstr(csv, "unroll_slp,3,"));
  fputs(csv, stdout);
  unsigned t3_bytes = st.promote_stats[2].code_bytes;
  void *t3_code = air_tier_entry_target(te);
  assert(t3_bytes > 0 && t3_code != NULL);
  uint8_t *t3_copy = (uint8_t *)malloc(t3_bytes);
  assert(t3_copy != NULL);
  memcpy(t3_copy, t3_code, t3_bytes);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  cfg.telemetry = NULL;
  memset(&st, 0, sizeof st);
  st.target = host_air_target();
  st.live_exec = 1;
  AirTierEntry *plain = air_tier_compile(host_air_target(), &f, NULL, 0, &cfg,
                                        &host, NULL);
  assert(plain != NULL);
  assert(air_tier_promote(plain, 3));
  assert(st.promote_stats[2].code_bytes == t3_bytes);
  assert(!memcmp(t3_copy, air_tier_entry_target(plain), t3_bytes));
  free(t3_copy);
  air_tier_entry_free(plain);
  assert(st.alloc_count == st.free_count);

  /* Countdown-driven bench: three calls walk T0 -> T1 -> T2 -> T3. */
  AirTierTelemetry tel2;
  air_tier_telemetry_init(&tel2);
  cfg.telemetry = &tel2;
  cfg.t0_threshold = cfg.t1_threshold = 1;
  cfg.t2_threshold = 2;
  memset(&st, 0, sizeof st);
  st.target = host_air_target();
  st.live_exec = 1;
  te = air_tier_compile(host_air_target(), &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);
  TEST_CAST_FN(fn, air_tier_entry_code(te));
  assert(fn(3) == 13 && air_tier_entry_level(te) == 1);
  assert(fn(3) == 13 && air_tier_entry_level(te) == 2);
  assert(fn(3) == 13 && air_tier_entry_level(te) == 3);
  assert(tel2.promotions == 3);
  assert(tel2.tier[1].reason == AIR_TIER_REASON_COUNTDOWN);
  assert(tel2.tier[2].reason == AIR_TIER_REASON_COUNTDOWN);
  assert(tel2.tier[3].reason == AIR_TIER_REASON_COUNTDOWN);
  assert(tel2.t3_counter_left == 0);
  csv_len = air_tier_telemetry_csv(&tel2, "countdown", csv, sizeof csv);
  assert(csv_len > 0 && csv_len < sizeof csv);
  fputs(csv, stdout);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);
}

/* Four independent counted fill loops over four pointer arguments:
 *   for (i = 0; i < n; i++) dstL[i] = k;   (L = 0..3, 32-bit elements)
 * Tier 1 may vectorize one loop (max_loops 1, unroll 2, 48 values); Tier 2 gets
 * the aggressive policy (4 loops, unroll 4, 1024 values, 4096 total). */
static void build_four_fill_loops(AirFunction *f, AirValue *v, AirBlock *b,
                                 AirVar *slots, uint8_t *pf64) {
  unsigned nv = 0, nb = 0, bstart = 0;
#define NEWV(opname, ...) (v[nv++] = (AirValue){.op = opname, __VA_ARGS__}, nv - 1)
#define B(exit_kind, result_id, target_id) do { \
    b[nb++] = (AirBlock){bstart, nv, (result_id), (target_id), (exit_kind), 0}; \
    bstart = nv; \
  } while (0)
  for (unsigned L = 0; L < 4; ++L) {
    unsigned pre = nb;
    unsigned zero = NEWV(AIR_IMM, .type = AIR_U64, .imm = 0);
    NEWV(AIR_VSET, .type = AIR_U64, .a = zero, .imm = 0);
    B(AIR_NEXT, 0, pre + 1);
    unsigned head = nb;
    unsigned iv = NEWV(AIR_VGET, .type = AIR_U64, .imm = 0);
    unsigned n = NEWV(AIR_ARG, .type = AIR_U64, .imm = 4);
    unsigned cmp = NEWV(AIR_ICMP, .type = AIR_BOOL, .a = iv, .b = n, .aux = AIR_CC_ULT);
    B(AIR_JNZ, cmp, head + 2);
    if (L == 3) {
      unsigned r = NEWV(AIR_IMM, .type = AIR_U64, .imm = 0);
      B(AIR_RET, r, 0);
    } else {
      B(AIR_JMP, 0, pre + 4);
    }
    unsigned i2 = NEWV(AIR_VGET, .type = AIR_U64, .imm = 0);
    unsigned two = NEWV(AIR_IMM, .type = AIR_U64, .imm = 2);
    unsigned base = NEWV(AIR_ARG, .type = AIR_U64, .imm = L);
    unsigned k = NEWV(AIR_ARG, .type = AIR_U64, .imm = 5);
    unsigned off = NEWV(AIR_SHL, .type = AIR_U64, .a = i2, .b = two);
    unsigned addr = NEWV(AIR_ADD, .type = AIR_U64, .a = base, .b = off);
    NEWV(AIR_STORE, .type = AIR_U64, .a = addr, .b = k, .aux = 4);
    unsigned one = NEWV(AIR_IMM, .type = AIR_U64, .imm = 1);
    unsigned inc = NEWV(AIR_ADD, .type = AIR_U64, .a = i2, .b = one);
    NEWV(AIR_VSET, .type = AIR_U64, .a = inc, .imm = 0);
    B(AIR_JMP, 0, head);
  }
#undef B
#undef NEWV
  *f = (AirFunction){
    .v = v, .nv = nv, .vcap = 256,
    .block = b, .nb = nb, .bcap = 32,
    .vars = slots, .nvars = 2,
    .param_f64 = pf64, .argc = 6, .param_cap = 6,
  };
}

static void test_t2_vectorize_policy(void) {
  AirTarget tgt = host_air_target();
  AirValue v[256];
  AirBlock b[32];
  AirVar slots[2] = {{.type = AIR_U64}, {.type = AIR_U64}};
  uint8_t pf64[6] = {0};
  AirFunction f = {0};
  build_four_fill_loops(&f, v, b, slots, pf64);

  TestHostState st = {.target = tgt, .live_exec = 1};
  AirTierHost host = {
    .ctx = &st,
    .alloc_code = test_alloc_code,
    .free_code = test_free_code,
    .flush_code = test_flush_code,
    .on_promote = test_on_promote,
  };
  /* Zero vectorize_* fields are the AirTierConfig defaults: enabled, with the
   * per-tier caps chosen by tier.c (Tier 1 capped, Tier 2 aggressive). */
  AirTierConfig cfg = {.t0_threshold = 1000000, .t1_threshold = 1000000,
                       .name = "four_fill_loops"};
  AirTierEntry *te = air_tier_compile(tgt, &f, NULL, 0, &cfg, &host, NULL);
  assert(te != NULL);
  assert(air_tier_promote(te, 1));
  assert(air_tier_entry_level(te) == 1);
  assert(air_tier_promote(te, 2));
  assert(air_tier_entry_level(te) == 2);
  assert(st.promote_count == 2);
  assert(st.promote_from[0] == 0 && st.promote_to[0] == 1);
  assert(st.promote_from[1] == 1 && st.promote_to[1] == 2);
  if (tgt == AIR_TARGET_X64_SYSV || tgt == AIR_TARGET_X64_WIN64 ||
      tgt == AIR_TARGET_AARCH64) {
    assert(st.promote_stats[0].vectorized_loops == 1);
    assert(st.promote_stats[1].vectorized_loops == 4);
  }

  typedef uint64_t (*FourFill)(void *, void *, void *, void *, uint64_t, uint64_t);
  FourFill fn;
  TEST_CAST_FN(fn, air_tier_entry_target(te));
  static uint32_t a0[256], a1[256], a2[256], a3[256];
  memset(a0, 0, sizeof a0); memset(a1, 0, sizeof a1);
  memset(a2, 0, sizeof a2); memset(a3, 0, sizeof a3);
  uint64_t n = 256, kval = 0x1234abcd;
  fn(a0, a1, a2, a3, n, kval);
  for (unsigned i = 0; i < 256; ++i)
    assert(a0[i] == kval && a1[i] == kval && a2[i] == kval && a3[i] == kval);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  /* The opt-out: vectorize_loops < 0 must disable the pass at both tiers and
   * still produce correct code. Use air_tier_compile_ex so fields appended
   * after AirTierConfig.abi (vectorize_loops) are read. */
  build_four_fill_loops(&f, v, b, slots, pf64);
  memset(&st, 0, sizeof st);
  st.target = tgt; st.live_exec = 1;
  AirTierConfig opt_out_cfg;
  air_tier_config_init(&opt_out_cfg);
  air_tier_config_set_t0_threshold(&opt_out_cfg, 1000000);
  air_tier_config_set_t1_threshold(&opt_out_cfg, 1000000);
  air_tier_config_set_name(&opt_out_cfg, "four_fill_loops");
  air_tier_config_set_vectorize_loops(&opt_out_cfg, -1);
  AirTierHost opt_out_host;
  air_tier_host_init(&opt_out_host);
  air_tier_host_set_ctx(&opt_out_host, &st);
  air_tier_host_set_alloc_code(&opt_out_host, test_alloc_code);
  air_tier_host_set_free_code(&opt_out_host, test_free_code);
  air_tier_host_set_flush_code(&opt_out_host, test_flush_code);
  air_tier_host_set_on_promote(&opt_out_host, test_on_promote);
  te = air_tier_compile_ex(tgt, &f, NULL, 0, &opt_out_cfg, sizeof opt_out_cfg,
                           &opt_out_host, sizeof opt_out_host, NULL);
  assert(te != NULL);
  assert(air_tier_promote(te, 1));
  assert(air_tier_promote(te, 2));
  assert(st.promote_stats[0].vectorized_loops == 0);
  assert(st.promote_stats[1].vectorized_loops == 0);
  TEST_CAST_FN(fn, air_tier_entry_target(te));
  memset(a0, 0, sizeof a0); memset(a1, 0, sizeof a1);
  memset(a2, 0, sizeof a2); memset(a3, 0, sizeof a3);
  fn(a0, a1, a2, a3, n, kval);
  for (unsigned i = 0; i < 256; ++i)
    assert(a0[i] == kval && a1[i] == kval && a2[i] == kval && a3[i] == kval);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  /* Tier-2+ only mode (vectorize_loops == 2): skips VPlan at Tier 1 so Tier 1
   * stays lean and collects live-PGO counters, then runs full VPlan at Tier 2
   * while preserving pgo_source == AIR_TIER_PGO_LIVE across vectorization. */
  build_four_fill_loops(&f, v, b, slots, pf64);
  memset(&st, 0, sizeof st);
  st.target = tgt; st.live_exec = 1;
  AirTierConfig t2_only_cfg;
  air_tier_config_init(&t2_only_cfg);
  air_tier_config_set_t0_threshold(&t2_only_cfg, 1000000);
  air_tier_config_set_t1_threshold(&t2_only_cfg, 1000000);
  air_tier_config_set_name(&t2_only_cfg, "four_fill_loops_t2vec");
  air_tier_config_set_vectorize_loops(&t2_only_cfg, 2);
  te = air_tier_compile_ex(tgt, &f, NULL, 0, &t2_only_cfg, sizeof t2_only_cfg,
                           &opt_out_host, sizeof opt_out_host, NULL);
  assert(te != NULL);
  assert(air_tier_promote(te, 1));
  assert(st.promote_stats[0].vectorized_loops == 0);
  TEST_CAST_FN(fn, air_tier_entry_target(te));
  memset(a0, 0, sizeof a0); memset(a1, 0, sizeof a1);
  memset(a2, 0, sizeof a2); memset(a3, 0, sizeof a3);
  fn(a0, a1, a2, a3, 64, 0x55aa1122u);
  assert(air_tier_promote(te, 2));
  assert(st.promote_stats[1].pgo_source == AIR_TIER_PGO_LIVE);
  if (tgt == AIR_TARGET_X64_SYSV || tgt == AIR_TARGET_X64_WIN64 ||
      tgt == AIR_TARGET_AARCH64) {
    assert(st.promote_stats[1].vectorized_loops == 4);
  }
  TEST_CAST_FN(fn, air_tier_entry_target(te));
  memset(a0, 0, sizeof a0); memset(a1, 0, sizeof a1);
  memset(a2, 0, sizeof a2); memset(a3, 0, sizeof a3);
  fn(a0, a1, a2, a3, n, kval);
  for (unsigned i = 0; i < 256; ++i)
    assert(a0[i] == kval && a1[i] == kval && a2[i] == kval && a3[i] == kval);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);
}

static void test_skip_t0_and_t3_aggressive(void) {
  AirTarget tgt = host_air_target();
  AirValue v[64];
  AirBlock blk[4];
  uint8_t pf64[1];
  AirFunction f;
  build_skewed_branch_fn(&f, v, blk, pf64);

  TestHostState st = {.target = tgt, .live_exec = 1};
  AirTierHost host;
  air_tier_host_init(&host);
  air_tier_host_set_ctx(&host, &st);
  air_tier_host_set_alloc_code(&host, test_alloc_code);
  air_tier_host_set_free_code(&host, test_free_code);
  air_tier_host_set_flush_code(&host, test_flush_code);
  air_tier_host_set_on_promote(&host, test_on_promote);

  AirTierConfig cfg;
  air_tier_config_init(&cfg);
  air_tier_config_set_skip_t0(&cfg, 1);
  air_tier_config_set_enable_t3(&cfg, 1);
  air_tier_config_set_t1_threshold(&cfg, 8);
  air_tier_config_set_t2_threshold(&cfg, 4);
  air_tier_config_set_direct_patch(&cfg, 1);
  air_tier_config_set_name(&cfg, "skip_t0_t3_fn");

  AirTierEntry *te = air_tier_compile_ex(tgt, &f, NULL, 0, &cfg, sizeof cfg,
                                         &host, sizeof host, NULL);
  assert(te != NULL);
  /* Only the lazy entry stub + promotion trampoline is published initially
   * (zero Tier-0 body compiled). The first call promotes 0 -> 1 and invokes
   * host.on_promote(0 -> 1) cleanly. */
  assert(air_tier_entry_level(te) == 0);
  assert(air_tier_entry_state(te) == AIR_TIER_STATE_T0);
  assert(st.alloc_count == 1);
  assert(st.promote_count == 0);

  typedef int64_t (*SkewFn)(int64_t);
  SkewFn fn;
  TEST_CAST_FN(fn, air_tier_entry_stub(te));

  /* First call tries Tier 0 -> lazy trampoline promotes 0 -> 1 and runs T1! */
  assert(fn(1) == 10);
  assert(air_tier_entry_level(te) == 1);
  assert(air_tier_entry_state(te) == AIR_TIER_STATE_T1);
  assert(st.promote_count == 1);
  assert(st.promote_from[0] == 0 && st.promote_to[0] == 1);
  unsigned pgo_nb = 0;
  assert(air_tier_entry_pgo_counters(te, &pgo_nb) != NULL && pgo_nb == 4);

  /* Remaining 8 calls in Tier 1 -> promotes 1 -> 2 with live PGO. */
  for (int i = 2; i <= 9; i++)
    assert(fn((int64_t)i) == (int64_t)i * 3 + 7);
  assert(air_tier_entry_level(te) == 2);
  assert(st.promote_count == 2);
  assert(st.promote_from[1] == 1 && st.promote_to[1] == 2);
  assert(st.promote_stats[1].pgo_source == AIR_TIER_PGO_LIVE);

  /* 4 calls in Tier 2 -> promotes 2 -> 3 (aggressive tier). */
  for (int i = 1; i <= 4; i++)
    assert(fn((int64_t)i) == (int64_t)i * 3 + 7);
  assert(air_tier_entry_level(te) == 3);
  assert(st.promote_count == 3);
  assert(st.promote_from[2] == 2 && st.promote_to[2] == 3);
  assert(fn(0) == 11);
  assert(fn(9) == 34);

  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  /* Multithreaded concurrent first-call test on skip_t0=1: 8 threads race on
   * the initial lazy 0 -> 1 promotion simultaneously; all must get exact results. */
  memset(&st, 0, sizeof st);
  st.target = tgt;
  st.live_exec = 1;
  AirTierConfig mt_cfg = cfg;
  air_tier_config_set_t1_threshold(&mt_cfg, 32);
  air_tier_config_set_t2_threshold(&mt_cfg, 32);
  air_tier_config_set_name(&mt_cfg, "skip_t0_mt_fn");
  te = air_tier_compile_ex(tgt, &f, NULL, 0, &mt_cfg, sizeof mt_cfg,
                           &host, sizeof host, NULL);
  assert(te != NULL && air_tier_entry_level(te) == 0);
  pthread_t tids[8];
  ThreadHammerArg args[8];
  for (int t = 0; t < 8; t++) {
    args[t] = (ThreadHammerArg){.te = te, .tid = t, .iters = 200};
    assert(pthread_create(&tids[t], NULL, branch_hammer_worker, &args[t]) == 0);
  }
  for (int t = 0; t < 8; t++) assert(pthread_join(tids[t], NULL) == 0);
  assert(air_tier_entry_level(te) == 3);
  assert(st.promote_count == 3 && st.promote_from[0] == 0 && st.promote_to[0] == 1);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  /* Reject out-of-range skip_t0 flag. */
  AirTierConfig bad = cfg;
  bad.skip_t0 = 2;
  assert(air_tier_compile_ex(tgt, &f, NULL, 0, &bad, sizeof bad,
                             &host, sizeof host, NULL) == NULL);
  free(f.vars);
}

int main(void) {
  test_tier_supported_targets();
  test_function_clone_and_free();
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__) || defined(__riscv) || defined(__s390x__))
  test_live_exact_arg_preservation();
  test_live_loop_and_pgo();
  test_unroll_and_slp_policy();
  test_live_blobs_and_veneer_retry();
  test_live_hooks_direct_patch_and_skip_t1();
  test_live_multithread_concurrent_hammer();
  test_live_t1_to_t2_measured_pgo();
  test_live_multithread_pgo_concurrent_tsan();
  test_live_pgo_inline_block_split();
  test_skip_t0_and_t3_aggressive();
#endif
  test_cross_target_all_five();
  test_failed_promotion_active_tier();
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__) || defined(__riscv) || defined(__s390x__))
  test_t2_vectorize_policy();
#endif
  printf("test_air_tier: all checks passed.\n");
  return 0;
}
