/* Unit tests for the LLVM-inspired AIR pre-RA instruction scheduler.
 * Verifies:
 *   1. SSA RAW, AirVar RAW/WAR/WAW, memory alias, and call/atomic/trap barriers.
 *   2. Register-pressure reduction & spill-slot reduction on x86-64.
 *   3. PGO-gated cost budget (cold block skip vs hot block bidirectional sched).
 *   4. Strict air_can_schedule(f) bypass for nasms > 0 and npins > 0.
 *   5. Multi-target compilation (x86-64 SysV/Win64, AArch64, RV64, s390x, E2K)
 *      and live x86-64 execution parity against unscheduled baseline. */
#define _GNU_SOURCE
#undef NDEBUG
#include <stdarg.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/block_ir.h"
#include "air/block_sched.h"
#include "air/block_aa.h"
#include "air/x64_layout.h"

#if defined(__linux__) && defined(__x86_64__)
#  include <sys/mman.h>
static void *compile_x64_exec_impl(AirFunction *f, AirSchedMode mode, size_t *sz_out,
                                  unsigned *spill_slots_out,
                                  const AirCirHazardCertificate *cert) {
  AirFunction w = *f;
  w.v = (AirValue *)malloc(f->nv * sizeof *f->v);
  w.block = (AirBlock *)malloc(f->nb * sizeof *f->block);
  assert(w.v && w.block);
  memcpy(w.v, f->v, f->nv * sizeof *f->v);
  memcpy(w.block, f->block, f->nb * sizeof *f->block);
  if (f->nvars) {
    w.vars = (AirVar *)malloc(f->nvars * sizeof *f->vars);
    memcpy(w.vars, f->vars, f->nvars * sizeof *f->vars);
  }
  if (f->ncalls) {
    w.calls = (AirCall *)malloc(f->ncalls * sizeof *f->calls);
    memcpy(w.calls, f->calls, f->ncalls * sizeof *f->calls);
  }
  if (f->ncall_args) {
    w.call_args = (AirCallArg *)malloc(f->ncall_args * sizeof *f->call_args);
    memcpy(w.call_args, f->call_args, f->ncall_args * sizeof *f->call_args);
  }
  AirAllocation a = {0};
  X64Layout layout = {0};
  AirOffsets off = {0};
  X64Stream code = {0};
  assert(air_valid(&w));
  assert(air_optimize(&w, &a));
  AirSchedTarget st = air_sched_target_default(AIR_TARGET_X64_SYSV);
  st.hazard_certs = cert;
  st.nhazard_certs = cert ? 1u : 0u;
  assert(air_schedule_with_target(&w, &a, &st, mode, NULL));
  assert(air_valid(&w));
  assert(x64_allocate(&w, &a, &layout));
  assert(x64_generate_mode(&w, &a, &layout, &off, &code, 0));
  if (spill_slots_out) *spill_slots_out = a.slots;

  void *mem = mmap(NULL, code.len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  memcpy(mem, code.bytes, code.len);
  assert(mprotect(mem, code.len, PROT_READ | PROT_EXEC) == 0);
  *sz_out = code.len;

  free(code.bytes);
  free(layout.arg_is_reg);
  free(layout.arg_loc);
  free(off.value); free(off.end); free(off.block);
  free(off.blob_refs); free(off.laddr_refs);
  free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
  free(w.v); free(w.block);
  if (f->nvars) free(w.vars);
  if (f->ncalls) free(w.calls);
  if (f->ncall_args) free(w.call_args);
  return mem;
}

static void *compile_x64_exec(AirFunction *f, AirSchedMode mode, size_t *sz_out,
                              unsigned *spill_slots_out) {
  return compile_x64_exec_impl(f, mode, sz_out, spill_slots_out, NULL);
}
#endif

/* 1. High register pressure block: 14 independent loads from a pointer array
 * followed by a sequential reduction. Naive order keeps all 14 loads live at
 * once (exceeding x86-64's 10-GPR budget and causing spills). The scheduler
 * should interleave loads with reductions to cut peak GPR pressure and spills. */
static void test_pressure_reduction_and_parity(void) {
  enum { K = 14 };
  AirValue v[128];
  unsigned nv = 0;
  /* 0: base pointer arg0 */
  v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0};
  unsigned load_id[K];
  for (unsigned i = 0; i < K; i++) {
    unsigned off = nv;
    v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(i * 8)};
    unsigned addr = nv;
    v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = off};
    load_id[i] = nv;
    v[nv++] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = addr, .aux = 8};
  }
  /* Reduce all K loaded values with distinct weights so order/value bugs show up. */
  unsigned acc = load_id[0];
  for (unsigned i = 1; i < K; i++) {
    unsigned c = nv;
    v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = (uint64_t)(i * 3 + 1)};
    unsigned prod = nv;
    v[nv++] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = load_id[i], .b = c};
    unsigned next = nv;
    v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc, .b = prod};
    acc = next;
  }
  AirBlock blk = {.start = 0, .end = nv, .exit = AIR_RET, .result = acc};
  uint8_t pf64[1] = {0};
  uint32_t counts[1] = {100};
  AirFunction f = {
    .v = v, .nv = nv, .vcap = 128,
    .block = &blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 1, .is_aot = 1,
    .block_counts = counts
  };

  /* Verify stats show reduced GPR pressure. */
  AirValue vcopy[128];
  AirBlock bcopy = blk;
  memcpy(vcopy, v, nv * sizeof *v);
  AirFunction fc = f;
  fc.v = vcopy;
  fc.block = &bcopy;
  AirAllocation a = {0};
  assert(air_valid(&fc));
  assert(air_optimize(&fc, &a));
  AirSchedStats st = {0};
  assert(air_schedule(&fc, &a, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &st));
  assert(air_valid(&fc));
  assert(st.blocks_scheduled == 1);
  assert(st.blocks_hot == 1);
  assert(st.blocks_reordered == 1);
  assert(st.peak_gpr_after < st.peak_gpr_before);
  free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);

#if defined(__linux__) && defined(__x86_64__)
  size_t sz_off = 0, sz_full = 0;
  unsigned spills_off = 0, spills_full = 0;
  int64_t (*fn_off)(const int64_t *) =
      (int64_t (*)(const int64_t *))compile_x64_exec(&f, AIR_SCHED_MODE_OFF, &sz_off, &spills_off);
  int64_t (*fn_full)(const int64_t *) =
      (int64_t (*)(const int64_t *))compile_x64_exec(&f, AIR_SCHED_MODE_FULL, &sz_full, &spills_full);
  assert(spills_full < spills_off);

  int64_t data[K];
  int64_t expected = 0;
  for (unsigned i = 0; i < K; i++) {
    data[i] = (int64_t)(i * 17 - 5);
    expected += (i == 0) ? data[0] : data[i] * (int64_t)(i * 3 + 1);
  }
  assert(fn_off(data) == expected);
  assert(fn_full(data) == expected);
  assert(munmap((void *)fn_off, sz_off) == 0);
  assert(munmap((void *)fn_full, sz_full) == 0);
#endif

  /* Multi-target compile parity: x64 Win64, AArch64, RV64, s390x, E2K. */
  static const AirTarget targets[] = {
    AIR_TARGET_X64_SYSV, AIR_TARGET_X64_WIN64,
    AIR_TARGET_AARCH64, AIR_TARGET_RV64, AIR_TARGET_S390X
#if defined(AIR_ENABLE_E2K_BACKEND) && AIR_ENABLE_E2K_BACKEND
    , AIR_TARGET_E2K
#endif
  };
  for (size_t ti = 0; ti < sizeof targets / sizeof targets[0]; ti++) {
    AirMachineCode mc = {0};
    assert(air_compile_copy(targets[ti], &f, &mc));
    assert(mc.bytes && mc.size > 0);
    air_machine_code_dispose(&mc);
  }
}

/* 2. AirVar RAW / WAR / WAW hazard preservation + memory alias barrier test. */
static void test_hazards_and_memory_barriers(void) {
  AirVar vars[2] = {{.type = AIR_I64}, {.type = AIR_I64}};
  AirValue v[] = {
    /* 0: ptr arg0, 1: val arg1 */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_I64, .imm = 1},
    /* var0 = arg1; t1 = var0; var0 = t1 + 10; t2 = var0 (RAW + WAR + WAW) */
    {.op = AIR_VSET, .type = AIR_I64, .a = 1, .imm = 0},           /* 2 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0},                   /* 3 */
    {.op = AIR_IMM,  .type = AIR_I64, .imm = 10},                  /* 4 */
    {.op = AIR_ADD,  .type = AIR_I64, .a = 3, .b = 4},             /* 5 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 5, .imm = 0},           /* 6 */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0},                   /* 7 */
    /* Memory RAW/WAR/WAW through pointer arg0:
     * *ptr = t1; m1 = *ptr; *ptr = t2; m2 = *ptr */
    {.op = AIR_STORE, .type = AIR_I64, .a = 0, .b = 3, .aux = 8},  /* 8 */
    {.op = AIR_LOAD,  .type = AIR_I64, .a = 0, .aux = 8},          /* 9 */
    {.op = AIR_STORE, .type = AIR_I64, .a = 0, .b = 7, .aux = 8},  /* 10 */
    {.op = AIR_LOAD,  .type = AIR_I64, .a = 0, .aux = 8},          /* 11 */
    /* Return m1 * 100 + m2 */
    {.op = AIR_IMM,  .type = AIR_I64, .imm = 100},                 /* 12 */
    {.op = AIR_MUL,  .type = AIR_I64, .a = 9, .b = 12},            /* 13 */
    {.op = AIR_ADD,  .type = AIR_I64, .a = 13, .b = 11},           /* 14 */
  };
  AirBlock blk = {.start = 0, .end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 14};
  uint8_t pf64[2] = {0, 0};
  uint32_t counts[1] = {50};
  AirFunction f = {
    .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
    .block = &blk, .nb = 1, .bcap = 1,
    .vars = vars, .nvars = 2, .varcap = 2,
    .param_f64 = pf64, .argc = 2, .is_aot = 1,
    .block_counts = counts
  };

#if defined(__linux__) && defined(__x86_64__)
  size_t sz_off = 0, sz_full = 0;
  int64_t (*fn_off)(int64_t *, int64_t) =
      (int64_t (*)(int64_t *, int64_t))compile_x64_exec(&f, AIR_SCHED_MODE_OFF, &sz_off, NULL);
  int64_t (*fn_full)(int64_t *, int64_t) =
      (int64_t (*)(int64_t *, int64_t))compile_x64_exec(&f, AIR_SCHED_MODE_FULL, &sz_full, NULL);
  int64_t cell1 = 0, cell2 = 0;
  int64_t r1 = fn_off(&cell1, 7);
  int64_t r2 = fn_full(&cell2, 7);
  /* m1 = 7, m2 = 17 => 7 * 100 + 17 = 717; final *ptr = 17 */
  assert(r1 == 717 && r2 == 717);
  assert(cell1 == 17 && cell2 == 17);
  assert(munmap((void *)fn_off, sz_off) == 0);
  assert(munmap((void *)fn_full, sz_full) == 0);
#endif
}

/* A native prefetch has one address dependency, but cannot publish a
 * pointer, kill alias facts, or fence ordinary architectural memory. */
static void test_prefetch_effect(void) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},
    {.op=AIR_PREFETCH,.type=AIR_U64,.a=0,.aux=3},
    {.op=AIR_PREFETCH,.type=AIR_U64,.a=1,.aux=7},
    {.op=AIR_IMM,.type=AIR_U64,.imm=23},
    {.op=AIR_STORE,.type=AIR_U64,.a=1,.b=4,.aux=8},
    {.op=AIR_LOAD,.type=AIR_U64,.a=1,.aux=8},
    {.op=AIR_STORE,.type=AIR_U64,.a=0,.b=6,.aux=8},
    {.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8},
  };
  AirBlock b={.start=0,.end=AIR_ARRAY_COUNT(v),.exit=AIR_RET,.result=8};
  uint8_t abi[1]={0}, restrict_arg[1]={1};
  AirFunction f={.v=v,.nv=AIR_ARRAY_COUNT(v),.block=&b,.nb=1,.argc=1,.param_f64=abi,.param_restrict=restrict_arg,
                 .frame_size=8,.is_aot=1,.cir_frame_private=1};
  assert(air_valid(&f));
  assert(air_mode_arity(AIR_PREFETCH, 0)==1 && air_mode_has_side_effect(AIR_PREFETCH, 0));
  assert(!air_value_memory_barrier(&f,&v[2]));
  AirAaFacts facts={0};
  assert(air_aa_facts_build(&f,&facts));
  assert(facts.frame_no_escape && facts.value_root[0] &&
         facts.root_clean[facts.value_root[0]-1]);
  air_aa_facts_dispose(&facts);
  const AirTarget targets[]={AIR_TARGET_X64_SYSV,AIR_TARGET_X64_WIN64,
                            AIR_TARGET_AARCH64,AIR_TARGET_RV64};
  for (unsigned i=0;i<AIR_ARRAY_COUNT(targets);++i) {
    AirMachineCode mc={0};
    assert(air_compile_copy(targets[i],&f,&mc));
    air_machine_code_dispose(&mc);
  }
#if defined(__linux__) && defined(__x86_64__)
  for (unsigned i=0;i<2;++i) {
    size_t sz=0;
    int64_t (*fn)(int64_t *)=(int64_t (*)(int64_t *))
        compile_x64_exec(&f,i?AIR_SCHED_MODE_FULL:AIR_SCHED_MODE_OFF,&sz,NULL);
    int64_t cell=0;
    assert(fn(&cell)==23 && cell==23);
    assert(!munmap((void *)fn,sz));
  }
#endif
}

/* 3. PGO gating: cold block (count == 0 with entry > 0) must be skipped;
 * hot block must be scheduled. */
static void test_pgo_gating(void) {
  AirValue v[] = {
    /* block 0 (entry, count=100): branch on arg0 */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},  /* 0 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},  /* 1 */
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 1, .aux = AIR_CC_EQ}, /* 2 */
    /* block 1 (cold, count=0): 6 ops */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},  /* 3 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 3},  /* 4 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 5},  /* 5 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 3, .b = 4}, /* 6 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 6, .b = 5}, /* 7 */
    /* block 2 (hot, count=500): 6 ops */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},  /* 8 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 7},  /* 9 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 11}, /* 10 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 8, .b = 9}, /* 11 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 11, .b = 10}, /* 12 */
  };
  AirBlock blks[3] = {
    {.start = 0, .end = 3, .exit = AIR_JNZ, .target = 2, .result = 2},
    {.start = 3, .end = 8, .exit = AIR_RET, .result = 7},
    {.start = 8, .end = 13, .exit = AIR_RET, .result = 12},
  };
  uint8_t pf64[1] = {0};
  uint32_t counts[3] = {100, 0, 500};
  AirFunction f = {
    .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
    .block = blks, .nb = 3, .bcap = 3,
    .param_f64 = pf64, .argc = 1,
    .block_counts = counts
  };
  AirSchedStats st = {0};
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &st));
  assert(air_valid(&f));
  assert(st.blocks_pgo_skipped == 1);
  assert(st.blocks_scheduled == 1);
  assert(st.blocks_hot == 1);
}

/* Without PGO or AOT, blocks_hot observes the lexical backedge mask.
 * Make only the selected block long enough to schedule so its individual
 * bit (not just the total population) has a public-path oracle. */
