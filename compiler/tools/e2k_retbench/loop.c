/* Generated AIR loops with fixed, adversarial RX page offsets.
 * Use --measure only on real e2k with one pinned/quiet CPU. Link with
 * AIR, e2k_bridge.c, e2k_gateway.S and ticks.S as in SCHEDULING.md. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "air/air.h"
#include "air/e2k.h"
#include "e2k_bridge.h"

#undef NDEBUG
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define ARG(n) {.op=AIR_ARG,.imm=(n)}
#define IMM(n) {.op=AIR_IMM,.imm=(n)}
#define BIN(op_,x,y) {.op=AIR_##op_,.a=(x),.b=(y)}
#define GET(n) {.op=AIR_VGET,.imm=(n)}
#define SET(n,val) {.op=AIR_VSET,.imm=(n),.a=(val)}
#define RET(first,last,id) {.start=(first),.end=(last),.result=(id),.exit=AIR_RET}

enum { PAGE=4096, LIMIT=8192, SAMPLES=9 };
static _Alignas(16) uint8_t stack[1 << 14];
static _Alignas(32) uint64_t data[LIMIT+1], prefix[LIMIT+1];
static int timing;
extern uint64_t rb_ticks(uint64_t);

typedef struct {
  uint8_t *base,*entry;
  AirE2kStats stats;
} Kernel;

static Kernel build(unsigned mode, unsigned offset) {
  Kernel k = {0};
  uint8_t params[2]={0};
  AirValue v[] = {
    IMM(0),SET(0,0),SET(1,0),
    GET(0), IMM(1), BIN(ADD,3,4), SET(0,5), ARG(0),
    {.op=AIR_ICMP,.a=5,.b=7,.aux=AIR_CC_ULT},
    GET(0),
  };
  AirBlock b[] = {
    {.end=3,.exit=AIR_NEXT},
    {.start=3,.end=9,.exit=AIR_JNZ,.target=1,.result=8},
    RET(9,10,9)
  };
  AirValue sum[] = {
    IMM(0), SET(0,0), SET(1,0), GET(0), GET(1), ARG(1), IMM(3),
    BIN(SHL,3,6), BIN(ADD,5,7), {.op=AIR_LOAD,.aux=8,.a=8},
    BIN(ADD,4,9), SET(1,10), IMM(1), BIN(ADD,3,12), SET(0,13),
    ARG(0), {.op=AIR_ICMP,.a=13,.b=15,.aux=AIR_CC_ULT}, GET(1)
  };
  AirBlock sb[] = {
    {.end=3,.exit=AIR_NEXT},
    {.start=3,.end=17,.exit=AIR_JNZ,.target=1,.result=16}, RET(17,18,17)
  };
  /* Entry self-loop with an externally visible state word. No preheader
   * block and the first call's input differs from later iterations. */
  AirValue first[] = {
    ARG(1), {.op=AIR_LOAD,.aux=8,.a=0}, IMM(1), BIN(ADD,1,2),
    {.op=AIR_STORE,.a=0,.b=3,.aux=8}, ARG(0),
    {.op=AIR_ICMP,.a=3,.b=5,.aux=AIR_CC_ULT}, ARG(1), {.op=AIR_LOAD,.a=7,.aux=8}
  };
  AirBlock fb[] = {
    {.end=7,.exit=AIR_JNZ,.target=0,.result=6}, RET(7,9,8)
  };
  AirFunction f = {AIR_LITERAL(v,b),.argc=2,.param_f64=params,
                   .vars=(AirVar[]){{.type=AIR_I64},{.type=AIR_I64}},.nvars=2,
                   .e2k_stats=&k.stats,.e2k_code_page_offset=offset};
  if (mode == 1) {
    f.v=sum; f.nv=AIR_ARRAY_COUNT(sum); f.block=sb; f.nb=AIR_ARRAY_COUNT(sb);
  } else if (mode == 2) {
    f.v=first; f.nv=AIR_ARRAY_COUNT(first); f.block=fb; f.nb=AIR_ARRAY_COUNT(fb);
    f.vars=NULL; f.nvars=0;
  }
  AirMachineCode mc={0};
  AirCompileError err={0};
  if (!air_compile_detailed(AIR_TARGET_E2K,&f,&mc,NULL,&err)) {
    fprintf(stderr,"compilation: %s (%u)\n",err.message,err.line);
    abort();
  }
  assert(mc.size && offset+mc.size<=2*PAGE);
  k.base=mmap(NULL,2*PAGE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(k.base!=MAP_FAILED);
  k.entry=k.base+offset;
  memcpy(k.entry,mc.bytes,mc.size);
  assert(!mprotect(k.base,2*PAGE,PROT_READ|PROT_EXEC));
  __builtin___clear_cache((char *)k.entry,(char *)k.entry+mc.size);
  air_machine_code_dispose(&mc);
  return k;
}

