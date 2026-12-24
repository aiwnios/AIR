#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/text.h"
#include "air/block_ir.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#if defined(__linux__)
#include <sys/mman.h>
#endif

#define LENGTH(a) (sizeof(a) / sizeof((a)[0]))

#if defined(__linux__) && defined(__x86_64__)
/* Keep GCC from folding the SysV and Win64 indirect calls into one call. */
static __attribute__((noinline)) uint64_t call_dispatch_win(void *entry, uint64_t input) {
  uint64_t (__attribute__((ms_abi)) *win)(uint64_t)=entry;
  return win(input);
}
#endif

static void dispatch(int mode,int layout) {
  /* Dense checked, dense proven, sparse, and dense with a default hole. */
  static const int64_t keys[][8] = {
    {-4,-3,-1,0,1,2,3,4},
    {0,1,2,3,4,5,6,7},
    {INT64_MIN,-23009,-3,0,15,9422,10000000,INT64_MAX},
    {0,1,2,4,5,6,7,8},
    {-3,-2,-1,0,1,2,3,4}, /* one run crossing zero */
    {-8,-4,0,1,9,16,30,55}, /* bit 63 and wrapped distances */
    {0,4,5,6,7,9,11,15}, /* masked bit test, some inputs take default */
    {INT64_MIN,INT64_MIN+1,INT64_MIN+2,0,1,2,7,8}, /* three ranges */
    {INT64_MAX-7,INT64_MAX-6,INT64_MAX-5,INT64_MAX-4,
     INT64_MAX-3,INT64_MAX-2,INT64_MAX-1,INT64_MAX}, /* high range */
    {0,1,2,3,4,5,6,7}, /* proven single range */
    {-8,-4,0,1,9,16,30,55}, /* empty aliases of one case body */
    {0,1,2,3,4,5,6,7}, /* explicit default entry between two ranges */
  };
  AirValue v[12]={{.op=AIR_ARG,.type=AIR_I64}};
  AirBlock b[10]={{.start=0,.end=1,.exit=AIR_SWITCH}};
  unsigned input_mask = mode == 6 ? 15 : (mode == 1 || mode == 9) ? 7 : 0;
  if (input_mask) {
    v[1] = (AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=input_mask};
    v[2] = (AirValue){.op=AIR_AND,.type=AIR_I64,.a=0,.b=1};
    b[0].end=3; b[0].result=2;
  }
  unsigned nv=b[0].end;
  AirSwitchCase cases[8];
  for (unsigned i=0;i<8;i++) {
    unsigned dst = mode == 7 ? i < 3 ? 1 : i < 6 ? 6 : 8 : mode >= 4 ? 1 : i+1;
    if (mode == 10) dst = i+1;
    if (mode == 11 && i==3) dst = 9;
    cases[i]=(AirSwitchCase){(uint64_t)keys[mode][i],dst};
  }
  for (unsigned k=1;k<LENGTH(b);k++) {
    if (mode == 10 && k>1 && k<9) {
      b[k]=(AirBlock){.start=nv,.end=nv,.exit=AIR_JMP,.target=1};
      continue;
    }
    v[nv]=(AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=k};
    b[k]=(AirBlock){.start=nv,.end=nv+1,.exit=AIR_RET,.result=nv};
    nv++;
  }
  uint8_t param[]={0};
  AirSwitch sw={0,8,9};
  AirFunction f={.v=v,.nv=nv,.block=b,.nb=LENGTH(b),.argc=1,.param_f64=param,
                 .switches=&sw,.nswitches=1,.switch_cases=cases,.nswitch_cases=8};
  assert(air_valid(&f));
  AirSwitchPlan p=air_switch_plan(&f,b);
  if (mode < 4) {
    assert(!!p.span==(mode!=2));
    if (p.span) assert(p.guarded==(mode!=1));
  }
  AirSwitchCompact compact;
  AirSwitchKind kind=air_switch_compact(&f,b,&compact);
  assert(kind==(mode<4 ? AIR_SWITCH_GENERAL :
                (mode==5 || mode==6 || mode==10) ? AIR_SWITCH_BITS : AIR_SWITCH_RUNS));
  if (kind!=AIR_SWITCH_GENERAL)
    assert(compact.guarded==(mode!=6 && mode!=9));
  if (mode==5) assert(compact.mask >> 63 && compact.runs[0].last==55);
  if (mode==7) assert(compact.nruns==3);
  if (mode==10) assert(compact.runs[0].target==1);
  if (mode==11) assert(compact.nruns==2);
  cases[1].key=cases[0].key;
  assert(!air_valid(&f));
  cases[1].key=(uint64_t)keys[mode][1];
  sw.default_block=LENGTH(b);
  assert(!air_valid(&f));
  sw.default_block=9;

  for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_WASM64;t++) {
    if(layout && t!=AIR_TARGET_X64_SYSV)continue;
    AirMachineCode code={0};
    AirX64OptStats stats={0};
    if(layout){f.x64_opt_flags=AIR_X64_OPT_ICACHE_LAYOUT|AIR_X64_OPT_ICACHE_ELF_ENTRY|AIR_X64_OPT_ICACHE_SWITCH;
      f.x64_icache_entry_align=16;f.x64_opt_stats=&stats;}
    assert(air_compile_copy(t,&f,&code) && code.size>0);
    if(layout)assert(stats.icache_line_cost>0);
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__) || defined(__riscv))
    int native=
