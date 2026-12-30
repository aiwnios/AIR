/* Exercise the production scoped planner in isolation with real CIR records.
 * Only its private scratch allocator is wrapped, so failure ordinals cannot
 * accidentally hit earlier frontend allocations. */
#include "cir.h"
#include "air/ir.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if(!(x)){fprintf(stderr,"%d: %s\n",__LINE__,#x);exit(1);} } while(0)
typedef struct {
  unsigned block,entry_writer;
  CirId scalar_writer;
  uint8_t private_bytes;
  bool exported,virtual_local,fixed_frame,sroa_copy_out;
  CirType type;
} Value;
typedef struct {
  const CirFn *src;
  Value *values;
  struct {uint32_t x64_opt_flags;} f;
  unsigned promoted_locals,inner_promoted,dispatch_promoted,dispatch_scoped,sroa_immutable;
  bool dispatch_homes,block_provenance,indirect_mem2reg,indirect_ssa,inner_mem2reg;
  uint8_t *inline_local;
} Fn;
static bool same_forwarded_type(CirType a,CirType b){
  return a.kind==b.kind&&a.bits==b.bits&&a.size==b.size&&a.flags==b.flags;
}
static unsigned attempts,live,fail;
static size_t requested;
static void *tracked_calloc(size_t n,size_t width){
  ++attempts;
  if(fail==attempts)return NULL;
  void *p=calloc(n,width);if(p){++live;requested+=n*width;}return p;
}
static void tracked_free(void *p){if(p){CHECK(live);--live;}free(p);}
#define calloc tracked_calloc
#define free tracked_free
#include "cir_air_scoped_mem2reg.inc"
#undef calloc
#undef free
static CirType word={.kind=CIR_INT,.bits=32,.size=4,.align=4};
static void reset(unsigned failure){CHECK(!live);attempts=0;requested=0;fail=failure;}
static void entry_case(unsigned n,unsigned highest,unsigned failure,bool split){
  unsigned max=highest?65536:2*n+2;
  Value *values=calloc(max,sizeof *values);
  CirInst *stores=calloc(n+1,sizeof *stores),*loads=calloc(n+1,sizeof *loads);
  CHECK(values&&stores&&loads);
  values[highest?1:n+1].type=word;
  for(unsigned j=0;j<n;++j){
    unsigned id=highest?65535:j+1;
    values[id]=(Value){.block=1,.private_bytes=4,.exported=true};
    stores[j]=(CirInst){.op=CIR_STORE,.a=id,.b=highest?1:n+1,.type=word};
    loads[j]=(CirInst){.op=CIR_LOAD,.id=highest?2:n+2+j,.a=id,.type=word};
  }
  stores[n]=(CirInst){.op=CIR_JUMP,.yes=2};
  loads[n]=(CirInst){.op=CIR_RETURN};
  CirBlock blocks[]={{stores,n+1,n+1},{loads,n+1,n+1}};
  CirFn fn={.blocks=blocks,.len=2,.next_id=max};
  Fn s={.src=&fn,.values=values};
  reset(failure);plan_scoped_mem2reg(&s,false,NULL);
  unsigned want=failure||!split?0:(n>4096?4096:n);
  CHECK(s.promoted_locals==want);CHECK(!live);
  CHECK(attempts==(n?1:0));
  for(unsigned j=0;j<n;++j)CHECK(values[highest?65535:j+1].virtual_local==(j<want));
  if(n<=64&&!highest&&n&&!failure)CHECK(requested<8192);
  free(stores);free(loads);free(values);
}
static void inner_case(unsigned failure){
  Value v[7]={0};v[1]=(Value){.block=1,.private_bytes=4,.exported=true};
  v[2]=(Value){.block=2,.private_bytes=4,.exported=true};v[3].type=word;
  CirInst a[]={{.op=CIR_STORE,.a=1,.b=3,.type=word},{.op=CIR_JUMP,.yes=2}};
  CirInst b[]={{.op=CIR_LOCAL,.id=2},{.op=CIR_STORE,.a=2,.b=3,.type=word},{.op=CIR_JUMP,.yes=3}};
  CirInst c[]={{.op=CIR_LOAD,.a=1,.id=4,.type=word},{.op=CIR_LOAD,.a=2,.id=5,.type=word},{.op=CIR_RETURN}};
  CirBlock blocks[]={{a,2,2},{b,3,3},{c,3,3}};
  CirFn fn={.blocks=blocks,.len=3,.next_id=7};
  Fn s={.src=&fn,.values=v,.inner_mem2reg=true};
  reset(failure);plan_scoped_mem2reg(&s,false,NULL);
  CHECK(s.promoted_locals==(failure==1?0:failure==2?1:2));
  CHECK(s.inner_promoted==(failure?0:1));
  CHECK(v[1].virtual_local==(failure!=1));CHECK(v[2].virtual_local==(!failure));
  CHECK(attempts==(failure==1?1:2));CHECK(!live);
}
static void edge_case(unsigned cases,bool bad_target){
  CirSwitchCase *rows=calloc(cases,sizeof *rows);CHECK(rows);
  for(unsigned i=0;i<cases;i++)rows[i]=(CirSwitchCase){.key=i,.target=2};
  if(bad_target)rows[cases-1].target=3;
  CirSwitch dispatch={.fallback=2,.count=cases,.cases=rows};
  Value v[5]={0};v[1]=(Value){.block=1,.private_bytes=4,.exported=true};v[2].type=word;
  CirInst a[]={{.op=CIR_STORE,.a=1,.b=2,.type=word},{.op=CIR_SWITCH,.dispatch=&dispatch}};
  CirInst b[]={{.op=CIR_LOAD,.a=1,.id=3,.type=word},{.op=CIR_RETURN}};
  CirBlock blocks[]={{a,2,2},{b,2,2}};
  CirFn fn={.blocks=blocks,.len=2,.next_id=5};
  Fn s={.src=&fn,.values=v};
  reset(0);plan_scoped_mem2reg(&s,false,NULL);
  CHECK(s.promoted_locals==(cases<8192&&!bad_target?1:0));
  CHECK(attempts==(cases<8192?1:0));CHECK(!live);
  free(rows);
}
/* Each arm goes to the same initializer. A bypassing default invalidates
 * the proof even if all the case edges are identical. */
