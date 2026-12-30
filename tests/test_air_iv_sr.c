/* Unit, JIT-execution, and cross-target tests for target-independent IV
 * Strength Reduction (include/air/block_iv_sr.h). */
#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_iv_sr.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__linux__)
#include <sys/mman.h>
#endif

typedef struct {
  AirFunction f;
} HeapFn;

static void hfn_init(HeapFn *h, unsigned argc, unsigned nvars) {
  memset(h, 0, sizeof *h);
  h->f.argc = argc;
  h->f.is_aot = 1;
  h->f.vcap = 128;
  h->f.bcap = 128;
  h->f.v = (AirValue *)calloc(h->f.vcap, sizeof *h->f.v);
  h->f.block = (AirBlock *)calloc(h->f.bcap, sizeof *h->f.block);
  assert(h->f.v && h->f.block);
  if (nvars) {
    h->f.nvars = nvars;
    h->f.varcap = nvars;
    h->f.vars = (AirVar *)calloc(nvars, sizeof *h->f.vars);
    assert(h->f.vars);
    for (unsigned i = 0; i < nvars; ++i)
      h->f.vars[i] = (AirVar){.type = AIR_I64, .uses = 1};
  }
  if (argc) {
    h->f.param_f64 = (uint8_t *)calloc(argc, 1);
    h->f.param_cap = argc;
    assert(h->f.param_f64);
  }
}

static void hfn_free(HeapFn *h) {
  free(h->f.v);
  free(h->f.block);
  free(h->f.vars);
  free(h->f.param_f64);
  memset(h, 0, sizeof *h);
}

static unsigned hfn_addv(HeapFn *h, AirValue val) {
  if (h->f.nv == h->f.vcap) {
    h->f.vcap *= 2u;
    h->f.v = (AirValue *)realloc(h->f.v, (size_t)h->f.vcap * sizeof *h->f.v);
    assert(h->f.v);
  }
  unsigned id = h->f.nv++;
  h->f.v[id] = val;
  return id;
}

static unsigned hfn_addb(HeapFn *h, AirBlock b) {
  if (h->f.nb == h->f.bcap) {
    h->f.bcap *= 2u;
    h->f.block = (AirBlock *)realloc(h->f.block, (size_t)h->f.bcap * sizeof *h->f.block);
    assert(h->f.block);
  }
  unsigned id = h->f.nb++;
  h->f.block[id] = b;
  return id;
}

static unsigned count_live_op_in_block(const AirFunction *f,
                                       const AirAllocation *a,
                                       unsigned b, AirOp op) {
  unsigned c = 0;
  for (unsigned i = f->block[b].start; i < f->block[b].end; ++i)
    if (f->v[i].op == op && a->last[i] != 0) c++;
  return c;
}

static void free_alloc(AirAllocation *a) {
  free(a->last);
  free(a->reg);
  free(a->spill);
  free(a->var_reg);
  free(a->var_slot);
  air_allocation_segments_dispose(a);
}

static void dummy_debug(void *ctx, size_t off, unsigned loc) {
  (void)ctx; (void)off; (void)loc;
}
static void dummy_cfi(void *ctx, size_t off, int reg, int disp) {
  (void)ctx; (void)off; (void)reg; (void)disp;
}

