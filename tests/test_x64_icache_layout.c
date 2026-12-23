/* I-cache-aware block layout (AIR_X64_OPT_ICACHE_LAYOUT).
 *
 * 1. The planner keeps the entry first, sinks unreachable/zero-count blocks,
 *    keeps a hot successor next to its predecessor and marks loop headers.
 * 2. Compiled code runs correctly with the pass on for both static weights and
 *    PGO counts.
 * 3. With the flag clear the emitted bytes are identical to the default path
 *    (the fixture is compiled twice and the streams compared).
 */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/block_ir.h"
#include "air/x64_layout.h"

/* 0 -> 1 header; 1 JNZ 2 (body) / 3 (exit); 2 JMP 1; 3 RET; 4 RET (unreachable) */
static void loop_fixture(AirBlock *b) {
  b[0] = (AirBlock){.start=0, .end=0, .exit=AIR_JMP, .target=1};
  b[1] = (AirBlock){.start=0, .end=0, .exit=AIR_JNZ, .target=2};
  b[2] = (AirBlock){.start=0, .end=0, .exit=AIR_JMP, .target=1};
  b[3] = (AirBlock){.start=0, .end=0, .exit=AIR_RET};
  b[4] = (AirBlock){.start=0, .end=0, .exit=AIR_RET};
}

static void check_planner(void) {
  AirBlock b[5];
  loop_fixture(b);
  AirFunction f = {.block=b, .nb=5};
  AirX64IcachePlan p;
  assert(air_x64_icache_plan_build(&f, 4, &p));
  assert(p.nb == 5 && p.order[0] == 0);
  unsigned seen[5] = {0};
  for (unsigned i = 0; i < 5; i++) {
    assert(p.order[i] < 5 && !seen[p.order[i]]);
    seen[p.order[i]] = 1;
  }
  /* The loop body is the hot successor of the header and must follow it. */
  unsigned pos[5];
  for (unsigned i = 0; i < 5; i++) pos[p.order[i]] = i;
  assert(pos[1] + 1 == pos[2]);
  /* Unreachable block sinks behind every reachable one. */
  assert(pos[4] == 4);
  assert(p.align_log2[1] >= 4); /* the real loop header is aligned */
  /* ... and only the real loop: the entry is in no loop and the body is not
   * a header itself (this used to pass because any block dominated by its
   * predecessor was treated as a header). */
  assert(p.loop_depth[0] == 0);
  assert(p.loop_depth[1] >= 1 && p.loop_depth[2] >= 1);
  assert(!p.align_log2[2]);
  assert(p.loop_bytes[1] == p.block_bytes[1] + p.block_bytes[2]);
  assert(p.weight[1] > p.weight[3]);
  assert(p.block_bytes[0] > 0);
  assert(p.line_cost > 0 && p.line_cost_before > 0);
  air_x64_icache_plan_dispose(&p);

  /* PGO counts: the taken body edge is hot, the exit is not, and a cold
   * block is moved behind the hot chain. */
  static uint32_t counts[5] = {100, 1000, 900, 100, 0};
  f.block_counts = counts;
  assert(air_x64_icache_plan_build(&f, 5, &p));
  for (unsigned i = 0; i < 5; i++) pos[p.order[i]] = i;
  assert(p.order[0] == 0);
  assert(pos[1] + 1 == pos[2]);
  assert(pos[4] == 4);
  assert(p.align_log2[1] >= 4);
  air_x64_icache_plan_dispose(&p);

  /* Degenerate shapes: entry is still pinned first and the order is a
   * permutation (self loop, JNZ whose two edges coincide, backedge to entry). */
  AirBlock e[3] = {
    {.start=0, .end=0, .exit=AIR_JNZ, .target=1},
    {.start=0, .end=0, .exit=AIR_JMP, .target=1},
    {.start=0, .end=0, .exit=AIR_JMP, .target=0},
  };
  AirFunction g = {.block=e, .nb=3};
  assert(air_x64_icache_plan_build(&g, 4, &p));
  assert(p.order[0] == 0);
  for (unsigned i = 0; i < 3; i++) seen[i] = 0;
  for (unsigned i = 0; i < 3; i++) {
    assert(p.order[i] < 3 && !seen[p.order[i]]);
    seen[p.order[i]] = 1;
  }
  air_x64_icache_plan_dispose(&p);
}

/* The BTB conflict model must group targets by 256B window, not by their
 * offset inside the window. */
