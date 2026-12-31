/* Bounded CFG jump threading.
 *
 * Pins the opt-in pass that retargets edges entering transparent forwarder
 * blocks (including switch case maps) and drops emptied trampolines:
 *   1. CFG fixture: case/default trampolines are retargeted and pruned.
 *   2. The rewrite budget caps how many edges change.
 *   3. Executed switch code returns identical values with and without it.
 *   4. The threaded object is shorter.
 */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/block_cfg.h"
#include "air/block_tco.h"
#include "air/cfg_wide_liveness.h"

static void switch_fixture(AirValue *v, AirBlock *b, AirSwitch *sw,
                           AirSwitchCase *cases, AirFunction *f) {
  /* 0: switch -- 1/2/3: empty trampolines -- 4/5/6: return bodies. */
  v[0] = (AirValue){.op=AIR_ARG, .type=AIR_I64, .imm=0};
  v[1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=7};
  v[2] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=42};
  v[3] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=99};
  b[0] = (AirBlock){.start=0, .end=1, .exit=AIR_SWITCH, .result=0, .target=0};
  b[1] = (AirBlock){.start=1, .end=1, .exit=AIR_JMP, .target=4};
  b[2] = (AirBlock){.start=1, .end=1, .exit=AIR_JMP, .target=5};
  b[3] = (AirBlock){.start=1, .end=1, .exit=AIR_JMP, .target=6};
  b[4] = (AirBlock){.start=1, .end=2, .exit=AIR_RET, .result=1};
  b[5] = (AirBlock){.start=2, .end=3, .exit=AIR_RET, .result=2};
  b[6] = (AirBlock){.start=3, .end=4, .exit=AIR_RET, .result=3};
  *sw = (AirSwitch){.start=0, .count=2, .default_block=3};
  cases[0] = (AirSwitchCase){.key=1, .span=0, .block=1};
  cases[1] = (AirSwitchCase){.key=2, .span=0, .block=2};
  static uint8_t abi[1] = {0};
  *f = (AirFunction){
    .v=v, .nv=4, .block=b, .nb=7, .switches=sw, .nswitches=1,
    .switch_cases=cases, .nswitch_cases=2, .argc=1, .param_f64=abi,
  };
}

static void thread_switch_fixture(void) {
  AirValue v[4]; AirBlock b[7]; AirSwitch sw; AirSwitchCase cases[2];
  AirFunction f;
  switch_fixture(v,b,&sw,cases,&f);
  assert(air_valid(&f));
  unsigned pruned = 0;
  assert(air_cfg_thread_jumps(&f,64,&pruned) == 3);
  assert(sw.default_block == 6 && cases[0].block == 4 && cases[1].block == 5);
  assert(pruned == 3);
  assert(b[1].exit == AIR_NEXT && b[2].exit == AIR_NEXT && b[3].exit == AIR_NEXT);
  assert(b[4].exit == AIR_RET && b[5].exit == AIR_RET && b[6].exit == AIR_RET);
  assert(air_valid(&f));
}

static void thread_budget(void) {
  AirValue v[4]; AirBlock b[7]; AirSwitch sw; AirSwitchCase cases[2];
  AirFunction f;
  switch_fixture(v,b,&sw,cases,&f);
  unsigned pruned = 0;
  assert(air_cfg_thread_jumps(&f,2,&pruned) == 2);
  /* Default is visited first, then case 1; case 2 stays on its trampoline. */
  assert(sw.default_block == 6 && cases[0].block == 4 && cases[1].block == 2);
  assert(pruned == 2);
  assert(b[3].exit == AIR_NEXT && b[1].exit == AIR_NEXT && b[2].exit == AIR_JMP);

  /* Zero budget is a no-op even on an unthreaded CFG. */
  switch_fixture(v,b,&sw,cases,&f);
  assert(air_cfg_thread_jumps(&f,0,&pruned) == 0);
  assert(sw.default_block == 3 && cases[0].block == 1 && cases[1].block == 2);
}