#if defined(__x86_64__)
      t==AIR_TARGET_X64_SYSV || t==AIR_TARGET_X64_WIN64;
#elif defined(__aarch64__)
      t==AIR_TARGET_AARCH64;
#else
      t==AIR_TARGET_RV64;
#endif
    if (native) {
      void *entry=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
      assert(entry!=MAP_FAILED);
      memcpy(entry,code.bytes,code.size);
      __builtin___clear_cache(entry,(char *)entry+code.size);
      assert(mprotect(entry,code.size,PROT_READ|PROT_EXEC)==0);
      uint64_t random=7;
      for (unsigned i=0;i<2048;i++) {
        random=random*UINT64_C(6364136223846793005)+1;
        uint64_t input=i<40 ? (uint64_t)i-16 :
                       i<64 ? (uint64_t)keys[mode][(i-40)%8] + (i-40)/8 - 1 : random;
        if (i==64) input=UINT64_C(1)<<32;
        if (i==65) input=56;
        if (i==66) input=(uint64_t)-72;
        uint64_t bits=input_mask?input&input_mask:input, expected=9;
        for (unsigned j=0;j<LENGTH(cases);j++) if (bits==cases[j].key) expected=mode==10?1:cases[j].block;
        uint64_t got;
#if defined(__x86_64__)
        if (t==AIR_TARGET_X64_WIN64) {
          got=call_dispatch_win(entry,input);
        } else
#endif
        {
          uint64_t (*fn)(uint64_t)=entry;
          got=fn(input);
        }
        assert(got==expected);
      }
      assert(munmap(entry,code.size)==0);
    }
#endif
    air_machine_code_dispose(&code);
  }
}

#if defined(__linux__) && defined(__x86_64__)
/* Keep the calling conventions separate in the host optimizer. */
static __attribute__((noinline)) uint64_t call_leaf_win(void *entry, uint64_t x, uint64_t y) {
  uint64_t (__attribute__((ms_abi)) *win)(uint64_t,uint64_t)=entry;
  return win(x,y);
}

/* A write-only phi copy needs no home; a live old value must not alias
 * its mutable home across a later store. The immutable inputs, a
 * mutable slot, and all dispatch tests still fit without a frame. */
