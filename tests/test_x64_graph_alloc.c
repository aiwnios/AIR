/* Unit test for the opt-in whole-function graph-coloring x64 allocator.
 *
 * Each program is parsed as AIR text, optimized, and allocated with
 * AIR_X64_OPT_GRAPH_REGALLOC. The test then re-derives the properties the
 * allocator promises, independently of its implementation:
 *   - two values whose live ranges overlap never share a register,
 *     except two reads of the same ABI argument or the same virtual slot;
 *   - two spilled values whose ranges overlap never share a slot;
 *   - a value live across a call, division or variable shift avoids the
 *     registers those clobber;
 *   - the graph path actually committed (it did not silently fall back).
 */
#undef NDEBUG
#include "air/air.h"
#include "air/text.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#if defined(__linux__) && defined(__x86_64__)
#include "air/x64_layout.h"
#include <sys/mman.h>

/* Sharing and the following loop-home allocation observe the same CFG
 * and virtual-slot definitions. Compare the borrowed proof with an
 * independent fresh solve, including real promotion above one word. */
static void wide_slot_reuse(void) {
  AirValue v[] = {
    {.op=AIR_IMM,.type=AIR_U64,.imm=3},
    {.op=AIR_VSET,.type=AIR_U64,.a=0,.imm=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=7},
    {.op=AIR_VSET,.type=AIR_U64,.a=2,.imm=64},
    {.op=AIR_VGET,.type=AIR_U64,.imm=0},
    {.op=AIR_VGET,.type=AIR_U64,.imm=64},
    {.op=AIR_ADD,.type=AIR_U64,.a=4,.b=5},
    {.op=AIR_VSET,.type=AIR_U64,.a=6,.imm=64},
    {.op=AIR_VGET,.type=AIR_U64,.imm=64},
    {.op=AIR_VGET,.type=AIR_U64,.imm=0},
    {.op=AIR_VGET,.type=AIR_U64,.imm=64},
    {.op=AIR_ADD,.type=AIR_U64,.a=9,.b=10},
  };
  AirBlock b[]={{.start=0,.end=4,.exit=AIR_NEXT},
                {.start=4,.end=9,.exit=AIR_JNZ,.target=1,.result=8},
                {.start=9,.end=12,.exit=AIR_RET,.result=11}};
  AirVar vars[65]; for(unsigned j=0;j<65;++j)vars[j]=(AirVar){.type=AIR_U64};
  AirFunction f={.v=v,.nv=12,.block=b,.nb=3,.vars=vars,.nvars=65};
  int regs[65], slots[65], regs2[65], slots2[65];
  unsigned last[12], off[13]={0}; AirSegment dummy={0};
  for(unsigned j=0;j<65;++j)regs[j]=slots[j]=-1;
  for(unsigned j=0;j<12;++j)last[j]=1;
  regs[0]=3; slots[64]=0;
  AirAllocation a={.var_reg=regs,.var_slot=slots,.var_slots=1,.saved_gprs=1u<<3,
                  .last=last,.seg_off=off,.segments=&dummy};
  X64WideSlotFacts facts={0}, fresh={0};
  assert(x64_share_var_holes_wide(&f,&a,&facts)==0);
  assert(facts.bits && facts.depths && a.var_slots==1);
  uint64_t before[24]; memcpy(before,facts.bits,sizeof before);
  memcpy(regs2,regs,sizeof regs); memcpy(slots2,slots,sizeof slots);
  AirAllocation c=a; c.var_reg=regs2; c.var_slot=slots2;
  unsigned got=x64_loop_homes_wide(&f,&a,NULL,NULL,1u<<10,1,&facts);
  unsigned want=x64_loop_homes_wide(&f,&c,NULL,NULL,1u<<10,1,&fresh);
  assert(got==want && got==1u<<10 && a.var_slots==c.var_slots);
  assert(!memcmp(regs,regs2,sizeof regs) && !memcmp(slots,slots2,sizeof slots));
  assert(!memcmp(before,facts.bits,sizeof before));
  x64_wide_slot_facts_dispose(&facts); assert(!facts.bits && !facts.depths);
  /* An inadmissible slot access cannot publish a stale/partial proof. */
  v[4].aux=1; regs[64]=-1; slots[64]=0; a.var_slots=1;
  assert(x64_share_var_holes_wide(&f,&a,&facts)==0 && !facts.bits && !facts.depths);
}