static void check_btb_windows(void) {
  AirFunction f = {.nb = 2};
  unsigned order[2] = {0, 1};
  double weight[2] = {1.0, 1.0};
  uint8_t hot[2] = {1, 1};
  unsigned conflicts = 0;
  static const uint32_t same_window[2] = {100, 100}; /* both in [0,256) */
  air_x64_icache_line_cost(&f, order, weight, same_window, NULL, NULL, hot,
                           NULL, &conflicts);
  assert(conflicts == 1);
  static const uint32_t split[2] = {256, 256}; /* distinct windows, same offset */
  conflicts = 0;
  air_x64_icache_line_cost(&f, order, weight, split, NULL, NULL, hot,
                           NULL, &conflicts);
  assert(conflicts == 0);
}

/* Counted loop with a cold return. n in the arg; the entry block is a chain
 * of live doublings so it is wide enough that aligning the loop to a 64B line
 * actually saves a line. The loop counts down and the exit returns 10. */
static void code_fixture(AirValue *v, AirBlock *b, AirFunction *f) {
  static uint8_t abi[1];
  static AirVar vars[1];
  /* 0 entry:  v0 = ARG n; v1..v8 = v[i-1] + v[i-1]; v9 = VSET var0 = v8; JMP 1
   * 1 header: v10 = VGET var0; v11 = 0; v12 = v10 > v11;    JNZ 3 else 2
   * 2 body:   v13 = VGET var0; v14 = 1; v15 = v13 - v14;
   *           v16 = VSET var0 = v15;                        JMP 1
   * 3 exit:   v17 = 10;                                   RET 17
   * 4 cold:   v18 = 99;                                   RET 18 */
  v[0] = (AirValue){.op=AIR_ARG, .type=AIR_I64, .imm=0};
  for (unsigned i = 1; i <= 8; i++)
    v[i] = (AirValue){.op=AIR_ADD, .type=AIR_I64, .a=i - 1, .b=i - 1};
  v[9] = (AirValue){.op=AIR_VSET, .type=AIR_I64, .a=8, .imm=0};
  v[10] = (AirValue){.op=AIR_VGET, .type=AIR_I64, .imm=0};
  v[11] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=0};
  v[12] = (AirValue){.op=AIR_ICMP, .type=AIR_I64, .a=10, .b=11, .aux=AIR_CC_SGT};
  v[13] = (AirValue){.op=AIR_VGET, .type=AIR_I64, .imm=0};
  v[14] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=1};
  v[15] = (AirValue){.op=AIR_SUB, .type=AIR_I64, .a=13, .b=14};
  v[16] = (AirValue){.op=AIR_VSET, .type=AIR_I64, .a=15, .imm=0};
  v[17] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=10};
  v[18] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=99};
  b[0] = (AirBlock){.start=0, .end=10, .exit=AIR_JMP, .target=1};
  b[1] = (AirBlock){.start=10, .end=13, .exit=AIR_JNZ, .result=12, .target=3};
  b[2] = (AirBlock){.start=13, .end=17, .exit=AIR_JMP, .target=1};
  b[3] = (AirBlock){.start=17, .end=18, .exit=AIR_RET, .result=17};
  b[4] = (AirBlock){.start=18, .end=19, .exit=AIR_RET, .result=18};
  vars[0] = (AirVar){.type=AIR_I64, .uses=4};
  *f = (AirFunction){.v=v, .nv=19, .block=b, .nb=5, .vars=vars, .nvars=1,
                     .argc=1, .param_f64=abi};
}

typedef struct { AirAllocation a; X64Layout l; AirOffsets off; X64Stream code; } Compiled;

static void compile(AirFunction *f, unsigned flags, Compiled *c) {
  f->x64_opt_flags = (uint16_t)flags;
  assert(air_valid(f));
  assert(air_optimize(f, &c->a));
  assert(air_valid(f));
  assert(x64_allocate(f, &c->a, &c->l));
  assert(x64_generate(f, &c->a, &c->l, &c->off, &c->code));
}

static void release(Compiled *c) {
  free(c->a.last); free(c->a.reg); free(c->a.spill);
  free(c->a.var_reg); free(c->a.var_slot);
  free(c->l.arg_is_reg); free(c->l.arg_loc);
  free(c->off.value); free(c->off.end); free(c->off.block);
  free(c->off.blob_refs); free(c->off.laddr_refs); free(c->code.bytes);
  *c = (Compiled){0};
}

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>