static void jmp_chain(void) {
  AirValue v[] = {
    {.op=AIR_IMM, .type=AIR_I64, .imm=5},
    {.op=AIR_IMM, .type=AIR_I64, .imm=9},
  };
  AirBlock b[] = {
    {.start=0, .end=1, .exit=AIR_JMP, .target=1},
    {.start=1, .end=1, .exit=AIR_JMP, .target=2},
    {.start=1, .end=2, .exit=AIR_RET, .result=1},
  };
  AirFunction f = {.v=v, .nv=2, .block=b, .nb=3};
  assert(air_valid(&f));
  unsigned pruned = 0;
  assert(air_cfg_thread_jumps(&f,64,&pruned) == 1);
  assert(b[0].target == 2 && b[1].exit == AIR_NEXT && pruned == 1);
  assert(air_valid(&f));
}

/* A conditional reload must see stores from the head, not the value used
 * to evaluate the condition. Keep a positive store-free control as well. */
enum ReturnEffect { RET_PURE, RET_SCALAR_STORE, RET_VECTOR_STORE, RET_VECTOR_MEM };
static void return_fixture(AirFunction *f, AirBlock b[3], AirVar *slot,
                           uint8_t abi[2], enum ReturnEffect effect) {
  AirValue *v = calloc(16, sizeof *v);
  assert(v);
  v[0] = (AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=0};
  v[1] = (AirValue){.op=AIR_VSET,.type=AIR_U64,.a=0,.imm=0};
  v[2] = (AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=1};
  v[3] = (AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=0,.aux=8};
  if (effect == RET_SCALAR_STORE) {
    v[4] = (AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=2,.aux=8};
    v[5] = (AirValue){.op=AIR_STORE,.type=AIR_U64,.a=0,.b=4,.aux=8};
  } else if (effect == RET_VECTOR_STORE) {
    v[4] = (AirValue){.op=AIR_V128_LOAD,.type=AIR_SVEC,.a=2,.vec_bytes=16};
    v[5] = (AirValue){.op=AIR_V128_STORE,.type=AIR_U64,.a=0,.b=4};
  } else if (effect == RET_VECTOR_MEM) {
    v[5] = (AirValue){.op=AIR_V128_BIN_MEM,.type=AIR_U64,.a=0,.b=2,.c=2,.aux=AIR_VEC_OR};
  }
  v[6] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=0};
  v[7] = (AirValue){.op=AIR_VGET,.type=AIR_U64,.imm=0};
  v[8] = (AirValue){.op=AIR_LOAD,.type=AIR_U64,.a=7,.aux=8};
  b[0] = (AirBlock){.start=0,.end=6,.exit=AIR_JNZ,.result=3,.target=2};
  b[1] = (AirBlock){.start=6,.end=7,.exit=AIR_RET,.result=6};
  b[2] = (AirBlock){.start=7,.end=9,.exit=AIR_RET,.result=8};
  *slot = (AirVar){.type=AIR_U64};
  abi[0] = abi[1] = 0;
  *f = (AirFunction){.v=v,.nv=9,.vcap=16,.block=b,.nb=3,.vars=slot,.nvars=1,
                     .argc=2,.param_f64=abi,.x64_opt_flags=AIR_X64_OPT_CFG_THREAD};
  assert(air_valid(f));
}

static void check_return_load_cse(void) {
  for (enum ReturnEffect kind=RET_PURE; kind<=RET_VECTOR_MEM; ++kind) {
    AirFunction f; AirBlock b[3]; AirVar slot; uint8_t abi[2];
    return_fixture(&f,b,&slot,abi,kind);
    AirAllocation a = {0};
    assert(air_reserve_values(&f,&a));
    unsigned folded = air_convert_ret_diamonds(&f,&a);
    assert(folded == (kind == RET_PURE ? 1u : 0u));
    assert(air_valid(&f));
    assert(f.block[0].exit == (kind == RET_PURE ? AIR_RET : AIR_JNZ));
    if (kind == RET_PURE) {
      unsigned loads=0, selects=0;
      for (unsigned i=0;i<f.nv;i++) {
        loads += f.v[i].op == AIR_LOAD;
        selects += f.v[i].op == AIR_SELECT;
      }
      assert(loads==1 && selects==1);
    }
    free(f.v); free(a.last); free(a.reg); free(a.spill);
  }
}

