/* Unit, JIT-execution, and cross-target tests for target-independent Loop
 * Unswitching (include/air/block_loop_unswitch.h). */
#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_loop_unswitch.h"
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

/* Build QOI-style loop:
 *   acc = 0;
 *   for (i = 0; i < n; i++) {
 *     if (channels == 4) acc += (i * 4 + 3);
 *     else               acc += (i * 3 + 1);
 *   }
 *   return acc;
 * If `guarded` != 0, b0 is a JNZ guard (non-dedicated preheader). */
static void build_qoi_channels_loop(HeapFn *h, int guarded) {
  /* args: 0=n, 1=channels; vars: 0=i, 1=acc, 2=n, 3=channels */
  hfn_init(h, 2, 4);

  /* b0: init vars */
  unsigned s0 = h->f.nv;
  unsigned a0 = hfn_addv(h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0});
  hfn_addv(h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a0, .imm = 2});
  unsigned a1 = hfn_addv(h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1});
  hfn_addv(h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a1, .imm = 3});
  unsigned z = hfn_addv(h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0});
  hfn_addv(h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 0});
  hfn_addv(h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 1});
  if (guarded) {
    unsigned le = hfn_addv(h, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                         .a = a0, .b = z, .aux = AIR_CC_SLE});
    AirBlock b0 = {.start = s0, .end = h->f.nv};
    air_block_set_jnz(&b0, le, 6, 1);
    hfn_addb(h, b0);
  } else {
    hfn_addb(h, (AirBlock){.start = s0, .end = h->f.nv, .exit = AIR_JMP, .target = 1});
  }

  /* b1 (header): if i >= n -> b6 else b2 */
  unsigned s1 = h->f.nv;
  unsigned ih = hfn_addv(h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned nh = hfn_addv(h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 2});
  unsigned ge = hfn_addv(h, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                       .a = ih, .b = nh, .aux = AIR_CC_SGE});
  AirBlock b1 = {.start = s1, .end = h->f.nv};
  air_block_set_jnz(&b1, ge, 6, 2);
  hfn_addb(h, b1);

  /* b2 (invariant check): if channels == 4 -> b3 else b4 */
  unsigned s2 = h->f.nv;
  unsigned ch = hfn_addv(h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 3});
  unsigned c4 = hfn_addv(h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 4});
  unsigned eq = hfn_addv(h, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                       .a = ch, .b = c4, .aux = AIR_CC_EQ});
  AirBlock b2 = {.start = s2, .end = h->f.nv};
  air_block_set_jnz(&b2, eq, 3, 4);
  hfn_addb(h, b2);

  /* b3 (channels == 4 arm): acc += i*4 + 3; JMP b5 */
  unsigned s3 = h->f.nv;
  unsigned i3 = hfn_addv(h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned m4 = hfn_addv(h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 4});
  unsigned p4 = hfn_addv(h, (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = i3, .b = m4});
  unsigned k3 = hfn_addv(h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 3});
  unsigned d4 = hfn_addv(h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = p4, .b = k3});
  unsigned acc3 = hfn_addv(h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  unsigned sum3 = hfn_addv(h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc3, .b = d4});
  hfn_addv(h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = sum3, .imm = 1});
  hfn_addb(h, (AirBlock){.start = s3, .end = h->f.nv, .exit = AIR_JMP, .target = 5});

  /* b4 (channels != 4 arm): acc += i*3 + 1; JMP b5 */
  unsigned s4 = h->f.nv;
  unsigned i4 = hfn_addv(h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned m3 = hfn_addv(h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 3});
  unsigned p3 = hfn_addv(h, (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = i4, .b = m3});
  unsigned k1 = hfn_addv(h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1});
  unsigned d3 = hfn_addv(h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = p3, .b = k1});
  unsigned acc4 = hfn_addv(h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  unsigned sum4 = hfn_addv(h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc4, .b = d3});
  hfn_addv(h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = sum4, .imm = 1});
  hfn_addb(h, (AirBlock){.start = s4, .end = h->f.nv, .exit = AIR_JMP, .target = 5});

  /* b5 (latch): i++; JMP b1 */
  unsigned s5 = h->f.nv;
  unsigned i5 = hfn_addv(h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned one = hfn_addv(h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1});
  unsigned inc = hfn_addv(h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = i5, .b = one});
  hfn_addv(h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = inc, .imm = 0});
  hfn_addb(h, (AirBlock){.start = s5, .end = h->f.nv, .exit = AIR_JMP, .target = 1});

  /* b6 (exit): return acc */
  unsigned s6 = h->f.nv;
  unsigned retv = hfn_addv(h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  hfn_addb(h, (AirBlock){.start = s6, .end = h->f.nv, .exit = AIR_RET, .result = retv});
}

