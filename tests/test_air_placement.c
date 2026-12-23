#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/block_ir.h"
#include <assert.h>
#include <stdio.h>
#if defined(__linux__)
#include <sys/mman.h>
#endif

#define N(x) (sizeof(x)/sizeof(*(x)))
#define V(opcode,x,y,imm_) {.op=AIR_##opcode,.type=AIR_U64,.a=x,.b=y,.imm=imm_}
#define B(s,e,t,r,j) {.start=s,.end=e,.exit=AIR_##t,.result=r,.target=j}

static void check(unsigned mode) {
  /* true returns x without needing (x*7)^19, false consumes the slot. */
  AirValue v[]={V(ARG,0,0,0),V(IMM,0,0,7),V(MUL,0,1,0),
                V(IMM,0,0,19),V(XOR,2,3,0),V(VSET,4,0,0),
                V(ARG,0,0,1),V(IMM,0,0,0),V(ICMP,6,7,0),
                V(VGET,0,0,0),V(ARG,0,0,0),V(ARG,0,0,0)};
  v[8].aux=AIR_CC_NE;
  AirBlock b[]={B(0,9,JNZ,8,2),B(9,10,RET,9,0),B(10,11,RET,10,0),
                B(11,12,RET,11,0)};
  AirVar slots[2]={{.type=AIR_U64},{.type=AIR_U64}};
  uint8_t abi[2]={0};
  AirFunction f={.v=v,.nv=N(v),.block=b,.nb=N(b),.nvars=2,.vars=slots,
                 .argc=N(abi),.param_f64=abi};
  if (mode==1) v[2].op=AIR_UDIV;             /* trap must remain before the fork */
  if (mode==2) v[10]= (AirValue)V(VGET,0,0,0); /* both arms read the value */
  if (mode==3) b[3]=(AirBlock)B(11,12,JMP,0,1); /* other entry to demand arm */
  if (mode==4) v[6]=(AirValue)V(VGET,0,0,0); /* condition reads just-written slot */
  if (mode==5) v[8].a=4;                      /* condition shares a producer */
  if (mode==6) {v[11]=(AirValue)V(LADDR,0,0,0);v[11].aux=1;}
  if (mode==7) {b[2].exit=AIR_JMP;b[2].target=3;v[11]=(AirValue)V(VGET,0,0,0);}
  if (mode==8) {b[2].exit=AIR_JMP;b[2].target=3;} /* skip chain, returns */
  if (mode==9) {b[2].exit=AIR_JMP;b[2].target=2;} /* unknown cyclic use */
  if (mode==10) {v[2]=(AirValue)V(LOAD,0,0,0);v[2].aux=8;} /* trapping read */
  if (mode==11) {b[0].result=4;} /* branch consumes a value inside the closed expression */
  if (mode==12) {v[2].op=AIR_UMOD;}
  assert(air_valid(&f));
  air_place_edge_values(&f);
  assert(air_valid(&f));
  assert(b[0].end==((mode==0||mode==8)?3:9));
  if (mode==0||mode==8) {
    assert(v[2].op==AIR_ICMP && v[2].a==0 && v[2].b==1 && b[0].result==2);
    assert(v[8].op==AIR_VSET && v[8].a==7 && b[1].start==3);
  }
  if (mode) return;
  for (AirTarget t=AIR_TARGET_X64_SYSV;t<=AIR_TARGET_WASM32;t++) {
    AirMachineCode code={0};
    assert(air_compile_copy(t,&f,&code));
#if defined(__linux__) && defined(__x86_64__)
    if(t==AIR_TARGET_X64_SYSV) {
      void *p=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
      assert(p!=MAP_FAILED);memcpy(p,code.bytes,code.size);
      assert(!mprotect(p,code.size,PROT_READ|PROT_EXEC));
      uint64_t (*fn)(uint64_t,uint64_t)=p,x=17;
      for(unsigned j=0;j<32768;j++) {
        x=x*UINT64_C(6364136223846793005)+1;
        assert(fn(x,0)==((x*7)^19));assert(fn(x,1)==x);
      }
      assert(!munmap(p,code.size));
    }
#endif
    air_machine_code_dispose(&code);
  }
}
/* Calls use private slots only through explicit arguments. Retain the call
 * and its observed slot; discard only a write that nobody can read. A
 * potentially faulting load must still run once its unused write is gone. */
static void unread_writes(void) {
  AirValue v[]={V(ARG,0,0,0),V(VSET,0,0,63),V(VSET,0,0,62),
                V(ARG,0,0,1),V(LOAD,3,0,0),V(VSET,4,0,61),
                V(VGET,0,0,62),V(ARG,0,0,2),V(CALL,7,0,0)};
  v[4].aux=8;
  AirVar slots[64]={{0}};
  for(unsigned i=0;i<64;i++) slots[i].type=AIR_U64;
  uint8_t abi[3]={0};
  AirCall call={.nargs=1};
  AirCallArg args[]={{.val=6}};
  AirBlock b[]={B(0,6,NEXT,0,0),B(6,9,RET,8,0)};
  AirFunction f={.v=v,.nv=N(v),.block=b,.nb=N(b),.vars=slots,.nvars=N(slots),
                 .argc=N(abi),.param_f64=abi,.ncalls=1,.calls=&call,
                 .ncall_args=N(args),.call_args=args};
  AirAllocation a={0};
  assert(air_valid(&f) && air_optimize(&f,&a) && air_valid(&f));
  assert(v[1].op==AIR_NOP && v[5].op==AIR_NOP && v[2].op==AIR_VSET);
  assert(a.last[4] && a.last[6] && a.last[8]);
  free(a.last);free(a.reg);free(a.spill);
}
int main(void) {
  for(unsigned i=0;i<13;i++) check(i);
  unread_writes();
  puts("guarded one-arm placement and private-slot checks passed");
}
