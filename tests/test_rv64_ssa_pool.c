#undef NDEBUG
/* Compile with rv64 GCC; run under native RV64 or qemu-riscv64. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <sys/mman.h>
#include "air/risc64_layout.h"

#define ARG(n) {.op=AIR_ARG,.type=AIR_I64,.imm=(n)}
#define ADD(x,y) {.op=AIR_ADD,.type=AIR_I64,.a=(x),.b=(y)}

static void exercise_pool(int pin) {
  AirValue v[] = {ARG(0), ARG(1), ARG(2), ARG(3), ADD(0,1), ADD(2,3), ADD(4,5)};
  AirBlock b = {.start=0,.end=7,.exit=AIR_RET,.result=6};
  uint8_t param_f64[] = {0,0,0,0};
  AirFunction f = {.v=v,.nv=7,.block=&b,.nb=1,.argc=4,.param_f64=param_f64};
  if (pin) {
    f.npins=1;
    f.pin_regs[0]=26;
  }
  AirAllocation a = {0};
  AirOffsets off = {0};
  AirRiscCode code = {.rv=1};
  const char *why = NULL;
  assert(air_valid(&f) && air_optimize(&f,&a));
  assert(risc_generate(&f,&a,&off,&code,&why));
  assert(a.reg[0]==5 && a.reg[1]==6);
  if (AIR_RV64_SSA_REGS==4) {
    assert(a.reg[2]==(pin ? 27 : 26));
    assert(a.reg[3]==(pin ? -1 : 27));
  } else {
    assert(a.reg[2]==-1 && a.reg[3]==-1);
  }
  void *buf=mmap(NULL,code.len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(buf!=MAP_FAILED);
  memcpy(buf,code.bytes,code.len);
  assert(!mprotect(buf,code.len,PROT_READ|PROT_EXEC));
  __builtin___clear_cache(buf,(char *)buf+code.len);
  typedef uint64_t (*Sum)(uint64_t,uint64_t,uint64_t,uint64_t);
  register uint64_t a10 __asm__("s10")=0x5a321002u;
  register uint64_t a11 __asm__("s11")=0x7f419223u;
  __asm__ volatile("" : "+r"(a10), "+r"(a11));
  uint64_t got=((Sum)buf)(13,37,42,99);
  __asm__ volatile("" : "+r"(a10), "+r"(a11));
  assert(got==191 && a10==0x5a321002u && a11==0x7f419223u);
  printf("RV64_SSA_POOL_PASS pool=%d pinned_s10=%d slots=%u bytes=%u\n",
         AIR_RV64_SSA_REGS,pin,a.slots,code.len);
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
  exercise_pool(0);
  exercise_pool(1);
  exercise_imm(0x7ffff7ffULL);
  exercise_imm(0x7ffff800ULL);
  exercise_imm(0xffffffff80000000ULL);
  exercise_imm(0xfffffffffffff7ffULL);
  exercise_imm(0x123456789abcdef0ULL);
  exercise_imm(0x8000000000000000ULL);
  puts("RV64_IMM_PASS");
}
