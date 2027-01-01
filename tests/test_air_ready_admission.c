/* Independent oracle for the original C23 ready queue and native raw gates. */
#undef NDEBUG
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include "../c23/frontend/cir_ready_admission.h"

static int old_module(int req,CirTarget target,const CirOptions *o,int layout,
                      int verify,int noasm,int lto,int report,int cross) {
  return req&&target==CIR_TARGET_X86_64&&o&&!layout&&
    !verify&&noasm&&!lto&&!o->verbose_asm&&!o->opt_stats&&!report&&
    !o->debug_input&&!o->pgo_gen_path&&!o->pgo_use_path&&!cross;
}
static int old_fn(bool enabled,int compiled,const AirFunction *f,const CirFn *src,
                  bool placement,bool regleaf,bool hazard,
                  const AirSourceHints *hints,const void *owner) {
  return enabled&&!compiled&&f->is_aot&&!f->nasms&&!src->has_musttail&&
    !src->ms_abi&&!placement&&!f->x64_debug&&!f->x64_opt_stats&&
    !regleaf&&!hazard&&!f->abi_profile&&!f->block_counts&&!f->branch_prob&&
    f->nb<=256u&&f->nvars<=256u&&f->nv<=8192u&&src->next_id<=8192u&&
    f->ncall_args<=8192u&&f->nswitch_cases<=8192u&&
    (!f->source_hints||f->source_hints==hints)&&
    (!f->x64_cfi||f->x64_cfi_context==owner);
}
static int old_native(const AirFunction *f) {
  return f&&f->is_aot&&!f->nasms&&!f->abi_profile&&!f->x64_debug&&
    f->nb&&f->nb<=1024u&&f->nvars<=256u&&f->nv<=8192u;
}
static void cfi(void *ctx,size_t off,int r,int d){(void)ctx;(void)off;(void)r;(void)d;}
static void debug(void *ctx,size_t off,unsigned id){(void)ctx;(void)off;(void)id;}