static void wide_case(unsigned nb,unsigned cases,bool bypass,bool wide,unsigned failure){
  CirSwitchCase *rows=calloc(cases,sizeof *rows);
  CirBlock *blocks=calloc(nb,sizeof *blocks);
  CirInst *jumps=calloc(nb,sizeof *jumps);
  CHECK(rows&&blocks&&jumps);
  for(unsigned i=0;i<cases;i++)rows[i]=(CirSwitchCase){.key=i,.target=2};
  CirSwitch dispatch={.fallback=bypass?nb:2,.count=cases,.cases=rows};
  Value v[5]={0};v[1]=(Value){.block=1,.private_bytes=4,.exported=true};v[2].type=word;
  CirInst start={.op=CIR_SWITCH,.dispatch=&dispatch};
  CirInst init[]={{.op=CIR_STORE,.a=1,.b=2,.type=word},{.op=CIR_JUMP,.yes=3}};
  CirInst end[]={{.op=CIR_LOAD,.a=1,.id=3,.type=word},{.op=CIR_RETURN}};
  blocks[0]=(CirBlock){&start,1,1};blocks[1]=(CirBlock){init,2,2};
  for(unsigned b=2;b+1<nb;b++){
    jumps[b]=(CirInst){.op=CIR_JUMP,.yes=b+2};
    blocks[b]=(CirBlock){jumps+b,1,1};
  }
  blocks[nb-1]=(CirBlock){end,2,2};
  CirFn fn={.blocks=blocks,.len=nb,.next_id=5};
  Fn s={.src=&fn,.values=v};
  reset(failure);plan_scoped_mem2reg(&s,wide,NULL);
  bool fits=(wide?(nb<=8192&&cases+nb-1<=32768):(nb<=2048&&cases+nb-1<=8192));
  CHECK(attempts==fits&&!live);
  CHECK(v[1].virtual_local==(fits&&!bypass&&!failure));
  free(rows);free(blocks);free(jumps);
}
/* Integrator: exercise the separately certified dispatch cohort, including
 * its allocation-failure rollback and fixed-frame state transition. */
static void verified_case(unsigned failure,bool certified){
  Value v[5]={0};v[1]=(Value){.block=1,.private_bytes=4,.exported=true,.fixed_frame=true};v[2].type=word;
  CirInst a[]={{.op=CIR_STORE,.a=1,.b=2,.type=word},{.op=CIR_JUMP,.yes=2}};
  CirInst b[]={{.op=CIR_LOAD,.id=3,.a=1,.type=word},{.op=CIR_RETURN}};
  CirBlock blocks[]={{a,2,2},{b,2,2}};
  CirFn fn={.blocks=blocks,.len=2,.next_id=5};
  Fn s={.src=&fn,.values=v};
  unsigned char verified[5]={0,(unsigned char)certified,0,0,0};
  reset(failure);plan_scoped_mem2reg(&s,true,verified);
  bool want=certified&&!failure;
  CHECK(s.promoted_locals==want&&s.dispatch_scoped==want);
  CHECK(v[1].virtual_local==want&&v[1].fixed_frame==!want&&v[1].exported==!want);
  CHECK(attempts==certified&&!live);
}
/* Exercise the new immutable SROA version using the same wrapped scratch
 * allocator: no publishing before the must-def proof or on allocation failure. */