static void verify_qoi_unswitch(int guarded) {
  HeapFn h;
  build_qoi_channels_loop(&h, guarded);
  assert(air_valid(&h.f));

  AirLoopUnswitchStats st = {0};
  int changed = air_loop_unswitch(&h.f, &st);
  assert(changed == 1);
  assert(st.loops_unswitched == 1);
  assert(st.blocks_cloned == (guarded ? 6u : 5u));
  assert(air_valid(&h.f));

  /* After unreachable-block cleanup, dead arms b4 (in original loop) and
   * clone(b3) (in cloned loop) must be removed, leaving 2 specialized loops. */
  AirAllocation a = {0};
  assert(air_optimize(&h.f, &a));
  (void)air_remove_unreachable_blocks(&h.f, &a);
  free_alloc(&a);
  assert(air_valid(&h.f));

  /* Verify 2 natural loops now exist and neither has an internal JNZ! */
  AirFlow g = {0};
  AirLoopInfo li = {0};
  assert(air_flow_build(&h.f, &g, NULL, 0) && air_flow_index(&g));
  assert(air_loop_info_build(&h.f, &g, &li));
  assert(li.nloops == 2);
  for (uint32_t lid = 0; lid < li.nloops; ++lid) {
    const AirLoop *lp = &li.loops[lid];
    for (uint32_t bi = 0; bi < lp->block_cnt; ++bi) {
      AirBlockId b = li.blocks[lp->block_off + bi];
      if (h.f.block[b].exit == AIR_JNZ) {
        AirBlockId y = h.f.block[b].target;
        AirBlockId n = air_jnz_false(&h.f.block[b], b);
        /* Only the loop-exit JNZ remains (one target outside loop). */
        assert(!(air_loop_contains(&li, lid, y) && air_loop_contains(&li, lid, n)));
      }
    }
  }
  air_loop_info_free(&li);
  air_flow_free(&g);

  smoke_compile_targets(&h.f);

#if defined(__linux__) && defined(__x86_64__)
  size_t len = 0;
  typedef int64_t (*Fn)(int64_t, int64_t);
  Fn fn = (Fn)jit_compile_x64(&h.f, &len);
  for (int64_t ch = 3; ch <= 4; ++ch) {
    for (int64_t n = -1; n <= 16; ++n) {
      int64_t want = 0;
      for (int64_t i = 0; i < n; ++i)
        want += (ch == 4) ? (i * 4 + 3) : (i * 3 + 1);
      assert(fn(n, ch) == want);
    }
  }
  munmap((void *)fn, len);
#endif
  hfn_free(&h);
}

/* Negative control 1: loop-variant condition (`i & 1`) must NOT unswitch. */
static void test_variant_branch_declined(void) {
  HeapFn h;
  build_qoi_channels_loop(&h, 0);
  /* Mutate b2's VGET from slot 3 (channels, invariant) to slot 0 (i, variant). */
  unsigned b2s = h.f.block[2].start;
  assert(h.f.v[b2s].op == AIR_VGET && h.f.v[b2s].imm == 3);
  h.f.v[b2s].imm = 0;
  assert(air_valid(&h.f));

  AirLoopUnswitchStats st = {0};
  assert(air_loop_unswitch(&h.f, &st) == 0);
  assert(st.loops_unswitched == 0);
  hfn_free(&h);
}

