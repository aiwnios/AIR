#undef NDEBUG
/* Compile with rv64 GCC; run under native RV64 or qemu-riscv64. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <sys/mman.h>
#include "air/risc64_layout.h"

#define ARG(n) {.op=AIR_ARG,.type=AIR_I64,.imm=(n)}
#define ADD(x,y) {.op=AIR_ADD,.type=AIR_I64,.a=(x),.b=(y)}

static void exercise_pool(unsigned argc, int pin) {
  AirValue v[] = {ARG(0), ARG(1), ARG(2), ARG(3), ADD(0,1), ADD(2,3), ADD(4,5)};
  AirBlock b = {.start=0,.end=7,.exit=AIR_RET,.result=6};
  if (argc == 8) v[3].imm = 6; /* a6 is still an incoming argument at v[2]. */
  uint8_t param_f64[8] = {0};
  AirFunction f = {.v=v,.nv=7,.block=&b,.nb=1,.argc=argc,.param_f64=param_f64};
  if (pin) {
    f.npins=1;
    f.pin_regs[0]=pin;
  }
  AirAllocation a = {0};
  AirOffsets off = {0};
  AirRiscCode code = {.rv=1};
  const char *why = NULL;
  assert(air_valid(&f) && air_optimize(&f,&a));
  assert(risc_generate(&f,&a,&off,&code,&why));
  assert(a.reg[0]==5 && a.reg[1]==6);
  if (AIR_RV64_SSA_REGS==4) {
    if (argc == 4) {
      assert(a.reg[2]==(pin==16 ? 17 : 16));
      assert(a.reg[3]==(pin==16 ? 26 : 17));
    } else {
      assert(a.reg[2]==(pin ? 27 : 26));
      assert(a.reg[3]==(pin ? -1 : 27));
    }
  } else {
    assert(a.reg[2]==-1 && a.reg[3]==-1);
  }
  void *buf=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(buf!=MAP_FAILED);
  memcpy(buf,code.bytes,code.len);
  assert(!mprotect(buf,code.len,PROT_READ|PROT_EXEC));
  __builtin___clear_cache(buf,(char *)buf+code.len);
  typedef uint64_t (*Sum)(uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t);
  register uint64_t a10 __asm__("s10")=0x5a321002u;
  register uint64_t a11 __asm__("s11")=0x7f419223u;
  __asm__ volatile("" : "+r"(a10), "+r"(a11));
  uint64_t got=((Sum)buf)(13,37,42,99,0,0,101,0);
  __asm__ volatile("" : "+r"(a10), "+r"(a11));
  assert(got==(argc == 8 ? 193u : 191u) && a10==0x5a321002u && a11==0x7f419223u);
  printf("RV64_SSA_POOL_PASS pool=%d pin=%d slots=%u bytes=%u\n",
         AIR_RV64_SSA_REGS,pin,a.slots,code.len);
  munmap(buf,code.len);
  free(a.last); free(a.reg); free(a.spill);
  free(off.value); free(off.end); free(off.block); free(off.blob_refs);
  free(code.bytes);
}
/* Destroy caller-saved registers, including the two borrowed argument
 * registers. The ninth input is stack-passed, after a6/a7 have been filled. */
static __attribute__((noinline)) uint64_t hostile(uint64_t a, uint64_t b, uint64_t c,
    uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h, uint64_t i) {
  uint64_t out=a+3*b+5*c+7*d+11*e+13*f+17*g+19*h+23*i;
  __asm__ volatile ("li t0,1; li t1,2; li a6,3; li a7,4" ::: "t0","t1","a6","a7");
  return out;
}