#if defined(__linux__) && defined(__x86_64__)
static void *jit_compile_x64(const AirFunction *f, size_t *out_len) {
  AirMachineCode code = {0};
  int ok = air_compile_copy(AIR_TARGET_X64_SYSV, f, &code);
  assert(ok && code.bytes && code.size > 0);
  void *mem = mmap(NULL, code.size, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  memcpy(mem, code.bytes, code.size);
  *out_len = code.size;
  air_machine_code_dispose(&code);
  return mem;
}
#endif

static void smoke_compile_targets(const AirFunction *f) {
  AirMachineCode c_arm = {0}, c_rv = {0};
  assert(air_compile_copy(AIR_TARGET_AARCH64, f, &c_arm) && c_arm.size > 0);
  assert(air_compile_copy(AIR_TARGET_RV64, f, &c_rv) && c_rv.size > 0);
  air_machine_code_dispose(&c_arm);
  air_machine_code_dispose(&c_rv);
}

/* 1. stb-style shifted affine index:
 *    sum = 0;
 *    for (k = 0; k < n; k++) sum += *(int32_t*)(base + (k + cg - n0) * 4);
 *    return sum; */
static void test_stb_shifted_affine(void) {
  HeapFn h;
  /* args: 0=base, 1=n, 2=cg, 3=n0
   * vars: 0=k, 1=sum, 2=base, 3=n, 4=cg, 5=n0 */
  hfn_init(&h, 4, 6);
  h.f.vars[2].type = AIR_U64;

  /* b0: store args + init k=0, sum=0 -> JMP b1 */
  unsigned s0 = h.f.nv;
  unsigned a0 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = a0, .imm = 2});
  unsigned a1 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a1, .imm = 3});
  unsigned a2 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 2});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a2, .imm = 4});
  unsigned a3 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 3});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a3, .imm = 5});
  unsigned z = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s0, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  /* b1 (header): if k >= n -> b3 else b2 */
  unsigned s1 = h.f.nv;
  unsigned kh = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned nh = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 3});
  unsigned ge = hfn_addv(&h, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = kh, .b = nh, .aux = AIR_CC_SGE});
  AirBlock b1 = {.start = s1, .end = h.f.nv};
  air_block_set_jnz(&b1, ge, 3, 2);
  hfn_addb(&h, b1);

  /* b2 (body + latch): addr = base + (k + cg - n0) * 4; sum += load32(addr); k++; JMP b1 */
  unsigned s2 = h.f.nv;
  unsigned kb = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned cg = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 4});
  unsigned n0 = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 5});
  unsigned base = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 2});
  unsigned t1 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = kb, .b = cg});
  unsigned t2 = hfn_addv(&h, (AirValue){.op = AIR_SUB, .type = AIR_I64, .a = t1, .b = n0});
  unsigned four = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 4});
  unsigned off = hfn_addv(&h, (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = t2, .b = four});
  unsigned addr = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = base, .b = off});
  unsigned ld = hfn_addv(&h, (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = addr, .aux = 4});
  unsigned ld_s = hfn_addv(&h, (AirValue){.op = AIR_SEXT, .type = AIR_I64, .a = ld, .aux = 4});
  unsigned sm = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  unsigned sm2 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = sm, .b = ld_s});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = sm2, .imm = 1});
  unsigned one = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1});
  unsigned k1 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = kb, .b = one});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = k1, .imm = 0});
  hfn_addb(&h, (AirBlock){.start = s2, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  /* b3: return sum */
  unsigned s3 = h.f.nv;
  unsigned retv = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s3, .end = h.f.nv, .exit = AIR_RET, .result = retv});

  assert(air_valid(&h.f));

  /* Run IV-SR directly and verify AIR_MUL is eliminated after air_optimize. */
  AirIvSrStats st = {0};
  int changed = air_iv_sr(&h.f, &st);
  assert(changed == 1);
  assert(st.loops_transformed == 1);
  assert(st.derived_ivs == 1);
  assert(st.expressions_replaced == 1);
  assert(air_valid(&h.f));

  AirAllocation alloc = {0};
  assert(air_optimize(&h.f, &alloc));
  assert(count_live_op_in_block(&h.f, &alloc, 2, AIR_MUL) == 0);
  free_alloc(&alloc);

  smoke_compile_targets(&h.f);

#if defined(__linux__) && defined(__x86_64__)
  size_t len = 0;
  typedef int64_t (*Fn)(const int32_t *, int64_t, int64_t, int64_t);
  Fn fn = (Fn)jit_compile_x64(&h.f, &len);
  int32_t data[32];
  for (int i = 0; i < 32; ++i) data[i] = i * 7 - 50;
  for (int64_t n = 0; n <= 10; ++n) {
    int64_t cg = 12, n0v = 5;
    int64_t want = 0;
    for (int64_t k = 0; k < n; ++k) want += data[k + cg - n0v];
    int64_t got = fn(data, n, cg, n0v);
    assert(got == want);
  }
  munmap((void *)fn, len);
#endif
  hfn_free(&h);
}

