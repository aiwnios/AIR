/* Real-code concurrent model checker for AIR's 3-tier JIT (src/tier.c)
 * and thread-safe PGO profile engine (src/pgo.c).
 *
 * Links directly against vendor/air/src/{air,tier,pgo,sched,text,x64_sysv,
 * x64_win64,risc,s390x,wasm,jvm}.c and verifies under ASan+UBSan and TSan:
 *   1. Multi-arch air_tier_compile + concurrent racing air_tier_promote(1/2)
 *      across x86_64 SysV, x86_64 Win64, AArch64, RV64, and s390x.
 *   2. Live native multi-thread execution hammering T0 -> T1 -> T2 promotion
 *      (including live Tier-1 basic-block PGO instrumentation & shared
 *      AirPgoProfile updates) + exact output verification + air_tier_entry_free.
 *   3. Concurrent AirPgoProfile add_ex + load + merge_save across 6 threads.
 *   4. Teardown & partial-OOM failure invariants (alloc_count == free_count).
 */
#ifndef _GNU_SOURCE
#  define _GNU_SOURCE
#endif
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__)
#  include <sys/mman.h>
#endif

#include "air/air.h"
#include "air/block_ir.h"
#include "air/pgo.h"
#include "air/tier.h"

#define MC_CAST_FN(dst, src)                                                   \
  do {                                                                         \
    void *ptr_ = (src);                                                        \
    assert(sizeof(dst) == sizeof ptr_);                                        \
    memcpy(&(dst), &ptr_, sizeof(dst));                                        \
  } while (0)

typedef struct {
  void *ptr;
  size_t size;
  int is_mmap;
} McAllocHandle;

typedef struct {
  unsigned alloc_count;
  unsigned free_count;
  unsigned flush_count;
  unsigned promote_count;
  uint8_t promote_from[8];
  uint8_t promote_to[8];
  int fail_alloc_after;
  int live_exec;
  AirTarget target;
} McHostState;

static size_t round_up_page(size_t sz) {
  long ps = sysconf(_SC_PAGESIZE);
  size_t p = ps > 0 ? (size_t)ps : 4096u;
  return (sz + p - 1u) & ~(p - 1u);
}

