/* Native raw producers keep their historical integer result in the absence
 * of the explicit per-function proof. Test admission and exhaustive narrow
 * value uses without relying on an optimizer to retain our negative shapes. */
#undef NDEBUG
#include <assert.h>
#include <string.h>
#include "air/air.h"
#include "air/tier.h"
#include "air/block_ir.h"
#include "air/x64_layout.h"

static void uses(void) {
  AirValue v[66]={{.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_LOAD,.type=AIR_I64,.aux=20,.a=0},
    {.op=AIR_NOP},
    {.op=AIR_STORE,.type=AIR_U64,.aux=4,.a=1,.b=2},
    {.op=AIR_IMM,.type=AIR_U64}};
  AirBlock b={.start=0,.end=6,.exit=AIR_RET,.result=5};
  X64Layout L={0}; AirFunction f={.v=v,.nv=66,.block=&b,.nb=1};
  assert(x64_store_only_loads(&f,&L,&b)==4);
  /* Integrated direct-local lowering leaves dead SEXTs after redirecting
   * the two stores. A single real use of the normalized value vetoes. */
  v[3]=(AirValue){.op=AIR_SEXT,.type=AIR_I64,.aux=4,.a=2};assert(x64_store_only_loads(&f,&L,&b)==4);
  b.result=3;assert(!x64_store_only_loads(&f,&L,&b));b.result=5;
  v[4].b=3;assert(!x64_store_only_loads(&f,&L,&b));v[4].b=2;
  v[5]=(AirValue){.op=AIR_COPY,.type=AIR_I64,.a=3};b.exit=AIR_NEXT;
  assert(!x64_store_only_loads(&f,&L,&b)); /* even a dead consumer must reject */
  v[5]=(AirValue){.op=AIR_IMM,.type=AIR_U64};b.exit=AIR_RET;
  v[3].aux=2;assert(!x64_store_only_loads(&f,&L,&b));
  v[3]=(AirValue){.op=AIR_COPY,.type=AIR_I64,.a=2};assert(!x64_store_only_loads(&f,&L,&b));
  v[3]=(AirValue){.op=AIR_SEXT,.type=AIR_I64,.aux=4,.a=5};assert(!x64_store_only_loads(&f,&L,&b));
  /* Ignored fields/absent operands do not become false references to v0. */
  v[3]=(AirValue){.op=AIR_ADD,.type=AIR_U64,.a=2,.b=1};assert(!x64_store_only_loads(&f,&L,&b));
  v[3]=v[4];assert(!x64_store_only_loads(&f,&L,&b)); /* two stores */
  v[3]=(AirValue){.op=AIR_SELECT,.a=1,.b=1,.c=2};assert(!x64_store_only_loads(&f,&L,&b));
  v[3]=(AirValue){.op=AIR_CALL};assert(!x64_store_only_loads(&f,&L,&b)); /* opaque descriptor */
  v[3]=(AirValue){.op=AIR_RAW_ASM};assert(!x64_store_only_loads(&f,&L,&b));
  v[3]=(AirValue){.op=AIR_PIN_GET};assert(!x64_store_only_loads(&f,&L,&b));
  v[3]=(AirValue){.op=AIR_NOP};v[4].a=2;assert(!x64_store_only_loads(&f,&L,&b)); /* address */
  v[4].a=1; v[4].aux=8;assert(!x64_store_only_loads(&f,&L,&b));
  v[4].aux=4|AIR_MEM_VOLATILE;assert(!x64_store_only_loads(&f,&L,&b));
  v[4].aux=4;v[2].aux=20|AIR_MEM_VOLATILE;assert(!x64_store_only_loads(&f,&L,&b));
  v[2].aux=20;v[2].op=AIR_X64_ATOMIC_LOAD;assert(!x64_store_only_loads(&f,&L,&b));
  v[2].op=AIR_LOAD;v[2].type=AIR_F64;assert(!x64_store_only_loads(&f,&L,&b));
  v[2].type=AIR_I64;b.result=2;assert(!x64_store_only_loads(&f,&L,&b));
  b.result=5;b.end=64;assert(x64_store_only_loads(&f,&L,&b)==4);
  b.end=65;assert(!x64_store_only_loads(&f,&L,&b));
}

static AirMachineCode compile(AirTarget t,int aot,int aggr,int marked,int mask,int nonzero,int proof) {
  AirValue v[]={{.op=AIR_ARG,.type=AIR_U64},{.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_LOAD,.type=AIR_I64,.aux=20,.a=0},
    {.op=AIR_STORE,.type=AIR_U64,.aux=4,.a=1,.b=2},
    {.op=AIR_IMM,.type=AIR_U64,.imm=(uint64_t)nonzero}};
  AirBlock b={.end=5,.exit=AIR_RET,.result=4};uint8_t params[2]={0};
  AirFunction f={.v=v,.nv=5,.vcap=5,.block=&b,.nb=1,.bcap=1,.argc=2,.param_cap=2,
                 .param_f64=params,.is_aot=(uint8_t)aot};
  f.c_void_result=(uint8_t)proof;
  if(aggr)f.x64_opt_flags|=AIR_X64_OPT_AGGRESSIVE_AOT;
  AirFeatures features={0};
  air_features_set(&features,AIR_OPT_FEATURE_VOID_RETURN,(mask&1)!=0);
  air_features_set(&features,AIR_OPT_FEATURE_NARROW_STORE_LOAD,(mask&2)!=0);
  if(marked)air_function_set_features(&f,features);
  else f.features=features; /* unmarked record may contain padding/legacy bytes */
  AirMachineCode mc={0}; AirRelocs rel={0};
  assert(air_compile_detailed(t,&f,&mc,&rel,NULL));assert(!rel.count);air_relocs_dispose(&rel);return mc;
}
static int same(const AirMachineCode*a,const AirMachineCode*b){return a->size==b->size&&!memcmp(a->bytes,b->bytes,a->size);}
int main(void){
  uses();
  for(int target=AIR_TARGET_X64_SYSV;target<=AIR_TARGET_X64_WIN64;target++)
    for(int aot=0;aot<=1;aot++)for(int aggr=0;aggr<=1;aggr++)for(int marked=0;marked<=1;marked++){
      AirMachineCode base=compile(target,aot,aggr,marked,0,0,1);
      for(int mask=1;mask<4;mask++){
        AirMachineCode mc=compile(target,aot,aggr,marked,mask,0,1);
        assert(same(&mc,&base)==!(target==AIR_TARGET_X64_SYSV&&aot&&aggr&&marked));
        air_machine_code_dispose(&mc);
      }
      air_machine_code_dispose(&base);
    }
  /* Neither ordinary return-zero nor a generic mask supplies a C result type. */
  for(int proof=0;proof<=255;proof++)if(proof!=1){
    AirMachineCode a=compile(AIR_TARGET_X64_SYSV,1,1,1,0,0,proof),b=compile(AIR_TARGET_X64_SYSV,1,1,1,1,0,proof);
    assert(same(&a,&b));air_machine_code_dispose(&a);air_machine_code_dispose(&b);
  }
  AirMachineCode n=compile(AIR_TARGET_X64_SYSV,1,1,1,0,42,1),v=compile(AIR_TARGET_X64_SYSV,1,1,1,1,42,1);
  assert(same(&n,&v));air_machine_code_dispose(&n);air_machine_code_dispose(&v);
}
