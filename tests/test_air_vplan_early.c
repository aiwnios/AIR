#undef NDEBUG
#include <assert.h>
#include "air/block_vplan_early.h"
#if defined(__x86_64__) && defined(__linux__)
#include <sys/mman.h>
#endif

/* Inverse-layout body: unsigned iv < (64 / 8) and repeated identical
   bound. False edge is an actual trap, but never taken after header. */
static void check_dominance(void) {
  AirValue v[]={
    {.op=AIR_IMM,.type=AIR_U64,.imm=0},
    {.op=AIR_VSET,.type=AIR_U64,.a=0,.imm=0},
    {.op=AIR_VGET,.type=AIR_U64,.imm=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=8},
    {.op=AIR_UDIV,.type=AIR_U64,.a=3,.b=4},
    {.op=AIR_ICMP,.type=AIR_U64,.a=2,.b=5,.aux=AIR_CC_ULT},
    {.op=AIR_VGET,.type=AIR_U64,.imm=0},
    {.op=AIR_VSET,.type=AIR_U64,.a=7,.imm=1},
    {.op=AIR_VGET,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=8},
    {.op=AIR_ICMP,.type=AIR_U64,.a=9,.b=10,.aux=AIR_CC_ULT},
    {.op=AIR_VGET,.type=AIR_U64,.imm=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=1},
    {.op=AIR_ADD,.type=AIR_U64,.a=12,.b=13},
    {.op=AIR_VSET,.type=AIR_U64,.a=14,.imm=0},
    {.op=AIR_VGET,.type=AIR_U64,.imm=0}
  };
  AirBlock b[]={
    {.start=0,.end=2,.exit=AIR_JMP,.target=1},
    {.start=2,.end=7,.exit=AIR_JNZ,.target=3,.result=6},
    {.start=7,.end=7,.exit=AIR_JMP,.target=6},
    {.start=7,.end=12,.exit=AIR_JNZ,.target=5,.result=11},
    {.start=12,.end=12,.exit=AIR_TRAP},
    {.start=12,.end=16,.exit=AIR_JMP,.target=1},
    {.start=16,.end=17,.exit=AIR_RET,.result=16}
  };
  AirVar slots[2]={{.type=AIR_U64},{.type=AIR_U64}};
  AirFunction f={.v=v,.nv=17,.block=b,.nb=7,.vars=slots,.nvars=2,.loop_vectorize=1};
  assert(air_valid(&f));
  AirBlock large[72];memcpy(large,b,sizeof b);
  for(unsigned k=7;k<72;k++)large[k]=(AirBlock){.start=17,.end=17,.exit=AIR_TRAP};
  f.block=large;f.nb=72;assert(air_valid(&f));
  AirVpEarlyStats declined=air_vp_early_canonicalize(&f);
  assert(!declined.constants&&!declined.branches&&!declined.blocks_removed&&f.nb==72);
  AirVpEarlyStats st=air_vp_early_canonicalize_policy(&f,1);
  assert(st.constants>=1&&st.branches>=1&&st.blocks_removed>=65);
  assert(air_valid(&f));
  for(unsigned k=0;k<f.nb;k++)assert(f.block[k].exit!=AIR_TRAP);
#if defined(__x86_64__) && defined(__linux__)
  for(unsigned aot=0;aot<2;aot++){
    f.is_aot=aot;AirMachineCode mc={0};
    assert(air_compile_copy(AIR_TARGET_X64_SYSV,&f,&mc)&&mc.size);
    void *p=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    assert(p!=MAP_FAILED);memcpy(p,mc.bytes,mc.size);
    assert(!mprotect(p,mc.size,PROT_READ|PROT_EXEC));
    assert(((uint64_t(*)(void))p)()==8);
    assert(!munmap(p,mc.size));air_machine_code_dispose(&mc);
  }
#endif
}

/* Actual division by zero remains an effectful operation; no speculative
   change to unknown VGET or a live trap. */
static void check_negative(void) {
  AirValue v[]={
    {.op=AIR_IMM,.type=AIR_U64,.imm=8},
    {.op=AIR_IMM,.type=AIR_U64,.imm=0},
    {.op=AIR_UDIV,.type=AIR_U64,.a=0,.b=1},
    {.op=AIR_ARG,.type=AIR_U64,.imm=0},
    {.op=AIR_VSET,.type=AIR_U64,.a=3,.imm=0},
    {.op=AIR_VGET,.type=AIR_U64,.imm=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=7}
  };
  AirBlock b[]={{.start=0,.end=5,.exit=AIR_JMP,.target=1},
                {.start=5,.end=6,.exit=AIR_JNZ,.target=3,.result=5},
                {.start=6,.end=7,.exit=AIR_RET,.result=6},
                {.start=7,.end=7,.exit=AIR_TRAP}};
  AirVar slot={.type=AIR_U64};uint8_t abi=0;
  AirFunction f={.v=v,.nv=7,.block=b,.nb=4,.vars=&slot,.nvars=1,
                 .loop_vectorize=1,.argc=1,.param_f64=&abi};
  assert(air_valid(&f));
  AirVpEarlyStats st=air_vp_early_canonicalize(&f);
  assert(!st.branches&&v[2].op==AIR_UDIV&&b[3].exit==AIR_TRAP);
}
/* Folding a constant check can remove a diagnostic call. Its descriptor
   survives, and two live calls can refer to the same argument row. */
static void check_call_compaction(void) {
  AirValue v[]={
    {.op=AIR_IMM,.type=AIR_U64,.imm=1},
    {.op=AIR_IMM,.type=AIR_U64,.imm=99},
    {.op=AIR_CALL,.type=AIR_U64,.aux=0},
    {.op=AIR_IMM,.type=AIR_U64,.imm=42},
    {.op=AIR_CALL,.type=AIR_U64,.aux=1},
    {.op=AIR_CALL,.type=AIR_U64,.aux=2},
    {.op=AIR_IMM,.type=AIR_U64,.imm=7},
    {.op=AIR_CALL,.type=AIR_U64,.aux=3}
  };
  AirBlock b[]={{.start=0,.end=1,.exit=AIR_JNZ,.result=0,.target=2},
                {.start=1,.end=3,.exit=AIR_RET,.result=2},
                {.start=3,.end=6,.exit=AIR_RET,.result=5},
                {.start=6,.end=8,.exit=AIR_RET,.result=7}};
  AirCall calls[]={{.is_short=1,.nargs=1},
                   {.is_short=1,.nargs=1,.arg_start=1},
                   {.is_short=1,.nargs=1,.arg_start=1},
                   {.is_short=1,.nargs=1,.arg_start=2,.has_vargc_val=1,.vargc_val=6}};
  AirCallArg args[]={{.val=1},{.val=3},{.val=6}};
  AirFunction f={.v=v,.nv=8,.block=b,.nb=4,.calls=calls,.ncalls=4,
                 .call_args=args,.ncall_args=3,.loop_vectorize=1};
  assert(air_valid(&f));
  AirVpEarlyStats st=air_vp_early_canonicalize(&f);
  assert(st.branches==1&&st.blocks_removed>=2&&air_valid(&f));
  assert(f.nv==4&&args[1].val==1&&v[args[1].val].imm==42);
  assert(args[2].val<f.nv&&calls[3].vargc_val<f.nv);
}
int main(void){check_dominance();check_negative();check_call_compaction();return 0;}