static void *mc_alloc_code(void *ctx, size_t size, size_t align,
                           uint8_t **rw_out, void **exec_out) {
  McHostState *st = (McHostState *)ctx;
  unsigned cur = __atomic_load_n(&st->alloc_count, __ATOMIC_RELAXED);
  if (st->fail_alloc_after > 0 && (int)cur >= st->fail_alloc_after)
    return NULL;

  McAllocHandle *h = (McAllocHandle *)calloc(1, sizeof *h);
  assert(h != NULL);

#if defined(__linux__)
  if (st->live_exec) {
    size_t map_sz = round_up_page(size ? size : 16u);
    void *mem = mmap(NULL, map_sz, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(mem != MAP_FAILED);
    h->ptr = mem;
    h->size = map_sz;
    h->is_mmap = 1;
    *rw_out = (uint8_t *)mem;
    *exec_out = mem;
    __atomic_fetch_add(&st->alloc_count, 1u, __ATOMIC_RELAXED);
    return h;
  }
#endif

  size_t req_align = align > 16u ? align : 16u;
  void *buf = NULL;
  assert(posix_memalign(&buf, req_align, size ? size : 16u) == 0);
  memset(buf, 0, size ? size : 16u);
  h->ptr = buf;
  h->size = size;
  h->is_mmap = 0;
  *rw_out = (uint8_t *)buf;
  *exec_out = buf;
  __atomic_fetch_add(&st->alloc_count, 1u, __ATOMIC_RELAXED);
  return h;
}

static void mc_free_code(void *ctx, void *handle) {
  McHostState *st = (McHostState *)ctx;
  McAllocHandle *h = (McAllocHandle *)handle;
  if (!h) return;
#if defined(__linux__)
  if (h->is_mmap) {
    assert(munmap(h->ptr, h->size) == 0);
    free(h);
    __atomic_fetch_add(&st->free_count, 1u, __ATOMIC_RELAXED);
    return;
  }
#endif
  free(h->ptr);
  free(h);
  __atomic_fetch_add(&st->free_count, 1u, __ATOMIC_RELAXED);
}

static void mc_flush_code(void *ctx, uint8_t *rw, void *exec, size_t size) {
  McHostState *st = (McHostState *)ctx;
#if defined(__linux__)
  if (st->live_exec) {
    size_t map_sz = round_up_page(size ? size : 16u);
    assert(mprotect(rw, map_sz, PROT_READ | PROT_EXEC) == 0);
    __builtin___clear_cache((char *)exec, (char *)exec + size);
  }
#else
  (void)rw;
  (void)exec;
  (void)size;
#endif
  __atomic_fetch_add(&st->flush_count, 1u, __ATOMIC_RELAXED);
}

static void mc_on_promote(void *ctx, const char *name, uint8_t from_tier,
                          uint8_t to_tier, void *exec,
                          const AirTierPromoteStats *stats) {
  (void)name;
  (void)exec;
  (void)stats;
  McHostState *st = (McHostState *)ctx;
  unsigned idx = __atomic_fetch_add(&st->promote_count, 1u, __ATOMIC_RELAXED);
  if (idx < 8u) {
    st->promote_from[idx] = from_tier;
    st->promote_to[idx] = to_tier;
  }
}

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__) || defined(__riscv) || defined(__s390x__))
#  define MC_HAVE_LIVE_JIT 1
static AirTarget mc_host_target(void) {
#  if defined(__x86_64__)
  return AIR_TARGET_X64_SYSV;
#  elif defined(__aarch64__)
  return AIR_TARGET_AARCH64;
#  elif defined(__riscv)
  return AIR_TARGET_RV64;
#  elif defined(__s390x__)
  return AIR_TARGET_S390X;
#  endif
}
#else
#  define MC_HAVE_LIVE_JIT 0
#endif

/* Build a skewed 4-block CFG with an AirVar loop:
 *   f(x): acc = 0; if (x != 0) acc = x * 3 + 7; else acc = x * 5 + 11; return acc; */
static void build_branch_var_fn(AirFunction *f, AirValue *v, AirBlock *blk,
                                AirVar *vars, uint8_t *pf64) {
  unsigned nv = 0;
  unsigned b0_s = nv;
  unsigned a0 = nv; v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  unsigned z0 = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a0, .imm = 0};
  unsigned cmp = nv; v[nv++] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = a0, .b = z0, .aux = AIR_CC_NE};
  unsigned b0_e = nv;

  unsigned b1_s = nv;
  unsigned x1 = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned c5 = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 5};
  unsigned m1 = nv; v[nv++] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = x1, .b = c5};
  unsigned c11 = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 11};
  unsigned r1 = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = m1, .b = c11};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = r1, .imm = 1};
  unsigned b1_e = nv;

  unsigned b2_s = nv;
  unsigned x2 = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned c3 = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 3};
  unsigned m2 = nv; v[nv++] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = x2, .b = c3};
  unsigned c7 = nv; v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 7};
  unsigned r2 = nv; v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = m2, .b = c7};
  v[nv++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = r2, .imm = 1};
  unsigned b2_e = nv;

  unsigned b3_s = nv;
  unsigned out = nv; v[nv++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
  unsigned b3_e = nv;

  blk[0] = (AirBlock){.start = b0_s, .end = b0_e, .exit = AIR_JNZ, .result = cmp, .target = 2};
  blk[1] = (AirBlock){.start = b1_s, .end = b1_e, .exit = AIR_JMP, .target = 3};
  blk[2] = (AirBlock){.start = b2_s, .end = b2_e, .exit = AIR_JMP, .target = 3};
  blk[3] = (AirBlock){.start = b3_s, .end = b3_e, .exit = AIR_RET, .result = out};

  vars[0] = (AirVar){.type = AIR_I64, .uses = 3};
  vars[1] = (AirVar){.type = AIR_I64, .uses = 3};
  pf64[0] = 0;

  *f = (AirFunction){
    .v = v, .nv = nv, .vcap = 0,
    .block = blk, .nb = 4, .bcap = 0,
    .vars = vars, .nvars = 2, .varcap = 0,
    .param_f64 = pf64, .argc = 1, .param_cap = 0,
  };
}

