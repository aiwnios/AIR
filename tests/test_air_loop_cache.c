#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include "air/tier.h"
#include <stdlib.h>
#include "air/block_aa.h"
static int fail_at=-1;
static void *trial_malloc(size_t n){return fail_at--==0?NULL:malloc(n);}
static void *trial_realloc(void *old,size_t n){return fail_at--==0?NULL:realloc(old,n);}
#define malloc trial_malloc
#define realloc trial_realloc
#include "air/block_loop_cache.h"
#undef malloc
#undef realloc
#include "air/block_cross_ssa.h"
#include <assert.h>
#include <stdio.h>
#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
#include <unistd.h>
#endif

#define N(x) (sizeof(x)/sizeof(*(x)))
#define V(o,x,y,l,m) {.op=AIR_##o,.type=AIR_U64,.a=x,.b=y,.imm=l,.aux=m}
#define B(s,e,t,r,j) {.start=s,.end=e,.exit=AIR_##t,.result=r,.target=j}
static AirFunction example(AirValue **pv,AirBlock **pb){
  /* while (n--) { *p = *p + step; } return *p; */
  static AirValue v[]={
    V(ARG,0,0,0,0),V(VSET,0,0,0,0),V(ARG,0,0,1,0),V(VSET,2,0,1,0),
    V(ARG,0,0,2,0),V(VSET,4,0,2,0),V(VGET,0,0,0,0),V(IMM,0,0,250,0),
    V(STORE,6,7,0,1),
    V(VGET,0,0,1,0),
    V(VGET,0,0,0,0),V(LOAD,10,0,0,17),
    V(VGET,0,0,0,0),V(LOAD,12,0,0,17),V(VGET,0,0,2,0),
    V(ADD,13,14,0,0),V(STORE,12,15,0,1),V(VGET,0,0,1,0),
    V(IMM,0,0,1,0),V(SUB,17,18,0,0),V(VSET,19,0,1,0),
  };
  static AirVar vars[]={{AIR_U64,4},{AIR_U64,4},{AIR_U64,2}};
  static AirBlock b[]={B(0,9,NEXT,0,0),B(9,10,JNZ,9,3),B(10,12,RET,11,0),B(12,21,JMP,0,1)};
  static unsigned char abi[3];
  *pv=v;*pb=b;
  return (AirFunction){.v=v,.nv=N(v),.block=b,.nb=N(b),.vars=vars,.nvars=N(vars),
                        .param_f64=abi,.argc=3,.frame_size=16};
}
#if defined(__linux__) && defined(__x86_64__)
static void execute(const AirFunction *f,int external){
  AirMachineCode c={0};assert(air_compile_copy(AIR_TARGET_X64_SYSV,f,&c));
  void *p=mmap(NULL,c.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);memcpy(p,c.bytes,c.size);assert(!mprotect(p,c.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(void*,uint64_t,uint64_t)=p;
  long pg=sysconf(_SC_PAGESIZE);unsigned char *m=mmap(NULL,pg*2,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(m!=MAP_FAILED);assert(!mprotect(m+pg,pg,PROT_NONE));
  for(unsigned n=0;n<65;n++)for(unsigned step=11;step<90;step+=17){
    m[pg-1]=42;unsigned char byte=250+n*step;int64_t sign=(int8_t)byte;
    assert(fn(m+pg-1,n,step)==(uint64_t)sign);
    assert(m[pg-1]==(external?byte:42));
  }
  assert(!munmap(m,pg*2));assert(!munmap(p,c.size));air_machine_code_dispose(&c);
}
#endif
static void basic(void){
  AirValue *v;AirBlock *b;AirFunction f=example(&v,&b);AirLoopCache pl;
  assert(air_valid(&f));assert(air_loop_cache_plan(&f,&pl));
  assert(pl.reads==1&&pl.writes==1&&!pl.exits&&!pl.move);
  AirFunction w;
  for(int fail=0;fail<2;fail++){
    assert(air_function_clone(&f,&w));fail_at=fail;
    assert(!air_loop_cache_apply(&w,&pl));fail_at=-1;
    assert(w.nv==f.nv&&w.nvars==f.nvars&&!memcmp(w.v,f.v,f.nv*sizeof *f.v));
    assert(!memcmp(w.block,f.block,f.nb*sizeof *f.block));
    air_function_free(&w);
  }
  assert(air_function_clone(&f,&w));assert(air_loop_cache_apply(&w,&pl));
#if defined(__linux__) && defined(__x86_64__)
  execute(&f,1);execute(&w,1);
#endif
  air_function_free(&w);
  v[16].aux=2;assert(!air_loop_cache_plan(&f,&pl));v[16].aux=1;
  v[16].aux|=64;assert(!air_loop_cache_plan(&f,&pl));v[16].aux=1;
  AirValue old=v[20];v[20].imm=0;assert(!air_loop_cache_plan(&f,&pl));v[20]=old;
  old=v[8];v[8]=(AirValue){.op=AIR_NOP};assert(!air_loop_cache_plan(&f,&pl));v[8]=old;
  old=v[14]; v[14]=(AirValue){.op=AIR_CALL,.type=AIR_U64,.aux=0,.a=12};
  AirCall call={0};f.calls=&call;f.ncalls=1;
  assert(air_valid(&f)&&!air_loop_cache_plan(&f,&pl));v[14]=old;f.calls=NULL;f.ncalls=0;

  AirValue saved[3]={v[6],v[10],v[12]};
  v[6]=v[10]=v[12]=(AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8};
  assert(air_loop_cache_plan(&f,&pl)&&pl.exits==air_cfg_bit(2));
  assert(air_function_clone(&f,&w)&&air_loop_cache_apply(&w,&pl));
  AirCross x={0};AirCrossRequest request={0};
  assert(air_cross_build_slots(&x,&w,&request,0,1));
  unsigned phi=0;
  for(unsigned i=1;i<=x.np;i++)if(x.phi[i].slot==f.nvars&&x.phi[i].block==pl.head){
    assert(x.phi[i].count==2);phi++;
  }
  assert(phi==1);air_cross_free(&x);
  for(unsigned i=w.block[3].start;i<w.block[3].end;i++)assert(w.v[i].op!=AIR_STORE&&w.v[i].op!=AIR_LOAD);
#if defined(__linux__) && defined(__x86_64__)
  execute(&f,0);execute(&w,0);
#endif
  air_function_free(&w);
  AirBlock orig=b[0];b[0].exit=AIR_JNZ;b[0].target=2;b[0].result=7;
  assert(air_loop_cache_plan(&f,&pl)&&!pl.exits);b[0]=orig;
  v[6]=saved[0];v[10]=saved[1];v[12]=saved[2];
}
static void two_exits(void){
  AirValue *orig;AirBlock *blocks;AirFunction f=example(&orig,&blocks);
  AirValue v[26];memcpy(v,orig,f.nv*sizeof *v);
  AirBlock b[6];memcpy(b,blocks,f.nb*sizeof *b);f.v=v;f.block=b;
  v[6]=v[10]=v[12]=(AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8};
  v[21]=(AirValue)V(IMM,0,0,1,0);v[22]=(AirValue)V(AND,17,21,0,0);
  b[3]=(AirBlock)B(12,23,JNZ,22,5);b[4]=(AirBlock)B(23,23,JMP,0,1);
  v[23]=v[10];v[24]=(AirValue)V(LOAD,23,0,0,17);
  b[5]=(AirBlock)B(23,25,RET,24,0);f.nv=25;f.nb=6;
  AirLoopCache pl;AirFunction w;
  assert(air_loop_cache_plan(&f,&pl)&&pl.exits==(air_cfg_bit(2)|air_cfg_bit(5)));
  assert(air_function_clone(&f,&w));assert(air_loop_cache_apply(&w,&pl));
#if defined(__linux__) && defined(__x86_64__)
  AirMachineCode c={0};assert(air_compile_copy(AIR_TARGET_X64_SYSV,&w,&c));
  void *p=mmap(NULL,c.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);memcpy(p,c.bytes,c.size);assert(!mprotect(p,c.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(void*,uint64_t,uint64_t)=p;
  for(unsigned n=0;n<65;n++)for(unsigned step=13;step<140;step+=17){
    unsigned trips=!n?0:n%2?1:2;
    assert(fn(NULL,n,step)==(uint64_t)(int64_t)(int8_t)(250+trips*step));
  }
  assert(!munmap(p,c.size));air_machine_code_dispose(&c);
#endif
  air_function_free(&w);
}
/* Sharing the same location with a later loop defeats region ownership,
 * even when one main loop has all the usual legality proofs. */
static void sibling(void){
  AirValue *orig;AirBlock *blocks;AirFunction f=example(&orig,&blocks);
  AirValue v[26];memcpy(v,orig,f.nv*sizeof *v);AirBlock b[7];
  memcpy(b,blocks,f.nb*sizeof *b);f.v=v;f.block=b;
  v[6]=v[10]=v[12]=(AirValue){.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8};
  b[2].exit=AIR_JMP;b[2].target=4;
  v[21]=(AirValue)V(VGET,0,0,1,0);b[4]=(AirBlock)B(21,22,JNZ,21,6);
  v[22]=v[10];v[23]=(AirValue)V(LOAD,22,0,0,17);b[5]=(AirBlock)B(22,24,RET,23,0);
  v[24]=v[10];v[25]=(AirValue)V(LOAD,24,0,0,17);b[6]=(AirBlock)B(24,26,JMP,0,4);
  f.nv=26;f.nb=7;AirLoopCache pl;
  assert(air_valid(&f)&&!air_loop_cache_plan(&f,&pl));
}
int main(void){basic();two_exits();sibling();puts("AIR loop cache: OK");return 0;}
