/* Native Win64 outbound variadics, callable on x86-64 ELF via GCC/Clang's
 * ms_abi.  Independent C callee uses the real Microsoft va_list cursor. */
#define _GNU_SOURCE
#include "air/air.h"
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#ifndef __has_builtin
#define __has_builtin(x) 0
#endif
#if !defined(__linux__) || !defined(__x86_64__) || !__has_builtin(__builtin_ms_va_start) || !__has_builtin(__builtin_ms_va_end)
int main(void) { return 77; }
#else
#include <sys/mman.h>
typedef uint64_t U;
#define MSCALL __attribute__((ms_abi,noinline))

static U bits(double d) { U u; memcpy(&u,&d,8); return u; }
static U mix(U h, U x) { return h * UINT64_C(0x9e3779b185ebca87) + x; }
/* tag and mask are encoded in a single integer so slots 1..3 and spill
 * slots 4..5 can all be exercised as integer or double. */
static volatile U observed;
static MSCALL U observe(U mask, ...) {
  __builtin_ms_va_list ap; __builtin_ms_va_start(ap,mask);
  U h=mask;
  for(unsigned j=1; j<=5; j++) {
    U v = (mask & (1u<<j)) ? bits(__builtin_va_arg(ap,double)) : __builtin_va_arg(ap,U);
    h=mix(h,v);
  }
  __builtin_ms_va_end(ap); observed=h; return h;
}
/* Read both views for four floating register arguments, including slot 0
 * which a named C parameter alone wouldn't inspect through the integer bank. */
extern U mirror_observer(void);
__asm__(".text\n"
".type mirror_observer,@function\n"
"mirror_observer:\n"
" movq %xmm0,%rax; cmpq %rcx,%rax; jne 1f\n"
" movq %xmm1,%rax; cmpq %rdx,%rax; jne 1f\n"
" movq %xmm2,%rax; cmpq %r8,%rax;  jne 1f\n"
" movq %xmm3,%rax; cmpq %r9,%rax;  jne 1f\n"
" movl $1,%eax; ret\n1: xorl %eax,%eax; ret\n"
".size mirror_observer,.-mirror_observer\n");

static void run_case(unsigned mask, unsigned all_fp, unsigned constant_target, unsigned input_target, unsigned pinned) {
  /* Make the incoming target overlap in turn with each outgoing GPR. */
  unsigned nargs=all_fp ? 4 : 6;
  uintptr_t fn=all_fp ? (uintptr_t)mirror_observer : (uintptr_t)observe;
  AirValue v[9]={0}; AirCallArg args[6]={0}; uint8_t gp[4]={0};
  U h=mask;
  for(unsigned j=0;j<nargs;++j){
    unsigned is_fp=all_fp || (mask & (1u<<j));
    double d=19.25 + 2.5*j;
    U x=is_fp ? bits(d) : j ? UINT64_C(0x8263dc9127590031)+j : (U)mask;
    v[j]=(AirValue){.op=AIR_IMM,.type=is_fp?AIR_F64:AIR_U64,.imm=x};
    args[j]=(AirCallArg){.val=j,.is_f64=!!is_fp};
    if(j)h=mix(h,x);
  }
  v[nargs]=(AirValue){.op=constant_target ? AIR_IMM : AIR_ARG,.type=AIR_U64,.imm=constant_target ? (U)fn : input_target};
  v[nargs+1]=(AirValue){.op=AIR_CALL,.type=AIR_U64,.a=nargs,.aux=0};
  AirCall c={.nargs=nargs,.is_vararg=1,.vararg_fixed=1};
  AirBlock b={.end=nargs+2,.exit=AIR_RET,.result=nargs+1};
  AirFunction f={.v=v,.nv=nargs+2,.block=&b,.nb=1,.argc=4,.param_f64=gp,
                 .calls=&c,.ncalls=1,.call_args=args,.ncall_args=nargs};
  if(pinned){
    assert(!all_fp);
    f.npins=3; f.pin_regs[0]=0; f.pin_regs[1]=10; f.pin_regs[2]=11;
  }
  AirRelocs rel={0}; AirMachineCode mc={0};
  AirCompileError err={0};
  if(!air_compile_detailed(AIR_TARGET_X64_WIN64,&f,&mc,&rel,&err)){
    fprintf(stderr,"Win64 ABI compile failed: mask %u all %u constant %u target %u: %s\n",
            mask,all_fp,constant_target,input_target,err.message ? err.message : "unknown error");
    assert(0);
  }
  size_t len=mc.size;
  unsigned char *p=mmap(NULL,len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED); memcpy(p,mc.bytes,mc.size);
  assert(rel.count==0);
  assert(!mprotect(p,len,PROT_READ|PROT_EXEC));
  U (__attribute__((ms_abi)) *volatile call)(U,U,U,U)=(void*)p;
  U in[4]={1,2,3,4}; in[input_target]=fn;
  U out=call(in[0],in[1],in[2],in[3]), expected=all_fp ? 1 : h;
  /* The pinned-RAX contract restores its incoming value at return.  Read
   * the callback's observation to test the private indirect-target slot. */
  if(pinned) out=observed;
  if(out!=expected) fprintf(stderr,"mask=%u all_fp=%u constant=%u target=%u\n",mask,all_fp,constant_target,input_target);
  assert(out==expected);
  assert(!munmap(p,len));air_machine_code_dispose(&mc);air_relocs_dispose(&rel);
}