typedef struct {
  AirTierEntry *te;
  int tid;
  int iters;
} PromoteRaceArg;

static void *promote_race_worker(void *arg) {
  PromoteRaceArg *pa = (PromoteRaceArg *)arg;
  for (int i = 0; i < pa->iters; i++) {
    int ok1 = air_tier_promote(pa->te, 1);
    assert(ok1 == 0 || ok1 == 1);
    while (!air_tier_promote(pa->te, 2))
      sched_yield();
    assert(air_tier_entry_level(pa->te) == 2);
  }
  return NULL;
}

/* ---- 1. Multi-arch concurrent air_tier_promote race test ---- */
static void test_concurrent_promote_all_targets(void) {
  static const AirTarget targets[5] = {
    AIR_TARGET_X64_SYSV,
    AIR_TARGET_X64_WIN64,
    AIR_TARGET_AARCH64,
    AIR_TARGET_RV64,
    AIR_TARGET_S390X,
  };
  unsigned races = 0;
  for (size_t ti = 0; ti < 5; ti++) {
    AirValue v[32];
    AirBlock blk[4];
    AirVar vars[2];
    uint8_t pf64[1];
    AirFunction f;
    build_branch_var_fn(&f, v, blk, vars, pf64);

    McHostState st = {.target = targets[ti], .live_exec = 0};
    AirTierHost host = {
      .ctx = &st,
      .alloc_code = mc_alloc_code,
      .free_code = mc_free_code,
      .flush_code = mc_flush_code,
      .on_promote = mc_on_promote,
    };
    AirTierConfig cfg = {.t0_threshold = 4, .t1_threshold = 8, .name = "race_fn"};
    AirCompileError err = {0};
    AirTierEntry *te = air_tier_compile(targets[ti], &f, NULL, 0, &cfg, &host, &err);
    assert(te != NULL);

    enum { NTH = 4 };
    pthread_t th[NTH];
    PromoteRaceArg args[NTH];
    for (int t = 0; t < NTH; t++) {
      args[t] = (PromoteRaceArg){.te = te, .tid = t, .iters = 20};
      assert(pthread_create(&th[t], NULL, promote_race_worker, &args[t]) == 0);
    }
    for (int t = 0; t < NTH; t++)
      assert(pthread_join(th[t], NULL) == 0);

    assert(air_tier_entry_level(te) == 2);
    assert(st.promote_count == 2u);
    assert(st.promote_from[0] == 0 && st.promote_to[0] == 1);
    assert(st.promote_from[1] == 1 && st.promote_to[1] == 2);

    air_tier_entry_free(te);
    assert(st.alloc_count == st.free_count);
    races++;
  }
  printf("[AIR-TIER-MC] Multi-arch concurrent promote race (5 targets x 4 threads): PASS (%u targets).\n",
         races);
}

/* ---- 2. Live native multi-thread JIT T0->T1->T2 + PGO counters ---- */
#if MC_HAVE_LIVE_JIT
static void *live_exec_worker(void *arg) {
  PromoteRaceArg *pa = (PromoteRaceArg *)arg;
  typedef int64_t (*Fn1)(int64_t);
  Fn1 fn;
  MC_CAST_FN(fn, air_tier_entry_stub(pa->te));
  for (int i = 0; i < pa->iters; i++) {
    int64_t x = ((pa->tid + i) % 10 == 0) ? 0 : (int64_t)(pa->tid * 7 + i - 50);
    int64_t got = fn(x);
    int64_t exp = (x != 0) ? (x * 3 + 7) : (x * 5 + 11);
    assert(got == exp);
  }
  return NULL;
}