/* The member-offset version of a normal unsigned three-way comparator:
 * if (a[1] < b[1]) return -1; return a[1] > b[1]; */
static void comparator_fixture(AirFunction *f, AirBlock b[3], AirVar slots[2],
                               uint8_t abi[2]) {
  static const AirValue values[] = {
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_VSET,.type=AIR_U64,.a=0,.imm=0},
    {.op=AIR_VSET,.type=AIR_U64,.a=1,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=8},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=4,.aux=AIR_ADD_FIELD_HINT},
    {.op=AIR_ADD,.type=AIR_U64,.a=4,.b=1},
    {.op=AIR_LOAD,.type=AIR_U64,.a=5,.aux=8},
    {.op=AIR_LOAD,.type=AIR_U64,.a=6,.aux=8},
    {.op=AIR_ICMP,.type=AIR_BOOL,.a=7,.b=8,.aux=AIR_CC_ULT},
    {.op=AIR_VGET,.type=AIR_U64,.imm=0},
    {.op=AIR_VGET,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=8},
    {.op=AIR_ADD,.type=AIR_U64,.a=12,.b=10},
    {.op=AIR_ADD,.type=AIR_U64,.a=11,.b=12},
    {.op=AIR_LOAD,.type=AIR_U64,.a=13,.aux=8},
    {.op=AIR_LOAD,.type=AIR_U64,.a=14,.aux=8},
    {.op=AIR_ICMP,.type=AIR_I64,.a=15,.b=16,.aux=AIR_CC_UGT},
    {.op=AIR_IMM,.type=AIR_I64,.imm=UINT64_MAX},
  };
  unsigned n = sizeof values / sizeof *values;
  AirValue *v=malloc((n+1)*sizeof *v); assert(v);
  memcpy(v,values,sizeof values);
  b[0]=(AirBlock){.start=0,.end=10,.exit=AIR_JNZ,.result=9,.target=2};
  b[1]=(AirBlock){.start=10,.end=18,.exit=AIR_RET,.result=17};
  b[2]=(AirBlock){.start=18,.end=19,.exit=AIR_RET,.result=18};
  slots[0]=slots[1]=(AirVar){.type=AIR_U64};
  abi[0]=abi[1]=0;
  *f=(AirFunction){.v=v,.nv=n,.vcap=n+1,.block=b,.nb=3,.vars=slots,.nvars=2,
                   .argc=2,.param_f64=abi,.x64_opt_flags=AIR_X64_OPT_CFG_THREAD};
  assert(air_valid(f));
}

static void check_return_comparator(void) {
  /* Exact ordinary address keys fold. Volatile reloads and typed/symbolic
   * offsets which are not plain word literals must decline the proof. */
  for (unsigned variant=0; variant<5; ++variant) {
    AirFunction f; AirBlock b[3]; AirVar slots[2]; uint8_t abi[2];
    comparator_fixture(&f,b,slots,abi);
    if (variant==1) f.v[15].aux |= AIR_MEM_VOLATILE;
    if (variant==2) f.v[12].type=AIR_U32;
    if (variant==3) f.v[12].symbol_kind=AIR_SYMBOL_WASM_TABLE;
    if (variant==4) slots[0].type=AIR_U32;
    assert(air_valid(&f));
    /* The pass does its own allocation preflight, including at the exact
     * capacity boundary. Force it to reserve rather than rely on a caller. */
    AirAllocation a={0};
    f.vcap=f.nv;
    assert(air_convert_ret_diamonds(&f,&a)==(variant==0 ? 1u : 0u));
    assert(air_valid(&f));
    if (variant==0) {
      unsigned loads=0;
      for (unsigned i=0;i<f.nv;i++) loads+=f.v[i].op==AIR_LOAD;
      assert(loads==2 && a.cap>=f.nv);
    }
    free(f.v); free(a.last); free(a.reg); free(a.spill);
  }
}

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>

