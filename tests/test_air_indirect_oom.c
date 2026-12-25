/* Each indirect-target pass must clean up both its successful and failed
 * scratch allocations. The linker wrappers track every live allocation
 * while a pass is armed, then inject failure at every successful-path
 * allocation ordinal. No production allocator hooks are required. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "air/block_ssa.h"
#include "air/block_sccp.h"
#include "air/block_gvn.h"
#include "air/block_sched.h"

void *__real_malloc(size_t);
void *__real_calloc(size_t,size_t);
void *__real_realloc(void *,size_t);
void __real_free(void *);

enum { TRACK_MAX=4096 };
static void *tracked[TRACK_MAX];
static volatile unsigned live,calls,fail_at;/* linker interposition may modify these across a builtin call */
static volatile int armed;
static unsigned lookup(void *p) {
  for(unsigned i=0;i<live;i++)if(tracked[i]==p)return i;
  return TRACK_MAX;
}
static void add(void *p) {
  if(!p)return;
  assert(live<TRACK_MAX&&lookup(p)==TRACK_MAX);
  tracked[live++]=p;
}
static void remove_at(unsigned at) {
  assert(at<live);
  tracked[at]=tracked[--live];
}
static int fault(void) {return armed&&++calls==fail_at;}
void *__wrap_malloc(size_t n) {
  if(fault())return NULL;
  void *p=__real_malloc(n);if(armed)add(p);return p;
}
void *__wrap_calloc(size_t n,size_t size) {
  if(fault())return NULL;
  void *p=__real_calloc(n,size);if(armed)add(p);return p;
}
void *__wrap_realloc(void *p,size_t n) {
  if(fault())return NULL;
  unsigned at=armed&&p?lookup(p):TRACK_MAX;
  if(!n&&p){
    if(at!=TRACK_MAX)remove_at(at);
    __real_free(p);return NULL;
  }
  void *q=__real_realloc(p,n);
  if(armed&&q){if(at!=TRACK_MAX)tracked[at]=q;else add(q);}
  return q;
}
void __wrap_free(void *p) {
  if(armed&&p){unsigned at=lookup(p);assert(at!=TRACK_MAX);remove_at(at);}
  __real_free(p);
}
static void begin(unsigned fail) {
  assert(!armed&&!live);calls=0;fail_at=fail;armed=1;
}
static unsigned end(const char *name) {
  armed=0;
  if(live){fprintf(stderr,"%s failure %u: %u scratch allocation(s) leaked\n",name,fail_at,live);abort();}
  return calls;
}

enum { N=300, NV=3+N*4 };
typedef enum { PROOF, SSA, SCCP, GVN, SCHED, LOCAL } Pass;
typedef enum { DIRECT, CLOSED, LARGE, BAD_LARGE, UNKNOWN } Shape;
static const char *names[]={"proof","ssa","sccp","gvn","schedule","local"};
static const char *shapes[]={"direct","closed","large","late-bad","unknown"};

/* The large case forces the heap-backed marker uniqueness bitmap, the wide
 * SSA graph and multiple target fan-out. The late-bad case fails verification
 * only after it has visited every earlier heap-tracked marker. */