static int is_div(AirOp op) {
  return op == AIR_UMULHI || op == AIR_SDIV || op == AIR_UDIV ||
         op == AIR_SMOD || op == AIR_UMOD;
}

/* The operations whose x64 emission can write the result over a dying
 * operand register (see the can_lhs list in x64_layout.h). */
static int inplace_op(AirOp op) {
  switch (op) {
  case AIR_COPY: case AIR_NEG: case AIR_BNOT: case AIR_SEXT: case AIR_ZEXT:
  case AIR_ZERO: case AIR_LOAD: case AIR_ADD: case AIR_SUB: case AIR_MUL:
  case AIR_AND: case AIR_OR: case AIR_XOR: case AIR_SHL: case AIR_SHR:
  case AIR_SAR: case AIR_FADD: case AIR_FSUB: case AIR_FMUL: case AIR_FDIV:
  case AIR_FNEG:
    return 1;
  default:
    return 0;
  }
}
static int commutes(AirOp op) {
  return op == AIR_ADD || op == AIR_MUL || op == AIR_AND || op == AIR_OR ||
         op == AIR_XOR;
}

/* Position of the first div/shift/call in [start,end), or UINT_MAX. */
static unsigned first_div(const AirFunction *f, unsigned start, unsigned end) {
  for (unsigned i = start; i < end && i < f->nv; i++)
    if (is_div(f->v[i].op)) return i;
  return UINT_MAX;
}
static unsigned first_shift(const AirFunction *f, unsigned start, unsigned end) {
  for (unsigned i = start; i < end && i < f->nv; i++) {
    AirOp op = f->v[i].op;
    if ((op == AIR_SHL || op == AIR_SHR || op == AIR_SAR) &&
        f->v[f->v[i].b].op != AIR_IMM)
      return i;
  }
  return UINT_MAX;
}