static void check_loop_mask(const AirBlock *shape, unsigned n) {
  enum { CAP = 257 };
  assert(n && n <= CAP);
  uint8_t expected[CAP] = {0};
  for (unsigned i = 0; i < n; ++i)
    if (shape[i].exit == AIR_JMP || shape[i].exit == AIR_JNZ)
      for (unsigned j = shape[i].target; j <= i; ++j) expected[j] = 1;

  for (unsigned probe = 0; probe < n; ++probe) {
    AirBlock blocks[CAP];
    AirValue values[CAP + 3];
    unsigned nv = 0;
    for (unsigned i = 0; i < n; ++i) {
      blocks[i] = shape[i];
      blocks[i].start = nv;
      unsigned len = i == probe ? 4 : 1;
      for (unsigned j = 0; j < len; ++j)
        values[nv++] = (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=j};
      blocks[i].end = nv;
      blocks[i].result = nv - 1;
      if (blocks[i].exit == AIR_JMPI)
        values[nv-1] = (AirValue){.op=AIR_LADDR, .type=AIR_U64, .imm=0};
    }
    AirSwitch sw = {.default_block=0};
    AirFunction f = {.v=values, .nv=nv, .vcap=nv, .block=blocks, .nb=n, .bcap=n,
                     .switches=&sw, .nswitches=1, .switchcap=1};
    AirSchedStats st;
    assert(air_valid(&f));
    assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FAST, &st));
    assert(st.blocks_scheduled == 1 && st.blocks_hot == expected[probe]);
  }
}

static void test_loop_mask(void) {
  AirBlock b[257] = {0};
  b[0].exit = AIR_RET;
  check_loop_mask(b, 1);
  b[0].exit = AIR_JMP; /* self-loop on entry */
  check_loop_mask(b, 1);
  for (unsigned i = 0; i < 257; ++i) b[i] = (AirBlock){.exit=AIR_RET};
  b[0] = (AirBlock){.exit=AIR_JMP, .target=5};   /* forward, not hot */
  b[4] = (AirBlock){.exit=AIR_JNZ, .target=2};
  b[7] = (AirBlock){.exit=AIR_JMP, .target=3};   /* crossing */
  b[8] = (AirBlock){.exit=AIR_JNZ, .target=2};   /* containing */
  b[10] = (AirBlock){.exit=AIR_JMPI};             /* not a direct backedge */
  b[11] = (AirBlock){.exit=AIR_SWITCH};           /* table index, not target */
  b[255] = (AirBlock){.exit=AIR_JMP, .target=255};
  check_loop_mask(b, 256); /* stack/heap boundary and two disjoint ranges */
  b[256] = (AirBlock){.exit=AIR_JMP, .target=253};
  check_loop_mask(b, 257);

  uint32_t seed = 0x7aac4c77u;
  for (unsigned trial = 0; trial < 64; ++trial) {
    unsigned n = 2 + trial % 32;
    for (unsigned i = 0; i < n; ++i) {
      seed = seed * 1664525u + 1013904223u;
      AirExit op = (AirExit)(seed % AIR_EXIT_COUNT);
      if (i + 1 == n && (op == AIR_NEXT || op == AIR_JNZ)) op = AIR_JMP;
      b[i] = (AirBlock){.exit=op, .target=op == AIR_SWITCH ? 0 : (seed >> 8) % n};
    }
    check_loop_mask(b, n);
  }
}

/* 4. Strict safety guard: nasms > 0 or npins > 0 MUST bypass scheduling. */
static void test_can_schedule_bypass(void) {
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1},
    {.op = AIR_IMM, .type = AIR_I64, .imm = 2},
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1},
    {.op = AIR_MUL, .type = AIR_I64, .a = 3, .b = 2},
  };
  AirBlock blk = {.start = 0, .end = 5, .exit = AIR_RET, .result = 4};
  uint8_t pf64[1] = {0};
  AirFunction f = {
    .v = v, .nv = 5, .vcap = 5,
    .block = &blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 1, .is_aot = 1
  };
  AirValue snapshot[5];
  memcpy(snapshot, v, sizeof v);

  /* Case A: npins > 0 */
  f.npins = 1;
  f.pin_regs[0] = 3;
  assert(!air_can_schedule(&f));
  AirSchedStats st = {0};
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &st));
  assert(st.blocks_scheduled == 0 && st.blocks_reordered == 0);
  assert(memcmp(v, snapshot, sizeof v) == 0);

  /* Case B: nasms > 0 */
  f.npins = 0;
  AirRawAsm raw = {0};
  f.asms = &raw;
  f.nasms = 1;
  assert(!air_can_schedule(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &st));
  assert(st.blocks_scheduled == 0 && st.blocks_reordered == 0);
  assert(memcmp(v, snapshot, sizeof v) == 0);
}

/* Closed label markers are block-entry anchors, not arbitrary asm.
 * The remainder of each block is independently safe to schedule. */
static void test_closed_label_schedule(void) {
  for (unsigned variant=0; variant<7; ++variant) {
    AirRawAsm asms[1]={{.x64_fragment=AIR_X64_FRAGMENT_ELF_LABEL,.nrelocs=1}};
    AirValue v[]={
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_RAW_ASM,.type=AIR_U64,.imm=AIR_X64_CLOSED_LABEL_MARK},
      {.op=AIR_ARG,.type=AIR_U64},
      {.op=AIR_IMM,.type=AIR_U64,.imm=0},
      {.op=AIR_SUB,.type=AIR_U64,.a=2,.b=3},
      {.op=AIR_SUB,.type=AIR_U64,.a=4,.b=3},
      {.op=AIR_IMM,.type=AIR_U64,.imm=9},
      {.op=AIR_ADD,.type=AIR_U64,.a=5,.b=6},
    };
    AirBlock b[]={{.end=1,.exit=AIR_JMPI,.result=0},
                  {.start=1,.end=8,.exit=AIR_RET,.result=7}};
    AirFunction f={.v=v,.nv=8,.block=b,.nb=2,.argc=1,.asms=asms,.nasms=1,
      .is_aot=1,.x64_opt_flags=AIR_X64_OPT_LABEL_SCHED};
    if(variant==1)f.x64_opt_flags=0;
    if(variant==2)v[1].imm=AIR_X64_GRAPH_LABEL_MARK;
    if(variant==3)f.is_aot=0;
    if(variant==4)f.has_setjmp=1;
    if(variant==5){v[1]=(AirValue){.op=AIR_NOP};v[3]=(AirValue){
      .op=AIR_RAW_ASM,.type=AIR_U64,.imm=AIR_X64_CLOSED_LABEL_MARK};
      v[4].b=2;v[5].b=4;}
    if(variant==6)v[1].imm=AIR_X64_CLOSED_GRAPH_LABEL_MARK;
    AirValue old[8];memcpy(old,v,sizeof v);
    AirSchedStats st={0};
    assert(air_valid(&f));
    assert(!air_can_schedule(&f));
    assert(air_schedule(&f,NULL,AIR_TARGET_X64_SYSV,AIR_SCHED_MODE_EGRAPH,&st));
    assert(air_valid(&f));
    if(variant==0||variant==6){
      assert(st.blocks_scheduled==1&&st.egraph_rewrites>0);
      assert(v[b[1].start].op==AIR_RAW_ASM&&v[b[1].start].imm==old[1].imm);
    }else{
      assert(!st.blocks_scheduled&&!st.egraph_rewrites);
      assert(!memcmp(v,old,sizeof v));
    }
  }
}

/* Heap-backed certificate storage for tests (variable-sized in production). */
typedef struct {
  AirCirHazardCertificate cert;
  uint64_t preds[AIR_CERT_MAX_NODES];
  uint64_t reach[AIR_CERT_MAX_NODES];
  uint32_t ids[AIR_CERT_MAX_NODES];
  uint64_t fps[AIR_CERT_MAX_NODES];
} TestCert;

static void test_cert_init(TestCert *tc, const AirValue *v,
                           const unsigned *ids, unsigned count) {
  memset(tc, 0, sizeof *tc);
  tc->cert.preds = tc->preds;
  tc->cert.reach = tc->reach;
  tc->cert.air_ids = tc->ids;
  tc->cert.air_fps = tc->fps;
  tc->cert.count = count;
  for (unsigned i = 0; i < count; ++i) {
    tc->ids[i] = ids[i];
    tc->fps[i] = air_value_fingerprint(&v[ids[i]]);
  }
}

/* 5b. Shared CIR hazard certificate: a conservative memory edge is dropped
 * only when the certificate proves the AIR values independent. */
static void test_cir_hazard_certificate(void) {
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},                    /* 0: ptr p */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 5},                    /* 1 */
    {.op = AIR_STORE, .type = AIR_I64, .a = 0, .b = 1, .aux = 8},   /* 2: *p = 5 */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},                    /* 3: ptr q */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 9},                    /* 4 */
    {.op = AIR_STORE, .type = AIR_I64, .a = 3, .b = 4, .aux = 8},   /* 5: *q = 9 */
    {.op = AIR_LOAD, .type = AIR_I64, .a = 3, .aux = 8},           /* 6: load *q */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 3},                    /* 7 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 6, .b = 7},              /* 8 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 8, .b = 6},              /* 9 */
  };
  AirBlock blk = {.start = 0, .end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 9};
  uint8_t pf64[2] = {0, 0};
  AirFunction base = {
    .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
    .block = &blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 2, .is_aot = 1,
  };
  AirSchedTarget t = air_sched_target_default(AIR_TARGET_RV64);
  AirValue work[AIR_ARRAY_COUNT(v)];
  uint32_t counts[1] = {100};

  /* Without a certificate the *p store and the *q load are conservatively
   * ordered (two non-frame memory operations that may alias). */
  AirSchedStats st_off = {0};
  memcpy(work, v, sizeof v);
  AirFunction f1 = base;
  f1.v = work;
  f1.block_counts = counts;
  assert(air_schedule_with_target(&f1, NULL, &t, AIR_SCHED_MODE_FULL, &st_off));
  assert(st_off.cert_edges_skipped == 0);

  /* The certificate maps store (AIR 2) and load (AIR 6) with no path between
   * them, so that one conservative edge is dropped. */
  unsigned cert_ids[2] = {2, 6}; /* store through p, load through q */
  TestCert tc;
  test_cert_init(&tc, v, cert_ids, 2);
  AirSchedStats st_on = {0};
  memcpy(work, v, sizeof v);
  AirFunction f2 = base;
  f2.v = work;
  f2.block_counts = counts;
  t.hazard_certs = &tc.cert;
  t.nhazard_certs = 1;
  assert(air_schedule_with_target(&f2, NULL, &t, AIR_SCHED_MODE_FULL, &st_on));
  assert(st_on.cert_edges_skipped >= 1);

  /* A certificate that keeps a path between the values must not release the
   * edge (slot 0 must precede slot 1). */
  TestCert dep;
  test_cert_init(&dep, v, cert_ids, 2);
  dep.reach[1] = 1u;
  AirSchedStats st_dep = {0};
  memcpy(work, v, sizeof v);
  AirFunction f3 = base;
  f3.v = work;
  f3.block_counts = counts;
  t.hazard_certs = &dep.cert;
  assert(air_schedule_with_target(&f3, NULL, &t, AIR_SCHED_MODE_FULL, &st_dep));
  assert(st_dep.cert_edges_skipped == 0);

  /* Revalidation: if the AIR value changed after the certificate was built,
   * the proof is rejected and the edge is kept. */
  TestCert stale;
  test_cert_init(&stale, v, cert_ids, 2);
  memcpy(work, v, sizeof v);
  work[6].a = 0; /* load address rewritten */
  AirFunction f4 = base;
  f4.v = work;
  f4.block_counts = counts;
  AirSchedStats st_stale = {0};
  t.hazard_certs = &stale.cert;
  assert(air_schedule_with_target(&f4, NULL, &t, AIR_SCHED_MODE_FULL, &st_stale));
  assert(st_stale.cert_edges_skipped == 0);

#if defined(__linux__) && defined(__x86_64__)
  /* Oracle check: scheduled code with and without the certificate must
   * compute the same result and leave the same memory behind. */
  size_t sz_a = 0, sz_b = 0;
  unsigned sp_a = 0, sp_b = 0;
  int64_t (*fn_a)(int64_t *, int64_t *) =
      (int64_t (*)(int64_t *, int64_t *))compile_x64_exec(&base, AIR_SCHED_MODE_FULL, &sz_a, &sp_a);
  int64_t (*fn_b)(int64_t *, int64_t *) =
      (int64_t (*)(int64_t *, int64_t *))compile_x64_exec_impl(&base, AIR_SCHED_MODE_FULL, &sz_b, &sp_b, &tc.cert);
  int64_t cell_a = 0, cell_b = 0, q_a = 0, q_b = 0;
  int64_t r_a = fn_a(&cell_a, &q_a), r_b = fn_b(&cell_b, &q_b);
  assert(r_a == 36 && r_b == 36);
  assert(cell_a == 5 && cell_b == 5);
  assert(q_a == 9 && q_b == 9);
  /* Here the released edge does not change the chosen order, so the emitted
   * machine code stays identical: no pessimization from the certificate. */
  assert(sz_a == sz_b);
  assert(memcmp((void *)fn_a, (void *)fn_b, sz_a) == 0);
  assert(munmap((void *)fn_a, sz_a) == 0);
  assert(munmap((void *)fn_b, sz_b) == 0);
#endif
}

/* 5c. Measured win: many ready candidates plus one false alias. The store
 * through p is conservatively ordered before every load through q; the
 * certificate proves the pairs independent, the chosen order changes and the
 * estimated critical path shrinks. --no-air-sched-hazard-cert is the same
 * control at the C frontend (no certificate is attached there). */
typedef struct {
  AirValue v[80];
  AirBlock blk;
  AirFunction f;
  uint32_t counts[1];
  uint8_t pf64[2];
  unsigned store, loads[20], nv;
} CertWinFixture;

static void cert_win_build(CertWinFixture *fx, int nchain) {
  AirValue *v = fx->v;
  unsigned n = 0;
  v[n++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0}; /* p */
  v[n++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 1}; /* q */
  v[n++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 7};
  fx->store = n;
  v[n++] = (AirValue){.op = AIR_STORE, .type = AIR_I64, .a = 0, .b = 2, .aux = 8};
  for (int i = 0; i < nchain; i++) {
    unsigned ld = n, mul;
    fx->loads[i] = ld;
    v[n++] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = 1, .aux = 8};
    mul = n;
    v[n++] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = ld, .b = 2};
    v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = mul, .b = ld};
  }
  unsigned acc = fx->loads[0] + 2;
  for (int i = 1; i < nchain; i++) {
    v[n++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc, .b = fx->loads[i] + 2};
    acc = n - 1;
  }
  fx->nv = n;
  fx->blk = (AirBlock){.start = 0, .end = n, .exit = AIR_RET, .result = acc};
  fx->counts[0] = 100;
  fx->f = (AirFunction){.v = fx->v, .nv = n, .vcap = 80, .block = &fx->blk,
                        .nb = 1, .bcap = 1, .param_f64 = fx->pf64, .argc = 2,
                        .is_aot = 1};
}

static unsigned cert_win_position(const AirFunction *f, unsigned op) {
  for (unsigned i = 0; i < f->nv; i++)
    if (f->v[i].op == op) return i;
  return UINT32_MAX;
}