static unsigned exercise(Pass pass,Shape shape,unsigned fail,unsigned *result) {
  AirRawAsm asms[N]={0};
  AirValue v[NV]={0},old[NV];
  AirBlock b[N+1]={0},ob[N+1];
  AirVar slots[3]={{.type=AIR_U64},{.type=AIR_U64},{.type=AIR_U64}};
  unsigned last[NV]={0};int spill[NV]={0};
  unsigned labels=(shape==LARGE||shape==BAD_LARGE)?N:2;
  AirFunction f={.v=v,.block=b,.vars=slots,.nvars=1,.argc=2,.is_aot=1,
    .x64_opt_flags=AIR_X64_OPT_LABEL_SCHED|AIR_X64_OPT_LABEL_COMBINE};
  if(shape==DIRECT||shape==UNKNOWN){
    v[0]=(AirValue){.op=AIR_ARG,.type=AIR_U64};
    v[1]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=21};
    v[2]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=1};
    v[3]=(AirValue){.op=AIR_LADDR,.type=AIR_U64,.aux=1};
    v[4]=(AirValue){.op=AIR_LADDR,.type=AIR_U64,.aux=2};
    v[5]=(AirValue){.op=AIR_SELECT,.type=AIR_U64,.a=0,.b=3,.c=4};
    b[0]=(AirBlock){.end=6,.exit=AIR_JMPI,.result=shape==UNKNOWN?0:5};
    v[6]=(AirValue){.op=AIR_VGET,.type=AIR_U64};
    v[7]=(AirValue){.op=AIR_VGET,.type=AIR_U64};
    b[1]=(AirBlock){.start=6,.end=7,.exit=AIR_RET,.result=6};
    b[2]=(AirBlock){.start=7,.end=8,.exit=AIR_RET,.result=7};
    f.nb=3;f.nv=8;
  }else{
    v[0]=(AirValue){.op=AIR_ARG,.type=AIR_U64};
    v[1]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=21};
    v[2]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=1};
    b[0]=(AirBlock){.end=3,.exit=AIR_JMPI,.result=0};
    for(unsigned k=0;k<labels;k++){
      unsigned i=3+4*k;
      asms[k]=(AirRawAsm){.x64_fragment=AIR_X64_FRAGMENT_ELF_LABEL,.nrelocs=1,.reloc_start=k};
      v[i]=(AirValue){.op=AIR_RAW_ASM,.type=AIR_U64,.imm=AIR_X64_CLOSED_LABEL_MARK,.aux=(int)k};
      v[i+1]=(AirValue){.op=AIR_VGET,.type=AIR_U64};
      v[i+2]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=7};
      v[i+3]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=i+1,.b=i+2};
      b[k+1]=(AirBlock){.start=i,.end=i+4,.exit=AIR_RET,.result=i+3};
    }
    if(shape==BAD_LARGE)v[3+4*(labels-1)].imm=AIR_X64_GRAPH_LABEL_MARK;
    f.asms=asms;f.nasms=labels;f.nb=labels+1;f.nv=3+4*labels;
  }
  /* Use a compact real GVN-positive case with a dominating arithmetic
   * carrier and two certified targets. */
  if(pass==GVN&&shape==CLOSED){
    AirValue positive[]={
      {.op=AIR_ARG,.type=AIR_U64},{.op=AIR_ARG,.type=AIR_U64,.imm=1},
      {.op=AIR_VSET,.type=AIR_U64,.a=0,.imm=0},
      {.op=AIR_VSET,.type=AIR_U64,.a=1,.imm=1},
      {.op=AIR_MUL,.type=AIR_U64,.a=0,.b=1},
      {.op=AIR_VSET,.type=AIR_U64,.a=4,.imm=2},
      {.op=AIR_RAW_ASM,.type=AIR_U64,.imm=AIR_X64_CLOSED_LABEL_MARK},
      {.op=AIR_IMM,.type=AIR_U64,.imm=7},
      {.op=AIR_RAW_ASM,.type=AIR_U64,.imm=AIR_X64_CLOSED_LABEL_MARK,.aux=1},
      {.op=AIR_VGET,.type=AIR_U64,.imm=1},
      {.op=AIR_VGET,.type=AIR_U64,.imm=0},
      {.op=AIR_MUL,.type=AIR_U64,.a=9,.b=10}
    };
    memcpy(v,positive,sizeof positive);f.nv=12;f.nvars=3;
    b[0]=(AirBlock){.end=6,.exit=AIR_JMPI,.result=0};
    b[1]=(AirBlock){.start=6,.end=8,.exit=AIR_RET,.result=7};
    b[2]=(AirBlock){.start=8,.end=12,.exit=AIR_RET,.result=11};
  }
  /* Force AEGraph scratch allocation with a long block-local identity
   * chain. The label anchor must stay at the start after compaction. */
  if(pass==SCHED&&shape==CLOSED){
    f.nvars=0;f.nv=260;
    v[0]=(AirValue){.op=AIR_ARG,.type=AIR_U64};
    b[0]=(AirBlock){.end=1,.exit=AIR_JMPI,.result=0};
    v[1]=(AirValue){.op=AIR_RAW_ASM,.type=AIR_U64,.imm=AIR_X64_CLOSED_LABEL_MARK};
    v[2]=(AirValue){.op=AIR_ARG,.type=AIR_U64,.imm=1};
    v[3]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=0};
    for(unsigned i=4;i<258;i++)v[i]=(AirValue){.op=AIR_SUB,.type=AIR_U64,.a=i==4?2:i-1,.b=3};
    b[1]=(AirBlock){.start=1,.end=258,.exit=AIR_RET,.result=257};
    v[258]=(AirValue){.op=AIR_RAW_ASM,.type=AIR_U64,.imm=AIR_X64_CLOSED_LABEL_MARK,.aux=1};
    v[259]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=7};
    b[2]=(AirBlock){.start=258,.end=260,.exit=AIR_RET,.result=259};
  }
  assert(air_valid(&f));
  AirAllocation a={.last=last,.spill=spill,.cap=NV};
  for(unsigned k=0;k<f.nb;k++)air_liveness_block(&f,&a,&b[k]);
  memcpy(old,v,sizeof old);memcpy(ob,b,sizeof ob);
  begin(fail);unsigned success=0;
  switch(pass){
  case PROOF:{
    unsigned *targets=NULL,nt=0;
    success=air_ssa_indirect_targets(&f,&targets,&nt)&&nt;
    if(success)assert(nt==labels);
    free(targets);break;
  }
  case SSA:success=air_global_ssa(&f,&a).folds;break;
  case SCCP:success=air_sccp_indirect(&f).folds;break;
  case GVN:success=air_gvn_indirect_existing_slots(&f);break;
  case SCHED:{
    AirSchedStats st={0};
    int ok=air_schedule(&f,NULL,AIR_TARGET_X64_SYSV,AIR_SCHED_MODE_EGRAPH,&st);
    success=ok&&st.blocks_scheduled;
    break;
  }
  case LOCAL:{
    AirAllocation own={0};
    success=air_optimize(&f,&own);
    free(own.last);free(own.reg);free(own.spill);
    break;
  }
  }
  unsigned count=end(names[pass]);
  assert(!fail||count>=fail); /* every requested failure actually fired */
  if(pass!=SCHED||success)assert(air_valid(&f));
  if(fail&&fail<=count&&pass<=GVN){
    /* All scratch allocations precede dataflow mutation. */
    assert(!success&&!memcmp(old,v,sizeof v)&&!memcmp(ob,b,sizeof b));
  }
  if(shape==BAD_LARGE||shape==UNKNOWN){
    if(pass<=GVN)assert(!success&&!memcmp(old,v,sizeof v)&&!memcmp(ob,b,sizeof b));
  }
  if(success&&pass==SCHED){
    for(unsigned k=1;k<f.nb;k++)assert(v[b[k].start].op==AIR_RAW_ASM);
  }
  *result=success;return count;
}
static unsigned sweep(Pass p,Shape s,int positive) {
  unsigned result=0,n=exercise(p,s,0,&result);
  if(!n||!!result!=positive)fprintf(stderr,"sweep %s/%s: calls=%u result=%u expected=%d\n",names[p],shapes[s],n,result,positive);
  assert(n&&!!result==positive);
  for(unsigned fail=1;fail<=n;fail++)(void)exercise(p,s,fail,&result);
  /* Repeat normal cleanup to catch accidental retention between invocations. */
  for(unsigned rep=0;rep<16;rep++)(void)exercise(p,s,0,&result);
  assert(!!result==positive);
  printf("%s/%s: %u fault ordinals, cleanup clean\n",names[p],shapes[s],n);
  return n;
}
int main(void) {
  unsigned total=0;
  for(Pass p=PROOF;p<=SCCP;p++){
    total+=sweep(p,DIRECT,1);total+=sweep(p,CLOSED,1);
    total+=sweep(p,LARGE,1);total+=sweep(p,BAD_LARGE,0);
    total+=sweep(p,UNKNOWN,0);
  }
  total+=sweep(GVN,CLOSED,1);
  total+=sweep(SCHED,CLOSED,1);total+=sweep(SCHED,LARGE,1);
  total+=sweep(SCHED,BAD_LARGE,0);
  total+=sweep(LOCAL,CLOSED,1);total+=sweep(LOCAL,LARGE,1);
  printf("all %u indirect-pass allocation ordinals clean\n",total);
  return 0;
}