static uint64_t run_switch(uint8_t flags, uint64_t selector, unsigned *len_out) {
  AirValue v[4]; AirBlock b[7]; AirSwitch sw; AirSwitchCase cases[2];
  AirFunction f;
  switch_fixture(v,b,&sw,cases,&f);
  uint8_t abi[] = {0};
  f.argc = 1; f.param_f64 = abi; f.x64_opt_flags = flags;
  assert(air_valid(&f));
  AirMachineCode code = {0};
  AirCompileError error = {0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&code,NULL,&error));
  if (len_out) *len_out = code.size;
  void *page = mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page != MAP_FAILED);
  memcpy(page,code.bytes,code.size);
  assert(!mprotect(page,code.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t) = page;
  uint64_t r = fn(selector);
  assert(!munmap(page,code.size));
  air_machine_code_dispose(&code);
  return r;
}

/* A constant slot predecessor can be threaded across a typed COPY, but
 * only after evaluating the conversion. The dynamic twin cannot thread. */
static void execute_threaded_copy(void) {
  const uint64_t xs[] = {0, 1, UINT64_C(1)<<32, (UINT64_C(1)<<32)+1,
                         UINT64_C(0x80000000), UINT64_MAX};
  for(unsigned dynamic=0;dynamic<=1;dynamic++) for(unsigned mode=0;mode<5;mode++)
    for(unsigned i=0;i<sizeof(xs)/sizeof(xs[0]);i++) {
      uint64_t x=xs[i];
      AirType ty=mode<2 ? AIR_U32 : mode<4 ? AIR_I32 : AIR_U64;
      AirValue v[]={
        {.op=dynamic?AIR_ARG:AIR_IMM,.type=AIR_U64,.imm=dynamic?0:x},
        {.op=AIR_VSET,.type=AIR_U64,.a=0},
        {.op=AIR_VGET,.type=AIR_U64},
        {.op=AIR_COPY,.type=ty,.a=2},
        {.op=AIR_COPY,.type=AIR_U64,.a=3},
        {.op=AIR_IMM,.type=AIR_U64,.imm=UINT64_MAX},
        {.op=AIR_ICMP,.type=AIR_BOOL,.a=4,.b=5,.aux=AIR_CC_EQ},
        {.op=AIR_IMM,.type=AIR_U64,.imm=31},
        {.op=AIR_IMM,.type=AIR_U64,.imm=42}};
      AirBlock b[]={{.end=2,.exit=AIR_JMP,.target=1},
                    {.start=2,.end=7,.exit=AIR_JNZ,.result=mode%2==1?6u:3u,.target=3},
                    {.start=7,.end=8,.exit=AIR_RET,.result=7},
                    {.start=8,.end=9,.exit=AIR_RET,.result=8}};
      AirVar slot={.type=AIR_U64};uint8_t abi[]={0};
      AirFunction f={AIR_LITERAL(v,b),.vars=&slot,.nvars=1,.varcap=1,
                     .argc=1,.param_f64=abi,.param_cap=1};
      assert(air_valid(&f));
      unsigned truth = mode%2==0 ? (mode==4 ? x!=0 : (uint32_t)x!=0)
                                 : (mode==3 && (uint32_t)x==UINT32_MAX);
      AirMachineCode mc={0}; AirCompileError err={0};
      assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&mc,NULL,&err));
      void *m=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
      assert(m!=MAP_FAILED);memcpy(m,mc.bytes,mc.size);
      assert(!mprotect(m,mc.size,PROT_READ|PROT_EXEC));
      uint64_t (*fn)(uint64_t)=m;
      assert(fn(x)==(truth?42u:31u));
      assert(!munmap(m,mc.size));air_machine_code_dispose(&mc);
    }
}
static void execute_identical(void) {
  unsigned plain_len = 0, thread_len = 0;
  for (uint64_t sel = 0; sel < 4; sel++) {
    uint64_t plain = run_switch(0, sel, &plain_len);
    uint64_t thread = run_switch(AIR_X64_OPT_CFG_THREAD, sel, &thread_len);
    assert(plain == thread);
    assert(plain == (sel == 1 ? 7 : sel == 2 ? 42 : 99));
  }
  assert(thread_len < plain_len);
}
/* Exercise the same IR through the actual native optimizer/allocator and
 * generated code, with CFG threading both disabled and enabled. */