/* 2. Non-power-of-two stride + sibling offset sharing:
 *    sum += arr[i * 3 + 0] + arr[i * 3 + 1]  (stride 12 bytes, delta +4)
 *    Verify BOTH addresses share ONE derived IV! */
static void test_non_pow2_stride_and_sibling_sharing(void) {
  HeapFn h;
  /* args: 0=base, 1=n; vars: 0=i, 1=sum, 2=base, 3=n */
  hfn_init(&h, 2, 4);
  h.f.vars[2].type = AIR_U64;

  unsigned s0 = h.f.nv;
  unsigned a0 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = a0, .imm = 2});
  unsigned a1 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a1, .imm = 3});
  unsigned z = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s0, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  unsigned s1 = h.f.nv;
  unsigned ih = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned nh = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 3});
  unsigned ge = hfn_addv(&h, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = ih, .b = nh, .aux = AIR_CC_SGE});
  AirBlock b1 = {.start = s1, .end = h.f.nv};
  air_block_set_jnz(&b1, ge, 3, 2);
  hfn_addb(&h, b1);

  unsigned s2 = h.f.nv;
  unsigned ib = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned base = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 2});
  unsigned twelve = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 12});
  unsigned off0 = hfn_addv(&h, (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = ib, .b = twelve});
  unsigned p0 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = base, .b = off0});
  unsigned four = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 4});
  unsigned off1 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = off0, .b = four});
  unsigned p1 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = base, .b = off1});
  unsigned l0 = hfn_addv(&h, (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = p0, .aux = 4});
  unsigned l0s = hfn_addv(&h, (AirValue){.op = AIR_SEXT, .type = AIR_I64, .a = l0, .aux = 4});
  unsigned l1 = hfn_addv(&h, (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = p1, .aux = 4});
  unsigned l1s = hfn_addv(&h, (AirValue){.op = AIR_SEXT, .type = AIR_I64, .a = l1, .aux = 4});
  unsigned both = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = l0s, .b = l1s});
  unsigned sm = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  unsigned sm2 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = sm, .b = both});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = sm2, .imm = 1});
  unsigned one = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1});
  unsigned i1 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = ib, .b = one});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = i1, .imm = 0});
  hfn_addb(&h, (AirBlock){.start = s2, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  unsigned s3 = h.f.nv;
  unsigned retv = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s3, .end = h.f.nv, .exit = AIR_RET, .result = retv});

  assert(air_valid(&h.f));
  AirIvSrStats st = {0};
  assert(air_iv_sr(&h.f, &st) == 1);
  assert(st.derived_ivs == 1);
  assert(st.expressions_replaced == 2);
  assert(air_valid(&h.f));

  AirAllocation alloc = {0};
  assert(air_optimize(&h.f, &alloc));
  assert(count_live_op_in_block(&h.f, &alloc, 2, AIR_MUL) == 0);
  free_alloc(&alloc);

  smoke_compile_targets(&h.f);

#if defined(__linux__) && defined(__x86_64__)
  size_t len = 0;
  typedef int64_t (*Fn)(const int32_t *, int64_t);
  Fn fn = (Fn)jit_compile_x64(&h.f, &len);
  int32_t data[30];
  for (int i = 0; i < 30; ++i) data[i] = (i + 1) * 3;
  for (int64_t n = 0; n <= 10; ++n) {
    int64_t want = 0;
    for (int64_t i = 0; i < n; ++i) want += data[i * 3] + data[i * 3 + 1];
    assert(fn(data, n) == want);
  }
  munmap((void *)fn, len);
#endif
  hfn_free(&h);
}