/* Negative control 2: clone budget (>16 blocks in loop) must be declined. */
static void test_block_budget_declined(void) {
  HeapFn h;
  /* args: 0=n, 1=mode; vars: 0=i, 1=acc, 2=n, 3=mode */
  hfn_init(&h, 2, 4);
  unsigned s0 = h.f.nv;
  unsigned a0 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a0, .imm = 2});
  unsigned a1 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a1, .imm = 3});
  unsigned z = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s0, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  /* b1: header -> exit (b27) or b2 */
  unsigned s1 = h.f.nv;
  unsigned ih = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned nh = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 2});
  unsigned ge = hfn_addv(&h, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                        .a = ih, .b = nh, .aux = AIR_CC_SGE});
  AirBlock b1 = {.start = s1, .end = h.f.nv};
  air_block_set_jnz(&b1, ge, 27, 2);
  hfn_addb(&h, b1);

  /* b2: invariant JNZ -> b3 or b4 */
  unsigned s2 = h.f.nv;
  unsigned md = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 3});
  AirBlock b2 = {.start = s2, .end = h.f.nv};
  air_block_set_jnz(&b2, md, 3, 4);
  hfn_addb(&h, b2);

  /* b3..b25: chain of 23 blocks inside the loop (total loop blocks = 26 > 24!) */
  hfn_addb(&h, (AirBlock){.start = h.f.nv, .end = h.f.nv, .exit = AIR_JMP, .target = 5});
  hfn_addb(&h, (AirBlock){.start = h.f.nv, .end = h.f.nv, .exit = AIR_JMP, .target = 5});
  for (unsigned b = 5; b <= 25; ++b)
    hfn_addb(&h, (AirBlock){.start = h.f.nv, .end = h.f.nv, .exit = AIR_JMP, .target = b + 1});

  /* b26 (latch): i++; JMP b1 */
  unsigned s18 = h.f.nv;
  unsigned ib = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned one = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1});
  unsigned inc = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = ib, .b = one});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = inc, .imm = 0});
  hfn_addb(&h, (AirBlock){.start = s18, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  /* b27 (exit) */
  unsigned s19 = h.f.nv;
  unsigned rv = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s19, .end = h.f.nv, .exit = AIR_RET, .result = rv});

  assert(air_valid(&h.f));
  AirLoopUnswitchStats st = {0};
  assert(air_loop_unswitch(&h.f, &st) == 0);
  hfn_free(&h);
}

/* Negative control 3: CFI / PGO decline; debug_location preserved under x64_debug. */
static void test_guards_declined(void) {
  HeapFn h;
  build_qoi_channels_loop(&h, 0);
  AirLoopUnswitchStats st = {0};
  h.f.x64_cfi = dummy_cfi;
  assert(air_loop_unswitch(&h.f, &st) == 0);
  h.f.x64_cfi = NULL;
  uint32_t counts[7] = {1, 10, 10, 5, 5, 10, 1};
  h.f.block_counts = counts;
  assert(air_loop_unswitch(&h.f, &st) == 0);
  h.f.block_counts = NULL;
  /* Debug line callbacks are preserved across loop unswitching. */
  for (unsigned i = 0; i < h.f.nv; ++i) h.f.v[i].debug_location = i + 1u;
  h.f.x64_debug = dummy_debug;
  assert(air_loop_unswitch(&h.f, &st) == 1);
  assert(air_valid(&h.f));
  unsigned nonzero_dloc = 0;
  for (unsigned i = 0; i < h.f.nv; ++i)
    if (h.f.v[i].debug_location) nonzero_dloc++;
  assert(nonzero_dloc == h.f.nv);
  hfn_free(&h);
}