static void verify(const AirFunction *f, const AirAllocation *a,
                   const X64Layout *L) {
  uint32_t gclob = x64_call_clobber_gprs();
  uint32_t xclob = x64_call_clobber_fprs();
  uint32_t divmask = AIR_X64_WORD_DIV_FIXED_MASK;
  for (unsigned i = 0; i < f->nv; i++) {
    if (!a->last[i]) continue;
    unsigned end = a->last[i] > i ? a->last[i] : i + 1;
    if (a->reg[i] >= 0) {
      int isf = air_is_float_type(f->v[i].type);
      unsigned r = (unsigned)a->reg[i];
      assert(r < 16);
      /* Overlap: for i < j, the ranges [i,end) and [j,last_j) overlap iff
       * j < end. Same-register overlaps are only legal for repeated reads of
       * one ABI argument or repeated reads of one virtual slot. */
      for (unsigned j = i + 1; j < f->nv && j < end; j++) {
        if (!a->last[j] || a->reg[j] != (int)r ||
            air_is_float_type(f->v[j].type)!=isf) continue;
        int same_arg = f->v[i].op == AIR_ARG && f->v[j].op == AIR_ARG &&
                       f->v[i].imm == f->v[j].imm;
        int same_slot = f->v[i].op == AIR_VGET && f->v[j].op == AIR_VGET &&
                        f->v[i].imm == f->v[j].imm;
        /* A variable home may be an incoming argument register; reading it
         * next to the argument is the pre-existing scalar-home design. */
        int arg_home = (f->v[i].op == AIR_ARG && f->v[j].op == AIR_VGET &&
                        a->var_reg[f->v[j].imm] == (int)r) ||
                       (f->v[j].op == AIR_ARG && f->v[i].op == AIR_VGET &&
                        a->var_reg[f->v[i].imm] == (int)r);
        /* A call result is produced after the call reads its arguments, so it
         * may share a register with an argument that dies at the call. */
        int call_pair = (f->v[i].op == AIR_CALL && a->last[j] == i + 1) ||
                        (f->v[j].op == AIR_CALL && a->last[i] == j + 1);
        /* A dying operand may hand its register to the result in place. */
        int inplace = a->last[i] == j + 1 && inplace_op(f->v[j].op) &&
                      (f->v[j].a == i || (commutes(f->v[j].op) && f->v[j].b == i));
        if (!same_arg && !same_slot && !arg_home && !call_pair && !inplace) {
          fprintf(stderr, "reg %u shared by overlapping %u and %u\n", r, i, j);
          assert(0);
        }
      }
      /* Calls: a value that does not die at a parallel call must avoid every
       * register that call clobbers. A call result starts after its call. */
      unsigned first = f->v[i].op == AIR_CALL ? i + 1 : i;
      for (unsigned c = first; c < end; c++) {
        AirOp op = f->v[c].op;
        if (op != AIR_CALL && op != AIR_BOUNDS_CHECK) continue;
        int parallel = op == AIR_CALL &&
            x64_parallel_call_ok(f, L, &f->calls[f->v[c].aux]);
        if (parallel && c + 1 >= end) continue;
        uint32_t clob = isf ? xclob : gclob;
        if (((clob >> r) & 1u) && !(parallel && a->spill[i]>=0 && L->graph_splits && a->last[i]>c+1)) {
          fprintf(stderr, "reg %u of %u crosses call %u\n", r, i, c);
          assert(0);
        }
      }
      if (!isf) {
        unsigned d = first_div(f, i, end);
        assert(d == UINT_MAX || !((divmask >> r) & 1u));
        unsigned sh = first_shift(f, i, end);
        assert(sh == UINT_MAX || r != 1u);
      }
    } else if (a->spill[i] >= 0) {
      int slot = a->spill[i];
      for (unsigned j = i + 1; j < f->nv && j < end; j++) {
        if (!a->last[j] || a->reg[j] >= 0 || a->spill[j] != slot) continue;
        fprintf(stderr, "slot %d shared by overlapping %u and %u\n", slot, i, j);
        assert(0);
      }
    }
  }
}

static AirX64OptStats check(const char *text, int expect_commit) {
  AirTextError err = {0};
  AirTextProgram *p = air_text_parse(text, strlen(text), &err);
  if (!p) {
    fprintf(stderr, "parse error line %u: %s\n", err.line, err.message);
    assert(0);
  }
  AirFunction *f = air_text_function(p);
  f->x64_opt_flags = AIR_X64_OPT_GRAPH_REGALLOC;
  AirAllocation a = {0};
  assert(air_optimize(f, &a));
  assert(air_valid(f));
  AirX64OptStats st = {0};
  f->x64_opt_stats = &st;
  X64Layout L = {0};
  assert(x64_allocate(f, &a, &L));
  if (expect_commit) assert(st.graph_regalloc_done == 1);
  verify(f, &a, &L);
  free(L.arg_is_reg);
  free(L.arg_loc);
  free(a.last);
  free(a.reg);
  free(a.spill);
  free(a.var_reg);
  free(a.var_slot);
  air_text_free(p);
  return st;
}

/* Many simultaneously live values: more than the 14-register SysV pool, so
 * the allocator must spill and reuse slots. */
static const char *pressure =
  "air 3\nfn pressure u64 u64 u64\nslot u64\nflags 0 1 0 0\nblock 0\n"
  "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
  "2 = add u64 0 1 0 0 0\n3 = mul u64 0 1 0 0 0\n4 = xor u64 0 1 0 0 0\n"
  "5 = sub u64 0 1 0 0 0\n6 = and u64 0 1 0 0 0\n7 = or u64 0 1 0 0 0\n"
  "8 = add u64 2 3 0 0 0\n9 = mul u64 4 5 0 0 0\n10 = xor u64 6 7 0 0 0\n"
  "11 = sub u64 2 4 0 0 0\n12 = and u64 3 5 0 0 0\n13 = or u64 6 2 0 0 0\n"
  "14 = add u64 7 3 0 0 0\n15 = mul u64 8 9 0 0 0\n16 = xor u64 10 11 0 0 0\n"
  "17 = sub u64 12 13 0 0 0\n18 = and u64 14 8 0 0 0\n19 = or u64 15 16 0 0 0\n"
  "20 = add u64 17 18 0 0 0\n21 = mul u64 19 2 0 0 0\n22 = xor u64 20 21 0 0 0\n"
  "23 = sub u64 22 3 0 0 0\n24 = and u64 23 4 0 0 0\n25 = or u64 24 5 0 0 0\n"
  "ret 25\n";