static void test_live_concurrent_tier_and_pgo(void) {
  AirTarget tgt = mc_host_target();
  AirPgoProfile prof;
  air_pgo_profile_init(&prof);

  enum { NFNS = 4, NTH = 8, ITERS = 800 };
  AirValue v[NFNS][32];
  AirBlock blk[NFNS][4];
  AirVar vars[NFNS][2];
  uint8_t pf64[NFNS][1];
  AirFunction f[NFNS];
  McHostState st[NFNS];
  AirTierEntry *tes[NFNS];
  char names[NFNS][32];

  for (int k = 0; k < NFNS; k++) {
    build_branch_var_fn(&f[k], v[k], blk[k], vars[k], pf64[k]);
    memset(&st[k], 0, sizeof st[k]);
    st[k].target = tgt;
    st[k].live_exec = 1;
    snprintf(names[k], sizeof names[k], "live_fn_%d", k);
    AirTierHost host = {
      .ctx = &st[k],
      .alloc_code = mc_alloc_code,
      .free_code = mc_free_code,
      .flush_code = mc_flush_code,
      .on_promote = mc_on_promote,
    };
    AirTierConfig cfg = {
      .t0_threshold = 4,
      .t1_threshold = 32,
      .name = names[k],
      .pgo_profile = &prof,
    };
    tes[k] = air_tier_compile(tgt, &f[k], NULL, 0, &cfg, &host, NULL);
    assert(tes[k] != NULL);
  }

  pthread_t th[NTH];
  PromoteRaceArg args[NTH];
  for (int t = 0; t < NTH; t++) {
    args[t] = (PromoteRaceArg){.te = tes[t % NFNS], .tid = t, .iters = ITERS};
    assert(pthread_create(&th[t], NULL, live_exec_worker, &args[t]) == 0);
  }
  for (int t = 0; t < NTH; t++)
    assert(pthread_join(th[t], NULL) == 0);

  for (int k = 0; k < NFNS; k++) {
    assert(air_tier_entry_level(tes[k]) == 2);
    assert(st[k].promote_count == 2u);
    const AirPgoHints *h = air_tier_entry_pgo_hints(tes[k]);
    assert(h != NULL && h->nb == 4 && h->block_counts[0] > 0);
    uint64_t found_counts[4] = {0};
    assert(air_pgo_profile_find(&prof, names[k], 4, found_counts) == 1 && found_counts[0] > 0);
    air_tier_entry_free(tes[k]);
    assert(st[k].alloc_count == st[k].free_count);
  }
  air_pgo_profile_free(&prof);
  printf("[AIR-TIER-MC] Live multi-thread T0->T1->T2 + PGO hints (%d fns x %d threads x %d calls): PASS.\n",
         NFNS, NTH, ITERS);
}
#endif

/* ---- 3. Concurrent AirPgoProfile add_ex + load + merge_save stress ---- */
typedef struct {
  AirPgoProfile *prof;
  const char *path;
  int tid;
  int role; /* 0=add_ex, 1=merge_save, 2=load */
  int iters;
} PgoWorkerArg;

static void *pgo_stress_worker(void *arg) {
  PgoWorkerArg *wa = (PgoWorkerArg *)arg;
  uint64_t counts[4] = {10, 20, 30, 40};
  uint16_t probs[4] = {32768, 49152, 16384, 32768};
  char name[48];
  for (int i = 0; i < wa->iters; i++) {
    if (wa->role == 0) {
      snprintf(name, sizeof name, "pgo_sym_%d_%d", wa->tid, i % 12);
      uint64_t cfg_hash = 0x9e3779b97f4a7c15ULL ^ (uint64_t)(i % 12);
      counts[0] = (uint64_t)(i + 1);
      assert(air_pgo_profile_add_ex(wa->prof, name, cfg_hash, counts, 4, probs) == 1);
    } else if (wa->role == 1) {
      assert(air_pgo_profile_merge_save(wa->prof, wa->path) == 1);
    } else {
      /* File may be replaced atomically by merge_save; load returns 1 or 0 cleanly. */
      (void)air_pgo_profile_load(wa->prof, wa->path);
    }
  }
  return NULL;
}