/* Large >64-block outer CFG with an eligible inner loop. */
static void test_large_cfg_unswitch(void) {
  HeapFn h;
  hfn_init(&h, 2, 4);
  unsigned s0 = h.f.nv;
  unsigned a0 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a0, .imm = 2});
  unsigned a1 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a1, .imm = 3});
  unsigned z = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s0, .end = h.f.nv, .exit = AIR_JMP, .target = 68});

  /* b1..b67: 67 exit-chain blocks */
  for (unsigned b = 1; b <= 66; ++b)
    hfn_addb(&h, (AirBlock){.start = h.f.nv, .end = h.f.nv, .exit = AIR_JMP, .target = b + 1});
  unsigned s67 = h.f.nv;
  unsigned rv = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s67, .end = h.f.nv, .exit = AIR_RET, .result = rv});

  /* b68 (header): if i >= n -> b1 else b69 */
  unsigned s68 = h.f.nv;
  unsigned ih = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned nh = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 2});
  unsigned ge = hfn_addv(&h, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                        .a = ih, .b = nh, .aux = AIR_CC_SGE});
  AirBlock b68 = {.start = s68, .end = h.f.nv};
  air_block_set_jnz(&b68, ge, 1, 69);
  hfn_addb(&h, b68);

  /* b69: if mode != 0 -> b70 else b71 */
  unsigned s69 = h.f.nv;
  unsigned md = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 3});
  AirBlock b69 = {.start = s69, .end = h.f.nv};
  air_block_set_jnz(&b69, md, 70, 71);
  hfn_addb(&h, b69);

  /* b70: acc += 5; JMP b72 */
  unsigned s70 = h.f.nv;
  unsigned acc0 = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  unsigned c5 = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 5});
  unsigned add0 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc0, .b = c5});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = add0, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s70, .end = h.f.nv, .exit = AIR_JMP, .target = 72});

  /* b71: acc += 2; JMP b72 */
  unsigned s71 = h.f.nv;
  unsigned acc1 = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  unsigned c2 = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 2});
  unsigned add1 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc1, .b = c2});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = add1, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s71, .end = h.f.nv, .exit = AIR_JMP, .target = 72});

  /* b72 (latch): i++; JMP b68 */
  unsigned s72 = h.f.nv;
  unsigned ib = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned one = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1});
  unsigned inc = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = ib, .b = one});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = inc, .imm = 0});
  hfn_addb(&h, (AirBlock){.start = s72, .end = h.f.nv, .exit = AIR_JMP, .target = 68});

  assert(h.f.nb == 73);
  assert(air_valid(&h.f));
  AirLoopUnswitchStats st = {0};
  assert(air_loop_unswitch(&h.f, &st) == 1);
  assert(st.loops_unswitched == 1);
  assert(air_valid(&h.f));
  hfn_free(&h);
}

