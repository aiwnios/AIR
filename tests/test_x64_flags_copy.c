/* Branch on the original integer flags without postponing CMP across a
 * variable assignment. Run both ABIs and both branch polarities natively. */
#undef NDEBUG
#include "air/air.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

enum Kind { REG, STACK, INVERT, RESULT_COPY, ALU, CALL_USE, RAW, PIN, OBSERVER,
            DEBUG, VOLATILE_STORE, ZERO_COPY, TWO_COPIES, COALESCED, NCASES };

static unsigned calls;
static uint64_t echo(uint64_t u) { ++calls; return u; }
static uint64_t __attribute__((ms_abi)) w_echo(uint64_t u) { return echo(u); }
static void debug(void *p,size_t pc,unsigned id) { (void)p;(void)pc;(void)id; }
static int pred(AirCc cc,uint64_t a,uint64_t b) {
  switch(cc){
  case AIR_CC_EQ:return a==b; case AIR_CC_NE:return a!=b;
  case AIR_CC_ULT:return a<b; case AIR_CC_ULE:return a<=b;
  case AIR_CC_UGT:return a>b; case AIR_CC_UGE:return a>=b;
  case AIR_CC_SLT:return (int64_t)a<(int64_t)b; case AIR_CC_SLE:return (int64_t)a<=(int64_t)b;
  case AIR_CC_SGT:return (int64_t)a>(int64_t)b; case AIR_CC_SGE:return (int64_t)a>=(int64_t)b;
  default: assert(0); return 0;
  }
}
static void check(AirTarget abi,AirCc cc,enum Kind kind) {
  /* No call addresses in the emitted text: callback arrives as argument 3. */
  AirValue v[]={
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_ARG,.type=AIR_U64,.imm=2},
    {.op=AIR_ARG,.type=AIR_U64,.imm=3},
    {.op=AIR_IMM,.type=AIR_U64},
    {.op=AIR_ICMP,.type=AIR_U64,.a=0,.b=1,.aux=cc},
    {.op=AIR_NOP,.type=AIR_U64},
    {.op=AIR_VSET,.type=AIR_U64,.a=0},
    {.op=AIR_VGET,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=17},
    {.op=AIR_ADD,.type=AIR_U64,.a=8,.b=9},
    {.op=AIR_VGET,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=255},
    {.op=AIR_XOR,.type=AIR_U64,.a=11,.b=12}
  };
  /* A variable shift uses CL and is not result-coalesced into the AirVar.
   * Keep a real register MOV for the REG and INVERT positive cases. */
  if(kind==REG||kind==INVERT){v[4]=(AirValue){.op=AIR_SHR,.type=AIR_U64,.a=0,.b=1};v[7].a=4;}
  if(kind==RESULT_COPY) v[7].a=5;
  if(kind==ALU){v[6]=(AirValue){.op=AIR_SUB,.type=AIR_U64,.a=0,.b=1};v[7].a=6;}
  if(kind==CALL_USE){v[6]=(AirValue){.op=AIR_CALL,.type=AIR_U64,.a=3};v[7].a=6;}
  if(kind==RAW) v[6].op=AIR_RAW_ASM;
  if(kind==OBSERVER) {v[3].op=AIR_PIN_GET;v[3].aux=5;}
  if(kind==VOLATILE_STORE) v[6]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=2,.b=0,.aux=8|AIR_MEM_VOLATILE};
  if(kind==ZERO_COPY) v[7].a=4;
  if(kind==TWO_COPIES) {
    v[6]=(AirValue){.op=AIR_VSET,.type=AIR_U64,.a=5,.imm=1};
    v[8].imm=1;
  }
  AirBlock b[]={{.end=8,.exit=AIR_JNZ,.result=5,.target=2},
      {.start=8,.end=11,.exit=AIR_RET,.result=10},{.start=11,.end=14,.exit=AIR_RET,.result=13}};
  AirVar vars[]={{.type=AIR_U64,.uses=kind==STACK?0:4},{.type=AIR_U64,.uses=4}};
  uint8_t params[4]={0},stc=0xf9;uint32_t counts[]={5,0,5};
  AirX64OptStats stats={0};
  AirRawAsm raw={.bytes=&stc,.len=1};AirCall call={.nargs=1};AirCallArg carg={.val=5};
  AirFunction f={.v=v,.nv=14,.vcap=14,.block=b,.nb=3,.bcap=3,.vars=vars,.nvars=kind==TWO_COPIES?2u:1u,.varcap=2,
      .argc=4,.param_cap=4,.param_f64=params,.pin_regs={12},.npins=kind==PIN,
      .asms=&raw,.nasms=kind==RAW,.asmcap=1,.calls=&call,.ncalls=kind==CALL_USE,.callcap=1,
      .call_args=&carg,.ncall_args=kind==CALL_USE,.call_argcap=1,.x64_debug=kind==DEBUG?debug:NULL,
      .frame_size=(kind==REG||kind==STACK||kind==INVERT)?16:0,
      .block_counts=kind==INVERT?counts:NULL,.x64_opt_stats=&stats};
  AirMachineCode mc={0}; AirRelocs rel={0};
  assert(air_compile_detailed(abi,&f,&mc,&rel,NULL) && !rel.count);
  if(kind==INVERT) assert(stats.pgo_branch_inverted);
  /* The fixture only contains small immediates. Verify exact instruction
   * boundaries for CMP r64,r64; MOV r64,r64 or MOV [rbp+disp],r64; Jcc.
   * An incumbent direct CMP/Jcc does not match this three-instruction shape. */
  /* Keep the original three-instruction cases by requesting a raw frame;
   * the separate frameless case may bind the variable to the input itself. */
  unsigned matched=0,direct=0;
  for(size_t n=0;n+4<mc.size;n++){
    const uint8_t *q=mc.bytes+n;
    direct += (q[0]&0xf8)==0x48 && q[1]==0x39 && (q[2]&0xc0)==0xc0 &&
      q[3]==0x0f && (q[4]&0xf0)==0x80;
  }
  for(size_t n=0;n+8<mc.size;n++) {
    const uint8_t *q=mc.bytes+n;
    if((q[0]&0xf8)!=0x48 || q[1]!=0x39 || (q[2]&0xc0)!=0xc0 ||
       (q[3]&0xf8)!=0x48) continue;
    size_t j=0;
    if(q[4]==0x8b && (q[5]&0xc0)==0xc0) j=6;
    if(q[4]==0x89 && (q[5]&0xc7)==0x45) j=7;
    if(q[4]==0x89 && (q[5]&0xc7)==0x85) j=10;
    matched += j && n+j+1<mc.size && q[j]==0x0f && (q[j+1]&0xf0)==0x80;
  }
  assert(matched==(kind==REG||kind==STACK||kind==INVERT));
  assert(direct==(kind==COALESCED));
  void *p=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);assert(p!=MAP_FAILED);
  memcpy(p,mc.bytes,mc.size);assert(!mprotect(p,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*sys)(uint64_t,uint64_t,void*,uintptr_t)=p;
  uint64_t (__attribute__((ms_abi)) *volatile ms)(uint64_t,uint64_t,void*,uintptr_t)=p;
  static const uint64_t edge[]={0,1,UINT64_MAX,INT64_MAX,UINT64_C(1)<<63,UINT32_MAX};
  uint64_t a=1,bv=UINT64_C(0xca39e21855ab3501); calls=0;
  for(unsigned i=0;i<1060;i++) {
    if(i<36){a=edge[i/6];bv=edge[i%6];}
    else { a=a*UINT64_C(6364136223846793005)+1;bv^=bv<<13;bv^=bv>>7;bv^=bv<<17; }
    uint64_t seen=~a;int c=pred(cc,a,bv);
    uint64_t val=kind==RESULT_COPY||kind==CALL_USE?(uint64_t)c:kind==ALU?a-bv:kind==ZERO_COPY?0:kind==TWO_COPIES&&!c?(uint64_t)c:a;
    if(kind==REG||kind==INVERT) val=a>>(bv&63);
    uint64_t got=abi==AIR_TARGET_X64_WIN64?ms(a,bv,&seen,(uintptr_t)w_echo):sys(a,bv,&seen,(uintptr_t)echo);
    assert(got==(c?(val^255):val+17));assert(seen==(kind==VOLATILE_STORE?a:~a));
  }
  assert(calls==(kind==CALL_USE?1060u:0u));assert(!munmap(p,mc.size));
  air_relocs_dispose(&rel);air_machine_code_dispose(&mc);
}
int main(void) {
  for(int a=AIR_TARGET_X64_SYSV;a<=AIR_TARGET_X64_WIN64;a++)
    for(int cc=AIR_CC_EQ;cc<=AIR_CC_UGE;cc++)
      for(int k=0;k<NCASES;k++) check((AirTarget)a,(AirCc)cc,(enum Kind)k);
}