static uint64_t run(const Kernel *k,unsigned n,unsigned mode) {
  uint64_t state=0;
  int64_t args[]={n,(uintptr_t)(mode==2 ? &state : data)};
  AirE2kEntry e;
  AirE2kThread *t=air_e2k_thread();
  assert(air_e2k_entry_begin(&e,t,(uintptr_t)k->entry,(uintptr_t)(stack+sizeof(stack)),
                            0,(uintptr_t)air_e2k_guest_leave,2,args));
  uint64_t start=timing?rb_ticks(n):0;
  uint64_t got=air_e2k_gateway(&e);
  uint64_t dt=timing?rb_ticks(got)-start:0;
  assert(air_e2k_entry_end(&e)==AIR_E2K_ENTRY_DONE && !t->active);
  assert(got==(mode==1?prefix[n]:n));
  assert(state==(mode==2?n:0));
  return dt;
}

int main(int argc,char **argv) {
  timing = argc==2 && !strcmp(argv[1],"--measure");
  if(argc!=1 && !timing)return 2;
  for(unsigned i=0;i<LIMIT;++i) {
    data[i]=UINT64_C(0x9e3779b97f4a7c15)*(i+13);
    prefix[i+1]=prefix[i]+data[i];
  }
  static const unsigned offsets[]={0,0xda8,0xeb0};
  static const unsigned steps[]={8,32,128,512,2048,4096};
  unsigned nchecks=0;
  if(timing) puts("mode,offset,step,bytes,padding,packets,slots,med_cycles_per_iter,lo,hi");
  for(unsigned m=0;m<3;++m) {
    for(unsigned o=0;o<AIR_ARRAY_COUNT(offsets);++o) {
      Kernel k=build(m,offsets[o]);
      for(unsigned j=0;j<AIR_ARRAY_COUNT(steps);++j) {
        unsigned n=steps[j];
        run(&k,n,m); run(&k,n*2,m); nchecks+=2;
        if(!timing)continue;
        int64_t times[SAMPLES];
        for(unsigned i=0;i<SAMPLES;++i) {
          uint64_t a=run(&k,n,m), b=run(&k,n*2,m);
          unsigned p=i;
          int64_t diff=(int64_t)(b-a);
          while(p && diff<times[p-1]) {times[p]=times[p-1];--p;}
          times[p]=diff;
        }
        assert(times[SAMPLES/2]>0);
        printf("%u,%u,%u,%u,%u,%u,%u,%.3f,%.3f,%.3f\n",m,offsets[o],n,
               k.stats.code_bytes,k.stats.padding_bytes,k.stats.packet_count,k.stats.alu_slots,
               (double)times[4]/n,(double)times[1]/n,(double)times[7]/n);
      }
      assert(!munmap(k.base,2*PAGE));
    }
  }
  fprintf(stderr,"%u loop checks passed\n",nchecks);
  return 0;
}