static void test_cir_hazard_certificate_win(void) {
  CertWinFixture fx = {0};
  cert_win_build(&fx, 12);
  unsigned win_ids[1 + 12];
  win_ids[0] = fx.store;
  for (int i = 0; i < 12; i++) win_ids[1 + i] = fx.loads[i];
  TestCert win;
  test_cert_init(&win, fx.v, win_ids, 1 + 12);

  AirSchedTarget t = air_sched_target_default(AIR_TARGET_RV64);
  AirSchedStats st_ctrl = {0}, st_cert = {0};
  AirValue work_c[80], work_w[80];

  AirBlock blk_c = fx.blk, blk_w = fx.blk;
  memcpy(work_c, fx.v, fx.nv * sizeof *work_c);
  AirFunction fc = fx.f;
  fc.v = work_c;
  fc.block = &blk_c;
  assert(air_schedule_with_target(&fc, NULL, &t, AIR_SCHED_MODE_FAST, &st_ctrl));
  assert(st_ctrl.cert_edges_skipped == 0 && st_ctrl.apter64_regions == 1);

  memcpy(work_w, fx.v, fx.nv * sizeof *work_w);
  AirFunction fw = fx.f;
  fw.v = work_w;
  fw.block = &blk_w;
  t.hazard_certs = &win.cert;
  t.nhazard_certs = 1;
  assert(air_schedule_with_target(&fw, NULL, &t, AIR_SCHED_MODE_FAST, &st_cert));
  assert(st_cert.cert_edges_skipped >= 12 && st_cert.apter64_regions == 1);
  /* Measured effect: the false-alias edge no longer constrains the order. */
  /* CSR window (> 64 values) consumes the same certificate. */
  CertWinFixture big = {0};
  cert_win_build(&big, 16);
  big.f.block_counts = big.counts; /* hot block: bidirectional, CSR window */
  unsigned big_ids[1 + 16];
  big_ids[0] = big.store;
  for (int i = 0; i < 16; i++) big_ids[1 + i] = big.loads[i];
  TestCert bcert;
  test_cert_init(&bcert, big.v, big_ids, 1 + 16);
  AirSchedStats b_ctrl = {0}, b_cert = {0};
  AirBlock bblk_c = big.blk, bblk_w = big.blk;
  memcpy(work_c, big.v, big.nv * sizeof *work_c);
  AirFunction bc = big.f;
  bc.v = work_c;
  bc.block = &bblk_c;
  t.hazard_certs = NULL;
  t.nhazard_certs = 0;
  assert(air_schedule_with_target(&bc, NULL, &t, AIR_SCHED_MODE_FULL, &b_ctrl));
  assert(b_ctrl.csr_regions == 1 && b_ctrl.cert_edges_skipped == 0);
  memcpy(work_w, big.v, big.nv * sizeof *work_w);
  AirFunction bw = big.f;
  bw.v = work_w;
  bw.block = &bblk_w;
  t.hazard_certs = &bcert.cert;
  t.nhazard_certs = 1;
  assert(air_schedule_with_target(&bw, NULL, &t, AIR_SCHED_MODE_FULL, &b_cert));
  assert(b_cert.csr_regions == 1 && b_cert.cert_edges_skipped >= 16);
  assert(b_cert.crit_cycles_after < b_ctrl.crit_cycles_after);

#if defined(__linux__) && defined(__x86_64__)
  /* Oracle: both schedules execute and compute the same value and memory. */
  size_t sz_a = 0, sz_b = 0;
  unsigned sp_a = 0, sp_b = 0;
  int64_t (*fn_a)(int64_t *, int64_t *) =
      (int64_t (*)(int64_t *, int64_t *))compile_x64_exec(&fx.f, AIR_SCHED_MODE_FAST, &sz_a, &sp_a);
  int64_t (*fn_b)(int64_t *, int64_t *) =
      (int64_t (*)(int64_t *, int64_t *))compile_x64_exec_impl(&fx.f, AIR_SCHED_MODE_FAST, &sz_b, &sp_b, &win.cert);
  int64_t p_a = 0, p_b = 0, q_a = 5, q_b = 5;
  assert(fn_a(&p_a, &q_a) == fn_b(&p_b, &q_b));
  assert(p_a == 7 && p_b == 7);
  assert(munmap((void *)fn_a, sz_a) == 0);
  assert(munmap((void *)fn_b, sz_b) == 0);
#endif
}

/* These legal bit-vector offsets would overflow signed host negation or
 * addition. Keep this test in sanitizer builds as well as native builds. */
static void test_affine_offset_wraparound(void) {
  const uint64_t hi = UINT64_C(1) << 63;
  const struct { AirType ty; AirOp inner, outer; uint64_t c1, c2, offset; } cases[] = {
    {AIR_U64, AIR_SUB, AIR_ADD, hi, 11, hi + 11},
    {AIR_I64, AIR_ADD, AIR_SUB, 11, hi, hi + 11},
    {AIR_U64, AIR_SUB, AIR_ADD, 1, hi, hi - 1},
    {AIR_I64, AIR_SUB, AIR_SUB, hi - 1, 2, hi - 1},
    {AIR_U32, AIR_ADD, AIR_SUB, UINT32_MAX, UINT32_C(0x80000000), INT32_MAX},
    {AIR_I32, AIR_SUB, AIR_ADD, 1, UINT32_C(0x80000000)+1, UINT64_C(0xffffffff80000000)}
  };
  for (unsigned i = 0; i < AIR_ARRAY_COUNT(cases); ++i) {
    AirType ty = cases[i].ty;
    AirValue v[] = {
      {.op=AIR_ARG,.type=ty}, {.op=AIR_IMM,.type=ty,.imm=cases[i].c1},
      {.op=cases[i].inner,.type=ty,.a=0,.b=1},
      {.op=AIR_IMM,.type=ty,.imm=cases[i].c2},
      {.op=cases[i].outer,.type=ty,.a=2,.b=3}
    };
    AirBlock b = {.end=5,.exit=AIR_RET,.result=4};
    uint8_t pf[] = {0};
    uint32_t counts[] = {100};
    AirFunction f = {.v=v,.nv=5,.vcap=5,.block=&b,.nb=1,.bcap=1,
                     .param_f64=pf,.argc=1,.is_aot=1,.block_counts=counts};
    AirSchedStats stats = {0};
    assert(air_valid(&f));
    assert(air_schedule(&f,NULL,AIR_TARGET_X64_SYSV,AIR_SCHED_MODE_EGRAPH,&stats));
    assert(stats.egraph_rewrites && air_valid(&f));
    const AirValue *add = &f.v[b.result];
    assert(add->op == AIR_ADD);
    unsigned k = f.v[add->a].op == AIR_IMM ? add->a : add->b;
    unsigned arg = k == add->a ? add->b : add->a;
    assert(f.v[arg].op == AIR_ARG && f.v[k].op == AIR_IMM);
    assert(f.v[k].imm == cases[i].offset);
  }
}

/* 5. E-graph equality saturation: tree-height balancing, strength reduction
 * (mul by pow2 -> shl), constant reassociation, and distributive factoring
 * (a*c + b*c -> (a+b)*c), plus Apter-64 fast-path verification & x64 parity. */
static void test_egraph_saturation_and_apter64(void) {
  /* Expression: ((a * 8) + (b * 8)) + ((c + 10) + 20) + (d + e)
   * E-graph should rewrite:
   *   - a*8 -> a<<3, b*8 -> b<<3 (or factor (a+b)*8 -> (a+b)<<3!)
   *   - (c+10)+20 -> c+30
   *   - balance the addition chain for shorter critical path. */
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0}, /* 0: a */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 1}, /* 1: b */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 2}, /* 2: c */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 3}, /* 3: d */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 4}, /* 4: e */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 8}, /* 5 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 0, .b = 5}, /* 6: a*8 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 1, .b = 5}, /* 7: b*8 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 6, .b = 7}, /* 8: a*8 + b*8 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 10},      /* 9 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 2, .b = 9}, /* 10: c + 10 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 20},      /* 11 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 10, .b = 11}, /* 12: (c+10)+20 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 8, .b = 12},  /* 13 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 13, .b = 3},  /* 14 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 14, .b = 4},  /* 15 */
  };
  AirBlock blk = {.start = 0, .end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 15};
  uint8_t pf64[5] = {0, 0, 0, 0, 0};
  uint32_t counts[1] = {100};
  AirFunction f = {
    .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
    .block = &blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 5, .is_aot = 1,
    .block_counts = counts
  };

  AirValue vc[AIR_ARRAY_COUNT(v)];
  AirBlock bc = blk;
  memcpy(vc, v, sizeof v);
  AirFunction fc = f;
  fc.v = vc;
  fc.block = &bc;
  AirSchedStats st = {0};
  assert(air_valid(&fc));
  assert(air_schedule(&fc, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &st));
  assert(air_valid(&fc));
  assert(st.egraph_rewrites > 0);
  assert(st.apter64_regions == 1 && st.csr_regions == 0);

#if defined(__linux__) && defined(__x86_64__)
  size_t sz_off = 0, sz_eg = 0;
  int64_t (*fn_off)(int64_t, int64_t, int64_t, int64_t, int64_t) =
      (int64_t (*)(int64_t, int64_t, int64_t, int64_t, int64_t))compile_x64_exec(&f, AIR_SCHED_MODE_OFF, &sz_off, NULL);
  int64_t (*fn_eg)(int64_t, int64_t, int64_t, int64_t, int64_t) =
      (int64_t (*)(int64_t, int64_t, int64_t, int64_t, int64_t))compile_x64_exec(&f, AIR_SCHED_MODE_EGRAPH, &sz_eg, NULL);
  for (int64_t i = -10; i <= 10; i++) {
    int64_t a = i * 3, b = i * 7 - 2, c = i * 11 + 5, d = i * 13, e = i * 17 + 1;
    int64_t want = ((a * 8) + (b * 8)) + ((c + 10) + 20) + d + e;
    assert(fn_off(a, b, c, d, e) == want);
    assert(fn_eg(a, b, c, d, e) == want);
  }
  assert(munmap((void *)fn_off, sz_off) == 0);
  assert(munmap((void *)fn_eg, sz_eg) == 0);
#endif
}

/* The last node uses bit 63. Two uses in one instruction consume one
 * distinct SSA value, so each step peaks at just the input and result. */
static void test_apter64_repeated_operand(void) {
  for (int mode = AIR_SCHED_MODE_FAST; mode <= AIR_SCHED_MODE_FULL; ++mode) {
    AirValue v[64] = {{.op = AIR_ARG, .type = AIR_I64, .imm = 0}};
    for (unsigned i = 1; i < 64; ++i)
      v[i] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = i - 1, .b = i - 1};
    AirBlock block = {.start = 0, .end = 64, .exit = AIR_RET, .result = 63};
    uint8_t param_f64[1] = {0};
    AirFunction f = {.v = v, .nv = 64, .vcap = 64, .block = &block, .nb = 1,
                     .bcap = 1, .argc = 1, .param_f64 = param_f64, .is_aot = 1};
    AirSchedTarget target = air_sched_target_default(AIR_TARGET_X64_SYSV);
    target.gpr_limit = 1;
    AirSchedStats st;
    assert(air_schedule_with_target(&f, NULL, &target, (AirSchedMode)mode, &st));
    assert(air_valid(&f));
    assert(st.apter64_regions == 1 && st.csr_regions == 0);
    assert(st.peak_gpr_before == 2 && st.peak_gpr_after == 2);
    for (unsigned i = 1; i < 64; ++i)
      assert(v[i].a == i - 1 && v[i].b == i - 1);
  }
}

/* 7. 64-node vs 65-node Apter-64 / CSR boundary differential test.
 * Both blocks encode the exact same 14-load + reduction + WAR/WAW + mem_units
 * DAG (padded to 64 vs 65 ops via an extra AirVar round-trip / chain node) and
 * must produce identical before/after peak GPR and critical-cycle metrics. */
static void test_apter64_vs_csr_boundary_differential(void) {
  AirValue v64[128], v65[128];
  unsigned n64 = 0, n65 = 0;

  for (int pass = 0; pass < 2; pass++) {
    AirValue *v = pass == 0 ? v64 : v65;
    unsigned nv = 0;
    v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0}; /* 0: ptr */
    v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1}; /* 1: val */
    unsigned load_id[10];
    for (unsigned i = 0; i < 10; i++) {
      unsigned off = nv;
      v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = (uint64_t)(i * 8)};
      unsigned addr = nv;
      v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = 0, .b = off};
      load_id[i] = nv;
      v[nv++] = (AirValue){.op = AIR_LOAD, .type = AIR_I64, .a = addr, .aux = 8};
    }
    /* Now nv == 32. Add 10*(imm+mul+add) - 3 = 27 -> 59 ops. */
    unsigned acc = load_id[0];
    for (unsigned i = 1; i < 10; i++) {
      unsigned c = nv;
      v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = (uint64_t)(i + 2)};
      unsigned prod = nv;
      v[nv++] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = load_id[i], .b = c};
      unsigned next = nv;
      v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc, .b = prod};
      acc = next;
    }
    /* nv == 59. Add a 5-op tail (imm, store/load WAR? no, imm+add+imm+add+add = 64)
     * vs 6-op tail (imm+add+imm+add+add+add = 65). */
    unsigned k1 = nv;
    v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 7}; /* 59 */
    unsigned t1 = nv;
    v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc, .b = k1}; /* 60 */
    unsigned k2 = nv;
    v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 11}; /* 61 */
    unsigned t2 = nv;
    v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = t1, .b = k2}; /* 62 */
    unsigned t3 = nv;
    v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = t2, .b = 1}; /* 63 */
    if (pass == 1) {
      unsigned t4 = nv;
      v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = t3, .b = 1}; /* 64 */
      t3 = t4;
    }
    if (pass == 0) n64 = nv;
    else n65 = nv;
  }
  assert(n64 == 64 && n65 == 65);

  AirBlock b64 = {.start = 0, .end = 64, .exit = AIR_RET, .result = 63};
  AirBlock b65 = {.start = 0, .end = 65, .exit = AIR_RET, .result = 64};
  uint8_t pf64[2] = {0, 0};
  uint32_t counts[1] = {100};
  AirFunction f64 = {
    .v = v64, .nv = 64, .vcap = 128, .block = &b64, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 2, .is_aot = 1, .block_counts = counts
  };
  AirFunction f65 = {
    .v = v65, .nv = 65, .vcap = 128, .block = &b65, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 2, .is_aot = 1, .block_counts = counts
  };

  AirSchedTarget tgt = air_sched_target_default(AIR_TARGET_RV64);
  tgt.gpr_limit = 5;
  /* A) Top-down FAST mode with 64 vs 65 (extra tail ADD): exact +1 cycle diff. */
  {
    AirValue v64c[128], v65c[128];
    AirBlock b64c = b64, b65c = b65;
    memcpy(v64c, v64, n64 * sizeof *v64);
    memcpy(v65c, v65, n65 * sizeof *v65);
    AirFunction fc64 = f64, fc65 = f65;
    fc64.v = v64c; fc64.block = &b64c;
    fc65.v = v65c; fc65.block = &b65c;
    AirSchedStats s64 = {0}, s65 = {0};
    assert(air_schedule_with_target(&fc64, NULL, &tgt, AIR_SCHED_MODE_FAST, &s64));
    assert(air_schedule_with_target(&fc65, NULL, &tgt, AIR_SCHED_MODE_FAST, &s65));
    assert(air_valid(&fc64) && air_valid(&fc65));
    assert(s64.apter64_regions == 1 && s64.csr_regions == 0);
    assert(s65.apter64_regions == 0 && s65.csr_regions == 1);
    assert(s64.peak_gpr_before == s65.peak_gpr_before);
    assert(s64.peak_gpr_after == s65.peak_gpr_after);
    assert(s65.crit_cycles_before == s64.crit_cycles_before + 1);
    assert(s65.crit_cycles_after == s64.crit_cycles_after + 1);
  }

  /* B) Bidirectional FULL mode: verify identical pressure reduction and parity
   * across the 64-vs-65 boundary. */
  AirSchedStats st64 = {0}, st65 = {0};
  assert(air_valid(&f64) && air_valid(&f65));
  assert(air_schedule_with_target(&f64, NULL, &tgt, AIR_SCHED_MODE_FULL, &st64));
  assert(air_schedule_with_target(&f65, NULL, &tgt, AIR_SCHED_MODE_FULL, &st65));
  assert(air_valid(&f64) && air_valid(&f65));

  assert(st64.apter64_regions == 1 && st64.csr_regions == 0);
  assert(st65.apter64_regions == 0 && st65.csr_regions == 1);
  assert(st64.peak_gpr_before == st65.peak_gpr_before);
  assert(st64.peak_gpr_after == st65.peak_gpr_after);
  assert(st64.peak_gpr_after < st64.peak_gpr_before);
  assert(st65.crit_cycles_before == st64.crit_cycles_before + 1);