static void execute_return_load_cse(void) {
  for (enum ReturnEffect kind=RET_PURE; kind<=RET_VECTOR_MEM; ++kind) {
    for (unsigned enabled=0; enabled<2; ++enabled) {
      AirFunction f; AirBlock b[3]; AirVar slot; uint8_t abi[2];
      return_fixture(&f,b,&slot,abi,kind);
      f.x64_opt_flags=enabled ? AIR_X64_OPT_CFG_THREAD : 0;
      AirMachineCode code={0}; AirCompileError error={0};
      assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&code,NULL,&error));
      void *page=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
      assert(page!=MAP_FAILED);
      memcpy(page,code.bytes,code.size);
      assert(!mprotect(page,code.size,PROT_READ|PROT_EXEC));
      uint64_t (*fn)(uint64_t*,uint64_t*)=page;
      for (unsigned zero=0;zero<2;++zero) {
        uint64_t dst[2]={zero?0:11,22}, src[2]={99,88};
        uint64_t got=fn(dst,src);
        assert(got==(zero ? 0 : kind==RET_PURE ? 11 : 99));
        assert(dst[0]==(kind==RET_PURE ? (zero?0:11) : 99));
        assert(dst[1]==(kind>=RET_VECTOR_STORE ? 88 : 22));
      }
      assert(!munmap(page,code.size)); air_machine_code_dispose(&code); free(f.v);
    }
  }
}

static void execute_return_comparator(void) {
  for (unsigned enabled=0; enabled<2; ++enabled) {
    AirFunction f; AirBlock b[3]; AirVar slots[2]; uint8_t abi[2];
    comparator_fixture(&f,b,slots,abi);
    f.x64_opt_flags=enabled ? AIR_X64_OPT_CFG_THREAD : 0;
    AirMachineCode code={0}; AirCompileError error={0};
    assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&code,NULL,&error));
    void *page=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(page!=MAP_FAILED);
    memcpy(page,code.bytes,code.size);
    assert(!mprotect(page,code.size,PROT_READ|PROT_EXEC));
    int64_t (*fn)(const uint64_t*,const uint64_t*)=page;
    const uint64_t lhs[2]={42,UINT64_C(0x8000000000000000)};
    const uint64_t low[2]={42,7}, equal[2]={1,lhs[1]}, high[2]={42,UINT64_MAX};
    assert(fn(lhs,low)==1 && fn(lhs,equal)==0 && fn(lhs,high)==-1);
    assert(!munmap(page,code.size)); air_machine_code_dispose(&code); free(f.v);
  }
}

#endif

/* Independent successor-matrix oracle for the shared wide home solver.
 * Include backwards edges, duplicate switch destinations, fallthroughs and
 * different generator/kill masks in all four words. */