int main(void) {
  /* All module bits except optional absent-options (separately exercised). */
  for(unsigned bits=0;bits<(1u<<13);bits++){
    CirOptions o={0};unsigned expected=0;
#define M(n,flag) ((bits&(1u<<(n)))?(expected|=(flag),1):0)
    int requested=!M(0,CIR_READY_MODULE_DISABLED);
    CirTarget target=M(1,CIR_READY_MODULE_TARGET)?CIR_TARGET_RV64:CIR_TARGET_X86_64;
    int layout=M(2,CIR_READY_MODULE_LAYOUT),verify=M(3,CIR_READY_MODULE_VERIFY);
    int noasm=!M(4,CIR_READY_MODULE_FILE_ASM),lto=M(5,CIR_READY_MODULE_LTO);
    o.verbose_asm=M(6,CIR_READY_MODULE_VERBOSE);
    o.opt_stats=M(7,CIR_READY_MODULE_STATS);
    int report=M(8,CIR_READY_MODULE_REPORT);
    o.debug_input=M(9,CIR_READY_MODULE_DEBUG)?"d":NULL;
    o.pgo_gen_path=M(10,CIR_READY_MODULE_PGO_GEN)?"g":NULL;
    o.pgo_use_path=M(11,CIR_READY_MODULE_PGO_USE)?"u":NULL;
    int cross=M(12,CIR_READY_MODULE_CROSS_TRACE);
#undef M
    uint32_t mask=cir_ready_module_rejections(requested,target,&o,layout,verify,noasm,lto,report,cross);
    assert(mask==expected && (!mask)==old_module(requested,target,&o,layout,verify,noasm,lto,report,cross));
    mask=cir_ready_module_rejections(requested,target,NULL,layout,verify,noasm,lto,report,cross);
    assert((mask&CIR_READY_MODULE_NO_OPTIONS)!=0 && !old_module(requested,target,NULL,layout,verify,noasm,lto,report,cross));
  }
  AirSourceHints owned={0},foreign={0};AirAbiProfile abi={0};AirX64OptStats stats={0};
  uint32_t counts=0;uint16_t prob=0;int own=0,other=0;
  /* All Boolean veto combinations, including thresholds at exactly limit+1. */
  for(unsigned bits=0;bits<(1u<<22);bits++){
    AirFunction f={0};CirFn src={0};uint32_t expected=0;
#define M(n,flag) ((bits&(1u<<(n)))?(expected|=(flag),1):0)
    f.is_aot=!M(0,AIR_READY_NOT_AOT);f.nasms=M(1,AIR_READY_RAW_ASM);
    f.abi_profile=M(2,AIR_READY_ABI_PROFILE)?&abi:NULL;
    f.x64_debug=M(3,AIR_READY_DEBUG)?debug:NULL;
    f.nb=256u+M(4,AIR_READY_BLOCK_LIMIT);f.nvars=256u+M(5,AIR_READY_SLOT_LIMIT);
    f.nv=8192u+M(6,AIR_READY_VALUE_LIMIT);
    bool enabled=!M(7,CIR_READY_QUEUE_DISABLED);int compiled=M(8,CIR_READY_ALREADY_COMPILED);
    src.has_musttail=M(9,CIR_READY_MUSTTAIL);src.ms_abi=M(10,CIR_READY_MS_ABI);
    bool placement=M(11,CIR_READY_PLACEMENT);f.x64_opt_stats=M(12,CIR_READY_STATS)?&stats:NULL;
    bool regleaf=M(13,CIR_READY_REGLEAF),hazard=M(14,CIR_READY_HAZARD);
    f.block_counts=M(15,CIR_READY_BLOCK_COUNTS)?&counts:NULL;
    f.branch_prob=M(16,CIR_READY_BRANCH_PROB)?&prob:NULL;
    src.next_id=8192u+M(17,CIR_READY_SOURCE_LIMIT);
    f.ncall_args=8192u+M(18,CIR_READY_CALL_ARGS_LIMIT);
    f.nswitch_cases=8192u+M(19,CIR_READY_SWITCH_CASES_LIMIT);
    f.source_hints=M(20,CIR_READY_HINT_OWNER)?&foreign:&owned;
    f.x64_cfi=cfi;f.x64_cfi_context=M(21,CIR_READY_CFI_OWNER)?&other:&own;
#undef M
    uint32_t mask=cir_ready_function_rejections(enabled,compiled,&f,&src,placement,regleaf,hazard,&owned,&own);
    assert(mask==expected && (!mask)==old_fn(enabled,compiled,&f,&src,placement,regleaf,hazard,&owned,&own));
    assert((air_ready_native_rejections(&f)==0)==old_native(&f));
  }
  /* Explicit 0 and unsigned extremes, and inactive optional callback/context combinations. */
  const unsigned bounds[]={0,255,256,257,1023,1024,1025,8191,8192,8193,UINT_MAX};
  for(unsigned i=0;i<sizeof bounds/sizeof *bounds;i++)for(unsigned fld=0;fld<6;fld++){
    CirFn src={0};AirFunction f={.is_aot=1,.nb=1};
    switch(fld){
      case 0:f.nb=bounds[i];break;case 1:f.nvars=bounds[i];break;
      case 2:f.nv=bounds[i];break;case 3:src.next_id=bounds[i];break;
      case 4:f.ncall_args=bounds[i];break;case 5:f.nswitch_cases=bounds[i];break;
    }
    for(unsigned h=0;h<3;h++)for(unsigned c=0;c<2;c++)for(unsigned ctx=0;ctx<3;ctx++){
      f.source_hints=h==0?NULL:h==1?&owned:&foreign;
      f.x64_cfi=c?cfi:NULL;f.x64_cfi_context=ctx==0?NULL:ctx==1?&own:&other;
      uint32_t mask=cir_ready_function_rejections(1,0,&f,&src,0,0,0,&owned,&own);
      assert((!mask)==old_fn(1,0,&f,&src,0,0,0,&owned,&own));
      assert((air_ready_native_rejections(&f)==0)==old_native(&f));
    }
  }
  assert(air_ready_native_rejections(NULL)&AIR_READY_NO_FUNCTION);
  puts("8192 module, 4194304 producer, 1188 threshold/ownership and native parity cases");
}