/* Virtual slots across a loop: stable reads, a rewritten slot and a second
 * slot that keeps changing. */
static const char *varhome =
  "air 3\nfn varhome u64 u64\nslot u64\nslot u64\nflags 0 1 0 0\nblock 0\n"
  "0 = arg u64 0 0 0 0 0\n1 = vset u64 0 0 0 0 0\n2 = zero u64 0 0 0 0 0\n"
  "3 = vset u64 2 0 0 0 1\nnext\nblock 1\n"
  "4 = vget u64 0 0 0 0 1\n5 = vget u64 0 0 0 0 0\n"
  "6 = add u64 5 4 0 0 0\n7 = vset u64 6 0 0 0 0\n"
  "8 = sub u64 4 5 0 0 0\n9 = vset u64 8 0 0 0 1\n"
  "10 = vget u64 0 0 0 0 1\njnz 10 1\nblock 2\n"
  "11 = vget u64 0 0 0 0 0\nret 11\n";

/* Division and a variable shift force RAX/RDX/RCX out of the way. */
static const char *fixedregs =
  "air 3\nfn fixedregs u64 u64 u64\nslot u64\nflags 0 1 0 0\nblock 0\n"
  "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
  "2 = udiv u64 0 1 0 0 0\n3 = shl u64 2 1 0 0 0\n"
  "4 = add u64 2 3 0 0 0\n5 = mul u64 2 0 0 0 0\nret 5\n";

/* A value live across a call must leave the call-clobbered registers. */
static const char *callspan =
  "air 3\nfn callspan u64 u64 u64\nslot u64\ncall 0 0 0 0 0 0 0 -1 0 0\n"
  "flags 0 1 0 0\nblock 0\n"
  "0 = arg u64 0 0 0 0 0\n1 = arg u64 0 0 0 0 1\n"
  "2 = add u64 0 1 0 0 0\n3 = call u64 2 0 0 0 0\n"
  "4 = add u64 2 3 0 0 0\nret 4\n";

/* Floating point lives in the XMM class, apart from the GPR graph. */
static const char *floats =
  "air 3\nfn floats f64 f64 f64\nslot f64\nflags 0 1 0 0\nblock 0\n"
  "0 = arg f64 0 0 0 0 0\n1 = arg f64 0 0 0 0 1\n"
  "2 = fadd f64 0 1 0 0 0\n3 = fmul f64 2 0 0 0 0\n"
  "4 = fsub f64 1 3 0 0 0\nret 4\n";

static void pool_first_chunk(void) {
  /* No arena is needed for inline neighbors. Small overflow lists should
   * not reserve a large-graph slab; a single large request still fits. */
  X64GNodes small = {.len = 19}, big = {.len = 256}, bulk = {.len = 1};
  assert(!small.pool && !big.pool);
  int *first = x64g_pool_alloc(&small, 24);
  assert(first && small.pool->cap < 4096);
  *first = 123;
  unsigned capacity = small.pool->cap;
  assert(x64g_pool_alloc(&small, capacity) && small.pool->next);
  assert(*first == 123);  /* old adjacency remains stable after arena growth */
  assert(x64g_pool_alloc(&big, 24) && big.pool->cap == 4096);
  assert(x64g_pool_alloc(&bulk, 1024) && bulk.pool->cap >= 1024);
  x64g_nodes_dispose(&small);
  x64g_nodes_dispose(&big);
  x64g_nodes_dispose(&bulk);
}

/* A value live across many short, pairwise-disjoint ranges is perfectly
 * colorable even though it has far more than 128 neighbors. */
