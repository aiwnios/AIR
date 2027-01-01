/* Exercise effect propagation on actual CIR records, independently of
 * inlining and frontend layout. */
#undef NDEBUG
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include "../../c23/frontend/cir.h"
#include "../../c23/frontend/cir_name_index.h"
#include "air/ir.h"
static unsigned fail_at, allocations;
static int fail_alloc(void) { return ++allocations == fail_at; }
static void *eff_malloc(size_t n) { return fail_alloc() ? NULL : malloc(n); }
static void *eff_calloc(size_t n,size_t z) { return fail_alloc() ? NULL : calloc(n,z); }
static void *eff_realloc(void *p,size_t n) { return fail_alloc() ? NULL : realloc(p,n); }
#define malloc eff_malloc
#define calloc eff_calloc
#define realloc eff_realloc
#include "../../c23/frontend/cir_callee_effects.inc"
#undef malloc
#undef calloc
#undef realloc

enum { NF = 32, NI = 16 };
static CirFn fn[NF];
static CirFn *fns[NF];
static CirBlock block[NF];
static CirInst inst[NF][NI];
static char name[NF][16];
static unsigned n;
static unsigned add(CirKind ret) {
  unsigned i = n++;
  assert(i < NF);
  snprintf(name[i], sizeof name[i], "fn%u", i);
  fn[i] = (CirFn){.name=name[i], .internal=true, .result={.kind=ret},
                  .blocks=&block[i], .len=1, .next_id=4};
  block[i].inst = inst[i];
  fns[i] = &fn[i];
  return i;
}
static void emit(unsigned i, CirInst v) {
  assert(block[i].len < NI);
  inst[i][block[i].len++] = v;
}
static void call(unsigned i, unsigned j) {
  emit(i,(CirInst){.op=CIR_CALL,.sym=name[j],.call_flags=CIR_CALL_PRIVATE_DIRECT});
}
static void store(unsigned i, CirOp origin, uint8_t flags) {
  emit(i,(CirInst){.op=origin,.id=1,.sym="global",.type={.kind=CIR_PTR}});
  emit(i,(CirInst){.op=CIR_STORE,.a=1,.b=2,.type={.kind=CIR_INT,.flags=flags}});
}
static void check_total(void) {
  CirType u={.kind=CIR_INT,.flags=CIR_UNSIGNED,.bits=32,.size=4,.align=4};
  CirType ptr={.kind=CIR_PTR,.bits=64,.size=8,.align=8};
  CirInst body[]={
    {.op=CIR_PARAM,.id=1,.type=u},
    {.op=CIR_LOCAL,.id=2,.type=ptr,.imm=4},
    {.op=CIR_STORE,.a=2,.b=1,.type=u},
    {.op=CIR_LOAD,.id=3,.a=2,.type=u},
    {.op=CIR_CONST,.id=4,.imm=3,.type=u},
    {.op=CIR_MUL,.id=5,.a=3,.b=4,.type=u},
    {.op=CIR_RETURN,.a=5}
  };
  CirBlock b={.inst=body,.len=sizeof body/sizeof body[0]};
  CirFn leaf={.name="leaf",.internal=true,.result=u,.params=&u,.nparams=1,.len=1,.blocks=&b,.next_id=6};
  CirId av=1;
  CirCall call={.args=&av,.arg_types=&u,.nargs=1};
  CirInst inv[]={
    {.op=CIR_PARAM,.id=1,.type=u},
    {.op=CIR_CALL,.id=2,.type=u,.sym="leaf",.call=&call,.call_flags=CIR_CALL_PRIVATE_DIRECT},
    {.op=CIR_RETURN,.a=2}
  };
  CirBlock ib={.inst=inv,.len=3};
  CirFn wrapper={.name="wrapper",.internal=true,.result=u,.params=&u,.nparams=1,.len=1,.blocks=&ib,.next_id=3};
  CirFn *funcs[]={&wrapper,&leaf};
  CirModule m={.fns=funcs,.len=2};
  const unsigned strong=AIR_CALL_EFF_READNONE|AIR_CALL_EFF_TOTAL;
  CirCalleeEffects e;
  cir_callee_effects_build(&m,&e,true);
  assert((cir_callee_effect_flags(&e,"leaf")&strong)==strong);
  assert((cir_callee_effect_flags(&e,"wrapper")&strong)==strong);
  cir_callee_effects_dispose(&e);
  /* A readonly but externally loaded result, an uninitialized local, a
     variable divisor, an opaque call, or a backedge must lose the proof. */
  CirInst save=body[2];body[2]=(CirInst){.op=CIR_CONST,.id=6,.imm=0,.type=u};leaf.next_id=7;
  cir_callee_effects_build(&m,&e,true);assert(!(cir_callee_effect_flags(&e,"wrapper")&strong));cir_callee_effects_dispose(&e);body[2]=save;leaf.next_id=6;
  save=body[5];body[5]=(CirInst){.op=CIR_DIV,.id=5,.a=3,.b=1,.type=u};
  cir_callee_effects_build(&m,&e,true);assert(!(cir_callee_effect_flags(&e,"leaf")&strong));cir_callee_effects_dispose(&e);body[5]=save;
  save=body[6];body[6]=(CirInst){.op=CIR_JUMP,.yes=1};
  cir_callee_effects_build(&m,&e,true);assert(!(cir_callee_effect_flags(&e,"leaf")&strong));cir_callee_effects_dispose(&e);body[6]=save;
  leaf.noipa=true;cir_callee_effects_build(&m,&e,true);assert(!(cir_callee_effect_flags(&e,"wrapper")&strong));cir_callee_effects_dispose(&e);
}
int main(void) {
  check_total();
  const unsigned ro = AIR_CALL_EFF_PURE|AIR_CALL_EFF_READONLY|AIR_CALL_EFF_NO_FRAME_WRITE;
  const unsigned fw = AIR_CALL_EFF_NO_FRAME_WRITE;
  /* Reverse definition order: the previous four round sweep misses this
   * deep chain. More than eight distinct children in the fanout. */
  for (unsigned i=0;i<12;i++) add(CIR_INT);
  for(unsigned i=0;i<11;i++) call(i,i+1);
  store(11,CIR_LOCAL,0);
  unsigned fan=add(CIR_VOID);
  for(unsigned i=0;i<12;i++) call(fan,i);
  call(fan,0); /* duplicate dependency must not block resolution */
  unsigned glob=add(CIR_VOID); store(glob,CIR_SYMBOL,0);
  unsigned trans=add(CIR_INT); call(trans,glob); call(trans,0);
  unsigned arg=add(CIR_INT); store(arg,CIR_PARAM,0);
  unsigned vol=add(CIR_VOID); store(vol,CIR_SYMBOL,CIR_VOLATILE);
  unsigned atom=add(CIR_VOID); store(atom,CIR_LOCAL,CIR_ATOMIC);
  unsigned cyc1=add(CIR_INT),cyc2=add(CIR_INT);
  call(cyc1,cyc2);call(cyc2,cyc1);
  unsigned cycle_user=add(CIR_INT); call(cycle_user,cyc1);
  unsigned self=add(CIR_INT);call(self,self);
  unsigned external=add(CIR_INT);fn[external].internal=false;
  unsigned ext_user=add(CIR_INT);call(ext_user,external);
  unsigned indirect=add(CIR_VOID);
  emit(indirect,(CirInst){.op=CIR_CALL,.a=1});
  unsigned frame=add(CIR_VOID);
  emit(frame,(CirInst){.op=CIR_FRAME_ADDRESS,.id=1});
  unsigned overflow=add(CIR_INT);
  CirId outarg=1;
  CirType outtype={.kind=CIR_INT};
  CirCall ov={.args=&outarg,.arg_types=&outtype,.nargs=1};
  emit(overflow,(CirInst){.op=CIR_PARAM,.id=1,.type={.kind=CIR_PTR}});
  emit(overflow,(CirInst){.op=CIR_OVERFLOW,.call=&ov});
  unsigned intreturn=add(CIR_INT);
  emit(intreturn,(CirInst){.op=CIR_PARAM,.id=1,.type={.kind=CIR_PTR}});
  emit(intreturn,(CirInst){.op=CIR_CAST,.id=2,.a=1,.type={.kind=CIR_INT}});
  unsigned weak=add(CIR_INT);fn[weak].weak=true;
  unsigned weak_user=add(CIR_INT);call(weak_user,weak);

  CirModule m={.fns=fns,.len=n};
  CirCalleeEffects e;
  cir_callee_effects_build(&m,&e,false);
  for(unsigned i=0;i<12;i++) assert(cir_callee_effect_flags(&e,name[i])==ro);
  assert(cir_callee_effect_flags(&e,name[fan])==(ro|AIR_CALL_EFF_NOCAPTURE));
  assert(cir_callee_effect_flags(&e,name[glob])==fw);
  assert(cir_callee_effect_flags(&e,name[trans])==fw);
  assert(cir_callee_effect_flags(&e,name[intreturn])==ro);
  unsigned unknown[]={arg,vol,atom,cyc1,cyc2,cycle_user,self,external,ext_user,
                      indirect,frame,overflow,weak,weak_user};
  for(unsigned i=0;i<sizeof unknown/sizeof unknown[0];i++)
    assert(cir_callee_effect_flags(&e,name[unknown[i]])==0);
  assert(cir_eff_lookup(&e,name[arg])==(int)arg);
  assert(cir_eff_lookup(&e,name[weak])==-1);
  uint32_t expected[NF];
  for(unsigned i=0;i<n;i++) expected[i]=cir_callee_effect_flags(&e,name[i]);
  cir_callee_effects_dispose(&e);
  unsigned count=allocations;
  /* Any failed allocation can lose facts, never gain one. Partial reverse
   * links must not incorrectly publish a caller whose callee is unknown. */
  for(fail_at=1;fail_at<=count;fail_at++) {
    allocations=0;
    cir_callee_effects_build(&m,&e,false);
    for(unsigned i=0;i<n;i++)
      assert(!(cir_callee_effect_flags(&e,name[i])&~expected[i]));
    cir_callee_effects_dispose(&e);
  }
  printf("callee effects: PASS (%u allocation failure points)\n",count);
}