/* 3. Negative control: simple SIB `base + (i << 2)` must NOT be reduced. */
static void test_simple_sib_not_reduced(void) {
  HeapFn h;
  hfn_init(&h, 2, 4);
  h.f.vars[2].type = AIR_U64;

  unsigned s0 = h.f.nv;
  unsigned a0 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_U64, .a = a0, .imm = 2});
  unsigned a1 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a1, .imm = 3});
  unsigned z = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s0, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  unsigned s1 = h.f.nv;
  unsigned ih = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned nh = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 3});
  unsigned ge = hfn_addv(&h, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = ih, .b = nh, .aux = AIR_CC_SGE});
  AirBlock b1 = {.start = s1, .end = h.f.nv};
  air_block_set_jnz(&b1, ge, 3, 2);
  hfn_addb(&h, b1);

  unsigned s2 = h.f.nv;
  unsigned ib = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned base = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_U64, .imm = 2});
  unsigned two = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 2});
  unsigned sh = hfn_addv(&h, (AirValue){.op = AIR_SHL, .type = AIR_I64, .a = ib, .b = two});
  unsigned p = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = base, .b = sh});
  unsigned ld = hfn_addv(&h, (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = p, .aux = 4});
  unsigned sm = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  unsigned sm2 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = sm, .b = ld});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = sm2, .imm = 1});
  unsigned one = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1});
  unsigned i1 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = ib, .b = one});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = i1, .imm = 0});
  hfn_addb(&h, (AirBlock){.start = s2, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  unsigned s3 = h.f.nv;
  unsigned retv = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s3, .end = h.f.nv, .exit = AIR_RET, .result = retv});

  assert(air_valid(&h.f));
  AirIvSrStats st = {0};
  assert(air_iv_sr(&h.f, &st) == 0);
  assert(st.derived_ivs == 0);
  hfn_free(&h);
}

/* 4. Negative controls: register-pressure budget, 32-bit wrapped SEXT4 IV,
 *    and PGO / debug / CFI guards. */
static void test_guards_and_pressure_budget(void) {
  HeapFn h;
  /* High pressure: 8 distinct AirVars live in the loop -> budget 0. */
  hfn_init(&h, 1, 9);
  unsigned s0 = h.f.nv;
  unsigned a0 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0});
  unsigned z = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0});
  for (unsigned v = 0; v < 9; ++v)
    hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = (v == 8 ? a0 : z), .imm = v});
  hfn_addb(&h, (AirBlock){.start = s0, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  unsigned s1 = h.f.nv;
  unsigned ih = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned nh = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 8});
  unsigned ge = hfn_addv(&h, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = ih, .b = nh, .aux = AIR_CC_SGE});
  AirBlock b1 = {.start = s1, .end = h.f.nv};
  air_block_set_jnz(&b1, ge, 3, 2);
  hfn_addb(&h, b1);

  unsigned s2 = h.f.nv;
  unsigned ib = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned c12 = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 12});
  unsigned acc = hfn_addv(&h, (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = ib, .b = c12});
  for (unsigned v = 1; v < 8; ++v) {
    unsigned vg = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = v});
    acc = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc, .b = vg});
  }
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = acc, .imm = 1});
  unsigned one = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1});
  unsigned i1 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = ib, .b = one});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = i1, .imm = 0});
  hfn_addb(&h, (AirBlock){.start = s2, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  unsigned s3 = h.f.nv;
  unsigned retv = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s3, .end = h.f.nv, .exit = AIR_RET, .result = retv});

  assert(air_valid(&h.f));
  AirIvSrStats st = {0};
  assert(air_iv_sr(&h.f, &st) == 0);
  hfn_free(&h);

  /* 32-bit wrapped SEXT4 IV without NSW must be declined. */
  hfn_init(&h, 1, 3);
  s0 = h.f.nv;
  a0 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a0, .imm = 2});
  z = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s0, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  s1 = h.f.nv;
  ih = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  nh = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 2});
  ge = hfn_addv(&h, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = ih, .b = nh, .aux = AIR_CC_SGE});
  b1 = (AirBlock){.start = s1, .end = h.f.nv};
  air_block_set_jnz(&b1, ge, 3, 2);
  hfn_addb(&h, b1);

  s2 = h.f.nv;
  ib = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  c12 = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 12});
  unsigned m = hfn_addv(&h, (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = ib, .b = c12});
  unsigned sm = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  unsigned sm2 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = sm, .b = m});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = sm2, .imm = 1});
  one = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1});
  i1 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = ib, .b = one});
  unsigned i1s = hfn_addv(&h, (AirValue){.op = AIR_SEXT, .type = AIR_I64, .a = i1, .aux = 4});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = i1s, .imm = 0});
  hfn_addb(&h, (AirBlock){.start = s2, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  s3 = h.f.nv;
  retv = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s3, .end = h.f.nv, .exit = AIR_RET, .result = retv});

  assert(air_valid(&h.f));
  assert(air_iv_sr(&h.f, &st) == 0);

  /* Check PGO / debug / CFI decline on an otherwise eligible loop. */
  h.f.v[i1s] = (AirValue){.op = AIR_COPY, .type = AIR_I64, .a = i1};
  assert(air_valid(&h.f));
  h.f.x64_debug = dummy_debug;
  assert(air_iv_sr(&h.f, &st) == 0);
  h.f.x64_debug = NULL;
  h.f.x64_cfi = dummy_cfi;
  assert(air_iv_sr(&h.f, &st) == 0);
  h.f.x64_cfi = NULL;
  uint32_t pgo_counts[4] = {1, 10, 10, 1};
  h.f.block_counts = pgo_counts;
  assert(air_iv_sr(&h.f, &st) == 0);
  h.f.block_counts = NULL;
  assert(air_iv_sr(&h.f, &st) == 1);
  hfn_free(&h);
}

