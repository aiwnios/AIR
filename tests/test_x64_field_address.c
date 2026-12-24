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

/* Keep the index independently live over the memory consumers, so replacing
 * an address with its base does not increase pressure. Test the escape and
 * volatile negatives, a second array sharing the shifted index, and both
 * signed displacement endpoints that fit the fixture. */
static size_t test_multi(AirTarget abi,int enabled,int common,int reject,
                         int shift,int disp,unsigned flags) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_ARG,.type=AIR_U64,.imm=2},
    {.op=AIR_IMM,.type=AIR_U64,.imm=shift},
    {.op=AIR_SHL,.type=AIR_U64,.a=1,.b=3},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=4},
    {.op=AIR_IMM,.type=AIR_U64,.imm=(uint64_t)(int64_t)disp},
    {.op=common?AIR_NOP:AIR_ADD,.type=AIR_U64,.a=5,.b=6,.aux=AIR_ADD_FIELD_HINT},
    {.op=AIR_LOAD,.type=AIR_U64,.a=common?5:7,.aux=1},
    {.op=common?AIR_ADD:AIR_NOP,.type=AIR_U64,.a=2,.b=4},
    {.op=AIR_STORE,.type=AIR_U64,.a=common?9:7,.b=8,.aux=1 | (reject==2?AIR_MEM_VOLATILE:0)},
    {.op=AIR_XOR,.type=AIR_U64,.a=8,.b=reject==1?(common?4:7):1}
  };
  if(!common && reject==3) { /* Make the address require two newly live leaves. */
    v[11].b=8;
  }
  AirBlock block={.end=12,.exit=AIR_RET,.result=11};
  uint8_t abi_arg[3]={0};
  AirX64OptStats stats={0};
  AirFunction f={.v=v,.nv=12,.vcap=12,.block=&block,.nb=1,.bcap=1,
    .argc=3,.param_cap=3,.param_f64=abi_arg,.x64_opt_stats=&stats,
    .x64_opt_flags=flags|(enabled?AIR_X64_OPT_MULTI_ADDRESS:0)};
  AirMachineCode code={0};
  assert(air_compile_copy(abi,&f,&code));
  if(enabled && !reject) {
    assert(stats.multi_address_groups==1 && stats.multi_address_uses==2);
  } else assert(stats.multi_address_groups==0);
  void *mem=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);
  memcpy(mem,code.bytes,code.size);
  assert(mprotect(mem,code.size,PROT_READ|PROT_EXEC)==0);
  uint64_t (*fn)(uintptr_t,int64_t,uintptr_t)=mem;
  uint64_t (__attribute__((ms_abi)) *volatile ms)(uintptr_t,int64_t,uintptr_t)=mem;
  unsigned char a[2048], b[2048];
  for(int j=-37;j<=37;j++) {
    int off=j*(1<<shift);
    unsigned char *p=a+1000+off+(common?0:disp);
    unsigned char *q=common?b+1000+off:p;
    *q=0; *p=(unsigned char)(91*j+123);
    unsigned char val=*p;
    uint64_t expected=val^(reject==1?(common?(uint64_t)(int64_t)off:(uintptr_t)p):
                                         reject==3?val:(uint64_t)(int64_t)j);
    uint64_t actual=abi==AIR_TARGET_X64_WIN64?
           ms((uintptr_t)(a+1000),j,(uintptr_t)(b+1000)):
           fn((uintptr_t)(a+1000),j,(uintptr_t)(b+1000));
    assert(actual==expected && *q==val);
  }
  size_t size=code.size;
  assert(munmap(mem,code.size)==0);
  air_machine_code_dispose(&code);
  return size;
}

static uint64_t escape_expected;
static uint64_t escape_check(uint64_t a) { assert(a==escape_expected); return *(unsigned char *)(uintptr_t)a; }
static uint64_t __attribute__((ms_abi)) escape_check_ms(uint64_t a) {return escape_check(a);}

/* Opaque call arguments and the exit operand are not represented by the
 * scalar memory consumer list. Both must leave the address materialized. */