#if defined(__linux__) && defined(__x86_64__)
  /* Rebuild clean copies for live execution parity. */
  size_t sz64 = 0, sz65 = 0;
  int64_t (*fn64)(const int64_t *, int64_t) =
      (int64_t (*)(const int64_t *, int64_t))compile_x64_exec(&f64, AIR_SCHED_MODE_FULL, &sz64, NULL);
  int64_t (*fn65)(const int64_t *, int64_t) =
      (int64_t (*)(const int64_t *, int64_t))compile_x64_exec(&f65, AIR_SCHED_MODE_FULL, &sz65, NULL);
  int64_t data[10];
  int64_t want = 0;
  for (unsigned i = 0; i < 10; i++) {
    data[i] = (int64_t)(i * 13 - 4);
    want += (i == 0) ? data[0] : data[i] * (int64_t)(i + 2);
  }
  assert(fn64(data, 5) == want + 7 + 11 + 5);
  assert(fn65(data, 5) == want + 7 + 11 + 5 + 5);
  assert(munmap((void *)fn64, sz64) == 0);
  assert(munmap((void *)fn65, sz65) == 0);
#endif
}

/* 8. E-graph rebuilding + congruence closure:
 * (a + 0) * c + a * c must merge (a + 0) -> a, then via congruence closure
 * merge (a + 0) * c with a * c, leaving only a single AIR_MUL and 0 AIR_NOPs. */
static void test_egraph_congruence_closure(void) {
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},             /* 0: a */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 1},             /* 1: c */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},             /* 2: 0 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 2},       /* 3: a + 0 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 3, .b = 1},       /* 4: (a + 0) * c */
    {.op = AIR_MUL, .type = AIR_I64, .a = 0, .b = 1},       /* 5: a * c */
    {.op = AIR_ADD, .type = AIR_I64, .a = 4, .b = 5},       /* 6: (a+0)*c + a*c */
  };
  AirBlock blk = {.start = 0, .end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 6};
  uint8_t pf64[2] = {0, 0};
  uint32_t counts[1] = {100};
  AirFunction f = {
    .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
    .block = &blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 2, .is_aot = 1, .block_counts = counts
  };

  AirValue vc[AIR_ARRAY_COUNT(v)];
  AirBlock bc = blk;
  memcpy(vc, v, sizeof v);
  AirFunction fc = f;
  fc.v = vc;
  fc.block = &bc;
  AirSchedStats st = {0};
  assert(air_valid(&fc));
  assert(air_schedule(&fc, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &st));
  assert(air_valid(&fc));

  unsigned muls = 0, nops = 0;
  for (unsigned i = 0; i < fc.nv; i++) {
    if (fc.v[i].op == AIR_MUL) muls++;
    if (fc.v[i].op == AIR_NOP) nops++;
  }
  assert(muls == 1);
  assert(nops == 0);
  assert(st.egraph_nodes_saved > 0);
  assert(fc.nv == AIR_ARRAY_COUNT(v) - st.egraph_nodes_saved);

#if defined(__linux__) && defined(__x86_64__)
  size_t sz_eg = 0;
  int64_t (*fn_eg)(int64_t, int64_t) =
      (int64_t (*)(int64_t, int64_t))compile_x64_exec(&f, AIR_SCHED_MODE_EGRAPH, &sz_eg, NULL);
  /* Compare the public compile entry with independently selected scheduler
   * modes. These must differ on this fixture, or the test is vacuous. */
  size_t sz_full;
  void *full = compile_x64_exec(&f, AIR_SCHED_MODE_FULL, &sz_full, NULL);
  AirMachineCode mc = {0};
  assert(sz_full != sz_eg || memcmp(full, (void *)fn_eg, sz_eg) != 0);
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, &f, &mc));
  assert(mc.size == sz_eg && !memcmp(mc.bytes, (void *)fn_eg, mc.size));
  air_machine_code_dispose(&mc);
  f.x64_opt_flags = AIR_X64_OPT_NO_EGRAPH;
  assert(air_compile_copy(AIR_TARGET_X64_SYSV, &f, &mc));
  assert(mc.size == sz_full && !memcmp(mc.bytes, full, mc.size));
  air_machine_code_dispose(&mc);
  assert(munmap(full, sz_full) == 0);
  for (int64_t a = -7; a <= 7; a++) {
    for (int64_t c = -5; c <= 5; c++)
      assert(fn_eg(a, c) == 2 * a * c);
  }
  assert(munmap((void *)fn_eg, sz_eg) == 0);
#endif
}

/* 9. Commutative constants defined BEFORE variable (landing on LHS):
 * Verify (0 + x), (1 * x), (8 * x), (0 ^ x), and (10 + x) + 20 all rewrite
 * properly even when every constant has a lower ID / e-class than x. */
static void test_egraph_lhs_constants(void) {
  AirValue v[] = {
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},             /* 0: 0 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1},             /* 1: 1 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 8},             /* 2: 8 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 10},            /* 3: 10 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 20},            /* 4: 20 */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},             /* 5: x */
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 5},       /* 6: 0 + x -> x */
    {.op = AIR_MUL, .type = AIR_I64, .a = 1, .b = 6},       /* 7: 1 * (0+x) -> x */
    {.op = AIR_XOR, .type = AIR_I64, .a = 0, .b = 7},       /* 8: 0 ^ x -> x */
    {.op = AIR_MUL, .type = AIR_I64, .a = 2, .b = 8},       /* 9: 8 * x -> x << 3 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 3, .b = 5},       /* 10: 10 + x */
    {.op = AIR_ADD, .type = AIR_I64, .a = 10, .b = 4},      /* 11: (10 + x) + 20 -> x + 30 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 9, .b = 11},      /* 12: (x<<3) + (x+30) */
  };
  AirBlock blk = {.start = 0, .end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 12};
  uint8_t pf64[1] = {0};
  uint32_t counts[1] = {100};
  AirFunction f = {
    .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
    .block = &blk, .nb = 1, .bcap = 1,
    .param_f64 = pf64, .argc = 1, .is_aot = 1, .block_counts = counts
  };

  AirValue vc[AIR_ARRAY_COUNT(v)];
  AirBlock bc = blk;
  memcpy(vc, v, sizeof v);
  AirFunction fc = f;
  fc.v = vc;
  fc.block = &bc;
  AirSchedStats st = {0};
  assert(air_valid(&fc));
  assert(air_schedule(&fc, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &st));
  assert(air_valid(&fc));
  assert(st.egraph_rewrites > 0);
  assert(st.egraph_nodes_saved >= 4);

  int saw_shl3 = 0, saw_imm30 = 0, saw_mul = 0, saw_nop = 0;
  for (unsigned i = 0; i < fc.nv; i++) {
    if (fc.v[i].op == AIR_SHL) saw_shl3 = 1;
    if (fc.v[i].op == AIR_IMM && fc.v[i].imm == 30) saw_imm30 = 1;
    if (fc.v[i].op == AIR_MUL) saw_mul = 1;
    if (fc.v[i].op == AIR_NOP) saw_nop = 1;
  }
  assert(saw_shl3 && saw_imm30 && !saw_mul && !saw_nop);

#if defined(__linux__) && defined(__x86_64__)
  size_t sz_eg = 0;
  int64_t (*fn_eg)(int64_t) =
      (int64_t (*)(int64_t))compile_x64_exec(&f, AIR_SCHED_MODE_EGRAPH, &sz_eg, NULL);
  for (int64_t x = -20; x <= 20; x++)
    assert(fn_eg(x) == (8 * x) + (x + 30));
  assert(munmap((void *)fn_eg, sz_eg) == 0);
#endif
}

/* 10. AIR_CALL operand remapping & >32-arg call liveness/pressure accounting. */
static void test_call_remap_and_gt32_args(void) {
  enum { NARGS = 40 };
  AirValue v[128];
  AirCallArg cargs[NARGS];
  unsigned nv = 0;
  /* 0: arg0 (base), 1: arg1 (callee fn ptr), 2: arg2 (vargc) */
  v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 0}; /* 0 */
  v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = 1}; /* 1 */
  v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 2}; /* 2 */
  /* Produce 40 distinct live-out values before the AIR_CALL using imm+add so
   * scheduling reorders instructions inside [0, nv) and must remap all 40
   * call_args, plus v.a (callee) and vargc_val, AND count >= 40 live GPRs! */
  unsigned produced[NARGS];
  for (unsigned i = 0; i < NARGS; i++) {
    unsigned k = nv;
    v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = (uint64_t)(100 + i)};
    produced[i] = nv;
    v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = k};
    cargs[i] = (AirCallArg){.val = produced[i], .is_f64 = 0};
  }
  /* Both call sites use the same vargc and argument side-table entries. */
  v[nv++] = (AirValue){.op = AIR_CALL, .type = AIR_I64, .a = 1, .aux = 0};
  unsigned call_idx = nv;
  v[nv++] = (AirValue){.op = AIR_CALL, .type = AIR_I64, .a = 1, .aux = 0};

  AirCall call = {
    .arg_start = 0, .nargs = NARGS, .ret_f64 = 0, .is_vararg = 1,
    .is_short = 0, .has_vargc_val = 1, .vargc_val = 2
  };
  AirBlock blk = {.start = 0, .end = nv, .exit = AIR_RET, .result = call_idx};
  uint8_t pf64[3] = {0, 0, 0};
  uint32_t counts[1] = {100};
  AirFunction f = {
    .v = v, .nv = nv, .vcap = 128,
    .block = &blk, .nb = 1, .bcap = 1,
    .calls = &call, .ncalls = 1, .callcap = 1,
    .call_args = cargs, .ncall_args = NARGS, .call_argcap = NARGS,
    .param_f64 = pf64, .argc = 3, .is_vararg = 1, .is_aot = 1,
    .block_counts = counts
  };

  AirAllocation a = {0};
  AirSchedStats st = {0};
  assert(air_valid(&f));
  assert(air_optimize(&f, &a));
  assert(air_schedule(&f, &a, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &st));
  assert(air_valid(&f));
  /* All 40 arguments + callee + vargc must be tracked as live into the call:
   * peak GPR pressure must reflect >= 40 live values (never truncated at 32). */
  assert(st.peak_gpr_before >= NARGS);
  assert(st.peak_gpr_after >= NARGS);

  const AirValue *cv = &f.v[f.nv - 1];
  assert(cv->op == AIR_CALL);
  assert(f.v[cv->a].op == AIR_ARG && f.v[cv->a].imm == 1);
  assert(f.v[call.vargc_val].op == AIR_ARG && f.v[call.vargc_val].imm == 2);
  for (unsigned i = 0; i < NARGS; i++) {
    const AirValue *av = &f.v[f.call_args[i].val];
    assert(av->op == AIR_ADD);
    assert(f.v[av->a].op == AIR_ARG && f.v[av->a].imm == 0);
    assert(f.v[av->b].op == AIR_IMM && f.v[av->b].imm == (uint64_t)(100 + i));
  }
  free(a.last); free(a.reg); free(a.spill); free(a.var_reg); free(a.var_slot);
}

/* 11. MEM_TRAP vs non-frame load ordering (both directions) & frame-load rule. */
static void test_trap_vs_nonframe_load_ordering(void) {
  /* Case A: non-frame load AFTER sdiv must NOT hoist above sdiv.
   * Give load a long latency and high pressure motivation to hoist, yet
   * trap<->non-frame-load edge must keep sdiv before load. */
  {
    AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0}, /* 0: a */
      {.op = AIR_ARG, .type = AIR_I64, .imm = 1}, /* 1: b */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 2}, /* 2: ptr */
      {.op = AIR_SDIV, .type = AIR_I64, .a = 0, .b = 1},       /* 3: trap */
      {.op = AIR_LOAD, .type = AIR_I64, .a = 2, .aux = 8},     /* 4: non-frame load */
      {.op = AIR_ADD,  .type = AIR_I64, .a = 3, .b = 4},       /* 5 */
    };
    AirBlock blk = {.start = 0, .end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 5};
    uint8_t pf64[3] = {0, 0, 0};
    uint32_t counts[1] = {100};
    AirFunction f = {
      .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
      .block = &blk, .nb = 1, .bcap = 1,
      .param_f64 = pf64, .argc = 3, .is_aot = 1, .block_counts = counts
    };
    AirSchedTarget tgt = air_sched_target_default(AIR_TARGET_X64_SYSV);
    tgt.gpr_limit = 2;
    assert(air_valid(&f));
    assert(air_schedule_with_target(&f, NULL, &tgt, AIR_SCHED_MODE_FULL, NULL));
    assert(air_valid(&f));
    int sdiv_pos = -1, load_pos = -1;
    for (unsigned i = 0; i < f.nv; i++) {
      if (f.v[i].op == AIR_SDIV) sdiv_pos = (int)i;
      if (f.v[i].op == AIR_LOAD) load_pos = (int)i;
    }
    assert(sdiv_pos >= 0 && load_pos >= 0 && sdiv_pos < load_pos);
  }

  /* Case B: non-frame load BEFORE sdiv must stay BEFORE sdiv. */
  {
    AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0}, /* 0: a */
      {.op = AIR_ARG, .type = AIR_I64, .imm = 1}, /* 1: b */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 2}, /* 2: ptr */
      {.op = AIR_LOAD, .type = AIR_I64, .a = 2, .aux = 8},     /* 3: non-frame load */
      {.op = AIR_SDIV, .type = AIR_I64, .a = 0, .b = 1},       /* 4: trap */
      {.op = AIR_ADD,  .type = AIR_I64, .a = 4, .b = 3},       /* 5 */
    };
    AirBlock blk = {.start = 0, .end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 5};
    uint8_t pf64[3] = {0, 0, 0};
    uint32_t counts[1] = {100};
    AirFunction f = {
      .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
      .block = &blk, .nb = 1, .bcap = 1,
      .param_f64 = pf64, .argc = 3, .is_aot = 1, .block_counts = counts
    };
    AirSchedTarget tgt = air_sched_target_default(AIR_TARGET_X64_SYSV);
    tgt.gpr_limit = 2;
    assert(air_valid(&f));
    assert(air_schedule_with_target(&f, NULL, &tgt, AIR_SCHED_MODE_FULL, NULL));
    assert(air_valid(&f));
    int sdiv_pos = -1, load_pos = -1;
    for (unsigned i = 0; i < f.nv; i++) {
      if (f.v[i].op == AIR_SDIV) sdiv_pos = (int)i;
      if (f.v[i].op == AIR_LOAD) load_pos = (int)i;
    }
    assert(sdiv_pos >= 0 && load_pos >= 0 && load_pos < sdiv_pos);
  }
}

/* Extracting copies compacts the hot interval immediately before three calls.
 * Two calls share one descriptor and the middle call shares the tail of its
 * arg slice. Applying the same non-idempotent map twice silently changes arg2
 * to arg1 even though both IDs are valid. */
