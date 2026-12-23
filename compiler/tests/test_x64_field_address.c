/* Same code executed through both x64 ABIs. The member hint is optional:
 * changing it must not change arithmetic, memory width or multiply-used values. */
#undef NDEBUG
#include "air/air.h"
#include <assert.h>
#include <string.h>
#include <sys/mman.h>

static size_t test(AirTarget abi, int hint, int disp, unsigned logscale, int store,
                   int shared) {
  /* Base + (index << logscale) + disp. shared=1 needs the inner ADD twice;
     shared=2 needs the shift after the load. Both must survive. */
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=logscale},
    {.op=AIR_SHL,.type=AIR_U64,.a=1,.b=2},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=3},
    {.op=AIR_IMM,.type=AIR_U64,.imm=(uint64_t)(int64_t)disp},
    {.op=AIR_ADD,.type=AIR_U64,.a=4,.b=5,.aux=hint},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0xd3},
    {.op=store ? AIR_STORE : AIR_NOP,.type=AIR_U64,.a=6,.b=7,.aux=1},
    {.op=AIR_LOAD,.type=AIR_U64,.a=6,.aux=1},
    {.op=AIR_XOR,.type=AIR_U64,.a=9,.b=shared==1 ? 4u : 3u},
  };
  AirBlock block = {.end=11,.exit=AIR_RET,.result=shared ? 10u : 9u};
  AirVar slots[2]={{.type=AIR_U64},{.type=AIR_U64}};
  uint8_t abi_arg[2]={0};
  AirFunction f={.v=v,.nv=11,.vcap=11,.block=&block,.nb=1,.bcap=1,
                 .vars=slots,.nvars=2,.varcap=2,.argc=2,.param_cap=2,.param_f64=abi_arg};
  AirMachineCode code={0};
  assert(air_compile_copy(abi,&f,&code));
  void *mem=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);
  memcpy(mem,code.bytes,code.size);
  assert(mprotect(mem,code.size,PROT_READ|PROT_EXEC)==0);
  uint64_t (*fn)(uintptr_t,int64_t)=mem;
  uint64_t (__attribute__((ms_abi)) *volatile ms)(uintptr_t,int64_t)=mem;
  uint8_t bytes[2048];
  for (int i=0;i<2048;i++) bytes[i]=(uint8_t)(33*i+3);
  uint8_t *base=bytes+1000;
  for (int idx=-37;idx<=37;idx++) {
    ptrdiff_t off=idx*(1<<logscale);
    uint8_t *p=base+off+disp;
    *p=(uint8_t)(91*idx);
    uint64_t expected=store ? 0xd3 : *p;
    if (shared==1) expected^=(uintptr_t)(base+off);
    if (shared==2) expected^=(uint64_t)off;
    uint64_t result=abi==AIR_TARGET_X64_WIN64 ? ms((uintptr_t)base,idx) : fn((uintptr_t)base,idx);
    assert(result==expected && (!store || *p==0xd3));
  }
  size_t size=code.size;
  assert(munmap(mem,code.size)==0);
  air_machine_code_dispose(&code);
  return size;
}

int main(void) {
  static const int disps[]={-301,-128,-1,0,1,127,300};
  for (int abi=AIR_TARGET_X64_SYSV;abi<=AIR_TARGET_X64_WIN64;abi++)
    for (unsigned shift=0;shift<=3;shift++)
      for (unsigned j=0;j<AIR_ARRAY_COUNT(disps);j++)
        for (int store=0;store<2;store++)
          for (int shared=0;shared<3;shared++) {
            size_t original=test(abi,0,disps[j],shift,store,shared);
            size_t hinted=test(abi,AIR_ADD_FIELD_HINT,disps[j],shift,store,shared);
            if (!shared && !store && shift && disps[j]) assert(hinted<=original); /* hinting must never pessimize; unhinted can now fold too */
          }
}