/* 6. Unswitch a loop that contains an internal AIR_SWITCH (ascii_escape_size shape). */
static void test_switch_in_loop_unswitch(void) {
  HeapFn h;
  hfn_init(&h, 2, 4); /* args: (n, mode); vars: 0=i, 1=acc, 2=n, 3=mode */
  h.f.switches = (AirSwitch *)malloc(sizeof(AirSwitch));
  h.f.switch_cases = (AirSwitchCase *)malloc(2u * sizeof(AirSwitchCase));
  assert(h.f.switches && h.f.switch_cases);
  h.f.nswitches = 1; h.f.switchcap = 1;
  h.f.nswitch_cases = 2; h.f.switch_casecap = 2;
  h.f.switches[0] = (AirSwitch){.start = 0, .count = 2, .default_block = 6};
  h.f.switch_cases[0] = (AirSwitchCase){.key = 0, .block = 5};
  h.f.switch_cases[1] = (AirSwitchCase){.key = 1, .block = 5};

  /* b0 (preheader): i=0, acc=0, n=arg0, mode=arg1; JMP b1 */
  unsigned s0 = h.f.nv;
  unsigned a0 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0});
  unsigned a1 = hfn_addv(&h, (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1});
  unsigned z = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 0});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = z, .imm = 1});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a0, .imm = 2});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = a1, .imm = 3});
  hfn_addb(&h, (AirBlock){.start = s0, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  /* b1 (header): if (i >= n) goto b8 else goto b2 */
  unsigned s1 = h.f.nv;
  unsigned ih = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned nh = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 2});
  unsigned ge = hfn_addv(&h, (AirValue){.op = AIR_ICMP, .type = AIR_BOOL,
                                        .a = ih, .b = nh, .aux = AIR_CC_SGE});
  AirBlock b1 = {.start = s1, .end = h.f.nv};
  air_block_set_jnz(&b1, ge, 8, 2);
  hfn_addb(&h, b1);

  /* b2: invariant branch on mode -> b3 or b4 */
  unsigned s2 = h.f.nv;
  unsigned md = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 3});
  AirBlock b2 = {.start = s2, .end = h.f.nv};
  air_block_set_jnz(&b2, md, 3, 4);
  hfn_addb(&h, b2);

  /* b3: switch (i & 3) -> b5 or b6 */
  unsigned s3 = h.f.nv;
  unsigned i3 = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned m3 = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 3});
  unsigned k3 = hfn_addv(&h, (AirValue){.op = AIR_AND, .type = AIR_I64, .a = i3, .b = m3});
  hfn_addb(&h, (AirBlock){.start = s3, .end = h.f.nv, .exit = AIR_SWITCH, .target = 0, .result = k3});

  /* b4: acc += 10; JMP b7 */
  unsigned s4 = h.f.nv;
  unsigned ac4 = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  unsigned c10 = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 10});
  unsigned ad4 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = ac4, .b = c10});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = ad4, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s4, .end = h.f.nv, .exit = AIR_JMP, .target = 7});

  /* b5: acc += 2; JMP b7 */
  unsigned s5 = h.f.nv;
  unsigned ac5 = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  unsigned c2 = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 2});
  unsigned ad5 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = ac5, .b = c2});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = ad5, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s5, .end = h.f.nv, .exit = AIR_JMP, .target = 7});

  /* b6: acc += 6; JMP b7 */
  unsigned s6 = h.f.nv;
  unsigned ac6 = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  unsigned c6 = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 6});
  unsigned ad6 = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = ac6, .b = c6});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = ad6, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s6, .end = h.f.nv, .exit = AIR_JMP, .target = 7});

  /* b7 (latch): i++; JMP b1 */
  unsigned s7 = h.f.nv;
  unsigned i7 = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 0});
  unsigned one = hfn_addv(&h, (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 1});
  unsigned inc = hfn_addv(&h, (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = i7, .b = one});
  hfn_addv(&h, (AirValue){.op = AIR_VSET, .type = AIR_I64, .a = inc, .imm = 0});
  hfn_addb(&h, (AirBlock){.start = s7, .end = h.f.nv, .exit = AIR_JMP, .target = 1});

  /* b8 (exit): return acc */
  unsigned s8 = h.f.nv;
  unsigned rv = hfn_addv(&h, (AirValue){.op = AIR_VGET, .type = AIR_I64, .imm = 1});
  hfn_addb(&h, (AirBlock){.start = s8, .end = h.f.nv, .exit = AIR_RET, .result = rv});

  assert(air_valid(&h.f));
  AirLoopUnswitchStats st = {0};
  assert(air_loop_unswitch(&h.f, &st) == 1);
  assert(st.loops_unswitched == 1);
  assert(h.f.nswitches == 2);
  assert(air_valid(&h.f));
  free(h.f.switches);
  free(h.f.switch_cases);
  hfn_free(&h);
}

int main(void) {
  verify_qoi_unswitch(0);
  verify_qoi_unswitch(1);
  test_variant_branch_declined();
  test_block_budget_declined();
  test_guards_declined();
  test_large_cfg_unswitch();
  test_switch_in_loop_unswitch();
  printf("test_air_loop_unswitch: all 7 suites passed\n");
  return 0;
}