/* Rotated/repeated incoming FP args; exercise non-immediate values and
 * check the full IEEE payload, *not* just a floating comparison. */
static void rotated(unsigned count) {
  uint8_t input_types[]={1,1,1,1};
  AirValue v[7]={0}; AirCallArg args[6]={0};
  for(unsigned j=0;j<4;j++) v[j]=(AirValue){.op=AIR_ARG,.type=AIR_F64,.imm=j};
  v[4]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=62};
  v[5]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=(uintptr_t)observe};
  v[6]=(AirValue){.op=AIR_CALL,.type=AIR_U64,.a=5};
  args[0].val=4;
  for(unsigned j=1;j<=5;j++)
    args[j]=(AirCallArg){.val=(j+count)%4,.is_f64=1};
  AirCall c={.nargs=6,.is_vararg=1,.vararg_fixed=1};
  AirBlock b={.end=7,.exit=AIR_RET,.result=6};
  AirFunction f={.v=v,.nv=7,.block=&b,.nb=1,.argc=4,.param_f64=input_types,
                 .calls=&c,.ncalls=1,.call_args=args,.ncall_args=6,.is_aot=(count%2)};
  AirMachineCode mc={0};assert(air_compile_copy(AIR_TARGET_X64_WIN64,&f,&mc));
  void *p=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);memcpy(p,mc.bytes,mc.size);
  assert(!mprotect(p,mc.size,PROT_READ|PROT_EXEC));
  U (__attribute__((ms_abi)) *volatile call)(double,double,double,double)=p;
  const U u[4]={UINT64_C(0x8000000000000000),UINT64_C(0x7ff8000012345678),
                UINT64_C(0x3ff0000000000001),UINT64_C(0x0fedcba99abcdeff)};
  double d[4];memcpy(d,u,sizeof d);
  U want=62;for(unsigned j=1;j<=5;j++)want=mix(want,u[(j+count)%4]);
  assert(call(d[0],d[1],d[2],d[3])==want);
  assert(!munmap(p,mc.size));air_machine_code_dispose(&mc);
}

int main(void){
  for(unsigned s=0;s<2;s++)for(unsigned k=0;k<4;k++){
    run_case(15,1,s,k,0);
    for(unsigned m=0;m<32;m++)run_case(m*2,0,s,k,0);
  }
  run_case(62,0,0,0,1); run_case(26,0,1,1,1);
  for(unsigned k=0;k<4;k++)rotated(k);
  puts("Win64 FP mirrors: 270 mixed register/stack, target overlap, pinned scratch and FP rotation cases.");
}
#endif
