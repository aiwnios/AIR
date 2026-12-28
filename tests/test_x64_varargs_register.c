/* Exercise the actual SysV AIR lowering, including x64's legacy HolyC %ah. */
#define _GNU_SOURCE
#include <air/air.h>
#undef NDEBUG
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#if !defined(__x86_64__) || !defined(__linux__)
int main(void) { return 77; }
#else

/* This ABI observer reads AX before the C compiler may use it as scratch. */
extern uint64_t count_and_words(uint64_t a, uint64_t b, uint64_t c);
__asm__(".text\n"
        ".type count_and_words,@function\n"
        "count_and_words:\n"
        "movzwl %ax,%eax\n"
        "movq %rsp,%r10\n"
        "andl $15,%r10d\n"
        "cmpq $8,%r10\n"
        "jne 1f\n"
        "addq %rdi,%rax\n"
        "leaq (%rax,%rsi,2),%rax\n"
        "leaq (%rax,%rdx,4),%rax\n"
        "ret\n"
        "1: xor %eax,%eax\n"
        "ret\n"
        ".size count_and_words,.-count_and_words\n");

static uint64_t actual_c_vargs(uint64_t tag, ...) {
  va_list ap;
  va_start(ap, tag);
  uint64_t total = tag;
  for (unsigned i = 0; i < (tag & 15); ++i) total += (i + 1) * va_arg(ap, uint64_t);
  if (tag & 16) total += (uint64_t)(va_arg(ap, double) * 4.0);
  va_end(ap);
  return total;
}

typedef uint64_t (*five_args)(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t);
static uint8_t *map_caller(AirFunction *f, int short_call, uintptr_t target, size_t *n) {
  AirMachineCode mc = {0};
  AirRelocs rel = {0};
  assert(air_compile_relocatable(AIR_TARGET_X64_SYSV, f, &mc, &rel));
  *n = mc.size + (short_call ? 13 : 0);
  uint8_t *base = mmap(NULL, *n, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
  assert(base != MAP_FAILED);
  memcpy(base, mc.bytes, mc.size);
  assert(rel.count == (unsigned)short_call);
  if (short_call) {
    assert(rel.items[0].kind == AIR_RELOC_X64_SHORT_CALL && rel.items[0].id == 0);
    unsigned at = rel.items[0].site;
    assert(at > 0 && at + 4 <= mc.size && base[at - 1] == 0xe8);
    int32_t disp = (int32_t)(mc.size - at - 4);
    memcpy(base + at, &disp, 4);
    /* Near PC-relative test target in this mapping; forwarding is ABI inert. */
    const uint8_t jmp_target[] = {0x49, 0xbb, 0,0,0,0,0,0,0,0, 0x41,0xff,0xe3};
    memcpy(base + mc.size, jmp_target, sizeof jmp_target);
    memcpy(base + mc.size + 2, &target, 8);
  }
  assert(mprotect(base, *n, PROT_READ|PROT_EXEC) == 0);
  air_relocs_dispose(&rel);
  air_machine_code_dispose(&mc);
  return base;
}

static void check_legacy(int short_call, int dynamic) {
  uintptr_t fn = (uintptr_t)count_and_words;
  uint8_t fp[5] = {0};
  AirValue v[] = {{.op=AIR_ARG,.type=AIR_U64,.imm=0},
                  {.op=AIR_ARG,.type=AIR_U64,.imm=1},
                  {.op=AIR_ARG,.type=AIR_U64,.imm=2},
                  {.op=AIR_ARG,.type=AIR_U64,.imm=3},
                  {.op=AIR_ARG,.type=AIR_U64,.imm=4},
                  {.op=AIR_CALL,.type=AIR_U64,.a=4,.aux=0}};
  AirBlock b[] = {{.start=0,.end=6,.exit=AIR_RET,.result=5}};
  /* Cycle a->arg2, b->arg1. The count is *not* passed positionally: it
   * can live in an overwritten destination instead of a private spill. */
  AirCallArg args[] = {{.val=1},{.val=0},{.val=3}};
  AirCall call[] = {{.nargs=3,.is_vararg=1,.has_vargc_val=dynamic,
                     .vargc_val=2,.vargc_imm=251,.is_short=short_call}};
  AirFunction f = {.v=v,.nv=6,.block=b,.nb=1,.argc=5,.param_f64=fp,.calls=call,
                   .ncalls=1,.call_args=args,.ncall_args=3,.is_aot=1};
  size_t size;
  uint8_t *code = map_caller(&f, short_call, fn, &size);
  five_args volatile run = (five_args)code;
  for (unsigned i=0;i<513;i++) {
    uint64_t count=dynamic ? i : 251;
    uint64_t a=381+i,bv=(uint64_t)290-i,c=9+i;
    uint64_t got=run(a,bv,i,c,fn), expected=((count&255)<<8)+bv+2*a+4*c;
    if(got!=expected) fprintf(stderr,"short=%d dynamic=%d i=%u got=%llx expected=%llx\n",short_call,dynamic,i,(unsigned long long)got,(unsigned long long)expected);
    assert(got==expected);
  }
  assert(munmap(code,size)==0);
}

static void check_sysv(int stack_and_fp) {
  unsigned n = stack_and_fp ? 9 : 4, extra = stack_and_fp ? 2 : 1;
  AirValue v[13]={0};
  AirCallArg args[12]={0};
  uint64_t want = n + (stack_and_fp ? 16 : 0);
  v[0] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=(uintptr_t)actual_c_vargs};
  v[1] = (AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=want};
  args[0].val=1;
  for (unsigned i=0;i<n;++i) {
    v[i+2]=(AirValue){.op=AIR_IMM,.type=AIR_U64,.imm=135+i*31};
    args[i+1].val=i+2;
    want+=(i+1)*v[i+2].imm;
  }
  if (stack_and_fp) {
    v[n+2]=(AirValue){.op=AIR_IMM,.type=AIR_F64,.imm=UINT64_C(0x4022800000000000)}; /* 9.25 */
    args[n+1]=(AirCallArg){.val=n+2,.is_f64=1};
    want+=37;
  }
  unsigned at=n+extra+1;
  v[at]=(AirValue){.op=AIR_CALL,.type=AIR_U64,.a=0,.aux=0};
  AirBlock b[]={{.start=0,.end=at+1,.exit=AIR_RET,.result=at}};
  AirCall call[]={{.nargs=n+extra,.is_vararg=1}};
  AirFunction f={.v=v,.nv=at+1,.block=b,.nb=1,.calls=call,.ncalls=1,.call_args=args,.ncall_args=n+extra,.is_aot=1};
  size_t size;
  uint8_t *code=map_caller(&f,0,0,&size);
  uint64_t (*volatile run)(void)=(uint64_t(*)(void))code;
  assert(run()==want);
  assert(munmap(code,size)==0);
}