static uint64_t wide_rand(uint64_t *state) {
  *state ^= *state << 13; *state ^= *state >> 7; *state ^= *state << 17;
  return *state;
}
static void wide_live_slot_solver(void) {
  enum { N = 73, W = 4 };
  AirBlock b[N]; AirSwitch sw[N]; AirSwitchCase cases[3*N];
  unsigned char edge[N][N];
  uint64_t use[N*W], def[N*W], in[N*W], out[N*W], rin[N*W], rout[N*W];
  uint64_t seed = UINT64_C(0xb4e7559a3e07151d);
  for (unsigned trial = 0; trial < 64; ++trial) {
    unsigned nb = trial < 32 ? 7 + trial : N;
    unsigned nw = 1 + trial % W;
    memset(edge, 0, sizeof edge);
    memset(b, 0, sizeof b);
    unsigned nsw = 0, ncase = 0;
    for (unsigned k = 0; k < nb; ++k) {
      unsigned kind = (unsigned)(wide_rand(&seed) % 5);
      if (kind == 0 && k + 1 < nb) {
        b[k].exit = AIR_NEXT; edge[k][k+1] = 1;
      } else if (kind == 1 || (kind == 2 && k + 1 < nb)) {
        b[k].exit = kind == 1 ? AIR_JMP : AIR_JNZ;
        b[k].target = (unsigned)(wide_rand(&seed) % nb);
        edge[k][b[k].target] = 1;
        if (kind == 2) edge[k][k+1] = 1;
      } else if (kind == 3) {
        b[k].exit = AIR_SWITCH; b[k].target = nsw;
        sw[nsw] = (AirSwitch){.start=ncase,.count=3,.default_block=(unsigned)(wide_rand(&seed)%nb)};
        edge[k][sw[nsw].default_block] = 1;
        for (unsigned j = 0; j < 3; ++j) {
          cases[ncase] = (AirSwitchCase){.key=j,.block=(unsigned)(wide_rand(&seed)%nb)};
          edge[k][cases[ncase++].block] = 1;
        }
        ++nsw;
      } else b[k].exit = AIR_RET;
    }
    AirFunction f = {.block=b,.nb=nb,.switches=sw,.nswitches=nsw,
                     .switch_cases=cases,.nswitch_cases=ncase};
    memset(in,0,sizeof in); memset(out,0,sizeof out);
    memset(rin,0,sizeof rin); memset(rout,0,sizeof rout);
    for (unsigned j=0;j<nb*nw;++j) {
      use[j] = wide_rand(&seed) & wide_rand(&seed);
      def[j] = wide_rand(&seed) & wide_rand(&seed);
    }
    int changed = 1;
    for (unsigned pass=0;changed && pass<=nb+1;++pass) {
      changed=0;
      for (unsigned k=0;k<nb;++k) for (unsigned wi=0;wi<nw;++wi) {
        uint64_t o=0;
        for (unsigned t=0;t<nb;++t) if(edge[k][t]) o |= rin[t*nw+wi];
        uint64_t n=use[k*nw+wi] | (o & ~def[k*nw+wi]);
        changed |= o!=rout[k*nw+wi] || n!=rin[k*nw+wi];
        rout[k*nw+wi]=o; rin[k*nw+wi]=n;
      }
    }
    assert(!changed);
    assert(air_cfg_wide_slot_live(&f,nw,nb+9,use,def,in,out));
    assert(!memcmp(in,rin,nb*nw*sizeof *in));
    assert(!memcmp(out,rout,nb*nw*sizeof *out));
  }
  /* A backwards chain needs multiple reverse sweeps. Retain the old
   * bounded partial state, rather than silently accepting exhaustion. */
  AirBlock chain[4]={{.exit=AIR_RET},{.exit=AIR_JMP,.target=0},
                     {.exit=AIR_JMP,.target=1},{.exit=AIR_JMP,.target=2}};
  AirFunction f={.block=chain,.nb=4};
  uint64_t u[4]={1}, d[4]={0}, i[4]={0}, o[4]={0};
  assert(!air_cfg_wide_slot_live(&f,1,1,u,d,i,o));
  assert(i[0]==1 && !i[1] && !i[2] && !i[3]);
  assert(air_cfg_wide_slot_live(&f,1,4,u,d,i,o));
  assert(i[0]==1 && i[1]==1 && i[2]==1 && i[3]==1);
  assert(!o[0] && o[1]==1 && o[2]==1 && o[3]==1);
  /* Regression: > 256 vars (nw = 5..16, up to 1024 vars for RISC64 RA). */
  uint64_t wu[4*6]={0}, wd[4*6]={0}, wi[4*6]={0}, wo[4*6]={0};
  wu[0*6 + 5] = UINT64_C(1) << 17; /* var 337 used in block 0 */
  assert(air_cfg_wide_slot_live(&f,6,8,wu,wd,wi,wo));
  assert(wi[3*6 + 5] == (UINT64_C(1) << 17));
  assert(wo[3*6 + 5] == (UINT64_C(1) << 17));
}