static void test_egraph_shared_call_suffix(void) {
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0}, {.op=AIR_IMM,.type=AIR_I64,.imm=0},
    {.op=AIR_ARG,.type=AIR_I64,.imm=1}, {.op=AIR_ARG,.type=AIR_I64,.imm=2},
    {.op=AIR_COPY,.type=AIR_I64,.a=2}, {.op=AIR_COPY,.type=AIR_I64,.a=3},
    {.op=AIR_CALL,.type=AIR_I64,.a=0,.aux=0}, {.op=AIR_CALL,.type=AIR_I64,.a=0,.aux=1},
    {.op=AIR_CALL,.type=AIR_I64,.a=0,.aux=0}
  };
  AirCall c[] = {
    {.nargs=2,.has_vargc_val=1,.is_vararg=1,.vargc_val=5},
    {.arg_start=1,.nargs=1,.has_vargc_val=1,.is_vararg=1,.vargc_val=5}
  };
  AirCallArg args[] = {{.val=4},{.val=5}};
  AirBlock b = {.end=9,.result=8,.exit=AIR_RET};
  uint8_t pf[3] = {0};
  AirFunction f = {.v=v,.nv=9,.vcap=9,.block=&b,.nb=1,.bcap=1,
    .calls=c,.ncalls=2,.callcap=2,.call_args=args,.ncall_args=2,.call_argcap=2,
    .param_f64=pf,.argc=3,.is_aot=1};
  assert(air_valid(&f));
  AirSchedStats st;
  assert(air_schedule(&f,NULL,AIR_TARGET_X64_SYSV,AIR_SCHED_MODE_EGRAPH,&st));
  assert(air_valid(&f) && st.egraph_nodes_saved == 3);
  assert(v[args[0].val].op == AIR_ARG && v[args[0].val].imm == 1);
  assert(v[args[1].val].op == AIR_ARG && v[args[1].val].imm == 2);
  assert(c[0].vargc_val == args[1].val && c[1].vargc_val == args[1].val);
}

/* A window-wide shrink, then another shrinking window on each side of a
 * barrier. Shared call metadata and the exit keep distinct tail values live. */
static void test_egraph_suffix_liveness(void) {
  enum { W = 256, N = W + 10 };
  AirValue v[N] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0}, {.op=AIR_ARG,.type=AIR_U64,.imm=1}
  };
  for (unsigned i=2;i<W;++i)
    v[i]=(AirValue){.op=AIR_COPY,.type=AIR_U64,.a=1};
  v[W]   = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=7};
  v[W+1] = (AirValue){.op=AIR_ADD,.type=AIR_U64,.a=W-1,.b=W};
  v[W+2] = (AirValue){.op=AIR_COPY,.type=AIR_U64,.a=W+1};
  v[W+3] = (AirValue){.op=AIR_COPY,.type=AIR_U64,.a=W+2};
  v[W+4] = (AirValue){.op=AIR_CALL,.type=AIR_U64,.a=0};
  v[W+5] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=17};
  v[W+6] = (AirValue){.op=AIR_XOR,.type=AIR_U64,.a=W+4,.b=W+5};
  v[W+7] = (AirValue){.op=AIR_COPY,.type=AIR_U64,.a=W+6};
  v[W+8] = (AirValue){.op=AIR_COPY,.type=AIR_U64,.a=W+7};
  v[W+9] = (AirValue){.op=AIR_CALL,.type=AIR_U64,.a=0};
  AirCall c={.nargs=1,.is_vararg=1,.has_vargc_val=1,.vargc_val=W};
  AirCallArg a={.val=W+3};
  AirBlock b={.end=N,.exit=AIR_RET,.result=W+8};
  uint8_t pf[2]={0};
  AirFunction f={.v=v,.nv=N,.vcap=N,.block=&b,.nb=1,.bcap=1,
    .calls=&c,.ncalls=1,.callcap=1,.call_args=&a,.ncall_args=1,.call_argcap=1,
    .argc=2,.param_f64=pf,.is_aot=1};
  AirSchedStats st;
  assert(air_valid(&f));
  assert(air_schedule(&f,NULL,AIR_TARGET_X64_SYSV,AIR_SCHED_MODE_EGRAPH,&st));
  assert(air_valid(&f) && st.egraph_nodes_saved==W+2);
  assert(v[a.val].op == AIR_ADD && v[c.vargc_val].op == AIR_IMM && v[c.vargc_val].imm == 7);
  unsigned lhs = v[a.val].a, rhs = v[a.val].b;
  assert((lhs == c.vargc_val && v[rhs].op == AIR_ARG && v[rhs].imm == 1) ||
         (rhs == c.vargc_val && v[lhs].op == AIR_ARG && v[lhs].imm == 1));
  assert(v[b.result].op == AIR_XOR);
  unsigned ncalls = 0, first = N;
  for (unsigned i = 0; i < f.nv; ++i) if (v[i].op == AIR_CALL) {
    assert(i > a.val && i > c.vargc_val && v[v[i].a].op == AIR_ARG && !v[v[i].a].imm);
    if (!ncalls++) first = i;
  }
  lhs = v[b.result].a; rhs = v[b.result].b;
  assert(ncalls == 2 && ((lhs == first && v[rhs].op == AIR_IMM && v[rhs].imm == 17) ||
                         (rhs == first && v[lhs].op == AIR_IMM && v[lhs].imm == 17)));
}

/* Several earlier rewrites leave cumulative gaps. A later PGO-cold block
 * still needs its call callee, shared arg range and shared vargc descriptor
 * shifted exactly once, including when alloc->last is absent. */
static void test_egraph_slide_cold_shared_calls(void) {
  for (int with_alloc = 0; with_alloc <= 1; with_alloc++) {
    AirValue v[32] = {0};
    AirBlock b[5] = {0};
    unsigned nv = 0;
    for (unsigned k = 0; k < 3; k++) {
      unsigned s = nv;
      v[nv++] = (AirValue){.op=AIR_ARG, .type=AIR_I64, .imm=0};
      v[nv++] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=0};
      v[nv++] = (AirValue){.op=AIR_ADD, .type=AIR_I64, .a=s, .b=s+1};
      v[nv++] = (AirValue){.op=AIR_COPY,.type=AIR_I64, .a=s+2};
      b[k] = (AirBlock){.start=s, .end=nv, .exit=AIR_JNZ, .result=s+3, .target=4};
    }
    b[3] = (AirBlock){.start=nv,.end=nv,.exit=AIR_NEXT};
    unsigned s = nv;
    v[nv++] = (AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=0};
    v[nv++] = (AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=17};
    v[nv++] = (AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=0};
    v[nv++] = (AirValue){.op=AIR_CALL,.type=AIR_I64,.a=s,.aux=0};
    v[nv++] = (AirValue){.op=AIR_CALL,.type=AIR_I64,.a=s,.aux=0};
    b[4] = (AirBlock){.start=s,.end=nv,.exit=AIR_RET,.result=nv-1};
    AirCall c = {.nargs=1,.is_vararg=1,.vararg_fixed=1,
                 .has_vargc_val=1,.vargc_val=s+2};
    AirCallArg arg = {.val=s+1};
    uint8_t pf[1] = {0};
    uint32_t counts[5] = {100,100,100,0,0};
    AirFunction f = {.v=v,.nv=nv,.vcap=32,.block=b,.nb=5,.bcap=5,
      .calls=&c,.ncalls=1,.callcap=1,.call_args=&arg,.ncall_args=1,
      .call_argcap=1,.param_f64=pf,.argc=1,.block_counts=counts,.is_aot=1};
    unsigned last[32] = {0}, oracle[32] = {0};
    AirAllocation a = {.last=last}, ref = {.last=oracle};
    assert(air_valid(&f));
    for (unsigned k=0;k<f.nb;k++) air_liveness_block(&f,&a,&b[k]);
    AirSchedStats stats;
    assert(air_schedule(&f,with_alloc ? &a : NULL,AIR_TARGET_X64_SYSV,
                        AIR_SCHED_MODE_EGRAPH,&stats));
    assert(stats.egraph_nodes_saved == 9 && f.nv == nv-9);
    assert(air_valid(&f));
    assert(b[3].start == b[3].end && b[3].end == b[4].start);
    assert(b[4].start == s-9 && v[b[4].result].op == AIR_CALL);
    assert(v[b[4].result].a == b[4].start && v[b[4].result-1].a == b[4].start);
    assert(arg.val == b[4].start+1 && c.vargc_val == b[4].start+2);
    if (with_alloc) {
      for (unsigned k=0;k<f.nb;k++) air_liveness_block(&f,&ref,&b[k]);
      assert(!memcmp(last,oracle,nv * sizeof *last));
    }
  }
}

/* Packed fields must preserve the winning congruence node's compare kind,
 * 64-bit literal and source metadata, not those of the duplicate use. */
static void test_egraph_packed_metadata(void) {
  AirValue v[] = {
    {.op = AIR_ARG, .type = AIR_U64},
    {.op = AIR_IMM, .type = AIR_U64, .imm = UINT64_C(0xfedcba9876543210),
     .line = 31, .debug_location = 0x1234},
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 1, .aux = AIR_CC_UGE,
     .line = 32, .debug_location = 0x2345},
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 1, .aux = AIR_CC_UGE,
     .line = 92, .debug_location = 0x9234},
  };
  uint8_t pf = 0;
  AirBlock b = {.end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 3};
  AirFunction f = {
    .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
    .block = &b, .nb = 1, .bcap = 1, .param_f64 = &pf, .argc = 1, .is_aot = 1,
  };
  AirSchedStats st;
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &st));
  assert(air_valid(&f) && f.nv == 3 && st.egraph_nodes_saved == 1);
  const AirValue *cmp = &v[b.result];
  assert(cmp->op == AIR_ICMP && cmp->type == AIR_BOOL && cmp->aux == AIR_CC_UGE);
  assert(cmp->line == 32 && cmp->debug_location == 0x2345);
  const AirValue *literal = &v[cmp->b];
  assert(literal->op == AIR_IMM && literal->type == AIR_U64);
  assert(literal->imm == UINT64_C(0xfedcba9876543210));
  assert(literal->line == 31 && literal->debug_location == 0x1234);
}

/* An immediate outside of the window is an opaque reference, not a local
 * folding constant. Keep the two original SSA operand identities intact. */
static void test_egraph_external_immediate_tag(void) {
  enum { W = 256, N = W + 4 };
  AirValue v[N] = {
    {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64},
  };
  for (unsigned i = 2; i < W; i++) v[i].op = AIR_NOP;
  v[W] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = 1, .b = 0};
  for (unsigned i = W + 1; i < N; i++)
    v[i] = (AirValue){.op = AIR_COPY, .type = AIR_U64, .a = i - 1};
  uint8_t pf = 0;
  AirBlock b = {.end = N, .exit = AIR_RET, .result = N - 1};
  AirFunction f = {
    .v = v, .nv = N, .vcap = N, .block = &b, .nb = 1, .bcap = 1,
    .param_f64 = &pf, .argc = 1, .is_aot = 1,
  };
  AirSchedStats st;
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &st));
  assert(air_valid(&f) && f.nv == W + 1 && st.egraph_nodes_saved == 3);
  const AirValue *sum = &v[b.result];
  assert(sum->op == AIR_ADD && sum->type == AIR_U64);
  assert(sum->a < W && sum->b < W);
  assert((v[sum->a].op == AIR_IMM && v[sum->b].op == AIR_ARG) ||
         (v[sum->a].op == AIR_ARG && v[sum->b].op == AIR_IMM));
}

/* 12. Real NOP compaction across multi-block function:
 * Eliminated nodes shrink f->nv and block[0].end by exact egraph_nodes_saved,
 * shift block[1] cleanly, and leave zero AIR_NOP instructions. */
static void test_egraph_real_compaction_multiblock(void) {
  AirValue v[] = {
    /* Block 0: redundant ops that e-graph eliminates */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},             /* 0: a */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 1},             /* 1: b */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 0},             /* 2: 0 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 1},             /* 3: 1 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 2},       /* 4: a + 0 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 1, .b = 3},       /* 5: b * 1 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 4, .b = 5},       /* 6: a + b */
    {.op = AIR_XOR, .type = AIR_I64, .a = 6, .b = 2},       /* 7: (a+b) ^ 0 */
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 7, .b = 2, .aux = AIR_CC_NE}, /* 8 */
    /* Block 1: uses block-local values */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},             /* 9 */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 1},             /* 10 */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 5},             /* 11 */
    {.op = AIR_ADD, .type = AIR_I64, .a = 9, .b = 10},      /* 12 */
    {.op = AIR_MUL, .type = AIR_I64, .a = 12, .b = 11},     /* 13 */
    /* Block 2: fallback */
    {.op = AIR_IMM, .type = AIR_I64, .imm = 42},            /* 14 */
  };
  AirBlock blks[3] = {
    {.start = 0, .end = 9, .exit = AIR_JNZ, .target = 2, .result = 8},
    {.start = 9, .end = 14, .exit = AIR_RET, .result = 13},
    {.start = 14, .end = 15, .exit = AIR_RET, .result = 14},
  };
  uint8_t pf64[2] = {0, 0};
  uint32_t counts[3] = {100, 100, 100};
  AirFunction f = {
    .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
    .block = blks, .nb = 3, .bcap = 3,
    .param_f64 = pf64, .argc = 2, .is_aot = 1, .block_counts = counts
  };
  AirValue vc[AIR_ARRAY_COUNT(v)];
  AirBlock bc[3];
  memcpy(vc, v, sizeof v);
  memcpy(bc, blks, sizeof blks);
  AirFunction fc = f;
  fc.v = vc;
  fc.block = bc;

  AirAllocation alloc = {0};
  AirSchedStats st = {0};
  unsigned orig_nv = fc.nv;
  unsigned orig_b0_len = bc[0].end - bc[0].start;
  assert(air_valid(&fc));
  assert(air_optimize(&fc, &alloc));
  assert(air_schedule(&fc, &alloc, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &st));
  assert(air_valid(&fc));

  assert(st.egraph_nodes_saved > 0);
  assert(fc.nv == orig_nv - st.egraph_nodes_saved);
  assert(bc[0].end - bc[0].start == orig_b0_len - st.egraph_nodes_saved);
  assert(bc[1].start == bc[0].end);
  assert(bc[2].start == bc[1].end);
  assert(bc[2].end == fc.nv);
  for (unsigned i = 0; i < fc.nv; i++)
    assert(fc.v[i].op != AIR_NOP);
  free(alloc.last); free(alloc.reg); free(alloc.spill);
  free(alloc.var_reg); free(alloc.var_slot);

#if defined(__linux__) && defined(__x86_64__)
  size_t sz_eg = 0;
  int64_t (*fn_eg)(int64_t, int64_t) =
      (int64_t (*)(int64_t, int64_t))compile_x64_exec(&f, AIR_SCHED_MODE_EGRAPH, &sz_eg, NULL);
  assert(fn_eg(3, -3) == (3 + -3) * 5);
  assert(fn_eg(3, 4) == 42);
  assert(munmap((void *)fn_eg, sz_eg) == 0);
#endif
}

/* 13. Non-zero aux (AIR_ADD_FIELD_HINT) must stay untouched, and deep/cyclic
 * e-graph saturation must extract a valid acyclic DAG without hitting caps. */
static void test_aux_guard_and_cyclic_acyclic_extraction(void) {
  /* Case A: non-zero aux preserved untouched */
  {
    AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0},             /* 0: a */
      {.op = AIR_IMM, .type = AIR_I64, .imm = 0},             /* 1: 0 */
      {.op = AIR_IMM, .type = AIR_I64, .imm = 16},            /* 2: 16 */
      {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1, .aux = AIR_ADD_FIELD_HINT}, /* 3 */
      {.op = AIR_ADD, .type = AIR_I64, .a = 3, .b = 2, .aux = AIR_ADD_FIELD_HINT}, /* 4 */
    };
    AirBlock blk = {.start = 0, .end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 4};
    uint8_t pf64[1] = {0};
    uint32_t counts[1] = {100};
    AirFunction f = {
      .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
      .block = &blk, .nb = 1, .bcap = 1,
      .param_f64 = pf64, .argc = 1, .is_aot = 1, .block_counts = counts
    };
    AirSchedStats st = {0};
    assert(air_valid(&f));
    assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &st));
    assert(air_valid(&f));
    assert(st.egraph_rewrites == 0);
    assert(f.v[3].aux == AIR_ADD_FIELD_HINT && f.v[4].aux == AIR_ADD_FIELD_HINT);
  }

  /* Case B: deep 12-op associative chain + identity cycle (a + 0 == a) */
  {
    AirValue v[32];
    unsigned nv = 0;
    for (unsigned i = 0; i < 6; i++)
      v[nv++] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = i}; /* 0..5 */
    unsigned z = nv;
    v[nv++] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 0}; /* 6: 0 */
    unsigned acc = nv;
    v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = z}; /* 7: a0+0 */
    for (unsigned step = 0; step < 11; step++) {
      unsigned nxt = nv;
      v[nv++] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc, .b = (step % 5) + 1};
      acc = nxt;
    }
    AirBlock blk = {.start = 0, .end = nv, .exit = AIR_RET, .result = acc};
    uint8_t pf64[6] = {0};
    uint32_t counts[1] = {100};
    AirFunction f = {
      .v = v, .nv = nv, .vcap = 32,
      .block = &blk, .nb = 1, .bcap = 1,
      .param_f64 = pf64, .argc = 6, .is_aot = 1, .block_counts = counts
    };
    AirValue vc[32];
    AirBlock bc = blk;
    memcpy(vc, v, nv * sizeof *v);
    AirFunction fc = f;
    fc.v = vc;
    fc.block = &bc;
    AirSchedStats st = {0};
    assert(air_valid(&fc));
    assert(air_schedule(&fc, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &st));
    assert(air_valid(&fc));
    assert(st.egraph_rewrites > 0);
    assert(st.egraph_nodes_saved >= 1);

