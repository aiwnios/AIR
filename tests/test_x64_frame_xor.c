/* Compile through the regular AIR entry point and run SysV and Win64 bodies.
 * Only D32 and Q64 are eligible. No widening at the input page boundary. */
#undef NDEBUG
#include "air/air.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum Case { D32, Q64, HIGH_LIVE, VOLATILE, EXTRA_USE, SIGNED_LOAD,
            ATOMIC, ESCAPE, PIN, ASM, CALL_USE, MUTATE, PHYSICAL_FRAME, NCASES };

static uint64_t echo(uint64_t u) { return u; }
static uint64_t __attribute__((ms_abi)) w_echo(uint64_t u) { return u; }

static void check(AirTarget abi, enum Case kind, unsigned mask) {
  unsigned w = kind==Q64 ? 8 : 4, other = kind==HIGH_LIVE ? 8 : w;
  AirValue v[] = {
    {.op=AIR_ARG,.type=AIR_U64},
    {.op=AIR_ARG,.type=AIR_U64,.imm=1},
    {.op=AIR_ARG,.type=AIR_U64,.imm=2},
    {.op=AIR_LOAD,.type=AIR_U64,.a=1,.aux=(int)other},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-16},
    {.op=AIR_STORE,.type=AIR_U64,.a=4,.b=3,.aux=(int)other},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},
    {.op=AIR_STORE,.type=AIR_U64,.a=6,.b=0,.aux=(int)w},
    {.op=kind==ESCAPE?AIR_STORE:kind==PHYSICAL_FRAME?AIR_PIN_GET:AIR_NOP,
     .type=AIR_U64,.a=2,.b=6,.aux=kind==PHYSICAL_FRAME?5:8},
    {.op=kind==ASM?AIR_RAW_ASM:kind==PHYSICAL_FRAME?AIR_STORE:AIR_NOP,
     .type=AIR_U64,.a=2,.b=8,.aux=kind==PHYSICAL_FRAME?8:0},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-16},
    {.op=AIR_FRAME_ADDR,.type=AIR_U64,.imm=(uint64_t)-8},
    {.op=AIR_LOAD,.type=AIR_U64,.a=10,.aux=(int)other},
    {.op=kind==ATOMIC?AIR_X64_ATOMIC_LOAD:AIR_LOAD,.type=AIR_U64,.a=11,
     .aux=(int)w + (kind==VOLATILE?AIR_MEM_VOLATILE:kind==SIGNED_LOAD?16:0)},
    {.op=AIR_XOR,.type=AIR_U64,.a=13,.b=12},
    {.op=AIR_NOP,.type=AIR_U64},
    {.op=AIR_IMM,.type=AIR_U64,.imm=(abi==AIR_TARGET_X64_WIN64?(uintptr_t)w_echo:(uintptr_t)echo)},
    {.op=kind==CALL_USE?AIR_CALL:AIR_NOP,.type=AIR_U64,.a=16},
    {.op=AIR_ADD,.type=AIR_U64,.a=14,.b=kind==CALL_USE?17:13},
  };
  if(kind==MUTATE) {
    /* The original read observes the old word, before the aliasing write. */
    v[15]=v[14]; v[14]=(AirValue){.op=AIR_STORE,.type=AIR_U64,.a=11,.b=12,.aux=4|AIR_MEM_VOLATILE};
    v[18].a=15; /* Even an unused ADD must reference the XOR, not a void STORE. */
  }
  AirBlock b[] = {{.end=10,.exit=AIR_NEXT},
      {.start=10,.end=19,.exit=AIR_RET,.result=kind==EXTRA_USE||kind==CALL_USE?18u:kind==MUTATE?15u:14u}};
  uint8_t params[3]={0}, nop=0x90; AirRawAsm raw={.bytes=&nop,.len=1};
  AirCall call={.nargs=1}; AirCallArg ca={.val=13};
  AirFunction f={.x64_select=mask,.v=v,.nv=19,.vcap=19,.block=b,.nb=2,.bcap=2,.frame_size=24,
      .argc=3,.param_cap=3,.param_f64=params,.pin_regs={12},.npins=kind==PIN,
      .asms=&raw,.nasms=kind==ASM,.asmcap=1,.calls=&call,.ncalls=kind==CALL_USE,
      .callcap=1,.call_args=&ca,.ncall_args=kind==CALL_USE,.call_argcap=1};
  AirMachineCode mc={0}; AirRelocs rel={0};
  assert(air_compile_detailed(abi,&f,&mc,&rel,NULL));
  assert(!rel.count); air_relocs_dispose(&rel);

  /* A controlled tiny body: every memory XOR has [rbp+disp8]; there are
   * no arbitrary immediates except the callback pointer in CALL_USE.
   * Check XOR encoding for deterministic fixtures; execute the latter. */
  if (kind!=CALL_USE && kind!=MUTATE) {
    unsigned folded=0, wide=0;
    for (size_t j=0;j+2<mc.size;j++) if (mc.bytes[j]==0x33 &&
        (mc.bytes[j+1]&0xc7)==0x45) {
      folded++;
      wide += j && (mc.bytes[j-1]&0xf8)==0x48;
    }
#if defined(AIR_EXPERIMENTAL_X64_FRAME_XOR) && AIR_EXPERIMENTAL_X64_FRAME_XOR
    assert(folded==((mask&AIR_X64_SELECT_FRAME_XOR) && (kind==D32||kind==Q64)) &&
           wide==((mask&AIR_X64_SELECT_FRAME_XOR) && kind==Q64));
#else
    assert(folded==0 && wide==0);
#endif
  }
  long page=sysconf(_SC_PAGESIZE); assert(page>0);
  uint8_t *map=mmap(NULL,2*(size_t)page,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(map!=MAP_FAILED && !mprotect(map+page,page,PROT_NONE));
  uint8_t *p=map+page-other;
  void *c=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(c!=MAP_FAILED); memcpy(c,mc.bytes,mc.size);
  assert(!mprotect(c,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*sys)(uint64_t,void*,uintptr_t*)=c;
  uint64_t (__attribute__((ms_abi)) *volatile ms)(uint64_t,void*,uintptr_t*)=c;
  uint64_t x=UINT64_C(0x8123456789abcdef),y=UINT64_C(0xca39e21855ab3501);
  for(unsigned i=0;i<8192;i++) {
    x=x*UINT64_C(6364136223846793005)+1; y^=y<<13; y^=y>>7; y^=y<<17;
    uint64_t a=w==4?(uint32_t)x:x, d=other==4?(uint32_t)y:y;
    if(kind==SIGNED_LOAD && a>INT32_MAX) a|=UINT64_C(0xffffffff00000000);
    uint64_t expected=(a^d)+(kind==EXTRA_USE||kind==CALL_USE?a:0);
    uintptr_t escape=0; memcpy(p,&y,other);
    uint64_t result=abi==AIR_TARGET_X64_WIN64?ms(x,p,&escape):sys(x,p,&escape);
    assert(result==expected && (escape!=0)==(kind==ESCAPE||kind==PHYSICAL_FRAME));
  }
  assert(!munmap(c,mc.size) && !munmap(map,2*(size_t)page)); air_machine_code_dispose(&mc);
}

int main(void) {
  for(int a=AIR_TARGET_X64_SYSV;a<=AIR_TARGET_X64_WIN64;a++)
    for(int k=0;k<NCASES;k++) {
      check((AirTarget)a,(enum Case)k,0);
      check((AirTarget)a,(enum Case)k,AIR_X64_SELECT_FRAME_XOR);
    }
}
