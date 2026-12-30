/* Unit and differential tests for bounded known-trip loop unrolling.
 *
 * The fixture is a canonical counted loop:
 *   sum = arg0; for (i = 0; i >= bound; i++) sum += i; return sum;
 * with bound either a literal (known trip count) or arg1 (unknown). */
#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_unroll.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__)
#include <sys/mman.h>
#endif

#define N(x) (sizeof(x) / sizeof((x)[0]))

typedef struct {
  AirValue v[32];
  AirBlock b[8];
  AirVar slots[3];
  uint8_t abi[2];
  AirFunction f;
  unsigned nv, nb;
} LoopFixture;

/* trip == 0 uses arg1 as the bound; otherwise the bound is the literal. */
static void build_loop(LoopFixture *x, int trip) {
  memset(x, 0, sizeof *x);
  AirValue *v = x->v;
  unsigned n = 0;
  /* b0: sum = arg0; i = 0 */
  unsigned s0 = n;
  v[n++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = s0, .imm = 1};
  unsigned z = n;
  v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 0};
  unsigned e0 = n;
  /* b1: i >= bound -> exit */
  unsigned s1 = n;
  unsigned iv = n;
  v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned lim = n;
  if (trip)
    v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = (uint64_t)trip};
  else
    v[n++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1};
  unsigned cmp = n;
  v[n++] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = iv, .b = lim,
                      .aux = AIR_CC_SGE};
  unsigned e1 = n;
  /* b2: sum += i */
  unsigned s2 = n;
  unsigned a = n;
  v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
  unsigned i2 = n;
  v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned add = n;
  v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = a, .b = i2};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = add, .imm = 1};
  unsigned e2 = n;
  /* b3: i++ */
  unsigned s3 = n;
  unsigned j = n;
  v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0};
  unsigned one = n;
  v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1};
  unsigned inc = n;
  v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = j, .b = one};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = inc, .imm = 0};
  unsigned e3 = n;
  /* b4: return sum */
  unsigned s4 = n;
  unsigned r = n;
  v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
  unsigned e4 = n;

  x->b[0] = (AirBlock){.start = s0, .end = e0, .exit = AIR_JMP, .target = 1};
  x->b[1] = (AirBlock){.start = s1, .end = e1, .exit = AIR_JNZ, .result = cmp,
                      .target = 4};
  x->b[2] = (AirBlock){.start = s2, .end = e2, .exit = AIR_JMP, .target = 3};
  x->b[3] = (AirBlock){.start = s3, .end = e3, .exit = AIR_JMP, .target = 1};
  x->b[4] = (AirBlock){.start = s4, .end = e4, .exit = AIR_RET, .result = r};
  x->slots[0] = (AirVar){.type = AIR_I64, .uses = 6};
  x->slots[1] = (AirVar){.type = AIR_I64, .uses = 4};
  x->abi[0] = x->abi[1] = 0;
  x->nv = n;
  x->nb = 5;
  x->f = (AirFunction){.v = x->v, .nv = x->nv, .vcap = N(x->v),
                       .block = x->b, .nb = x->nb, .bcap = N(x->b),
                       .vars = x->slots, .nvars = 2, .varcap = 2,
                       .param_f64 = x->abi, .argc = trip ? 1 : 2,
                       .param_cap = 2};
  assert(air_valid(&x->f));
}

static void compile(const AirFunction *f, AirMachineCode *code) {
  AirFunction copy = *f;
  /* air_compile_copy preserves the input, including borrowed arrays. */
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, &copy, code));
}

#if defined(__linux__) && defined(__x86_64__)
typedef uint64_t (*LoopFn)(uint64_t, uint64_t);

static LoopFn map_code(AirMachineCode code) {
  void *p = mmap(NULL, code.size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, code.bytes, code.size);
  __builtin___clear_cache((char *)p, (char *)p + code.size);
  assert(mprotect(p, code.size, PROT_READ | PROT_EXEC) == 0);
  return (LoopFn)p;
}
#endif