static void relocate_block_operands(void) {
  AirCallArg args[]={{.val=9},{.val=10},{.val=14},{.val=15}};
  AirCall calls[]={{.arg_start=0,.nargs=4,.has_vargc_val=1,.vargc_val=12},
                   {.arg_start=0,.nargs=0,.is_short=1}};
  AirFunction f={.calls=calls,.ncalls=2,.call_args=args};
  AirValue v={.op=AIR_CALL,.aux=0,.a=13,.type=AIR_I64};
  AirValue moved=air_relocate_block_value(&f,v,10,15,20);
  assert(moved.a==23 && v.a==13 && calls[0].vargc_val==22);
  assert(args[0].val==9 && args[1].val==20 && args[2].val==24 && args[3].val==15);
  v=(AirValue){.op=AIR_CALL,.aux=1,.a=11,.type=AIR_I64};
  moved=air_relocate_block_value(&f,v,10,15,20);
  assert(moved.a==11); /* short-call symbol is not a value reference */
  v=(AirValue){.op=AIR_FMA,.a=11,.b=9,.c=14,.type=AIR_F64};
  moved=air_relocate_block_value(&f,v,10,15,20);
  assert(moved.a==21 && moved.b==9 && moved.c==24);
  v=(AirValue){.op=AIR_IMM,.a=11,.imm=12,.type=AIR_I64};
  moved=air_relocate_block_value(&f,v,10,15,20);
  assert(moved.a==11 && moved.imm==12);
}

/* Call/return threading: VSET ret, CALL(); JMP (VGET ret; RET) -> RET CALL(),
 * immediately exposing both arms of an if/else dispatcher to sibling TCO. */
static void thread_calls_and_tco(void) {
  static uint8_t abi[1] = {0};
  AirVar vars[1] = {{.type = AIR_I64}};
  AirCallArg cargs[2] = {{.val = 2}, {.val = 5}};
  AirCall calls[2] = {
    {.arg_start = 0, .nargs = 1, .is_short = 1},
    {.arg_start = 1, .nargs = 1, .is_short = 1},
  };
  AirValue v[9] = {
    /* b0: if (arg0) goto b1; else b2 */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},               /* 0 */
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 0, .aux = AIR_CC_EQ}, /* 1 */
    /* b1: ret_var = call0(arg0); jmp b3 */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},               /* 2 */
    {.op = AIR_CALL, .type = AIR_I64, .aux = 0},              /* 3 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 3, .imm = 0},      /* 4 */
    /* b2: ret_var = call1(arg0); jmp b3 */
    {.op = AIR_ARG, .type = AIR_I64, .imm = 0},               /* 5 */
    {.op = AIR_CALL, .type = AIR_I64, .aux = 1},              /* 6 */
    {.op = AIR_VSET, .type = AIR_I64, .a = 6, .imm = 0},      /* 7 */
    /* b3: return ret_var */
    {.op = AIR_VGET, .type = AIR_I64, .imm = 0},              /* 8 */
  };
  AirBlock b[4] = {
    {.start = 0, .end = 2, .exit = AIR_JNZ, .result = 1, .target = 2},
    {.start = 2, .end = 5, .exit = AIR_JMP, .target = 3},
    {.start = 5, .end = 8, .exit = AIR_JMP, .target = 3},
    {.start = 8, .end = 9, .exit = AIR_RET, .result = 8},
  };
  AirFunction f = {
    .v = v, .nv = 9, .vcap = 9, .block = b, .nb = 4, .bcap = 4,
    .vars = vars, .nvars = 1, .varcap = 1,
    .calls = calls, .ncalls = 2, .call_args = cargs, .ncall_args = 2,
    .argc = 1, .param_f64 = abi,
  };
  assert(air_valid(&f));
  assert(air_mark_sibling_tail_calls(&f) == 2);
  assert(b[1].exit == AIR_RET && b[1].result == 3 && calls[0].is_sibling_tail == 1);
  assert(b[2].exit == AIR_RET && b[2].result == 6 && calls[1].is_sibling_tail == 1);
  assert(v[4].op == AIR_NOP && v[7].op == AIR_NOP);
  assert(air_valid(&f));
}

int main(void) {
  wide_live_slot_solver();
  relocate_block_operands();
  thread_switch_fixture();
  thread_budget();
  jmp_chain();
  thread_calls_and_tco();
  check_return_load_cse();
  check_return_comparator();
#if defined(__linux__) && defined(__x86_64__)
  execute_identical();
  execute_threaded_copy();
  execute_return_load_cse();
  execute_return_comparator();
#endif
  puts("air_cfg_thread: ok");
  return 0;
}