static void exercise_calls(void) {
  AirValue v[] = {ARG(0), ARG(1), ARG(2), ARG(3), ARG(4),
    {.op=AIR_CALL,.type=AIR_I64,.a=4,.aux=0},
    {.op=AIR_CALL,.type=AIR_I64,.a=4,.aux=1},
    {.op=AIR_CALL,.type=AIR_I64,.a=4,.aux=2}, ADD(5,6), ADD(8,7)};
  AirCall calls[] = {{.arg_start=0,.nargs=9}, {.arg_start=9,.nargs=9}, {.arg_start=18,.nargs=9}};
  AirCallArg args[27] = {{0},{1},{2},{3},{0},{1},{3},{0},{2}};
  for (unsigned j=9;j<27;j++) args[j].val = j < 18 ? 5 : 6;
  AirBlock b = {.start=0,.end=10,.exit=AIR_RET,.result=9};
  uint8_t param_f64[5]={0};
  AirFunction f = {.v=v,.nv=10,.block=&b,.nb=1,.argc=5,.param_f64=param_f64,
                   .calls=calls,.ncalls=3,.call_args=args,.ncall_args=27};
  AirAllocation a = {0};
  AirOffsets off = {0};
  AirRiscCode code = {.rv=1};
  const char *why = NULL;
  assert(air_valid(&f) && air_optimize(&f,&a));
  assert(risc_generate(&f,&a,&off,&code,&why));
  if (AIR_RV64_SSA_REGS==4) {
    assert(a.reg[2]==26 && a.reg[3]==27); /* no a6/a7 during argument shuffle */
    assert(a.reg[5]==26 && a.reg[6]==27); /* already-saved bank spans the calls */
    assert(a.slots==1 && a.reg[4]==-1); /* indirect target is live through two calls */
  } else {
    assert(a.reg[5]==-1 && a.reg[6]==-1);
  }
  void *buf=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(buf!=MAP_FAILED);
  memcpy(buf,code.bytes,code.len);
  assert(!mprotect(buf,code.len,PROT_READ|PROT_EXEC));
  __builtin___clear_cache(buf,(char *)buf+code.len);
  typedef uint64_t (*Fn)(uint64_t,uint64_t,uint64_t,uint64_t,uintptr_t);
  for (uint64_t i=0;i<4096;i++) {
    uint64_t x=i*0x9e3779b97f4a7c15ull,y=i*31+1,z=~x,w=x^y;
    uint64_t c0=31*x+16*y+28*z+24*w;
    uint64_t c1=99*c0, c2=99*c1;
    assert(((Fn)buf)(x,y,z,w,(uintptr_t)hostile)==c0+c1+c2);
  }
  printf("RV64_CALLS_PASS pool=%d slots=%u bytes=%u\n",AIR_RV64_SSA_REGS,a.slots,code.len);
  munmap(buf,code.len);
  free(a.last); free(a.reg); free(a.spill);
  free(off.value); free(off.end); free(off.block); free(off.blob_refs);
  free(code.bytes);
}
static void exercise_imm(uint64_t val) {
  AirValue v[] = {{.op=AIR_IMM,.type=AIR_I64,.imm=val}};
  AirBlock b = {.start=0,.end=1,.exit=AIR_RET,.result=0};
  AirFunction f = {.v=v,.nv=1,.block=&b,.nb=1};
  AirAllocation a = {0};
  AirOffsets off = {0};
  AirRiscCode code = {.rv=1};
  const char *why = NULL;
  assert(air_valid(&f) && air_optimize(&f,&a));
  assert(risc_generate(&f,&a,&off,&code,&why));
  void *buf=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(buf!=MAP_FAILED);
  memcpy(buf,code.bytes,code.len);
  assert(!mprotect(buf,code.len,PROT_READ|PROT_EXEC));
  __builtin___clear_cache(buf,(char *)buf+code.len);
  typedef uint64_t (*ImmFn)(void);
  assert(((ImmFn)buf)()==val);
  munmap(buf,code.len);
  free(a.last); free(a.reg); free(a.spill);
  free(off.value); free(off.end); free(off.block); free(off.blob_refs);
  free(code.bytes);
}

int main(void) {
  exercise_pool(4,0);
  exercise_pool(4,16);
  exercise_pool(8,0);
  exercise_pool(8,26);
  exercise_calls();
  exercise_imm(0x7ffff7ffULL);
  exercise_imm(0x7ffff800ULL);
  exercise_imm(0xffffffff80000000ULL);
  exercise_imm(0xfffffffffffff7ffULL);
  exercise_imm(0x123456789abcdef0ULL);
  exercise_imm(0x8000000000000000ULL);
  puts("RV64_IMM_PASS");
}