/* 5. Large >64-block CFG (proves AirLoopInfo handles arbitrary CFG sizes). */
static void test_large_cfg_iv_sr(void) {
  HeapFn h;
  hfn_init(&h, 1, 3);
  /* b0: init -> JMP b68 (header); b1..b67: 67 exit-chain blocks; b68: header; b69: body */
  unsigned s0 = h.f.nv;
  unsigned a0 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a0, .imm = 2});
  unsigned z = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s0, .end = h.f.nv, .exit = AIR_JMP, .target = 68});

  for (unsigned b = 1; b <= 66; ++b)
    hfn_addb(&h, (AirBlock){.start = h.f.nv, .end = h.f.nv, .exit = AIR_JMP, .target = b + 1});
  unsigned s67 = h.f.nv;
  unsigned rv = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s67, .end = h.f.nv, .exit = AIR_RET, .result = rv});

  unsigned s68 = h.f.nv;
  unsigned ih = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned nh = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 2});
  unsigned ge = hfn_addv(&h, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL, .a = ih, .b = nh, .aux = AIR_CC_SGE});
  AirBlock b68 = {.start = s68, .end = h.f.nv};
  air_block_set_jnz(&b68, ge, 1, 69);
  hfn_addb(&h, b68);

  unsigned s69 = h.f.nv;
  unsigned ib = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned c24 = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 24});
  unsigned m = hfn_addv(&h, (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = ib, .b = c24});
  unsigned sm = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  unsigned sm2 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = sm, .b = m});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = sm2, .imm = 1});
  unsigned one = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1});
  unsigned i1 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = ib, .b = one});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = i1, .imm = 0});
  hfn_addb(&h, (AirBlock){.start = s69, .end = h.f.nv, .exit = AIR_JMP, .target = 68});

  assert(h.f.nb == 70);
  assert(air_valid(&h.f));
  AirIvSrStats st = {0};
  assert(air_iv_sr(&h.f, &st) == 1);
  assert(st.derived_ivs == 1);
  assert(air_valid(&h.f));
  hfn_free(&h);
}

/* The source-level reuse of an AirVar home must not change a value read
 * earlier in the preheader.  This is the shape produced by the paired XXH3
 * stripe VPlan when a scoped local's home is reused after its last read. */