static void known_trip(void) {
  LoopFixture x;
  build_loop(&x, 5);
  AirCirHazardCertificate original_certs[5] = {0};
  x.f.cir_hazard_certs = original_certs;
  x.f.ncir_hazard_certs = 5;
  AirFunction out;
  AirUnrollStats stats;
  assert(air_unroll_loop(&x.f, &out, NULL, &stats));
  assert(stats.loops == 1);
  assert(x.f.cir_hazard_certs == original_certs && x.f.ncir_hazard_certs == 5);
  assert(!out.cir_hazard_certs && !out.ncir_hazard_certs);
  assert(stats.values_added > 0 && stats.blocks_added > 0);
  assert(out.nb > x.f.nb && out.nv > x.f.nv);
  assert(air_valid(&out));

  AirMachineCode base = {0}, unrolled = {0};
  compile(&x.f, &base);
  compile(&out, &unrolled);
  assert(base.size != unrolled.size || memcmp(base.bytes, unrolled.bytes, base.size));
#if defined(__linux__) && defined(__x86_64__)
  LoopFn a = map_code(base), b = map_code(unrolled);
  for (uint64_t seed = 0; seed < 32; seed++) {
    uint64_t arg = seed * UINT64_C(0x9e3779b97f4a7c15) + 3;
    assert(a(arg, 0) == arg + 10);
    assert(b(arg, 0) == a(arg, 0));
  }
  assert(!munmap((void *)a, base.size));
  assert(!munmap((void *)b, unrolled.size));
#endif
  air_machine_code_dispose(&base);
  air_machine_code_dispose(&unrolled);
  free(out.v);
  free(out.block);
}

static void unknown_trip(void) {
  LoopFixture x;
  build_loop(&x, 0);
  AirFunction out;
  AirUnrollStats stats;
  assert(!air_unroll_loop(&x.f, &out, NULL, &stats));
  assert(out.v == NULL && out.block == NULL && out.nv == 0 && out.nb == 0);
  assert(stats.loops == 0);
  /* The input is untouched, so compiling again is byte-identical. */
  AirMachineCode a = {0}, b = {0};
  compile(&x.f, &a);
  compile(&x.f, &b);
  assert(a.size == b.size && !memcmp(a.bytes, b.bytes, a.size));
  air_machine_code_dispose(&a);
  air_machine_code_dispose(&b);
}

static void caps_and_guards(void) {
  LoopFixture x;
  build_loop(&x, 5);
  AirFunction out;
  AirUnrollCaps caps = air_unroll_caps_default();
  /* Explicitly disabled pass. */
  caps.max_trip = 0;
  assert(!air_unroll_loop(&x.f, &out, &caps, NULL));
  /* Trip count exceeds the cap. */
  caps = air_unroll_caps_default();
  caps.max_trip = 4;
  assert(!air_unroll_loop(&x.f, &out, &caps, NULL));
  /* Code-growth cap. */
  caps = air_unroll_caps_default();
  caps.max_growth_values = 16;
  assert(!air_unroll_loop(&x.f, &out, &caps, NULL));
  caps = air_unroll_caps_default();
  caps.max_growth_blocks = 4;
  assert(!air_unroll_loop(&x.f, &out, &caps, NULL));
  /* A one-trip loop has nothing worth duplicating. */
  build_loop(&x, 1);
  assert(!air_unroll_loop(&x.f, &out, NULL, NULL));
  /* Per-tier unroll caps scale from lean Tier 1 -> default Tier 2 ->
   * aggressive Tier 3 (which tier.c gates on hotness/compactness). */
  AirUnrollCaps t1 = air_unroll_caps_t1();
  AirUnrollCaps def = air_unroll_caps_default();
  AirUnrollCaps heavy = air_unroll_caps_aggressive();
  assert(t1.max_trip > 0 && t1.max_trip < def.max_trip);
  assert(t1.max_growth_values < def.max_growth_values);
  assert(heavy.max_trip > def.max_trip);
  assert(heavy.max_growth_values > def.max_growth_values);
  assert(heavy.max_growth_blocks > def.max_growth_blocks);
}

/* Memory-backed induction variable, the shape the C23 frontend emits:
 * i lives in a frame slot; the guard loads/extends it and the latch stores
 * i+1. The pass must still prove the trip count and unroll. */