#if defined(__linux__) && defined(__x86_64__)
    size_t sz_eg = 0;
    int64_t (*fn_eg)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t) =
        (int64_t (*)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t))
        compile_x64_exec(&f, AIR_SCHED_MODE_EGRAPH, &sz_eg, NULL);
    int64_t got = fn_eg(1, 2, 3, 4, 5, 6);
    int64_t want = 1 + 3 * (2 + 3 + 4 + 5 + 6) - 6; /* step 0..10: (0..4) twice + 0 once = 2*(2+3+4+5+6)+2 = 42 */
    want = 1 + 2 * (2 + 3 + 4 + 5 + 6) + 2;
    assert(got == want);
    assert(munmap((void *)fn_eg, sz_eg) == 0);
#endif
  }
}

/* 14. Exact semantic no-op check: win_lo > 0 and dirty struct padding bytes
 * must NOT cause spurious e-graph rewrites when nothing improves. */
static void test_egraph_semantic_noop_check(void) {
  AirValue v[10];
  /* Deliberately fill padding bytes with 0xAA. */
  memset(v, 0xAA, sizeof v);
  /* Block 0 (win_lo == 0) + Block 1 (win_lo > 0) with clean irreducible ops. */
  v[0] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  v[1] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 7};
  v[2] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = 0, .b = 1};
  v[3] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  v[4] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1};
  v[5] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 5};
  v[6] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 3, .b = 4};
  v[7] = (AirValue){.op = AIR_MUL, .type = AIR_I64, .a = 6, .b = 5};
  v[8] = (AirValue){.op = AIR_IMM, .type = AIR_I64, .imm = 3};
  v[9] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 7, .b = 8};
  AirBlock blks[2] = {
    {.start = 0, .end = 3, .exit = AIR_JNZ, .target = 1, .result = 2},
    {.start = 3, .end = 10, .exit = AIR_RET, .result = 9},
  };
  uint8_t pf64[2] = {0, 0};
  uint32_t counts[2] = {100, 100};
  AirFunction f = {
    .v = v, .nv = 10, .vcap = 10,
    .block = blks, .nb = 2, .bcap = 2,
    .param_f64 = pf64, .argc = 2, .is_aot = 1, .block_counts = counts
  };
  AirSchedStats st = {0};
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, &st));
  assert(air_valid(&f));
  assert(st.egraph_rewrites == 0);
  assert(st.egraph_nodes_saved == 0);
  assert(f.nv == 10);
}

/* 15. AIR_ARG must stay ordered before fixed-register clobbers (e.g. UDIV
 * clobbering RDX, SHL clobbering RCX), and e-graph must not collapse an
 * AIR_I64 op onto a narrower AIR_I32 child. */
static void test_arg_pin_and_i32_width_guard(void) {
  /* Case A: arg2 (RDX on SysV x64) used only at block end after UDIV */
  {
    AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_I64, .imm = 0},           /* 0: rdi */
      {.op = AIR_ARG, .type = AIR_I64, .imm = 1},           /* 1: rsi */
      {.op = AIR_ARG, .type = AIR_U64, .imm = 2},           /* 2: rdx (ptr!) */
      {.op = AIR_IMM, .type = AIR_I64, .imm = 7},           /* 3 */
      {.op = AIR_UDIV, .type = AIR_I64, .a = 0, .b = 3},    /* 4: clobbers rdx */
      {.op = AIR_ADD, .type = AIR_I64, .a = 4, .b = 1},     /* 5 */
      {.op = AIR_LOAD, .type = AIR_I64, .a = 2, .aux = 8},  /* 6: reads *ptr */
      {.op = AIR_ADD, .type = AIR_I64, .a = 5, .b = 6},     /* 7 */
    };
    AirBlock blk = {.start = 0, .end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 7};
    uint8_t pf64[3] = {0, 0, 0};
    uint32_t counts[1] = {100};
    AirFunction f = {
      .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
      .block = &blk, .nb = 1, .bcap = 1,
      .param_f64 = pf64, .argc = 3, .is_aot = 1, .block_counts = counts
    };
    for (int mode = AIR_SCHED_MODE_FAST; mode <= AIR_SCHED_MODE_EGRAPH; mode++) {
      AirValue vc[AIR_ARRAY_COUNT(v)];
      AirBlock bc = blk;
      memcpy(vc, v, sizeof v);
      AirFunction fc = f;
      fc.v = vc; fc.block = &bc;
      assert(air_valid(&fc));
      assert(air_schedule(&fc, NULL, AIR_TARGET_X64_SYSV, (AirSchedMode)mode, NULL));
      assert(air_valid(&fc));
      int arg2_pos = -1, udiv_pos = -1;
      for (unsigned i = 0; i < fc.nv; i++) {
        if (fc.v[i].op == AIR_ARG && fc.v[i].imm == 2) arg2_pos = (int)i;
        if (fc.v[i].op == AIR_UDIV) udiv_pos = (int)i;
      }
      assert(arg2_pos >= 0 && udiv_pos >= 0 && arg2_pos < udiv_pos);
    }
#if defined(__linux__) && defined(__x86_64__)
    size_t sz_fast = 0, sz_eg = 0;
    int64_t (*fn_fast)(int64_t, int64_t, const int64_t *) =
        (int64_t (*)(int64_t, int64_t, const int64_t *))compile_x64_exec(&f, AIR_SCHED_MODE_FAST, &sz_fast, NULL);
    int64_t (*fn_eg)(int64_t, int64_t, const int64_t *) =
        (int64_t (*)(int64_t, int64_t, const int64_t *))compile_x64_exec(&f, AIR_SCHED_MODE_EGRAPH, &sz_eg, NULL);
    int64_t cell = 12345;
    assert(fn_fast(100, 5, &cell) == (100 / 7) + 5 + 12345);
    assert(fn_eg(100, 5, &cell) == (100 / 7) + 5 + 12345);
    assert(munmap((void *)fn_fast, sz_fast) == 0);
    assert(munmap((void *)fn_eg, sz_eg) == 0);
#endif
  }

  /* Case B: AIR_I32 child inside AIR_I64 op must not collapse to AIR_I32 */
  {
    AirValue v[] = {
      {.op = AIR_ARG, .type = AIR_I32, .imm = 0},
      {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 0},
      {.op = AIR_IMM, .type = AIR_I64, .imm = 1},
      {.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 2},
      {.op = AIR_ADD, .type = AIR_I64, .a = 4, .b = 2},
      {.op = AIR_ATOMIC_CAS, .type = AIR_U64, .a = 1, .b = 5, .c = 3, .aux = 8},
    };
    AirBlock blk = {.start = 0, .end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 6};
    uint8_t pf64[2] = {0, 0};
    uint32_t counts[1] = {100};
    AirFunction f = {
      .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
      .block = &blk, .nb = 1, .bcap = 1,
      .param_f64 = pf64, .argc = 2, .is_aot = 1, .block_counts = counts
    };
    assert(air_valid(&f));
    assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, NULL));
    assert(air_valid(&f));
  }

  /* Case C: SELECT's identical arms only become the same node after GVN.
   * Check the resulting nested extensions through the public AOT path:
   * an outer narrowing must still clamp the result after that late fold. */
#if defined(__linux__) && defined(__x86_64__)
  {
    static const uint64_t inputs[] = {
      0, 0x7f, 0x80, 0xff, 0x100, 0x7fff, 0x8000, 0x10000,
      0x7fffffff, 0x80000000, 0x100000000, UINT64_MAX
    };
    uint8_t pf64[2] = {0, 0};
    uint32_t counts[1] = {100};
    for (unsigned sign = 0; sign < 2; ++sign) {
      AirOp op = sign ? AIR_SEXT : AIR_ZEXT;
      for (unsigned inner = 1; inner <= 4; inner *= 2) {
        for (unsigned outer = 1; outer <= 4; outer *= 2) {
          AirValue v[] = {
            {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
            {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
            {.op = op, .type = AIR_U64, .a = 0, .aux = (int)inner},
            {.op = op, .type = AIR_U64, .a = 0, .aux = (int)inner},
            {.op = AIR_SELECT, .type = AIR_U64, .a = 1, .b = 2, .c = 3},
            {.op = op, .type = AIR_U64, .a = 4, .aux = (int)outer},
            {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
            {.op = AIR_ADD, .type = AIR_U64, .a = 5, .b = 6},
          };
          AirBlock b = {.end = AIR_ARRAY_COUNT(v), .exit = AIR_RET, .result = 7};
          AirFunction f = {
            .v = v, .nv = AIR_ARRAY_COUNT(v), .vcap = AIR_ARRAY_COUNT(v),
            .block = &b, .nb = 1, .bcap = 1, .argc = 2, .param_f64 = pf64,
            .is_aot = 1, .block_counts = counts,
          };
          assert(air_valid(&f));
          for (unsigned no_egraph = 0; no_egraph < 2; ++no_egraph) {
            AirMachineCode code = {0};
            f.x64_opt_flags = no_egraph ? AIR_X64_OPT_NO_EGRAPH : 0;
            assert(air_compile_copy(AIR_TARGET_X64_SYSV, &f, &code));
            void *mem = mmap(NULL, code.size, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            assert(mem != MAP_FAILED);
            memcpy(mem, code.bytes, code.size);
            assert(mprotect(mem, code.size, PROT_READ | PROT_EXEC) == 0);
            uint64_t (*fn)(uint64_t, uint64_t) = mem;
            unsigned width = (inner < outer ? inner : outer) * 8;
            uint64_t mask = (UINT64_C(1) << width) - 1;
            uint64_t sign_bit = UINT64_C(1) << (width - 1);
            for (unsigned i = 0; i < AIR_ARRAY_COUNT(inputs); ++i) {
              uint64_t expect = inputs[i] & mask;
              if (sign && (expect & sign_bit)) expect |= ~mask;
              assert(fn(inputs[i], 0) == expect + 1);
              assert(fn(inputs[i], 1) == expect + 1);
            }
            assert(munmap(mem, code.size) == 0);
            air_machine_code_dispose(&code);
          }
        }
      }
    }
  }
#endif
}

/* A full CSR window reaches byte indices above 127 and sees duplicate
 * operands on both linear chains and reorderable DAGs. The cache must preserve
 * unique-use pressure tracking, including at the end of the window. */
static void test_csr_repeated_operand(void) {
  enum { K = 256 };
  {
    AirValue v[K] = {{.op = AIR_ARG, .type = AIR_I64, .imm = 0}};
    for (unsigned i = 1; i < K; ++i)
      v[i] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = i - 1, .b = i - 1};
    AirBlock block = {.start = 0, .end = K, .exit = AIR_RET, .result = K - 1};
    uint8_t param_f64[1] = {0};
    AirFunction f = {.v = v, .nv = K, .vcap = K, .block = &block, .nb = 1,
                     .bcap = 1, .argc = 1, .param_f64 = param_f64, .is_aot = 1};
    AirSchedTarget target = air_sched_target_default(AIR_TARGET_X64_SYSV);
    target.gpr_limit = 1;
    AirSchedStats st;
    assert(air_schedule_with_target(&f, NULL, &target, AIR_SCHED_MODE_FULL, &st));
    assert(air_valid(&f));
    assert(st.apter64_regions == 0 && st.csr_regions == 1);
    assert(st.peak_gpr_before == 2 && st.peak_gpr_after == 2);
    for (unsigned i = 1; i < K; ++i)
      assert(v[i].a == i - 1 && v[i].b == i - 1);
  }
  {
    /* Interleaved diamonds with repeated operands across indices > 127 so the
     * CSR scheduler must reorder instructions to reduce live GPR pressure. */
    AirValue v[K];
    v[0] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
    v[1] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1};
    unsigned prev = 0;
    unsigned idx = 2;
    for (unsigned g = 0; g < 6 && idx + 40 < K; ++g) {
      unsigned roots[8];
      for (unsigned k = 0; k < 8; ++k)
        roots[k] = idx++;
      for (unsigned k = 0; k < 8; ++k)
        v[roots[k]] = (AirValue){.op = AIR_ADD, .type = AIR_I64,
                                 .a = k ? roots[k - 1] : prev, .b = 1};
      unsigned doubled[8];
      for (unsigned k = 0; k < 8; ++k) {
        doubled[k] = idx++;
        v[doubled[k]] = (AirValue){.op = AIR_ADD, .type = AIR_I64,
                                   .a = roots[k], .b = roots[k]};
      }
      unsigned joined[8];
      for (unsigned k = 0; k < 8; ++k) {
        joined[k] = idx++;
        v[joined[k]] = (AirValue){.op = AIR_XOR, .type = AIR_I64,
                                  .a = doubled[k], .b = doubled[k]};
      }
      unsigned acc = joined[0];
      for (unsigned k = 1; k < 8; ++k) {
        unsigned next = idx++;
        v[next] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = acc, .b = joined[k]};
        acc = next;
      }
      prev = acc;
    }
    while (idx < K) {
      v[idx] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = prev, .b = prev};
      prev = idx++;
    }
    AirBlock block = {.start = 0, .end = K, .exit = AIR_RET, .result = prev};
    uint8_t param_f64[2] = {0, 0};
    AirFunction f = {.v = v, .nv = K, .vcap = K, .block = &block, .nb = 1,
                     .bcap = 1, .argc = 2, .param_f64 = param_f64, .is_aot = 1};
    AirSchedTarget target = air_sched_target_default(AIR_TARGET_X64_SYSV);
    target.gpr_limit = 3;
    AirSchedStats st;
    assert(air_schedule_with_target(&f, NULL, &target, AIR_SCHED_MODE_FULL, &st));
    assert(air_valid(&f));
    assert(st.apter64_regions == 0 && st.csr_regions == 1);
    assert(st.blocks_reordered == 1);
    assert(st.peak_gpr_after < st.peak_gpr_before);
  }
}

/* ARG is an ABI capture, not a pure constant. Keep even a late-used
 * parameter ahead of an independent operation that clobbers its incoming
 * register. Check both DAG representations and native execution. */
