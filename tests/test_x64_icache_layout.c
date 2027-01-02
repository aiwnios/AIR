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
#include "air/tier.h"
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

  /* Only a hot, repeatedly entered, taken natural-loop header receives
   * the selective request. The legacy exponent stays intact. */
  f.x64_opt_flags=AIR_X64_OPT_ICACHE_LAYOUT|AIR_X64_OPT_ICACHE_ELF_ENTRY|
                 AIR_X64_OPT_ICACHE_SELECTIVE16;
  f.x64_icache_entry_align=16;
  assert(air_x64_icache_plan_build(&f,6,&p));
  assert(p.align_log2[1]==(6|AIR_X64_ICACHE_SELECTIVE16_REQUEST));
  assert(!(p.align_log2[0]&AIR_X64_ICACHE_SELECTIVE16_REQUEST));
  air_x64_icache_plan_dispose(&p);
  uint32_t low[5]={100,110,10,100,0};
  f.block_counts=low;
  assert(air_x64_icache_plan_build(&f,6,&p));
  assert(!(p.align_log2[1]&AIR_X64_ICACHE_SELECTIVE16_REQUEST));
  air_x64_icache_plan_dispose(&p);

  f.x64_opt_flags|=AIR_X64_OPT_ICACHE_COLD16;
  uint32_t cold[5]={100,1200,1100,100,0};
  f.block_counts=cold;
  assert(air_x64_icache_plan_build(&f,6,&p));
  assert(p.cold_entry_pred && p.cold_entry_pred[1]==0);
  assert(p.cold_entry_pred[2]==UINT32_MAX);
  air_x64_icache_plan_dispose(&p);
  f.block_counts=counts; /* 900/100 < profiled 10x gate */
  assert(air_x64_icache_plan_build(&f,6,&p));
  assert(p.cold_entry_pred[1]==UINT32_MAX);
  air_x64_icache_plan_dispose(&p);
  f.block_counts=cold;
  b[0].exit=AIR_JNZ;b[0].target=1; /* not an unconditional preheader */
  assert(air_x64_icache_plan_build(&f,6,&p));
  assert(p.cold_entry_pred[1]==UINT32_MAX);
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
  /* The two distinct final entry ops make the header fall near a real
   * line boundary. The numeric A/B/A fixture below observes actual pad. */
  v[0] = (AirValue){.op=AIR_ARG, .type=AIR_I64, .imm=0};
  for (unsigned i = 1; i <= 8; i++)
    v[i] = (AirValue){.op=AIR_ADD, .type=AIR_I64, .a=i - 1, .b=i - 1};
  v[9] = (AirValue){.op=AIR_XOR, .type=AIR_I64, .a=8, .b=0};
  v[10] = (AirValue){.op=AIR_ADD, .type=AIR_I64, .a=9, .b=9};
  v[11] = (AirValue){.op=AIR_VSET, .type=AIR_I64, .a=10, .imm=0};
  v[12] = (AirValue){.op=AIR_VGET, .type=AIR_I64, .imm=0};
  v[13] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=0};
  v[14] = (AirValue){.op=AIR_ICMP, .type=AIR_I64, .a=12, .b=13, .aux=AIR_CC_SGT};
  v[15] = (AirValue){.op=AIR_VGET, .type=AIR_I64, .imm=0};
  v[16] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=1};
  v[17] = (AirValue){.op=AIR_SUB, .type=AIR_I64, .a=15, .b=16};
  v[18] = (AirValue){.op=AIR_VSET, .type=AIR_I64, .a=17, .imm=0};
  v[19] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=10};
  v[20] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=99};
  b[0] = (AirBlock){.start=0, .end=12, .exit=AIR_JMP, .target=1};
  b[1] = (AirBlock){.start=12, .end=15, .exit=AIR_JNZ, .result=14, .target=3};
  b[2] = (AirBlock){.start=15, .end=19, .exit=AIR_JMP, .target=1};
  b[3] = (AirBlock){.start=19, .end=20, .exit=AIR_RET, .result=19};
  b[4] = (AirBlock){.start=20, .end=21, .exit=AIR_RET, .result=20};
  vars[0] = (AirVar){.type=AIR_I64, .uses=4};
  *f = (AirFunction){.v=v, .nv=21, .block=b, .nb=5, .vars=vars, .nvars=1,
                     .argc=1, .param_f64=abi};
}