static void test_concurrent_pgo_profile_ops(void) {
  char tmpl[] = "/tmp/air-pgo-mc.XXXXXX";
  char *dir = mkdtemp(tmpl);
  assert(dir != NULL);
  char path[256];
  snprintf(path, sizeof path, "%s/profile.aipgo", dir);

  AirPgoProfile prof;
  air_pgo_profile_init(&prof);
  uint64_t seed_counts[4] = {1, 2, 3, 4};
  uint16_t seed_probs[4] = {32768, 32768, 32768, 32768};
  assert(air_pgo_profile_add_ex(&prof, "pgo_seed", 0x1111ULL, seed_counts, 4, seed_probs) == 1);
  assert(air_pgo_profile_merge_save(&prof, path) == 1);

  enum { NTH = 6 };
  pthread_t th[NTH];
  PgoWorkerArg args[NTH] = {
    {.prof = &prof, .path = path, .tid = 0, .role = 0, .iters = 120},
    {.prof = &prof, .path = path, .tid = 1, .role = 0, .iters = 120},
    {.prof = &prof, .path = path, .tid = 2, .role = 0, .iters = 120},
    {.prof = &prof, .path = path, .tid = 3, .role = 1, .iters = 30},
    {.prof = &prof, .path = path, .tid = 4, .role = 1, .iters = 30},
    {.prof = &prof, .path = path, .tid = 5, .role = 2, .iters = 40},
  };
  for (int t = 0; t < NTH; t++)
    assert(pthread_create(&th[t], NULL, pgo_stress_worker, &args[t]) == 0);
  for (int t = 0; t < NTH; t++)
    assert(pthread_join(th[t], NULL) == 0);

  /* Flush final state and verify round-trip load integrity. */
  assert(air_pgo_profile_merge_save(&prof, path) == 1);
  AirPgoProfile loaded;
  air_pgo_profile_init(&loaded);
  assert(air_pgo_profile_load(&loaded, path) == 1);
  assert(loaded.count >= 1u);
  uint64_t got[4] = {0};
  uint16_t bp[4] = {0};
  int has_bp = 0;
  assert(air_pgo_profile_find_ex(&loaded, "pgo_seed", 0x1111ULL, 4, got, bp, &has_bp) == 1);
  assert(got[0] >= 1u && has_bp == 1);

  air_pgo_profile_free(&loaded);
  air_pgo_profile_free(&prof);
  unlink(path);
  rmdir(dir);

  printf("[AIR-PGO-MC] Concurrent add_ex + merge_save + load across %d threads: PASS.\n",
         NTH);
}

/* ---- 4. Failure/OOM teardown verification ---- */
static void test_tier_oom_teardown(void) {
  AirValue v[32];
  AirBlock blk[4];
  AirVar vars[2];
  uint8_t pf64[1];
  AirFunction f;
  build_branch_var_fn(&f, v, blk, vars, pf64);

  McHostState st = {.target = AIR_TARGET_X64_SYSV, .fail_alloc_after = 1};
  AirTierHost host = {
    .ctx = &st,
    .alloc_code = mc_alloc_code,
    .free_code = mc_free_code,
    .flush_code = mc_flush_code,
  };
  AirTierEntry *te = air_tier_compile(AIR_TARGET_X64_SYSV, &f, NULL, 0, NULL, &host, NULL);
  assert(te != NULL);
  assert(air_tier_promote(te, 1) == 0);
  assert(air_tier_entry_level(te) == 0);
  air_tier_entry_free(te);
  assert(st.alloc_count == st.free_count);

  printf("[AIR-TIER-MC] Partial-OOM teardown (alloc_count==free_count): PASS.\n");
}

int main(void) {
  test_concurrent_promote_all_targets();
#if MC_HAVE_LIVE_JIT
  test_live_concurrent_tier_and_pgo();
#endif
  test_concurrent_pgo_profile_ops();
  test_tier_oom_teardown();
  return 0;
}