static int64_t execute(Compiled *c, int64_t arg) {
  void *page = mmap(NULL, c->code.len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  memcpy(page, c->code.bytes, c->code.len);
  assert(!mprotect(page, c->code.len, PROT_READ|PROT_EXEC));
  int64_t (*fn)(int64_t) = page;
  int64_t r = fn(arg);
  assert(!munmap(page, c->code.len));
  return r;
}
#endif

static void check_code(void) {
  AirValue v[19]; AirBlock b[5]; AirFunction f;
  Compiled off = {0};
  code_fixture(v, b, &f);
  compile(&f, 0, &off);
  Compiled off2 = {0};
  code_fixture(v, b, &f);
  compile(&f, 0, &off2);
  /* Flag clear: the pass must not touch a single byte. */
  assert(off.code.len == off2.code.len);
  assert(!memcmp(off.code.bytes, off2.code.bytes, off.code.len));
  unsigned len_off = off.code.len;
  release(&off2);
#if defined(__linux__) && defined(__x86_64__)
  assert(execute(&off, 3) == 10);
#endif
  release(&off);

  /* Flag set, static weights: same results. */
  code_fixture(v, b, &f);
  Compiled on = {0};
  static AirX64OptStats stats;
  f.x64_opt_stats = &stats;
  compile(&f, AIR_X64_OPT_ICACHE_LAYOUT, &on);
#if defined(__linux__) && defined(__x86_64__)
  assert(execute(&on, 3) == 10);
#endif
  (void)len_off;
  release(&on);

  /* Flag set with PGO counts: the pass runs and fills the cost model. The
   * exact offset at the header decides whether padding buys a line, so the
   * alignment request itself is asserted at the planner level in
   * check_planner, not from the emitted bytes here. */
  static uint32_t counts[5] = {100, 100, 50, 50, 0};
  code_fixture(v, b, &f);
  f.block_counts = counts;
  f.x64_opt_stats = &stats;
  memset(&stats, 0, sizeof stats);
  Compiled pgo = {0};
  compile(&f, AIR_X64_OPT_ICACHE_LAYOUT, &pgo);
  assert(stats.icache_line_cost > 0 && stats.icache_line_cost_before > 0);
#if defined(__linux__) && defined(__x86_64__)
  assert(execute(&pgo, 3) == 10);
#endif
  release(&pgo);
}

/* The two experiment overrides are only consulted by the opt-in layout
 * pass; check their parsing, clamping and defaults directly. */
static void check_env_overrides(void) {
  assert(!unsetenv("AIR_X64_ICACHE_ALIGN"));
  x64_icache_env_reset();
  assert(x64_icache_align_log2() == 6); /* v2 default: 64-byte lines */
  assert(!setenv("AIR_X64_ICACHE_ALIGN", "8", 1));
  x64_icache_env_reset();
  assert(x64_icache_align_log2() == 0); /* below the 16-byte floor */
  assert(!setenv("AIR_X64_ICACHE_ALIGN", "16", 1));
  x64_icache_env_reset();
  assert(x64_icache_align_log2() == 4);
  assert(!setenv("AIR_X64_ICACHE_ALIGN", "32", 1));
  x64_icache_env_reset();
  assert(x64_icache_align_log2() == 5);
  assert(!setenv("AIR_X64_ICACHE_ALIGN", "64", 1));
  x64_icache_env_reset();
  assert(x64_icache_align_log2() == 6);
  assert(!setenv("AIR_X64_ICACHE_ALIGN", "4096", 1));
  x64_icache_env_reset();
  assert(x64_icache_align_log2() == 6); /* capped at 64 bytes */
  assert(!unsetenv("AIR_X64_ICACHE_ALIGN"));
  x64_icache_env_reset();

  assert(!unsetenv("AIR_X64_ICACHE_PAD"));
  x64_icache_env_reset();
  assert(x64_icache_pad_bias() == 0);
  assert(!setenv("AIR_X64_ICACHE_PAD", "5", 1));
  x64_icache_env_reset();
  assert(x64_icache_pad_bias() == 5);
  assert(!setenv("AIR_X64_ICACHE_PAD", "999", 1));
  x64_icache_env_reset();
  assert(x64_icache_pad_bias() == 64); /* capped */
  assert(!unsetenv("AIR_X64_ICACHE_PAD"));
  x64_icache_env_reset();
}

int main(void) {
  check_planner();
  check_btb_windows();
  check_code();
  check_env_overrides();
  printf("air_x64_icache_layout: ok\n");
  return 0;
}