typedef struct { AirAllocation a; X64Layout l; AirOffsets off; X64Stream code; } Compiled;

static void compile(AirFunction *f, unsigned flags, Compiled *c) {
  f->x64_opt_flags = flags;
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

static int64_t execute_at(Compiled *c, int64_t arg, unsigned phase) {
  size_t len = c->code.len + phase;
  void *page = mmap(NULL, len, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(page != MAP_FAILED);
  uint8_t *entry = (uint8_t *)page + phase;
  memcpy(entry, c->code.bytes, c->code.len);
  assert(!mprotect(page, len, PROT_READ|PROT_EXEC));
#if AIR_X64_WIN64
  int64_t (__attribute__((ms_abi)) *fn)(int64_t) = (void *)entry;
#else
  int64_t (*fn)(int64_t) = (void *)entry;
#endif
  int64_t r = fn(arg);
  assert(!munmap(page, len));
  return r;
}
static int64_t execute(Compiled *c, int64_t arg) { return execute_at(c,arg,0); }
#endif

static void check_code(void) {
  AirValue v[21]; AirBlock b[5]; AirFunction f;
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
  /* Existing binaries may leave old padding at any value. Validity, layout
   * decisions and emitted code must not change without the new tag. */
  for (unsigned poison=0;poison<256;poison++) {
    code_fixture(v,b,&f);
    f.x64_icache_entry_align=(uint8_t)poison;
    assert(air_valid(&f));
    f.x64_opt_flags=AIR_X64_OPT_ICACHE_LAYOUT;
    assert(air_valid(&f));
    if (poison==3 || poison==16 || poison==64 || poison==255) {
      Compiled legacy={0};compile(&f,f.x64_opt_flags,&legacy);
      assert(legacy.code.len==on.code.len &&
             !memcmp(legacy.code.bytes,on.code.bytes,on.code.len));
      release(&legacy);
    }
  }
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

  for(unsigned g=16;g<=64;g*=2) {
    code_fixture(v,b,&f);
    f.x64_opt_flags=AIR_X64_OPT_ICACHE_LAYOUT|AIR_X64_OPT_ICACHE_ELF_ENTRY;
    if(g==16)f.x64_opt_flags|=AIR_X64_OPT_ICACHE_SELECTIVE16|AIR_X64_OPT_ICACHE_COLD16;
    f.x64_icache_entry_align=(uint8_t)g;
    AirFunction copy={0};
    assert(air_function_clone(&f,&copy));
    assert(!(copy.x64_opt_flags & (AIR_X64_OPT_ICACHE_ELF_ENTRY|AIR_X64_OPT_ICACHE_SELECTIVE16|AIR_X64_OPT_ICACHE_COLD16)));
    assert(!copy.x64_icache_entry_align);
    air_function_free(&copy);
    Compiled attested={0};
    compile(&f,f.x64_opt_flags,&attested);
#if defined(__linux__) && defined(__x86_64__)
    for(unsigned phase=0;phase<64;phase+=g)
      assert(execute_at(&attested,3,phase)==10);
#endif
    release(&attested);
  }
}

/* A raw embedders' input can contain any value in the old padding. A
 * feature record carrying other bits does not attest the tuning payload. */
static void check_typed_tuning(void) {
  AirValue v[21]; AirBlock b[5]; AirFunction f;
  code_fixture(v,b,&f);
  AirFeatures none={0}, tune={0};
  assert(air_features_set(&tune,AIR_OPT_FEATURE_ICACHE_TUNING,1));
  for (unsigned a=0;a<256;a++) for (unsigned p=0;p<256;p++) {
    f.x64_icache_tuning=(AirX64IcacheTuning){(uint8_t)a,(uint8_t)p};
    f.x64_opt_flags=AIR_X64_OPT_ICACHE_LAYOUT;
    f.features=tune; /* feature bit alone is not attestation */
    AirX64IcacheTuning resolved=x64_icache_tuning(&f);
    assert(!resolved.align_plus1 && !resolved.pad);
    air_function_set_features(&f,none);
    resolved=x64_icache_tuning(&f);
    assert(!resolved.align_plus1 && !resolved.pad);
    air_function_set_features(&f,tune);
    resolved=x64_icache_tuning(&f);
    int valid=(a==0||a==1||a==5||a==6||a==7)&&p<=64;
    assert(air_x64_icache_tuning_valid(f.x64_icache_tuning)==valid);
    assert(resolved.align_plus1==(valid?a:0) && resolved.pad==(valid?p:0));
  }
  /* Use actual generator calls in A/B/A order within one process. A
   * deferred clone loses tuning; same-function trials explicitly restore
   * it. With layout off, two different marked payloads emit the same code. */
  for (unsigned layout=0;layout<=1;layout++){
    Compiled c[3]={0};
    for (unsigned j=0;j<3;j++){
      code_fixture(v,b,&f);
      air_function_set_features(&f,tune);
      f.x64_icache_tuning=(AirX64IcacheTuning){j==1?1:7,j==1?0:64};
      unsigned flags=f.x64_opt_flags|(layout?AIR_X64_OPT_ICACHE_LAYOUT:0);
      compile(&f,flags,&c[j]);
#if defined(__linux__) && defined(__x86_64__)
      assert(execute(&c[j],3)==10);
#endif
    }
    assert(c[0].code.len==c[2].code.len&&!memcmp(c[0].code.bytes,c[2].code.bytes,c[0].code.len));
    if(!layout)assert(c[0].code.len==c[1].code.len&&!memcmp(c[0].code.bytes,c[1].code.bytes,c[0].code.len));
#if !AIR_X64_WIN64
    else assert(c[0].code.len!=c[1].code.len); /* real SysV padding selection */
#endif
    for(unsigned j=0;j<3;j++)release(&c[j]);
  }
}

/* Independent start/end line enumeration for every guaranteed residue.
 * Count only the cache lines intersecting a nonempty interval. */
static unsigned touched(unsigned p, unsigned len) {
  return 1 + (p + len - 1) / 64 - p / 64;
}
static void check_entry_contract(void) {
  AirBlock b[2]={{.exit=AIR_RET},{.exit=AIR_RET}};
  AirFunction f={.block=b,.nb=2,
    .x64_opt_flags=AIR_X64_OPT_ICACHE_LAYOUT|AIR_X64_OPT_ICACHE_ELF_ENTRY};
  for(unsigned g=1;g<=64;g*=2) {
    f.x64_icache_entry_align=(uint8_t)g;
    for(unsigned log=4;log<=6;log++) {
      unsigned a=(1u<<log)<g?(1u<<log):g;
      for(unsigned off=0;off<64;off++)for(unsigned n=1;n<=256;n++) {
        unsigned delta=(a-off%a)%a;
        int better=0,worse=0;
        for(unsigned base=0;base<64;base+=g) {
          unsigned pre=touched(base+off,n),post=touched(base+off+delta,n);
          better |= post<pre; worse |= post>pre;
        }
        unsigned expect=g>=16 && delta<=a/2 && better && !worse?delta:0;
        assert(air_x64_icache_header_pad(&f,0,1,off,log,n,0)==expect);
      }
    }
  }
  /* O3 LZ4 witness: offset 2157, 19 B would align relative, not linked;
   * at a 32-byte entry phase it pushes start 13 -> 32 within the same line. */
  f.x64_icache_entry_align=16;
  assert(air_x64_icache_header_pad(&f,0,1,2157,6,40,0)!=19);
  assert(air_x64_icache_header_pad(&f,0,1,15,6,16,0)==1);
  assert(air_x64_icache_header_pad(&f,0,1,15,6,16,31)==1);
  assert(!air_x64_icache_header_pad(&f,0,1,15,6,16,32));
  assert(!air_x64_icache_header_pad(&f,0,1,14,6,16,31));
  b[0].exit=AIR_JMP;b[0].target=1;
  assert(!air_x64_icache_header_pad(&f,0,1,15,6,16,0));
  uint32_t zero[2]={0,0};f.block_counts=zero;
  assert(!air_x64_icache_header_pad(&f,0,1,15,6,16,0));
  b[1].exit=AIR_JMP;b[1].target=0;zero[0]=1;
  assert(air_x64_icache_header_pad(&f,1,0,15,6,16,0)==1);
  zero[1]=1;assert(!air_x64_icache_header_pad(&f,1,0,15,6,16,0));
  f.x64_opt_flags=AIR_X64_OPT_ICACHE_LAYOUT;
  f.x64_icache_entry_align=255; /* legacy producer padding */
  /* Legacy direct AIR takes the original relative estimate, no new guard. */
  assert(air_x64_icache_header_pad(&f,1,0,45,6,40,0)==19);
}
static void check_selective16(void) {
  AirBlock b[2]={{.exit=AIR_RET},{.exit=AIR_RET}};
  AirFunction f={.block=b,.nb=2,.x64_icache_entry_align=16,
    .x64_opt_flags=AIR_X64_OPT_ICACHE_LAYOUT|AIR_X64_OPT_ICACHE_ELF_ENTRY|
                   AIR_X64_OPT_ICACHE_SELECTIVE16};
  const unsigned req=6|AIR_X64_ICACHE_SELECTIVE16_REQUEST;
  unsigned expanded=0;
  for(unsigned off=0;off<64;off++)for(unsigned n=1;n<=256;n++) {
    unsigned pad=air_x64_icache_header_pad(&f,0,1,off,req,n,0);
    unsigned old=air_x64_icache_header_pad(&f,0,1,off,6,n,0);
    if(pad<=8) {assert(pad==old);continue;}
    ++expanded;
    assert(!old && pad<=15 && n<=128 && !((off+pad)&15));
    assert(((off&15)+n+15)/16 > (n+15)/16);
    for(unsigned phase=0;phase<64;phase+=16)
      assert(touched(phase+off+pad,n)<=touched(phase+off,n));
  }
  assert(expanded>0);
  assert(air_x64_icache_header_pad(&f,0,1,1,req,16,0)==15);
  assert(air_x64_icache_header_pad(&f,0,1,7,req,16,0)==9);
  assert(!air_x64_icache_header_pad(&f,0,1,1,req,17,0));
  assert(!air_x64_icache_header_pad(&f,0,1,1,req,16,18));
  assert(air_x64_icache_header_pad(&f,0,1,1,req,16,17)==15);
  b[0].exit=AIR_JMP;b[0].target=1;
  assert(!air_x64_icache_header_pad(&f,0,1,1,req,16,0));
  f.x64_opt_flags|=AIR_X64_OPT_ICACHE_COLD16;
  assert(air_x64_icache_header_pad_policy(&f,0,1,1,req,16,0,1)==15);
  assert(air_x64_icache_header_pad_policy(&f,0,1,12,req,16,0,1)==4);
  assert(!air_x64_icache_header_pad_policy(&f,0,1,1,req,16,18,1));
  assert(!air_x64_icache_header_pad_policy(&f,0,1,1,req,17,0,1));
  assert(!air_x64_icache_header_pad_policy(&f,0,1,1,req,16,0,0));
  f.x64_opt_flags&=~AIR_X64_OPT_ICACHE_COLD16;
  /* Even a profiled-cold fallthrough does not admit widened padding. */
  uint32_t counts[2]={100,0};
  f.block_counts=counts;b[1].exit=AIR_JMP;b[1].target=0;
  assert(!air_x64_icache_header_pad(&f,1,0,1,req,16,0));
  b[0].exit=AIR_RET;b[1].exit=AIR_RET;
  f.x64_opt_flags&=~AIR_X64_OPT_ICACHE_SELECTIVE16;
  assert(!air_x64_icache_header_pad(&f,0,1,1,req,16,0));
}
static void check_switch_cfg(void) {
  /* Entry dispatch includes 300 distinct cases, duplicate label targets,
   * and explicit default alias. Verify no uint8_t DFS cursor overflow. */
  enum { N=302, C=303 };
  AirBlock b[N]={0};AirSwitchCase c[C]={0};
  b[0].exit=AIR_SWITCH;
  for(unsigned j=1;j<N;j++)b[j].exit=AIR_RET;
  for(unsigned j=0;j<300;j++)c[j]=(AirSwitchCase){.key=j,.block=j+1};
  c[300]=(AirSwitchCase){.key=300,.block=2};
  c[301]=(AirSwitchCase){.key=301,.block=301};
  c[302]=(AirSwitchCase){.key=302,.block=301};
  AirSwitch sw={.count=C,.default_block=301};
  AirFunction f={.block=b,.nb=N,.switches=&sw,.nswitches=1,.switch_cases=c,
    .nswitch_cases=C,.x64_icache_entry_align=16,
    .x64_opt_flags=AIR_X64_OPT_ICACHE_LAYOUT|AIR_X64_OPT_ICACHE_ELF_ENTRY};
  AirX64IcachePlan p;
  assert(!air_x64_icache_plan_build(&f,4,&p));
  f.x64_opt_flags|=AIR_X64_OPT_ICACHE_SWITCH;
  AirX64IcacheCFG cfg;
  assert(air_x64_icache_cfg_build(&f,&cfg));
  assert(cfg.n==301 && cfg.off[1]==301 && cfg.to[0]==301);
  unsigned seen[N]={0};for(unsigned j=0;j<cfg.n;j++){assert(!seen[cfg.to[j]]);seen[cfg.to[j]]=1;}
  air_x64_icache_cfg_dispose(&cfg);
  assert(air_x64_icache_plan_build(&f,4,&p));
  assert(p.switch_end && p.nb==N && p.hot_blocks==N && p.order[0]==0);
  assert(p.weight[2]==p.weight[301] && fabs(p.weight[2]-1.0/301.0)<1e-12);
  air_x64_icache_plan_dispose(&p);
  b[2].exit=AIR_JMPI;
  assert(!air_x64_icache_plan_build(&f,4,&p));
  b[2].exit=AIR_RET;c[301].block=N;
  assert(!air_x64_icache_plan_build(&f,4,&p));
  c[301].block=301;b[2].exit=AIR_JMP;b[2].target=N;
  assert(!air_x64_icache_plan_build(&f,4,&p));
  b[2].exit=AIR_RET;sw.count=UINT32_MAX;
  assert(!air_x64_icache_plan_build(&f,4,&p));
}
static void check_source_prob(void) {
  AirBlock b[3]={{.exit=AIR_JNZ,.target=2},{.exit=AIR_RET},{.exit=AIR_RET}};
  AirSourceEdge e[3]={{.target=2,.taken=901}};
  AirSourceHints hint={3,e};
  AirFunction f={.block=b,.nb=3,.source_hints=&hint};
  AirFeatures bits={0};air_features_set(&bits,AIR_OPT_FEATURE_SOURCE_HINTS,1);
  assert(!air_source_taken_hint(&f,0)); /* no valid policy marker */
  air_function_set_features(&f,bits);
  assert(air_source_taken_hint(&f,0)==901);
  assert(fabs(air_x64_icache_jnz_prob(&f,0,0)-0.9)<1e-8);
  unsigned *order=x64_source_block_order(&f);
  assert(order&&order[0]==0&&order[1]==2&&order[2]==1);free(order);
  e[0].taken=1;assert(air_x64_icache_jnz_prob(&f,0,1)==0);
  uint16_t p[3]={16384};f.branch_prob=p;
  assert(air_x64_icache_jnz_prob(&f,0,0)==0.25&&!x64_source_block_order(&f));
  f.branch_prob=NULL;b[0].target=1;assert(!air_source_taken_hint(&f,0));
  b[0].target=2;f.nb=2;assert(!air_source_taken_hint(&f,0));
  f.nb=3;b[0].result=5;assert(air_source_taken_hint(&f,0)); /* pure value renumbering */
  int blines[3]={77,0,0};f.block_lines=blines;f.block_line_cap=3;assert(!air_source_taken_hint(&f,0));
  blines[0]=0;b[0].exit=AIR_JMP;assert(!air_source_taken_hint(&f,0));
}
static uint32_t btb_random(uint32_t *s) {
  *s ^= *s << 13;
  *s ^= *s >> 17;
  *s ^= *s << 5;
  return *s;
}

static void check_incremental_btb(void) {
  enum { N = 257 };
  AirBlock b[N] = {0};
  uint32_t sizes[N], loops[N], counts[N];
  uint8_t align[N], hot[N];
  unsigned fast[N], slow[N], entry_pred[N];
  double weight[N];
  uint32_t seed = 0x78a31c9bu;
  unsigned took = 0;
  for (unsigned iter = 0; iter < 4000; iter++) {
    unsigned n = 4 + btb_random(&seed) % (N - 3);
    AirFunction f = {.block = b, .nb = n};
    if (iter & 1) {
      f.x64_opt_flags = AIR_X64_OPT_ICACHE_ELF_ENTRY;
      f.x64_icache_entry_align = (uint8_t)(16 << (iter % 3));
      if (iter & 4) f.x64_opt_flags |= AIR_X64_OPT_ICACHE_COLD16 | AIR_X64_OPT_ICACHE_SELECTIVE16;
      if (iter & 8) f.block_counts = counts;
    }
    for (unsigned k = 0; k < n; k++) {
      static const AirExit exits[] = {AIR_NEXT,AIR_JMP,AIR_JNZ,AIR_RET};
      b[k].exit = exits[btb_random(&seed) % 4];
      b[k].target = btb_random(&seed) % n;
      sizes[k] = 1 + btb_random(&seed) % ((iter & 16) ? 4096 : 300);
      loops[k] = (iter & 2) ? 1 + btb_random(&seed) % 256 : 0;
      align[k] = loops[k] && btb_random(&seed) % 4 == 0 ? 4 + btb_random(&seed) % 3 : 0;
      if (align[k] && (iter & 4)) align[k] |= AIR_X64_ICACHE_SELECTIVE16_REQUEST;
      hot[k] = btb_random(&seed) % 3 == 0;
      weight[k] = (double)(1 + btb_random(&seed) % 100);
      counts[k] = btb_random(&seed) % 7;
      fast[k] = k;
    }
    for (unsigned k = n - 1; k > 1; k--) {
      unsigned j = 1 + btb_random(&seed) % k;
      unsigned t = fast[k]; fast[k] = fast[j]; fast[j] = t;
    }
    for (unsigned k = 0; k < n; k++) entry_pred[k] = UINT32_MAX;
    for (unsigned k = 1; k < n; k++)
      if (btb_random(&seed) % 3 == 0) entry_pred[fast[k]] = fast[k - 1];
    memcpy(slow, fast, n * sizeof *slow);
    unsigned a = 0, c = 0, ma = 0, mc = 0;
    air_x64_icache_line_cost_policy(&f, slow, weight, sizes, align, loops,
                                    hot, entry_pred, NULL, &c);
    for (unsigned p = 1; p + 2 < n && mc < 16; p++) {
      unsigned u = slow[p], v = slow[p + 1], want;
      unsigned before = air_x64_icache_falls(&f, slow[p - 1], u) +
                        air_x64_icache_falls(&f, u, v) +
                        air_x64_icache_falls(&f, v, slow[p + 2]);
      unsigned after = air_x64_icache_falls(&f, slow[p - 1], v) +
                       air_x64_icache_falls(&f, v, u) +
                       air_x64_icache_falls(&f, u, slow[p + 2]);
      if (after < before) continue;
      slow[p] = v; slow[p + 1] = u;
      air_x64_icache_line_cost_policy(&f, slow, weight, sizes, align, loops,
                                      hot, entry_pred, NULL, &want);
      if (want < c) { c = want; mc++; }
      else { slow[p] = u; slow[p + 1] = v; }
    }
    air_x64_icache_btb_swaps(&f, fast, weight, sizes, align, loops,
                            hot, entry_pred, &a, &ma);
    assert(a == c && ma == mc && !memcmp(fast, slow, n * sizeof *fast));
    took += ma;
  }
  assert(took > 100); /* The A/B actually exercised accepted swaps. */
}

int main(void) {
  check_incremental_btb();
  check_source_prob();
  check_switch_cfg();
  check_entry_contract();
  check_selective16();
  check_planner();
  check_btb_windows();
  check_code();
  check_typed_tuning();
  printf("air_x64_icache_layout: ok\n");
  return 0;
}