static void leaf_switch_homes(void) {
  const char *ir =
    "air 3\nfn f u64 u64 u64\nslot u64\nslot u64\nslot u64\n"
    "switchcase 1 4\nswitchcase 4 4\nswitchcase 7 4\nswitchcase 9 4\n"
    "switchmap 0 4 5\nblock 0\n"
    "0 = arg u64 0 0 0 0 0\n1 = vset u64 0 0 0 0 0\n"
    "2 = arg u64 0 0 0 0 1\n3 = vset u64 2 0 0 0 1\nnext\n"
    "block 1\n4 = vget u64 0 0 0 0 0\nswitch 4 0\n"
    "block 2\ntrap\nblock 3\nnext\n"
    "block 4\n5 = vget u64 0 0 0 0 1\n6 = imm u64 0 0 0 0 33\n"
    "7 = vset u64 6 0 0 0 1\n8 = vset u64 5 0 0 0 2\n"
    "9 = add u64 5 6 0 0 0\nret 9\n"
    "block 5\n10 = vget u64 0 0 0 0 1\nret 10\n";
  for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_X64_WIN64;t++) {
    AirTextProgram *p=air_text_parse(ir,strlen(ir),NULL);
    assert(p);
    AirMachineCode code={0};
    assert(air_compile_copy(t,air_text_function(p),&code));
    assert(code.bytes[0]!=0x55); /* no push rbp */
    unsigned guarded_jumps=0;
    for (unsigned i=0;i+1<code.size;i++)
      if (code.bytes[i]==0x0f && code.bytes[i+1]==0x87) guarded_jumps++;
    assert(!guarded_jumps); /* out-of-range condition folded into BT */
    void *entry=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(entry!=MAP_FAILED);
    memcpy(entry,code.bytes,code.size);
    assert(mprotect(entry,code.size,PROT_READ|PROT_EXEC)==0);
    for (uint64_t x=0;x<128;x++) {
      uint64_t y=x*31+123, got;
      if (t==AIR_TARGET_X64_WIN64) {
        got=call_leaf_win(entry,x,y);
      } else {
        uint64_t (*fn)(uint64_t,uint64_t)=entry;
        got=fn(x,y);
      }
      assert(got == y + ((x==1 || x==4 || x==7 || x==9) ? 33 : 0));
    }
    assert(munmap(entry,code.size)==0);
    air_machine_code_dispose(&code);
    air_text_free(p);
  }
}
#endif

static void first_class_ranges(int layout) {
  /* More than four destinations, including a vast range and signed
     extremes. This forces the sparse tree rather than the compact chain. */
  static const AirSwitchCase cases[] = {
    {UINT64_C(0x8000000000000000),1,3},
    {(uint64_t)-3000000000000LL,2,UINT64_C(2999999999900)},
    {(uint64_t)-8,3,UINT64_C(16)},
    {11,4,0},
    {777,5,UINT64_C(12)},
    {UINT64_C(0x7ffffffffffffffc),6,3},
  };
  AirSwitchCase map[LENGTH(cases)];
  memcpy(map,cases,sizeof map);
  AirValue v[8]={{.op=AIR_ARG,.type=AIR_I64}};
  AirBlock b[8]={{.start=0,.end=1,.exit=AIR_SWITCH}};
  for (unsigned j=1;j<8;j++) {
    v[j]=(AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=j};
    b[j]=(AirBlock){.start=j,.end=j+1,.exit=AIR_RET,.result=j};
  }
  uint8_t abi[]={0};
  AirSwitch sw={0,LENGTH(cases),7};
  AirFunction f={.v=v,.nv=8,.block=b,.nb=8,.argc=1,.param_f64=abi,.switches=&sw,
                 .nswitches=1,.switch_cases=map,.nswitch_cases=LENGTH(cases)};
  assert(air_valid(&f) && !air_switch_plan(&f,b).span);
  AirSwitchCompact compact;
  assert(air_switch_compact(&f,b,&compact)==AIR_SWITCH_GENERAL);
  map[2].key=(uint64_t)-101;
  assert(!air_valid(&f));
  map[2]=cases[2];
  map[5].span=4;
  assert(!air_valid(&f));
  map[5]=cases[5];
  for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_WASM32;t++) {
    if(layout && t!=AIR_TARGET_X64_SYSV)continue;
    AirMachineCode code={0};
    AirX64OptStats stats={0};
    if(layout){f.x64_opt_flags=AIR_X64_OPT_ICACHE_LAYOUT|AIR_X64_OPT_ICACHE_ELF_ENTRY|AIR_X64_OPT_ICACHE_SWITCH;
      f.x64_icache_entry_align=16;f.x64_opt_stats=&stats;}
    assert(air_compile_copy(t,&f,&code) && code.size<2048);
    if(layout)assert(stats.icache_line_cost>0);
#if defined(__linux__) && defined(__x86_64__)
    if (t==AIR_TARGET_X64_SYSV) {
      void *entry=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
      assert(entry!=MAP_FAILED);
      memcpy(entry,code.bytes,code.size);
      assert(mprotect(entry,code.size,PROT_READ|PROT_EXEC)==0);
      uint64_t (*fn)(uint64_t)=entry;
      uint64_t r=5;
      for (unsigned i=0;i<8192;i++) {
        r=r*UINT64_C(6364136223846793005)+1;
        const AirSwitchCase *c=&cases[i%LENGTH(cases)];
        uint64_t x=i<36 ? c->key + (i/6>=3 ? c->span : 0) + (i/6%3) - 1
                        : (i&1 ? r : c->key + (r & 8191));
        unsigned want=7;
        for (unsigned j=0;j<LENGTH(cases);j++)
          if (x-cases[j].key<=cases[j].span) want=cases[j].block;
        assert(air_switch_find(&f,&sw,x)==want && fn(x)==want);
      }
      assert(munmap(entry,code.size)==0);
    }
#endif
    air_machine_code_dispose(&code);
  }
  /* A dense table can equally contain intervals: no hole aliases a case. */
  for (unsigned j=0;j<4;j++) map[j]=(AirSwitchCase){j*3, j+1, 1};
  sw.count=4;
  AirSwitchPlan plan=air_switch_plan(&f,b);
  assert(air_valid(&f) && plan.span==11 && plan.first==0 && plan.guarded);
  for (unsigned i=0,j=0;i<plan.span;i++)
    assert(air_switch_table_target(map,sw.count,&j,i,7) == (i%3==2 ? 7 : i/3+1));
}