#include "air/cross_source.h"
#include "air/tier.h"
/* Dynamic argc is consumed at DIFFERENT subpositions on the integer-only
 * parallel path and the general (stack/XMM) path. Construct a real SSA phi
 * for it. Fill all six outgoing integer destinations with unrelated words:
 * the count is not recoverable from any of the positional arguments. */
static void check_cross_count(unsigned mixed,unsigned across){
  AirValue v[64]={0};AirBlock b[4]={0};AirVar var={AIR_U64,12};
  AirCallArg args[8]={0};AirCall c={.nargs=mixed?8:6,.is_vararg=1,.has_vargc_val=1};
  unsigned n=0,st=0;
#define CV(OP,A,B,I) (v[n]=(AirValue){.op=AIR_##OP,.type=AIR_U64,.a=(A),.b=(B),.imm=(I)},n++)
#define CB(K,E,R,T) (b[K]=(AirBlock){.start=st,.end=n,.exit=(E),.result=(R),.target=(T)},st=n)
  unsigned arg=CV(ARG,0,0,0);CV(VSET,arg,0,0);
  unsigned one=CV(IMM,0,0,1),cond=CV(AND,arg,one,0);
  CB(0,AIR_JNZ,cond,2);
  for(unsigned j=1;j<=2;j++){
    unsigned old=CV(VGET,0,0,0),k=CV(IMM,0,0,j==1?7:13),next=CV(ADD,old,k,0);
    CV(VSET,next,0,0);CB(j,AIR_JMP,0,3);
  }
  unsigned count=CV(VGET,0,0,0);c.vargc_val=count;
  for(unsigned j=0;j<(mixed?7u:6u);j++)args[j].val=CV(IMM,0,0,23u+11u*j);
  if(mixed){args[7].is_f64=1;args[7].val=n;v[n++]=(AirValue){.op=AIR_IMM,.type=AIR_F64,.imm=UINT64_C(0x4008000000000000)};}
  unsigned fn=CV(IMM,0,0,(uintptr_t)count_and_words),res=CV(CALL,fn,0,0);
  if(across)res=CV(ADD,res,count,0);
  CB(3,AIR_RET,res,0);
#undef CV
#undef CB
  uint8_t fp=0;AirFunction input={.is_aot=1,.v=v,.nv=n,.block=b,.nb=4,.vars=&var,.nvars=1,
      .argc=1,.param_f64=&fp,.calls=&c,.ncalls=1,.call_args=args,.ncall_args=c.nargs},f={0};
  AirCrossSource source={1,42,AIR_U64,1,64,1};AirCrossRequest req={.source=&source,.count=1,.allocate=1,.trace_name="dynamic_count_contract",.native_scalar_residency=1};
  AirMachineCode mc={0};AirCompileError err={0};
  assert(air_function_clone(&input,&f));
  assert(air_compile_cross(&f,&mc,NULL,&err,&req)&&req.allocated&&req.phis);
  unsigned char *code=mmap(NULL,mc.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);assert(code!=MAP_FAILED);
  memcpy(code,mc.bytes,mc.size);assert(!mprotect(code,mc.size,PROT_READ|PROT_EXEC));
  uint64_t (*volatile call)(uint64_t)=(uint64_t(*)(uint64_t))code;
  for(uint64_t i=0;i<513;i++){
    uint64_t x=i+(i&1?13:7);
    uint64_t got=call(i),want=((x&255)<<8)+mixed+23+2*34+4*45+(across?x:0);
    if(got!=want)fprintf(stderr,"dynamic argc mixed=%u across=%u input=%llu got=%llu expected=%llu\n",mixed,across,(unsigned long long)i,(unsigned long long)got,(unsigned long long)want);
    assert(got==want);
  }
  assert(!munmap(code,mc.size));air_machine_code_dispose(&mc);air_function_free(&f);
}

int main(void) {
  assert(!setenv("AIR_X64_SSA_RESIDENCY","1",1));
  for(unsigned m=0;m<2;m++)for(unsigned a=0;a<2;a++)check_cross_count(m,a);
  for(int s=0;s<2;s++) for(int d=0;d<2;d++) check_legacy(s,d);
  check_sysv(0); check_sysv(1);
  puts("SysV variadics: GPR cycles, dynamic count, short/indirect calls, %ah and real C va_list with XMM/stack passed");
}
#endif