static void memory_trip(void) {
  AirValue v[32];
  unsigned n = 0;
  unsigned fa = n; v[n++] = (AirValue){.op = AIR_FRAME_ADDR, .type = AIR_U64,
                                       .imm = (uint64_t)-16};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = fa, .imm = 0};
  unsigned z = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0};
  v[n++] = (AirValue){.op = AIR_STORE, .type = AIR_I64, .a = fa, .b = z, .aux = 8};
  unsigned sz = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = sz, .imm = 1};
  unsigned b0e = n;
  unsigned iv = n; v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 0};
  unsigned ld = n; v[n++] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = iv, .aux = 8};
  unsigned lim = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 5};
  unsigned cmp = n; v[n++] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = ld, .b = lim,
                                        .aux = AIR_CC_SGE};
  unsigned zero = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0};
  unsigned nz = n; v[n++] = (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = cmp, .b = zero,
                                       .aux = AIR_CC_NE};
  unsigned b1e = n;
  unsigned acc = n; v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
  unsigned ia = n; v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 0};
  unsigned ivl = n; v[n++] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = ia, .aux = 8};
  unsigned sum = n; v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc, .b = ivl};
  v[n++] = (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = sum, .imm = 1};
  unsigned b2e = n;
  unsigned rr = n; v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1};
  unsigned b3e = n;
  unsigned li = n; v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 0};
  unsigned lv = n; v[n++] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = li, .aux = 8};
  unsigned one = n; v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1};
  unsigned inc = n; v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = lv, .b = one};
  unsigned si = n; v[n++] = (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 0};
  v[n++] = (AirValue){.op = AIR_STORE, .type = AIR_I64, .a = si, .b = inc, .aux = 8};
  unsigned b4e = n;

  AirBlock b[5] = {
    {.start = 0, .end = b0e, .exit = AIR_JMP, .target = 1},
    {.start = b0e, .end = b1e, .exit = AIR_JNZ, .result = nz, .target = 3},
    {.start = b1e, .end = b2e, .exit = AIR_JMP, .target = 4},
    {.start = b2e, .end = b3e, .exit = AIR_RET, .result = rr},
    {.start = b3e, .end = b4e, .exit = AIR_JMP, .target = 1},
  };
  AirVar slots[2] = {{.type = AIR_U64, .uses = 6}, {.type = AIR_I64, .uses = 4}};
  AirFunction f = {.v = v, .nv = n, .vcap = N(v), .block = b, .nb = 5, .bcap = 5,
                   .vars = slots, .nvars = 2, .varcap = 2, .frame_size = 16};
  assert(air_valid(&f));
  AirFunction out;
  AirUnrollStats stats;
  assert(air_unroll_loop(&f, &out, NULL, &stats));
  assert(stats.loops == 1 && out.nb > f.nb);
  assert(air_valid(&out));
  AirMachineCode base = {0}, unrolled = {0}, heavy = {0};
  compile(&f, &base);
  compile(&out, &unrolled);
  AirFunction heavy_f = f;
  heavy_f.enable_unroll = 1;
  heavy_f.heavy_opt = 1;
  compile(&heavy_f, &heavy);
  /* Default AOT policy is off; the explicit heavy flag selects the pass. */
  assert(heavy.size != base.size || memcmp(heavy.bytes, base.bytes, base.size));
#if defined(__linux__) && defined(__x86_64__)
  LoopFn a = map_code(base), u = map_code(unrolled), hv = map_code(heavy);
  assert(a(0, 0) == 10);
  assert(u(0, 0) == 10);
  assert(hv(0, 0) == 10);
  assert(!munmap((void *)a, base.size));
  assert(!munmap((void *)u, unrolled.size));
  assert(!munmap((void *)hv, heavy.size));
#endif
  air_machine_code_dispose(&base);
  air_machine_code_dispose(&unrolled);
  air_machine_code_dispose(&heavy);
  free(out.v);
  free(out.block);
}

/* Verify unrolling succeeds on functions with >64 blocks (beyond AirCfg limit). */
static void large_cfg_unroll(void) {
  LoopFixture x;
  build_loop(&x, 4);
  enum { PAD = 66 };
  AirBlock b[5 + PAD];
  /* Place 66 empty forwarding blocks after the loop exit (block 4) so nb > 64. */
  b[0] = x.b[0];
  b[1] = x.b[1];
  b[2] = x.b[2];
  b[3] = x.b[3];
  /* Route exit through a 66-block chain ending in the original return block. */
  b[1].target = 4;
  for (unsigned k = 0; k < PAD; k++)
    b[4 + k] = (AirBlock){.start = x.b[4].start, .end = x.b[4].start,
                          .exit = AIR_JMP, .target = 4 + k + 1};
  b[4 + PAD] = x.b[4];
  AirFunction f = x.f;
  f.block = b;
  f.nb = 5 + PAD;
  f.bcap = 5 + PAD;
  assert(air_valid(&f));
  AirFunction out;
  AirUnrollStats stats;
  assert(air_unroll_loop(&f, &out, NULL, &stats));
  assert(stats.loops == 1 && out.nb > f.nb && air_valid(&out));
  free(out.v);
  free(out.block);
}

int main(void) {
  known_trip();
  memory_trip();
  unknown_trip();
  caps_and_guards();
  large_cfg_unroll();
  puts("AIR_UNROLL_PASS");
  return 0;
}