static void immutable_case(unsigned failure,bool twice,bool bypass){
  Value v[7]={0};
  v[1]=(Value){.block=1,.private_bytes=4,.exported=true,.sroa_copy_out=true};
  v[2]=(Value){.block=2,.type=word};v[3]=(Value){.block=1,.type=word};
  CirInst a[]={bypass?(CirInst){.op=CIR_BRANCH,.a=3,.yes=2,.no=3}:
                       (CirInst){.op=CIR_JUMP,.yes=2}};
  CirInst b[]={{.op=CIR_CONST,.id=2,.type=word},
               {.op=CIR_STORE,.a=1,.b=2,.type=word},
               {.op=CIR_STORE,.a=1,.b=2,.type=word},
               {.op=CIR_JUMP,.yes=3}};
  if(!twice)b[2]=b[3];
  CirInst c[]={{.op=CIR_LOAD,.id=4,.a=1,.type=word},{.op=CIR_RETURN}};
  CirBlock blocks[]={{a,1,1},{b,twice?4:3,4},{c,2,2}};
  CirFn fn={.blocks=blocks,.len=3,.next_id=7};
  Fn s={.src=&fn,.values=v};
  reset(failure);plan_scoped_mem2reg(&s,false,NULL);
  bool immutable=!failure&&!twice&&!bypass;
  bool mutable=!failure&&twice&&!bypass;
  CHECK(s.sroa_immutable==immutable&&s.promoted_locals==mutable);
  CHECK(v[1].scalar_writer==(immutable?2:0));
  CHECK(v[1].virtual_local==mutable);
  CHECK(v[1].exported==(!immutable&&!mutable));
  CHECK(v[2].exported==immutable);
  CHECK(attempts==1&&!live);
}
/* SysV call-live private storage is legal, while MS ABI's existing
 * call-live admission veto still requires the backward analysis. */
static void live_call_case(bool ms,bool call){
  Value v[5]={0};v[1]=(Value){.block=1,.private_bytes=4,.exported=true};
  v[2].type=word;
  CirInst a[]={{.op=CIR_STORE,.a=1,.b=2,.type=word},{.op=CIR_JUMP,.yes=2}};
  CirInst b[]={{.op=CIR_CALL},{.op=CIR_LOAD,.id=3,.a=1,.type=word},{.op=CIR_RETURN}};
  CirBlock blocks[]={{a,2,2},{b+(call?0:1),call?3:2,3}};
  CirFn fn={.blocks=blocks,.len=2,.next_id=5,.ms_abi=ms};
  Fn s={.src=&fn,.values=v};
  reset(0);plan_scoped_mem2reg(&s,false,NULL);
  bool want=!ms||!call;
  CHECK(s.promoted_locals==want&&v[1].virtual_local==want);
  CHECK(attempts==1&&!live);
}
/* Multiple blocks alone don't make a single-block private home cross-block.
 * Its ordinary block-local handling is unchanged by skipping fixed points. */
static void single_home_case(void){
  Value v[5]={0};v[1]=(Value){.block=1,.private_bytes=4};v[2].type=word;
  CirInst a[]={{.op=CIR_STORE,.a=1,.b=2,.type=word},{.op=CIR_LOAD,.id=3,.a=1,.type=word},{.op=CIR_JUMP,.yes=2}};
  CirInst b[]={{.op=CIR_RETURN}};
  CirBlock blocks[]={{a,3,3},{b,1,1}};
  CirFn fn={.blocks=blocks,.len=2,.next_id=5};
  Fn s={.src=&fn,.values=v};
  reset(0);plan_scoped_mem2reg(&s,false,NULL);
  CHECK(!s.promoted_locals&&!v[1].virtual_local);
  CHECK(attempts==1&&!live);
}
int main(void){
  single_home_case();
  live_call_case(false,false);live_call_case(false,true);
  live_call_case(true,false);live_call_case(true,true);
  immutable_case(0,false,false);immutable_case(1,false,false);
  immutable_case(0,true,false);immutable_case(0,false,true);
  verified_case(0,true);verified_case(1,true);verified_case(0,false);
  const unsigned counts[]={0,1,63,64,65,127,128,129,2047,2048,2049,4095,4096,4097};
  for(unsigned i=0;i<sizeof counts/sizeof *counts;i++)entry_case(counts[i],0,0,true);
  entry_case(1,1,0,true);entry_case(65,0,1,true);
  inner_case(0);inner_case(1);inner_case(2);
  edge_case(8191,false);edge_case(8192,false);edge_case(10,true);
  wide_case(8192,24577,false,true,0); /* exactly 32,768 edges */
  wide_case(8192,24578,false,true,0);
  wide_case(8193,64,false,true,0);
  wide_case(2049,64,false,false,0);
  wide_case(2049,64,true,true,0);
  wide_case(2049,64,false,true,1);
  puts("scoped scratch: exact cohort/word/edge limits and two allocation failures passed");
}