static void dense_cluster_with_fringe(int layout) {
  /* Eight dense intervals, two distant intervals, and genuine table holes.
   * The original selector (not its adjusted table index) selects the
   * peeled ranges, including the first and last 64-bit keys. */
  static const AirSwitchCase cases[] = {
    {(uint64_t)INT64_MIN,1,2},
    {(uint64_t)-8,2,1}, {(uint64_t)-5,3,0}, {(uint64_t)-3,4,0},
    {(uint64_t)-1,5,1}, {1,6,0}, {2,7,0}, {4,8,2}, {7,9,0},
    {(uint64_t)INT64_MAX-2,10,2},
  };
  AirValue v[12]={{.op=AIR_ARG,.type=AIR_I64}};
  AirBlock b[12]={{.start=0,.end=1,.exit=AIR_SWITCH}};
  for (unsigned j=1;j<LENGTH(b);j++) {
    v[j]=(AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=j};
    b[j]=(AirBlock){.start=j,.end=j+1,.exit=AIR_RET,.result=j};
  }
  uint8_t abi[]={0};
  AirSwitchCase map[LENGTH(cases)];
  memcpy(map,cases,sizeof map);
  AirSwitch sw={0,LENGTH(cases),11};
  AirFunction f={.v=v,.nv=LENGTH(v),.block=b,.nb=LENGTH(b),.argc=1,.param_f64=abi,
                 .nswitches=1,.switches=&sw,.switch_cases=map,.nswitch_cases=LENGTH(cases)};
  assert(air_valid(&f) && !air_switch_plan(&f,b).span);
  AirSwitchCluster cluster=air_switch_cluster_plan(&f,b);
  assert(cluster.first==1 && cluster.count==8 && cluster.table.first==(uint64_t)-8 &&
         cluster.table.span==16 && cluster.table.guarded);
#if defined(__linux__) && defined(__x86_64__)
  for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_X64_WIN64;t++) {
    if(layout && t!=AIR_TARGET_X64_SYSV)continue;
    AirMachineCode code={0};
    AirX64OptStats stats={0};
    if(layout){f.x64_opt_flags=AIR_X64_OPT_ICACHE_LAYOUT|AIR_X64_OPT_ICACHE_ELF_ENTRY|AIR_X64_OPT_ICACHE_SWITCH;
      f.x64_icache_entry_align=16;f.x64_opt_stats=&stats;}
    assert(air_compile_copy(t,&f,&code) && code.size<2048);
    if(layout)assert(stats.icache_line_cost>0);
    void *entry=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(entry!=MAP_FAILED);
    memcpy(entry,code.bytes,code.size);
    assert(mprotect(entry,code.size,PROT_READ|PROT_EXEC)==0);
    uint64_t (*fn)(uint64_t)=entry;
    uint64_t random=7;
    for (unsigned i=0;i<2048;i++) {
      random=random*UINT64_C(6364136223846793005)+1;
      uint64_t x=i<32 ? (uint64_t)i-16 : i<37 ? (uint64_t)INT64_MIN+i-32 :
                 i<42 ? (uint64_t)INT64_MAX+i-41 : random;
      uint64_t result=t==AIR_TARGET_X64_WIN64 ? call_dispatch_win(entry,x) : fn(x);
      assert(result==air_switch_find(&f,&sw,x));
    }
    assert(munmap(entry,code.size)==0);
    air_machine_code_dispose(&code);
  }