static void test_escape(AirTarget abi,int call) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_ARG,.type=AIR_U64,.imm=2},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_LOAD,.type=AIR_U64,.a=3,.aux=1},
    {.op=AIR_STORE,.type=AIR_U64,.a=3,.b=4,.aux=1},
    {.op=call?AIR_CALL:AIR_NOP,.type=AIR_U64,.a=2}
  };
  AirCall ac={.nargs=1};
  AirCallArg ca={.val=3};
  AirBlock b={.end=7,.exit=AIR_RET,.result=call?6:3};
  uint8_t abi_arg[3]={0};
  AirX64OptStats stats={0};
  AirFunction f={.v=v,.nv=7,.vcap=7,.block=&b,.nb=1,.bcap=1,
    .argc=3,.param_cap=3,.param_f64=abi_arg,.x64_opt_stats=&stats,
    .calls=&ac,.ncalls=call,.callcap=1,.call_args=&ca,.ncall_args=call,.call_argcap=1,
    .x64_opt_flags=AIR_X64_OPT_MULTI_ADDRESS};
  AirMachineCode mc={0};assert(air_compile_copy(abi,&f,&mc));
  assert(!stats.multi_address_groups);
  void *mem=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,mc.bytes,mc.size);assert(!mprotect(mem,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*sys)(uint64_t,uint64_t,uintptr_t)=mem;
  uint64_t (__attribute__((ms_abi)) *volatile ms)(uint64_t,uint64_t,uintptr_t)=mem;
  unsigned char bytes[16]={0};
  for(unsigned j=0;j<16;j++) {
    bytes[j]=9*j+2;escape_expected=(uintptr_t)(bytes+j);
    uint64_t got=abi==AIR_TARGET_X64_WIN64?ms((uintptr_t)bytes,j,(uintptr_t)escape_check_ms):
                                           sys((uintptr_t)bytes,j,(uintptr_t)escape_check);
    assert(got==(call?bytes[j]:escape_expected));
  }
  assert(!munmap(mem,mc.size));air_machine_code_dispose(&mc);
}

static void test_modulo(AirTarget abi,unsigned shift,uint64_t delta,int sub) {
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=shift},
    {.op=AIR_SHL,.type=AIR_U64,.a=1,.b=2},
    {.op=AIR_ADD,.type=AIR_U64,.a=0,.b=3},
    {.op=AIR_IMM,.type=AIR_U64,.imm=delta},
    {.op=sub?AIR_SUB:AIR_ADD,.type=AIR_U64,.a=4,.b=5},
    {.op=AIR_LOAD,.type=AIR_U64,.a=6,.aux=1},
    {.op=AIR_STORE,.type=AIR_U64,.a=6,.b=7,.aux=1},
    {.op=AIR_XOR,.type=AIR_U64,.a=7,.b=1}
  };
  AirBlock b={.end=10,.exit=AIR_RET,.result=9};
  uint8_t abi_arg[2]={0};
  AirFunction f={.v=v,.nv=10,.vcap=10,.block=&b,.nb=1,.bcap=1,
    .argc=2,.param_cap=2,.param_f64=abi_arg,.x64_opt_flags=AIR_X64_OPT_MULTI_ADDRESS};
  AirMachineCode mc={0};assert(air_compile_copy(abi,&f,&mc));
  void *mem=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(mem!=MAP_FAILED);memcpy(mem,mc.bytes,mc.size);assert(!mprotect(mem,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*sys)(uint64_t,uint64_t)=mem;
  uint64_t (__attribute__((ms_abi)) *volatile ms)(uint64_t,uint64_t)=mem;
  unsigned char data=93;
  uint64_t idx=UINT64_MAX;
  for(unsigned j=0;j<128;j++,idx=idx*UINT64_C(6364136223846793005)+1) {
    /* All arithmetic on integers modulo 64 bits, even when the intermediate
     * arithmetic creates a noncanonical address. The final address is valid. */
    uint64_t base=(uintptr_t)&data-(idx<<shift)-(sub?UINT64_C(0)-delta:delta);
    uint64_t got=abi==AIR_TARGET_X64_WIN64?ms(base,idx):sys(base,idx);
    assert(got==(idx^data));
  }
  assert(!munmap(mem,mc.size));air_machine_code_dispose(&mc);
}
int main(void) {
  static const unsigned shifts[]={0,1,3,4,63};
  static const uint64_t edges[]={0,INT32_MAX,UINT64_C(1)<<31,
    UINT64_MAX-UINT32_C(2147483647),UINT64_C(1)<<63,UINT64_MAX};
  for(int abi=AIR_TARGET_X64_SYSV;abi<=AIR_TARGET_X64_WIN64;abi++) {
    test_escape(abi,0);test_escape(abi,1);
    for(unsigned j=0;j<AIR_ARRAY_COUNT(shifts);j++)
      for(unsigned k=0;k<AIR_ARRAY_COUNT(edges);k++)
        for(int sub=0;sub<2;sub++) test_modulo(abi,shifts[j],edges[k],sub);
  }
  static const unsigned allocators[]={0,AIR_X64_OPT_GLOBAL_REGALLOC,
      AIR_X64_OPT_GRAPH_REGALLOC|AIR_X64_OPT_GRAPH_FAST_AOT,
      AIR_X64_OPT_GLOBAL_REGALLOC|AIR_X64_OPT_REMAT};
  for(unsigned a=0;a<AIR_ARRAY_COUNT(allocators);a++)
  for(int abi=AIR_TARGET_X64_SYSV;abi<=AIR_TARGET_X64_WIN64;abi++)
    for(int common=0;common<2;common++)
      for(int reject=0;reject<4;reject++) {
        if(common && reject==3) continue;
        for(int shift=1;shift<=3;shift++)
          for(int disp=-129;disp<=129;disp+=258) {
            size_t stock=test_multi(abi,0,common,reject,shift,disp,allocators[a]);
            size_t multi=test_multi(abi,1,common,reject,shift,disp,allocators[a]);
            if(!reject && !a) assert(multi<=stock);
          }
      }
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