static void wide_star(void) {
  enum { N = 300 };
  X64GGraph g = {0};
  assert(x64g_prepare_ranges(&g, 0) && !g.g.n && !g.segs);
  assert(!x64g_prepare_ranges(&g, X64G_VALUE_LIMIT + 1u));
  assert(x64g_prepare_ranges(&g, N + 1) && g.g.cap == N + 1);
  X64GSeg *segs = g.segs;
  for (int i = 0; i <= N; i++) {
    assert(x64g_nodes_add(&g.g, 0) == i);
    segs[i] = (X64GSeg){i ? (unsigned)i : 0, i ? (unsigned)i + 1 : N + 1, i};
  }
  assert(x64g_nodes_add(&g.g, 0) == -1);
  assert(x64g_sweep(&g.g, segs, N + 1));
  assert(g.g.n[0].nadj == N);
  int stack[N + 1];
  unsigned sp = 0;
  uint8_t states[N + 1] = {0};
  g.gpal[0] = 1;
  g.gpal[1] = 2;
  g.gnpal = 2;
  g.gmask = 6;
  assert(x64g_simplify(&g, stack, &sp, states) && sp == N + 1);
  x64g_select(&g, stack, sp);
  assert(!g.g.n[0].spilled);
  for (unsigned i = 1; i <= N; i++) assert(!g.g.n[i].spilled && g.g.n[i].color != g.g.n[0].color);
  free(g.segs);
  x64g_nodes_dispose(&g.g);
}

__attribute__((noinline)) static unsigned long overwrite_xmm(void) {
  /* Normal SysV callees may destroy every caller-owned floating register. */
  __asm__ volatile("pxor %%xmm0,%%xmm0; pxor %%xmm1,%%xmm1; pxor %%xmm2,%%xmm2;"
                   "pxor %%xmm3,%%xmm3; pxor %%xmm4,%%xmm4; pxor %%xmm5,%%xmm5;"
                   "pxor %%xmm6,%%xmm6; pxor %%xmm7,%%xmm7; pxor %%xmm8,%%xmm8;"
                   "pxor %%xmm9,%%xmm9; pxor %%xmm10,%%xmm10; pxor %%xmm11,%%xmm11;"
                   "pxor %%xmm12,%%xmm12; pxor %%xmm13,%%xmm13" ::
                       : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",
                         "xmm9", "xmm10", "xmm11", "xmm12", "xmm13");
  return 7;
}
static void run_split(const char *text) {
  AirTextError e = {0};
  AirTextProgram *p = air_text_parse(text, strlen(text), &e);
  assert(p);
  AirFunction *f = air_text_function(p);
  f->x64_opt_flags = AIR_X64_OPT_GRAPH_REGALLOC;
  AirMachineCode mc = {0};
  AirRelocs rel = {0};
  AirCompileError err = {0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV, f, &mc, &rel, &err));
  assert(!rel.count);
  void *buf = mmap(NULL, mc.size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(buf != MAP_FAILED);
  memcpy(buf, mc.bytes, mc.size);
  assert(!mprotect(buf, mc.size, PROT_READ | PROT_EXEC));
  double (*fn)(unsigned long (*)(void), double, double) = buf;
  for (unsigned i = 1; i <= 4096; i++) {
    double x = i * .25, y = i * .5 + 1, z = x + y;
    assert(fn(overwrite_xmm, x, y) == (z * z - z) / z);
  }
  munmap(buf, mc.size);
  air_machine_code_dispose(&mc);
  air_relocs_dispose(&rel);
  air_text_free(p);
}

/* Allocate only when indirect entry cannot bypass an SSA definition.
 * Negative cases exercise the admission predicate, not invalid machine code. */