static void test_preheader_slot_snapshot(void) {
  HeapFn h;
  /* args: old base, replacement, n; vars: i, sum, reused, n, snapshot */
  hfn_init(&h, 3, 5);
  unsigned a = hfn_addv(&h, (AirValue){.op=AIR_ARG,.type=AIR_I64,.imm=0});
  unsigned b = hfn_addv(&h, (AirValue){.op=AIR_ARG,.type=AIR_I64,.imm=1});
  unsigned n = hfn_addv(&h, (AirValue){.op=AIR_ARG,.type=AIR_I64,.imm=2});
  hfn_addv(&h, (AirValue){.op=AIR_VSET,.type=AIR_I64,.a=a,.imm=2});
  unsigned snap = hfn_addv(&h, (AirValue){.op=AIR_VGET,.type=AIR_I64,.imm=2});
  hfn_addv(&h, (AirValue){.op=AIR_VSET,.type=AIR_I64,.a=snap,.imm=4});
  hfn_addv(&h, (AirValue){.op=AIR_VSET,.type=AIR_I64,.a=b,.imm=2});
  hfn_addv(&h, (AirValue){.op=AIR_VSET,.type=AIR_I64,.a=n,.imm=3});
  unsigned zero = hfn_addv(&h, (AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=0});
  hfn_addv(&h, (AirValue){.op=AIR_VSET,.type=AIR_I64,.a=zero,.imm=0});
  hfn_addv(&h, (AirValue){.op=AIR_VSET,.type=AIR_I64,.a=zero,.imm=1});
  hfn_addb(&h, (AirBlock){.start=0,.end=h.f.nv,.exit=AIR_JMP,.target=1});

  unsigned start=h.f.nv;
  unsigned i=hfn_addv(&h,(AirValue){.op=AIR_VGET,.type=AIR_I64,.imm=0});
  unsigned lim=hfn_addv(&h,(AirValue){.op=AIR_VGET,.type=AIR_I64,.imm=3});
  unsigned ge=hfn_addv(&h,(AirValue){.op=AIR_ICMP,.type=AIR_BOOL,.a=i,.b=lim,.aux=AIR_CC_SGE});
  AirBlock head={.start=start,.end=h.f.nv};
  air_block_set_jnz(&head,ge,3,2);
  hfn_addb(&h,head);

  start=h.f.nv;
  i=hfn_addv(&h,(AirValue){.op=AIR_VGET,.type=AIR_I64,.imm=0});
  unsigned old=hfn_addv(&h,(AirValue){.op=AIR_VGET,.type=AIR_I64,.imm=4});
  unsigned stride=hfn_addv(&h,(AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=24});
  unsigned off=hfn_addv(&h,(AirValue){.op=AIR_MUL,.type=AIR_I64,.a=i,.b=stride});
  unsigned val=hfn_addv(&h,(AirValue){.op=AIR_ADD,.type=AIR_I64,.a=old,.b=off});
  unsigned sum=hfn_addv(&h,(AirValue){.op=AIR_VGET,.type=AIR_I64,.imm=1});
  unsigned acc=hfn_addv(&h,(AirValue){.op=AIR_ADD,.type=AIR_I64,.a=sum,.b=val});
  hfn_addv(&h,(AirValue){.op=AIR_VSET,.type=AIR_I64,.a=acc,.imm=1});
  unsigned one=hfn_addv(&h,(AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=1});
  unsigned next=hfn_addv(&h,(AirValue){.op=AIR_ADD,.type=AIR_I64,.a=i,.b=one});
  hfn_addv(&h,(AirValue){.op=AIR_VSET,.type=AIR_I64,.a=next,.imm=0});
  hfn_addb(&h,(AirBlock){.start=start,.end=h.f.nv,.exit=AIR_JMP,.target=1});

  start=h.f.nv;
  unsigned ret=hfn_addv(&h,(AirValue){.op=AIR_VGET,.type=AIR_I64,.imm=1});
  hfn_addb(&h,(AirBlock){.start=start,.end=h.f.nv,.exit=AIR_RET,.result=ret});
  assert(air_valid(&h.f));
  AirIvSrStats st={0};
  assert(air_iv_sr(&h.f,&st)==1);
  assert(st.derived_ivs==1);
  assert(air_valid(&h.f));
#if defined(__linux__) && defined(__x86_64__)
  size_t len=0;
  typedef int64_t (*Fn)(int64_t,int64_t,int64_t);
  Fn fn=(Fn)jit_compile_x64(&h.f,&len);
  for(int64_t count=0;count<=16;++count)
    assert(fn(7,101,count)==7*count+12*count*(count-1));
  munmap((void *)fn,len);
#endif
  hfn_free(&h);
}

int main(void) {
  test_stb_shifted_affine();
  test_non_pow2_stride_and_sibling_sharing();
  test_simple_sib_not_reduced();
  test_guards_and_pressure_budget();
  test_large_cfg_iv_sr();
  test_preheader_slot_snapshot();
  printf("test_air_iv_sr: all 6 suites passed\n");
  return 0;
}