static void test_argument_capture_before_clobbers(void) {
  for (unsigned terms = 5; terms <= 35; terms += 30) {
    enum { CAP = 80 };
    AirValue original[CAP], v[CAP];
    uint8_t param_f64[4] = {0};
    uint32_t hot[1] = {64};
    unsigned n = 0;
    for (unsigned i = 0; i < 4; ++i)
      original[n++] = (AirValue){.op = AIR_ARG, .type = AIR_U64, .imm = i};
    const unsigned rem = n;
    original[n++] = (AirValue){.op = AIR_UMOD, .type = AIR_U64, .a = 0, .b = 1};
    const unsigned shifted = n;
    original[n++] = (AirValue){.op = AIR_SHL, .type = AIR_U64, .a = 0, .b = 1};
    unsigned fold = rem;
    for (unsigned i = 0; i < terms; ++i) {
      unsigned constant = n;
      original[n++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = i * 7 + 11};
      original[n] = (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = fold, .b = constant};
      fold = n++;
    }
    original[n] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = fold, .b = shifted};
    ++n;
    original[n] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = n - 1, .b = 2};
    ++n;
    original[n] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = n - 1, .b = 3};
    ++n;
    assert(n <= CAP);
    AirBlock block = {.end = n, .exit = AIR_RET, .result = n - 1};
    AirFunction f = {.v = original, .nv = n, .vcap = CAP, .block = &block, .nb = 1,
                     .bcap = 1, .argc = 4, .param_f64 = param_f64, .is_aot = 1, .block_counts = hot};
    for (int mode = AIR_SCHED_MODE_FAST; mode <= AIR_SCHED_MODE_EGRAPH; ++mode) {
      const AirTarget targets[] = {AIR_TARGET_X64_SYSV, AIR_TARGET_X64_WIN64};
      for (unsigned target = 0; target < sizeof targets / sizeof *targets; ++target) {
        memcpy(v, original, n * sizeof *v);
        AirBlock copy = block;
        AirFunction scheduled = f;
        scheduled.v = v;
        scheduled.block = &copy;
        AirSchedStats stats;
        assert(air_valid(&scheduled));
        assert(air_schedule(&scheduled, NULL, targets[target], (AirSchedMode)mode, &stats));
        assert(air_valid(&scheduled));
        unsigned captures = 0, clobbers = 0;
        for (unsigned i = 0; i < scheduled.nv; ++i) {
          if (v[i].op == AIR_ARG) {
            assert(v[i].imm < 4 && !clobbers);
            captures |= 1u << v[i].imm;
          }
          if (v[i].op == AIR_UMOD || v[i].op == AIR_SHL)
            ++clobbers;
        }
        assert(captures == 0xf && clobbers == 2);
        if (mode == AIR_SCHED_MODE_FULL)
          assert(terms == 5 ? stats.apter64_regions == 1 : stats.csr_regions == 1);
      }
#if defined(__linux__) && defined(__x86_64__)
      size_t size = 0;
      uint64_t (*fn)(uint64_t, uint64_t, uint64_t, uint64_t) =
          compile_x64_exec(&f, (AirSchedMode)mode, &size, NULL);
      for (uint64_t rhs = 1; rhs <= 63; ++rhs) {
        uint64_t lhs = rhs * UINT64_C(0x10203040506) + (rhs & 3);
        uint64_t keep_rdx = UINT64_C(0xfe913068fe0a00cd) ^ rhs;
        uint64_t keep_rcx = UINT64_C(0x1378c23eb1445afe) + rhs;
        uint64_t expected = lhs % rhs;
        for (unsigned i = 0; i < terms; ++i) expected ^= i * 7 + 11;
        expected += (lhs << rhs) + keep_rdx + keep_rcx;
        assert(fn(lhs, rhs, keep_rdx, keep_rcx) == expected);
      }
      assert(munmap((void *)fn, size) == 0);
#endif
    }
  }
}

/* Keep more than one 64-entry ready word live and refill from both ends.
 * Unlike a single chain, the scheduler may choose a new order here. */
static void test_csr_wide_frontier(void) {
  enum { TERMS = 85, N = TERMS * 3 };
  AirValue v[N] = {{.op = AIR_ARG, .type = AIR_U64}};
  unsigned id[TERMS], count = 1;
  for (unsigned i = 0; i < TERMS; ++i) {
    unsigned imm = count;
    v[count++] = (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = i + 19};
    id[i] = count;
    v[count++] = (AirValue){.op = AIR_XOR, .type = AIR_U64, .a = 0, .b = imm};
  }
  unsigned partial = id[0];
  for (unsigned i = 1; i < TERMS; ++i) {
    v[count] = (AirValue){.op = AIR_ADD, .type = AIR_U64, .a = partial, .b = id[i]};
    partial = count++;
  }
  assert(count == N);
  AirBlock block = {.end = N, .exit = AIR_RET, .result = partial};
  uint8_t param_f64[1] = {0};
  AirFunction f = {.v = v, .nv = N, .vcap = N, .block = &block, .nb = 1,
                   .bcap = 1, .argc = 1, .param_f64 = param_f64, .is_aot = 1};
#if defined(__linux__) && defined(__x86_64__)
  size_t size = 0;
  uint64_t (*fn)(uint64_t) = compile_x64_exec(&f, AIR_SCHED_MODE_FULL, &size, NULL);
  for (unsigned i = 0; i < 10; ++i) {
    uint64_t x = UINT64_MAX - i * UINT64_C(0x102030405060708);
    uint64_t expected = 0;
    for (unsigned j = 0; j < TERMS; ++j) expected += x ^ (j + 19);
    assert(fn(x) == expected);
  }
  assert(munmap((void *)fn, size) == 0);
#endif
  AirSchedStats stats;
  assert(air_valid(&f));
  assert(air_schedule(&f, NULL, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_FULL, &stats));
  assert(air_valid(&f) && stats.csr_regions == 1 && stats.apter64_regions == 0);
}

/* For 173 vs 174 total nodes, 510 vs 513 unique per-node operand
 * entries straddle the CSR cache's 512-byte inline storage. Calls remain
 * barriers; only ordinary ternary values exercise this scheduler path. */
static void fill_select_window(AirValue *v, unsigned n, unsigned seed) {
  for (unsigned i = 0; i < 3; ++i)
    v[i] = (AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=i,.line=(int)i + 1};
  for (unsigned i = 3; i < n; ++i) {
    unsigned a = ((i * 1103515245u + seed * 12345u) ^ (i >> 2u)) % i;
    unsigned b = (a + 1u + seed % (i - 1u)) % i;
    unsigned c = (b + 1u) % i;
    if (c == a) c = (c + 1u) % i;
    assert(a != b && b != c && c != a);
    v[i] = (AirValue){.op=AIR_SELECT,.type=AIR_U64,.a=a,.b=b,.c=c,.line=(int)i + 1};
  }
}

static void eval_select_window(const AirValue *v, unsigned n,
                               const uint64_t *args, uint64_t *value) {
  for (unsigned i = 0; i < n; ++i) {
    if (v[i].op == AIR_ARG)
      value[i] = args[v[i].imm];
    else {
      assert(v[i].op == AIR_SELECT && v[i].a < i && v[i].b < i && v[i].c < i);
      value[i] = value[v[i].a] ? value[v[i].b] : value[v[i].c];
    }
  }
}

static void test_dense_select_operand_windows(void) {
  static const unsigned sizes[] = {64,65,173,174,177,255,256};
  static const uint64_t inputs[][3] = {
    {0, 0, 17}, {1, 0, UINT64_MAX}, {0, 7, 0}, {0, 3, 5}, {11, 13, 17}
  };
  uint8_t param_f64[3] = {0};
  uint32_t counts[1] = {100}; /* ensure FULL selects a single width-256 window */
  AirSchedTarget target = air_sched_target_default(AIR_TARGET_X64_SYSV);
  target.gpr_limit = 1; /* don't skip the boundary cases in FAST mode */
  unsigned moved = 0, tested = 0;
  for (unsigned s = 0; s < AIR_ARRAY_COUNT(sizes); ++s) {
    unsigned n = sizes[s];
    for (unsigned seed = 0; seed < 16; ++seed) {
      AirValue src[256], work[256];
      fill_select_window(src, n, seed);
      for (int mode = AIR_SCHED_MODE_FAST; mode <= AIR_SCHED_MODE_FULL; ++mode) {
        if (mode == AIR_SCHED_MODE_FAST && n > 65) continue;
        memcpy(work, src, n * sizeof *work);
        AirBlock block = {.end=n,.exit=AIR_RET,.result=n-1};
        AirFunction f = {.v=work,.nv=n,.vcap=256,.block=&block,.nb=1,.bcap=1,
          .argc=3,.param_f64=param_f64,.is_aot=1,.block_counts=counts};
        AirSchedStats stats;
        assert(air_valid(&f));
        assert(air_schedule_with_target(&f,NULL,&target,(AirSchedMode)mode,&stats));
        assert(air_valid(&f) && f.nv == n);
        assert(stats.apter64_regions == (n == 64) && stats.csr_regions == (n > 64));
        moved += stats.blocks_reordered;
        tested++;
        unsigned seen[256] = {0};
        for (unsigned i = 0; i < n; ++i) {
          unsigned old = (unsigned)work[i].line - 1u;
          assert(old < n && seen[old]++ == 0);
          assert(work[i].op == src[old].op);
          if (work[i].op == AIR_ARG) {
            assert(work[i].imm == src[old].imm);
          } else {
            assert((unsigned)work[work[i].a].line == src[old].a + 1u);
            assert((unsigned)work[work[i].b].line == src[old].b + 1u);
            assert((unsigned)work[work[i].c].line == src[old].c + 1u);
          }
        }
        assert(work[block.result].line == (int)n);
        for (unsigned q = 0; q < AIR_ARRAY_COUNT(inputs); ++q) {
          uint64_t want[256], got[256];
          eval_select_window(src, n, inputs[q], want);
          eval_select_window(work, n, inputs[q], got);
          for (unsigned i = 0; i < n; ++i)
            assert(got[i] == want[(unsigned)work[i].line - 1u]);
        }
      }
    }
  }
  assert(tested == 144 && moved > 0);
  printf("dense scheduler windows: %u exact permutations, %u reordered\n", tested,moved);
}

/* A hot block starting at a nonzero global index. Its tail includes operands
 * from both its own window and the earlier window. These mixed ranges cover
 * Apter, CSR, and legitimately unscheduled short tails in the same function. */
static void test_split_window_remap(void) {
  enum { BASE = 3, CAP = BASE + 256 + 65 };
  static const unsigned tails[] = {0, 1, 2, 3, 4, 63, 64, 65};
  static const uint64_t inputs[][3] = {
    {0, 19, 0}, {1, 0, UINT64_MAX}, {0, UINT64_MAX, 19}, {2, 5, 37}
  };
  uint8_t param_f64[3] = {0};
  uint32_t counts[2] = {100, 100};
  AirSchedTarget target = air_sched_target_default(AIR_TARGET_X64_SYSV);
  target.gpr_limit = 1; /* Do not skip short, cheap FAST windows for low pressure. */
  unsigned tested = 0, reordered = 0;
  for (int mode = AIR_SCHED_MODE_FAST; mode <= AIR_SCHED_MODE_FULL; ++mode) {
    unsigned width = mode == AIR_SCHED_MODE_FAST ? 128 : 256;
    for (unsigned s = 0; s < AIR_ARRAY_COUNT(tails); ++s) {
      unsigned tail = tails[s], n = width + tail;
      for (unsigned seed = 0; seed < 4; ++seed) {
        AirValue src[CAP] = {0}, work[CAP], local[CAP];
        for (unsigned i = 0; i < BASE; ++i)
          src[i] = (AirValue){.op=AIR_IMM, .type=AIR_U64, .imm=i};
        fill_select_window(local, n, seed);
        for (unsigned i = width; i < n; ++i) {
          local[i].a = width - 1;
          local[i].b = i - 1;
          local[i].c = (i * 13 + seed * 23) % (width - 1);
        }
        for (unsigned i = 0; i < n; ++i) {
          AirValue v = local[i];
          if (v.op == AIR_SELECT) {
            v.a += BASE; v.b += BASE; v.c += BASE;
          }
          src[BASE + i] = v;
        }
        memcpy(work, src, (BASE + n) * sizeof *work);
        AirBlock blocks[2] = {
          {.start=0, .end=BASE, .exit=AIR_JMP, .target=1},
          {.start=BASE, .end=BASE+n, .exit=AIR_RET, .result=BASE+n-1}
        };
        AirFunction f = {.v=work,.nv=BASE+n,.vcap=CAP,.block=blocks,.nb=2,.bcap=2,
          .argc=3,.param_f64=param_f64,.is_aot=1,.block_counts=counts};
        AirSchedStats stats;
        assert(air_valid(&f));
        assert(air_schedule_with_target(&f,NULL,&target,(AirSchedMode)mode,&stats));
        assert(air_valid(&f) && f.nv == BASE+n);
        assert(stats.apter64_regions == (tail >= 4 && tail <= 64));
        assert(stats.csr_regions == 1u + (tail == 65));
        assert(blocks[0].target == 1 && blocks[1].start == BASE && blocks[1].end == BASE+n);
        assert(work[blocks[1].result].line == (int)n);
        unsigned seen[CAP] = {0};
        for (unsigned i = 0; i < n; ++i) {
          AirValue v = work[BASE+i];
          unsigned old = (unsigned)v.line - 1u;
          assert(old < n && seen[old]++ == 0);
          /* Reordering stays within each window. Tails shorter than four
             cannot run the scheduler, but their earlier inputs must remap. */
          assert((old < width) == (i < width));
          if (i >= width && tail < 4) assert(old == i);
          AirValue before = src[BASE+old];
          assert(v.op == before.op && v.type == before.type);
          if (v.op == AIR_ARG) {
            assert(v.imm == before.imm);
          } else {
            assert(v.a >= BASE && v.a < BASE+i && work[v.a].line == src[before.a].line);
            assert(v.b >= BASE && v.b < BASE+i && work[v.b].line == src[before.b].line);
            assert(v.c >= BASE && v.c < BASE+i && work[v.c].line == src[before.c].line);
            v.a -= BASE; v.b -= BASE; v.c -= BASE;
          }
          local[i] = v;
        }
        for (unsigned q = 0; q < AIR_ARRAY_COUNT(inputs); ++q) {
          uint64_t want[CAP], got[CAP];
          /* Evaluate the original graph without any scheduled ordinals. */
          for (unsigned i = 0; i < n; ++i) {
            AirValue v = src[BASE+i];
            want[i] = v.op == AIR_ARG ? inputs[q][v.imm] :
              (want[v.a-BASE] ? want[v.b-BASE] : want[v.c-BASE]);
          }
          eval_select_window(local, n, inputs[q], got);
          for (unsigned i = 0; i < n; ++i)
            assert(got[i] == want[(unsigned)local[i].line-1u]);
        }
        tested++;
        reordered += stats.blocks_reordered;
      }
    }
  }
  assert(tested == 64 && reordered > 0);
  printf("split scheduler windows: %u exact permutations, %u reordered\n", tested, reordered);
}

#if defined(__linux__) && defined(__x86_64__)
static uint64_t push_checksum(uint64_t acc, uint64_t item) {
  return (acc ^ item) * UINT64_C(0x100000001b3);
}

static uint64_t call_checksum(uint64_t n, ...) {
  va_list ap;
  va_start(ap, n);
  uint64_t acc = UINT64_C(0xcbf29ce484222325);
  for (uint64_t i = 0; i < n; ++i) acc = push_checksum(acc, va_arg(ap, uint64_t));
  va_end(ap);
  return acc;
}
#endif

/* 48 ordinary positional variadic arguments with repeat edges and late
 * operands. AIR_CALL stays at the end of the exactly 64/65-node producer
 * region; a live base value is consumed after the call. */