static void graph_label_admission(void) {
  AirRawAsm marker = {.x64_fragment = AIR_X64_FRAGMENT_ELF_LABEL, .nrelocs = 1};
  AirValue v[] = {{.op = AIR_LADDR, .type = AIR_U64, .aux = 1},
                  {.op = AIR_RAW_ASM, .type = AIR_U64},
                  {.op = AIR_IMM, .type = AIR_U64, .imm = 42}};
  AirBlock b[] = {{.start = 0, .end = 1, .exit = AIR_JMPI, .result = 0},
                  {.start = 1, .end = 3, .exit = AIR_RET, .result = 2}};
  AirFunction f = {.v = v, .nv = 3, .block = b, .nb = 2, .nasms = 1, .asms = &marker};
  X64Layout l = {0};
  assert(!x64g_label_dispatch(&f,&l)); /* Default or untagged producer. */
  v[1].imm=AIR_X64_CLOSED_LABEL_MARK;
  assert(!x64g_label_dispatch(&f,&l)); /* Named-home proof is not graph policy. */
  v[1].imm=AIR_X64_CLOSED_GRAPH_LABEL_MARK;
  assert(x64g_label_dispatch(&f,&l));
  v[1].imm=AIR_X64_GRAPH_LABEL_MARK;
  assert(x64g_label_dispatch(&f, &l));
  b[1].result = 0;  /* Cross-block SSA use at the destination. */
  assert(!x64g_label_dispatch(&f, &l));
  b[1].result = 2;
  marker.gpr_clobbers = 1;
  assert(!x64g_label_dispatch(&f, &l));
  marker.gpr_clobbers = 0;
  marker.x64_fragment = AIR_X64_FRAGMENT_SIGNAL_FENCE;
  assert(!x64g_label_dispatch(&f, &l));
  marker.x64_fragment = AIR_X64_FRAGMENT_ELF_LABEL;
  AirValue t = v[1]; v[1] = v[2]; v[2] = t;
  b[1].result = 1;
  assert(air_valid(&f));  /* A legitimate label inside a block is not safe here. */
  assert(!x64g_label_dispatch(&f, &l));
}

/* A native destination at block 1 reads slot 1; a separate island at
 * block 2 reads slot 0. Only a *closed* label list permits slot 1 to share
 * slot 0's preassigned RBX. For an unknown JMPI the island may be entered
 * with the previous RBX value: the write to slot 1 must not destroy it. */