#endif
}

#if defined(__linux__) && defined(__x86_64__)
static void x64_tree_vs_table_threshold(int layout) {
  for (unsigned ncases = 16; ncases <= 17; ncases++) {
    AirValue v[20]={{.op=AIR_ARG,.type=AIR_I64}};
    AirBlock b[20]={{.start=0,.end=1,.exit=AIR_SWITCH}};
    AirSwitchCase cases[17];
    /* Put default in block 1 (immediately after block 0) to exercise
     * x64_switch_tree fallthrough when dft == next. */
    v[1]=(AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=99};
    b[1]=(AirBlock){.start=1,.end=2,.exit=AIR_RET,.result=1};
    for (unsigned j=0;j<ncases;j++) {
      unsigned blk=j+2;
      v[blk]=(AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=(uint64_t)(j+10)};
      b[blk]=(AirBlock){.start=blk,.end=blk+1,.exit=AIR_RET,.result=blk};
      cases[j]=(AirSwitchCase){j,blk,0};
    }
    uint8_t abi[]={0};
    AirSwitch sw={0,ncases,1};
    AirFunction f={.v=v,.nv=ncases+2,.block=b,.nb=ncases+2,.argc=1,.param_f64=abi,
                   .nswitches=1,.switches=&sw,.switch_cases=cases,.nswitch_cases=ncases};
    assert(air_valid(&f));
    for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_X64_WIN64;t++) {
      if(layout && t!=AIR_TARGET_X64_SYSV)continue;
      AirMachineCode code={0};
      AirX64OptStats stats={0};
    if(layout){f.x64_opt_flags=AIR_X64_OPT_ICACHE_LAYOUT|AIR_X64_OPT_ICACHE_ELF_ENTRY|AIR_X64_OPT_ICACHE_SWITCH;
      f.x64_icache_entry_align=16;f.x64_opt_stats=&stats;}
    assert(air_compile_copy(t,&f,&code) && code.size<2048);
    if(layout)assert(stats.icache_line_cost>0);
      int has_indirect_jmp=0;
      for (unsigned i=0;i+2<code.size;i++)
        if (code.bytes[i]==0x41 && code.bytes[i+1]==0xff && code.bytes[i+2]==0xe2)
          has_indirect_jmp=1;
      assert(has_indirect_jmp == (ncases > 16));
      void *entry=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
      assert(entry!=MAP_FAILED);
      memcpy(entry,code.bytes,code.size);
      assert(mprotect(entry,code.size,PROT_READ|PROT_EXEC)==0);
      uint64_t (*fn)(uint64_t)=entry;
      uint64_t random=11;
      for (unsigned i=0;i<256;i++) {
        random=random*UINT64_C(6364136223846793005)+1;
        uint64_t x=i<32 ? (uint64_t)(int64_t)i-8 : random;
        uint64_t got=t==AIR_TARGET_X64_WIN64 ? call_dispatch_win(entry,x) : fn(x);
        uint64_t want=(x<ncases) ? (x+10) : 99;
        assert(got==want);
      }
      assert(munmap(entry,code.size)==0);
      air_machine_code_dispose(&code);
    }
  }
}
#endif