static void test_wide_call_across_window_boundaries(void) {
  enum { CAP=67, ARGS=48 };
  uint8_t param_f64[2] = {0};
  uint32_t counts[1] = {100};
  for (unsigned pre = 64; pre <= 65; ++pre) {
    AirValue src[CAP], work[CAP];
    AirCallArg args[ARGS+1], work_args[ARGS+1];
    src[0] = (AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=0,.line=1};
    src[1] = (AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=1,.line=2};
    src[2] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=3,.line=3};
    src[3] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=ARGS,.line=4};
    src[4] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=0,.line=5};
    for (unsigned i = 5; i < pre; ++i)
      src[i] = (AirValue){.op=AIR_ADD,.type=AIR_U64,.a=i<7 ? 0u : (i-2),.b=2,.line=(int)i+1};
    args[0] = (AirCallArg){.val=3};
    for (unsigned j = 0; j < ARGS; ++j) {
      unsigned index = j < 46 ? 5 + j : j == 46 ? pre - 1 : 9;
      args[j + 1] = (AirCallArg){.val=index};
    }
    AirCall call = {.nargs=ARGS+1,.is_vararg=1,.has_vargc_val=1,.vargc_val=4,.vararg_fixed=1};
    src[pre] = (AirValue){.op=AIR_CALL,.type=AIR_U64,.a=1,.aux=0,.line=(int)pre+1};
    src[pre+1] = (AirValue){.op=AIR_XOR,.type=AIR_U64,.a=pre,.b=0,.line=(int)pre+2};
    AirBlock block = {.end=pre+2,.exit=AIR_RET,.result=pre+1};
    AirFunction f = {.v=src,.nv=pre+2,.vcap=CAP,.block=&block,.nb=1,.bcap=1,
      .calls=&call,.ncalls=1,.callcap=1,.call_args=args,.ncall_args=ARGS+1,.call_argcap=ARGS+1,
      .argc=2,.param_f64=param_f64,.is_aot=1,.block_counts=counts};
    assert(air_valid(&f));
    for (int mode = AIR_SCHED_MODE_FAST; mode <= AIR_SCHED_MODE_FULL; ++mode) {
      AirBlock wblock = block;
      AirCall wcall = call;
      memcpy(work,src,f.nv * sizeof *work);
      memcpy(work_args,args,sizeof args);
      AirFunction wf = f;
      wf.v=work; wf.block=&wblock; wf.calls=&wcall; wf.call_args=work_args;
      AirSchedStats stats;
      assert(air_schedule(&wf,NULL,AIR_TARGET_X64_SYSV,(AirSchedMode)mode,&stats));
      assert(air_valid(&wf));
      assert(stats.apter64_regions == (pre == 64) && stats.csr_regions == (pre == 65));
      assert(stats.peak_gpr_before >= 32 && stats.peak_gpr_after >= 32);
      assert(work[pre].op == AIR_CALL && work[work[pre].a].imm == 1);
      assert(work[wcall.vargc_val].line == 5 && work[pre+1].a == pre);
      for (unsigned j = 0; j <= ARGS; ++j)
        assert(work[work_args[j].val].line == src[args[j].val].line);
#if defined(__linux__) && defined(__x86_64__)
      typedef uint64_t (*WideCallback)(uint64_t, ...);
      typedef uint64_t (*GeneratedFn)(uint64_t, WideCallback);
      size_t size = 0;
      GeneratedFn fn = (GeneratedFn)compile_x64_exec(&f,(AirSchedMode)mode,&size,NULL);
      for (uint64_t x = 0; x < 8; ++x) {
        uint64_t base = x == 0 ? 0 : UINT64_MAX - x * UINT64_C(0x137);
        uint64_t expected = UINT64_C(0xcbf29ce484222325);
        for (unsigned j = 1; j <= ARGS; ++j)
          expected = push_checksum(expected, base + 3u * ((args[j].val - 3u) / 2u));
        assert(fn(base,call_checksum) == (expected ^ base));
      }
      assert(munmap((void *)fn,size) == 0);
#endif
    }
  }
}

static void test_native_sched_policy(void) {
  /* No ABI/wire changes: an old x64-only opt-in is still x64-only.
   * Non-AOT stays FAST regardless of unrelated or AOT-only bits. */
  static const AirTarget targets[] = {AIR_TARGET_X64_SYSV, AIR_TARGET_X64_WIN64,
    AIR_TARGET_AARCH64, AIR_TARGET_RV64, AIR_TARGET_S390X};
  for (unsigned i=0; i<AIR_ARRAY_COUNT(targets); ++i) {
    for (unsigned aot=0; aot<=1; ++aot) {
      AirFunction f = {.is_aot=aot};
      f.x64_opt_flags=AIR_X64_OPT_VIRTUAL_SSA;
      assert(air_native_sched_mode(&f,targets[i])==(aot?AIR_SCHED_MODE_EGRAPH:AIR_SCHED_MODE_FAST));
      f.x64_opt_flags|=AIR_X64_OPT_NO_EGRAPH;
      assert(air_native_sched_mode(&f,targets[i])==(!aot?AIR_SCHED_MODE_FAST:
             i<2?AIR_SCHED_MODE_FULL:AIR_SCHED_MODE_EGRAPH));
      f.x64_opt_flags=0;
      f.native_schedule_full=1;
      assert(air_native_sched_mode(&f,targets[i])==(aot?AIR_SCHED_MODE_FULL:AIR_SCHED_MODE_FAST));
    }
  }
}

/* Even a 3-value block returns after the copy peel without scheduling a
 * window. The caller must see the rewritten source's new lifetime and the
 * now-dead copy, not the pre-schedule snapshot. */
static void test_extension_copy_liveness(void) {
  for (unsigned sign = 0; sign < 2; ++sign) {
    AirValue v[] = {
      {.op=AIR_ARG, .type=AIR_U64},
      {.op=AIR_COPY, .type=AIR_U32, .a=0},
      {.op=sign ? AIR_SEXT : AIR_ZEXT, .type=AIR_U64, .a=1, .aux=2},
    };
    AirBlock b = {.end=3, .exit=AIR_RET, .result=2};
    uint8_t pf64[] = {0};
    AirFunction f = {.v=v, .nv=3, .vcap=3, .block=&b, .nb=1, .bcap=1,
                     .argc=1, .param_f64=pf64, .is_aot=1};
    unsigned last[3]; uint16_t uses[3];
    AirAllocation a = {.last=last, .uses=uses, .cap=3};
    air_liveness_block(&f, &a, &b);
    assert(last[0] == 2 && last[1] == 3);
    assert(air_schedule(&f, &a, AIR_TARGET_X64_SYSV, AIR_SCHED_MODE_EGRAPH, NULL));
    assert(v[2].a == 0 && last[0] == 3 && last[1] == 0 &&
           uses[0] == 1 && uses[1] == 0);
  }
}

/* The per-opcode x64 model shares its execution class with the scalar class
 * model, and opcodes it does not list fall back to that class. */
static void test_opcode_cost_model(void) {
  AirSchedTarget t = air_sched_target_default(AIR_TARGET_X64_SYSV);
  const AirSchedCostModel *x64=air_sched_cost_model(t.cost_model);
  assert(t.cost_model==AIR_SCHED_COST_MODEL_X64 && x64 && x64->x64_fold_pairs);
  /* The shared lane operations retain the old dedicated compare costs. */
  AirValue cmp={.op=AIR_V256_LANE_MEM,.aux=AIR_LANE_CMPEQ|AIR_LANE_MEM_LE,.imm=4};
  assert(air_sched_value_cost(x64,&cmp).unit == 2 /* UNIT_MEM */);
  cmp.op=AIR_V128_LANE_MEM;
  assert(air_sched_value_cost(x64,&cmp).unit == 1 /* UNIT_FP */);
  assert(air_value_mem_class(&cmp)==AIR_OP_MEM_BARRIER);
  cmp.op=AIR_V256_LANE_MEM;
  assert(air_value_mem_class(&cmp)==AIR_OP_MEM_RMW);
  /* A listed integer op reports the table's class. */
  assert(air_sched_op_unit(x64, AIR_ADD, 2) == x64->op[AIR_ADD].unit);
  /* An unlisted opcode keeps the scalar class instead of the zero row. */
  assert(air_sched_op_unit(x64, AIR_NOP, 2) == 2);
  AirValue w={.op=AIR_WORD_BUILTIN,.type=AIR_U64,.aux=air_word_builtin_mode(AIR_WORD_OP_CTZ,8,0)};
  assert(air_sched_value_cost(x64,&w).lat==2);
  w.aux|=AIR_WORD_BUILTIN_REQUIRE_BMI;
  assert(air_sched_value_cost(x64,&w).lat==1);
  w.aux=air_word_builtin_mode(AIR_WORD_OP_POPCNT,8,0);
  assert(air_sched_value_cost(x64,&w).lat==3);
  AirSchedTarget a64=air_sched_target_default(AIR_TARGET_AARCH64);
  const AirSchedCostModel *arm=air_sched_cost_model(a64.cost_model);
  assert(arm && air_sched_value_cost(arm,&w).unit==1 /* UNIT_FP */);
  w.aux=air_word_builtin_mode(AIR_WORD_OP_BSR,4,0);
  assert(!air_sched_value_cost(arm,&w).lat);
  /* Embedder family-wide table remains the fallback with no word rows. */
  AirSchedCostModel custom={0};
  custom.op[AIR_WORD_BUILTIN]=(AirSchedOpCost){7,3,2,0};
  AirSchedOpCost cost=air_sched_value_cost(&custom,&w);
  assert(cost.lat==7 && cost.rtq==3 && cost.uops==2 && !cost.unit);
  custom.mode[AIR_WORD_OP_BSR]=(AirSchedOpCost){9,5,4,1};
  cost=air_sched_value_cost(&custom,&w);
  assert(cost.lat==9 && cost.rtq==5 && cost.uops==4 && cost.unit==1);
  /* E2K has its own existing base model, but no word-family lowering/cost. */
  AirSchedTarget e = air_sched_target_default(AIR_TARGET_E2K);
  const AirSchedCostModel *e2k=air_sched_cost_model(e.cost_model);
  assert(e2k && !e2k->mode[AIR_WORD_OP_BSR].lat);
  assert(e2k->mode[AIR_MODE_COST_MEMORY_COPY].lat==5);
  assert(e2k->mode[AIR_MODE_COST_MEMORY_FILL].lat==4);
  assert(e2k->mode[AIR_MODE_COST_MEMORY_COMPARE].lat==6);
  assert(air_sched_op_unit(e2k, AIR_ADD, 1) ==
         (e2k->op[AIR_ADD].lat ? e2k->op[AIR_ADD].unit : 1));
  assert(air_sched_target_default(AIR_TARGET_X64_WIN64).cost_model==t.cost_model);
  assert(air_sched_target_default(AIR_TARGET_RV64).cost_model==AIR_SCHED_COST_MODEL_RV64);
  assert(air_sched_target_default(AIR_TARGET_S390X).cost_model==AIR_SCHED_COST_MODEL_S390X);
  assert(air_sched_target_default(AIR_TARGET_WASM64).cost_model==AIR_SCHED_COST_MODEL_NONE);
  const AirSchedCostModel *scalar=air_sched_cost_model(AIR_SCHED_COST_MODEL_NONE);
  assert(scalar && !air_sched_value_cost(scalar,&w).lat && !scalar->x64_fold_pairs);
  assert(!air_sched_cost_model(AIR_SCHED_COST_MODEL_COUNT));
  assert(!air_sched_cost_model(UINT8_MAX));
}

/* Exercise both scheduler windows with a copied descriptor: identical
 * builtin and explicit custom rows must yield identical schedules/stats.
 * A custom row that changes word latency must change the evaluated cycles. */
static void test_explicit_cost_model_schedule(void) {
  for (unsigned n=32;n<=128;n*=4) {
    AirValue v[128]={0},w[128],z[128];
    v[0]=(AirValue){.op=AIR_ARG,.type=AIR_U64};
    v[1]=(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=1};
    for (unsigned i=2;i<n;i++)
      v[i]=(i%4==0)?(AirValue){.op=AIR_WORD_BUILTIN,.type=AIR_U64,
          .a=i-2,.aux=air_word_builtin_mode(AIR_WORD_OP_POPCNT,8,0)}:
        (AirValue){.op=AIR_ADD,.type=AIR_U64,.a=i-1,.b=i-2};
    memcpy(w,v,n*sizeof *v); memcpy(z,v,n*sizeof *v);
    AirBlock a={.end=n,.exit=AIR_RET,.result=n-1},b=a,c=a;
    uint8_t pf64[2]={0};
    AirFunction f={.v=v,.nv=n,.vcap=n,.block=&a,.nb=1,.bcap=1,
      .argc=2,.param_f64=pf64,.is_aot=1};
    AirFunction g=f,h=f; g.v=w; g.block=&b; h.v=z; h.block=&c;
    AirSchedTarget t=air_sched_target_default(AIR_TARGET_RV64);
    AirSchedCostModel custom=*air_sched_cost_model(t.cost_model);
    AirSchedStats sa={0},sb={0},sc={0};
    t.gpr_limit=2;
    assert(air_valid(&f));
    assert(air_schedule_with_target(&f,NULL,&t,AIR_SCHED_MODE_FULL,&sa));
    assert(air_schedule_with_custom_costs(&g,NULL,&t,AIR_SCHED_MODE_FULL,&sb,NULL,NULL,&custom));
    assert(!memcmp(v,w,n*sizeof *v) && a.result==b.result);
    assert(!memcmp(&sa,&sb,sizeof sa));
    assert(sa.blocks_scheduled>0);
    assert(n==32 ? sa.apter64_regions>0 : sa.csr_regions>0);
    custom.mode[AIR_WORD_OP_POPCNT]=(AirSchedOpCost){29,5,4,1};
    assert(air_schedule_with_custom_costs(&h,NULL,&t,AIR_SCHED_MODE_FULL,&sc,NULL,NULL,&custom));
    assert(sc.crit_cycles_before>sa.crit_cycles_before ||
           sc.crit_cycles_after>sa.crit_cycles_after);
    assert(air_valid(&h));
    assert(!air_schedule_with_custom_costs(&h,NULL,&t,AIR_SCHED_MODE_FULL,NULL,NULL,NULL,NULL));
    custom.mode[AIR_WORD_OP_POPCNT].unit=3;
    assert(!air_schedule_with_custom_costs(&h,NULL,&t,AIR_SCHED_MODE_FULL,NULL,NULL,NULL,&custom));
    custom.mode[AIR_WORD_OP_POPCNT].unit=1; custom.x64_fold_pairs=2;
    assert(!air_schedule_with_custom_costs(&h,NULL,&t,AIR_SCHED_MODE_FULL,NULL,NULL,NULL,&custom));
    t.cost_model=UINT8_MAX;
    assert(!air_sched_target_valid(&t));
    assert(!air_schedule_with_target(&h,NULL,&t,AIR_SCHED_MODE_FULL,NULL));
    assert(!air_schedule_with_target(&h,NULL,&t,AIR_SCHED_MODE_OFF,NULL));
  }
}

int main(void) {
  test_native_sched_policy();
  test_csr_wide_frontier();
  test_argument_capture_before_clobbers();
  test_apter64_repeated_operand();
  test_csr_repeated_operand();
  test_dense_select_operand_windows();
  test_split_window_remap();
  test_wide_call_across_window_boundaries();
  test_pressure_reduction_and_parity();
  test_hazards_and_memory_barriers();
  test_prefetch_effect();
  test_cir_hazard_certificate();
  test_cir_hazard_certificate_win();
  test_affine_offset_wraparound();
  test_pgo_gating();
  test_loop_mask();
  test_can_schedule_bypass();
  test_closed_label_schedule();
  test_egraph_saturation_and_apter64();
  test_apter64_vs_csr_boundary_differential();
  test_egraph_congruence_closure();
  test_egraph_lhs_constants();
  test_call_remap_and_gt32_args();
  test_trap_vs_nonframe_load_ordering();
  test_egraph_real_compaction_multiblock();
  test_egraph_packed_metadata();
  test_egraph_external_immediate_tag();
  test_egraph_slide_cold_shared_calls();
  test_egraph_shared_call_suffix();
  test_egraph_suffix_liveness();
  test_aux_guard_and_cyclic_acyclic_extraction();
  test_egraph_semantic_noop_check();
  test_arg_pin_and_i32_width_guard();
  test_extension_copy_liveness();
  test_opcode_cost_model();
  test_explicit_cost_model_schedule();
  puts("test_air_sched: ALL PASSED");
  return 0;
}
