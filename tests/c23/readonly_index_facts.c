/* Direct-CIR negative controls: C undefined operations need not be executed
 * to verify that this pass does not fold them. No copied index evaluator. */
#undef NDEBUG
#include <assert.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "../../c23/frontend/cir.h"
#include "../../c23/frontend/cir_name_index.h"
#include "../../c23/frontend/cir_specialize_int.inc"
#include "../../c23/frontend/cir_cfg_edit.inc"
#include "../../c23/frontend/cir_specialize_fold.inc"
enum { CIR_SPEC_SMALL_DATA_BYTES=64 };
#include "../../c23/frontend/cir_specialize_memory.inc"
/* These cases neither allocate frontend objects nor change scoped CFG. */
void *fe_alloc(size_t n) { (void)n; abort(); }
uint32_t cir_scope_lca(const CirFn *f,uint32_t a,uint32_t b) {
  (void)f;(void)a;(void)b;abort();
}
static const CirType u64={.kind=CIR_INT,.flags=CIR_UNSIGNED,.size=8,.align=8,.bits=64},
 u32={.kind=CIR_INT,.flags=CIR_UNSIGNED,.size=4,.align=4,.bits=32},
 s32={.kind=CIR_INT,.size=4,.align=4,.bits=32},u16={.kind=CIR_INT,.flags=CIR_UNSIGNED,.size=2,.align=2,.bits=16},
 ptr={.kind=CIR_PTR,.size=8,.align=8,.bits=64};
static void mod(CirType a,CirType b,CirType result,uint64_t x,uint64_t y,int ok){
 CirInst v[]={{.op=CIR_CONST,.id=1,.type=a,.imm=x},{.op=CIR_CONST,.id=2,.type=b,.imm=y},
  {.op=CIR_MOD,.id=3,.type=result,.a=1,.b=2},{.op=CIR_RETURN,.a=3}};
 CirBlock block={.len=4,.inst=v};CirFn f={.next_id=4,.blocks=&block,.len=1};
 uint8_t c[5]={0};uint64_t w[5]={0};CirInst original[4];memcpy(original,v,sizeof v);
 (void)cir_spec_fold_fn_mode(&f,c,w);assert((int)c[3]==ok);
 if(ok)assert(w[3]==x%y);
 assert(!memcmp(v,original,sizeof v)); /* even a positive proof is analysis-only */
}
static void scalar(uint64_t off,uint64_t delta,CirType load,size_t align,int reloc,int expect){
 unsigned char bytes[160]={0};bytes[156]=0x87;bytes[157]=0x65;bytes[158]=0x43;bytes[159]=0x21;
 CirData d={.name="priv",.internal=true,.readonly=true,.array_object=true,.bytes=bytes,.size=160,.align=align,.nrelocs=reloc};
 CirInst v[]={{.op=CIR_SYMBOL,.id=1,.type=ptr,.sym="priv",.sym_imm=off},{.op=CIR_CONST,.id=2,.type=u64,.imm=delta},
  {.op=CIR_PTRADD,.id=3,.type=ptr,.a=1,.b=2},{.op=CIR_LOAD,.id=4,.type=load,.a=3},{.op=CIR_RETURN,.a=4}};
 CirBlock b={.len=5,.inst=v};CirFn f={.next_id=5,.blocks=&b,.len=1};CirFn *fn=&f;CirModule m={.data=&d,.ndata=1,.fns=&fn,.len=1};
 unsigned n=0;bool touched=false;assert(cir_spec_fold_readonly_data(&m,&touched,&n)==(expect!=0));
 assert(n==(unsigned)expect&&touched==(expect!=0));
 if(expect)assert(v[3].op==CIR_CONST&&v[3].imm==0x21436587);else assert(v[3].op==CIR_LOAD);
}
static void storewidth(void){
 CirInst v[]={{.op=CIR_LOCAL,.id=1,.type=ptr,.imm=4},{.op=CIR_CONST,.id=2,.type=u32,.imm=42},
  {.op=CIR_STORE,.type=u32,.a=1,.b=2},{.op=CIR_CONST,.id=3,.type=u16,.imm=43},
  {.op=CIR_STORE,.type=u16,.a=1,.b=3},{.op=CIR_LOAD,.id=4,.type=u32,.a=1},{.op=CIR_RETURN,.a=4}};
 CirBlock b={.len=7,.inst=v};CirFn f={.next_id=5,.blocks=&b,.len=1};uint8_t c[6]={0};uint64_t vals[6]={0};
 (void)cir_spec_fold_fn_mode(&f,c,vals);assert(!c[4]&&v[5].op==CIR_LOAD);
}
int main(void){
 mod(u64,u64,u64,UINT64_MAX-2,160,1);mod(u64,u64,u64,7,0,0);
 mod(s32,s32,s32,(uint64_t)-7,3,0);mod(u32,u64,u32,7,3,0);mod(u32,u32,u64,7,3,0);
 scalar(156,0,u32,4,0,1);scalar(160,(uint64_t)-4,u32,4,0,1);
 scalar(160,0,u32,4,0,0);scalar(158,0,u32,4,0,0);scalar(0,UINT64_C(1)<<63,u32,4,0,0);
 scalar(156,0,u32,1,0,0);scalar(155,0,u32,4,0,0);scalar(156,0,u32,4,1,0);
 CirType t=u32;t.flags|=CIR_VOLATILE;scalar(156,0,t,4,0,0);t=u32;t.flags|=CIR_ATOMIC;scalar(156,0,t,4,0,0);
 t=(CirType){.kind=CIR_INT,.flags=CIR_UNSIGNED|CIR_BOOL,.bits=1,.size=1,.align=1};scalar(156,0,t,4,0,0);
 storewidth();return 0;
}