static void graph_var_home_targets(void) {
  AirRawAsm marker = {.x64_fragment=AIR_X64_FRAGMENT_ELF_LABEL,.nrelocs=1};
  AirValue v[] = {{.op=AIR_LADDR,.type=AIR_U64,.aux=1},
                  {.op=AIR_IMM,.type=AIR_U64,.imm=42},
                  {.op=AIR_VSET,.type=AIR_U64,.a=1,.imm=1},
                  {.op=AIR_NOP,.type=AIR_U64},
                  {.op=AIR_RAW_ASM,.type=AIR_U64,.imm=AIR_X64_CLOSED_LABEL_MARK},
                  {.op=AIR_VGET,.type=AIR_U64,.imm=1},
                  {.op=AIR_VGET,.type=AIR_U64,.imm=0}};
  AirBlock b[] = {{.start=0,.end=4,.exit=AIR_JMPI,.result=0},
                  {.start=4,.end=6,.exit=AIR_RET,.result=5},
                  {.start=6,.end=7,.exit=AIR_RET,.result=6}};
  AirVar vars[]={{.type=AIR_U64},{.type=AIR_U64}};
  AirFunction f={.v=v,.nv=7,.block=b,.nb=3,.vars=vars,.nvars=2,
                 .asms=&marker,.nasms=1,.is_aot=1};
  int home[]={3,-1}; unsigned last[]={5,3,3,0,5,7,8};
  AirAllocation a={.var_reg=home,.last=last,.saved_gprs=1u<<3};
  X64Layout l={0};
  /* Same scheduled function, different allocation calls: only a complete
   * structural proof may be handed to the mask selector of that same call. */
  int certificate=0;
  x64vh_reuse_checked(&f,&a,&l,&certificate); assert(certificate && home[1]==3);
  home[1]=-1; certificate=0; marker.gpr_clobbers=1;
  x64vh_reuse_checked(&f,&a,&l,&certificate); assert(!certificate && home[1]==-1);
  marker.gpr_clobbers=0;
  AirValue saved=v[4]; v[4]=v[5]; v[5]=saved; b[1].result=4; certificate=0;
  assert(air_valid(&f)); /* valid descriptor, but non-entry marker */
  x64vh_reuse_checked(&f,&a,&l,&certificate); assert(!certificate && home[1]==-1);
  v[5]=v[4]; v[4]=saved; b[1].result=5;
  x64vh_reuse(&f,&a,&l); assert(home[1]==3);
  home[1]=-1;
  v[4].imm=AIR_X64_CLOSED_GRAPH_LABEL_MARK;
  x64vh_reuse(&f,&a,&l); assert(home[1]==3);
  home[1]=-1;
  v[4].imm=AIR_X64_GRAPH_LABEL_MARK; /* Eligibility alone does not close targets. */
  x64vh_reuse(&f,&a,&l); assert(home[1]==-1);
  v[4].imm=0; /* untagged library client: every block */
  x64vh_reuse(&f,&a,&l); assert(home[1]==-1);
  v[4].imm=AIR_X64_CLOSED_LABEL_MARK;
  v[3]=(AirValue){.op=AIR_LADDR,.type=AIR_U64,.aux=2};
  x64vh_reuse(&f,&a,&l); assert(home[1]==-1); /* additional explicit target */
  /* Ordinary switch holes/defaults also carry live-in state. */
  v[4]=(AirValue){.op=AIR_NOP,.type=AIR_U64};
  v[3]=(AirValue){.op=AIR_NOP,.type=AIR_U64};
  AirSwitchCase c={.key=42,.span=0,.block=1};
  AirSwitch sw={.count=1,.default_block=2};
  f.asms=NULL; f.nasms=0; f.switches=&sw; f.nswitches=1;
  f.switch_cases=&c; f.nswitch_cases=1;
  b[0].exit=AIR_SWITCH; b[0].target=0; b[0].result=1;
  x64vh_reuse(&f,&a,&l); assert(home[1]==-1);
  sw.default_block=1;
  x64vh_reuse(&f,&a,&l); assert(home[1]==3);
}
int main(void) {
  pool_first_chunk();
  graph_label_admission();
  graph_var_home_targets();
  assert(check(pressure, 1).graph_merges);
  check(varhome, 1);
  check(fixedregs, 1);
  check(callspan, 1);
  check(floats, 1);
  /* F64 SSA carried in an XMM before and after an indirect scalar call.
     Multiple distinct consumers rule out a short-lived return-only value. */
  const char *split =
      "air 3\nfn split f64 u64 f64 f64\nslot u64\ncall 0 0 0 0 0 0 0 -1 0 0\nflags 0 1 0 0\nblock "
      "0\n"
      "0 = arg u64 0 0 0 0 0\n1 = arg f64 0 0 0 0 1\n2 = arg f64 0 0 0 0 2\n"
      "3 = fadd f64 1 2 0 0 0\n4 = call u64 0 0 0 0 0\n"
      "5 = fmul f64 3 3 0 0 0\n6 = fsub f64 5 3 0 0 0\n7 = fdiv f64 6 3 0 0 0\nret 7\n";
  assert(check(split, 1).graph_call_splits);
  run_split(split);
  /* The same hot value across two ordinary calls must stay in memory.
   * Using the one-call bridge here would restore the wrong lifetime. */
  const char *two_calls =
      "air 3\nfn two_calls f64 u64 f64 f64\nslot u64\n"
      "call 0 0 0 0 0 0 0 -1 0 0\nflags 0 1 0 0\nblock 0\n"
      "0 = arg u64 0 0 0 0 0\n1 = arg f64 0 0 0 0 1\n2 = arg f64 0 0 0 0 2\n"
      "3 = fadd f64 1 2 0 0 0\n4 = call u64 0 0 0 0 0\n5 = call u64 0 0 0 0 0\n"
      "6 = fmul f64 3 3 0 0 0\n7 = fsub f64 6 3 0 0 0\n8 = fdiv f64 7 3 0 0 0\nret 8\n";
  assert(!check(two_calls, 1).graph_call_splits);
  run_split(two_calls);
  wide_star();
  wide_slot_reuse();
  puts("x64 graph allocator: interference, coalescing and call splitting verified");
  return 0;
}
#else
int main(void) { return 0; }
#endif