#if defined(__linux__) && defined(__x86_64__)
static void x64_switch_cluster_layout(void) {
  /* More than 16 cases bypasses the x64 small-tree threshold.
   * Distant fringe keys plus dense interior produce a real cluster/table. */
  enum { N=22, NB=24 };
  AirValue v[NB]={{.op=AIR_ARG,.type=AIR_I64}};
  AirBlock b[NB]={{.start=0,.end=1,.exit=AIR_SWITCH}};
  AirSwitchCase c[N]={0};
  c[0]=(AirSwitchCase){.key=(uint64_t)INT64_MIN,.block=2,.span=2};
  for(unsigned j=1;j<N-1;j++)
    c[j]=(AirSwitchCase){.key=(uint64_t)((int64_t)j-11),.block=j+2};
  c[N-1]=(AirSwitchCase){.key=(uint64_t)INT64_MAX-2,.block=N+1,.span=2};
  for(unsigned j=1;j<NB;j++){
    v[j]=(AirValue){.op=AIR_IMM,.type=AIR_I64,.imm=j};
    b[j]=(AirBlock){.start=j,.end=j+1,.exit=AIR_RET,.result=j};
  }
  AirSwitch sw={.count=N,.default_block=1};uint8_t abi[]={0};
  AirFunction f={.v=v,.nv=NB,.block=b,.nb=NB,.argc=1,.param_f64=abi,
    .switches=&sw,.nswitches=1,.switch_cases=c,.nswitch_cases=N,
    .x64_icache_entry_align=16,
    .x64_opt_flags=AIR_X64_OPT_ICACHE_LAYOUT|AIR_X64_OPT_ICACHE_ELF_ENTRY|
                   AIR_X64_OPT_ICACHE_SWITCH};
  assert(air_valid(&f) && !air_switch_plan(&f,b).span);
  AirSwitchCluster cluster=air_switch_cluster_plan(&f,b);
  assert(cluster.count && cluster.first>0 && cluster.first+cluster.count<N);
  AirX64OptStats stats={0};f.x64_opt_stats=&stats;
  AirMachineCode code={0};assert(air_compile_copy(AIR_TARGET_X64_SYSV,&f,&code));
  assert(stats.icache_line_cost>0);
  for(unsigned phase=0;phase<64;phase+=16){
    size_t len=phase+code.size;
    void *page=mmap(NULL,len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(page!=MAP_FAILED);
    void *entry=(unsigned char*)page+phase;memcpy(entry,code.bytes,code.size);
    assert(!mprotect(page,len,PROT_READ|PROT_EXEC));
    uint64_t (*fn)(uint64_t)=entry;
    for(unsigned j=0;j<N;j++)
      for(int delta=-1;delta<=4;delta++){
        uint64_t x=c[j].key+(uint64_t)delta;
        assert(fn(x)==air_switch_find(&f,&sw,x));
      }
    assert(!munmap(page,len));
  }
  air_machine_code_dispose(&code);
}
#endif

int main(void) {
#if defined(__linux__) && defined(__x86_64__)
  x64_tree_vs_table_threshold(0);
  x64_tree_vs_table_threshold(1);
  x64_switch_cluster_layout();
#endif
#if defined(__linux__) && defined(__x86_64__)
  leaf_switch_homes();
#endif
  for (int mode=0;mode<12;mode++) {dispatch(mode,0);dispatch(mode,1);}
  first_class_ranges(0);first_class_ranges(1);
  dense_cluster_with_fringe(0);dense_cluster_with_fringe(1);
  const char *ir="air 3\nfn f i64 i64\nswitchrange -1 10 1\nswitchmap 0 1 2\n"
                 "block 0\n0 = arg i64 0 0 0 0 0\nswitch 0 0\n"
                 "block 1\n1 = imm i64 0 0 0 0 12\nret 1\nblock 2\ntrap\n";
  AirTextProgram *p=air_text_parse(ir,strlen(ir),NULL);
  assert(p && air_text_function(p)->block[0].exit == AIR_SWITCH);
  assert(air_text_function(p)->switch_cases[0].span==11);
  air_text_free(p);
  puts("AIR_SWITCH_PASS");
}
