#define _GNU_SOURCE
#undef NDEBUG
#include "air/air.h"
#include <assert.h>
#include <string.h>

#if defined(__linux__) && defined(__GNUC__)
#include <sys/mman.h>

/* Both x86-64 ABIs can be executed in one Linux process. */
static void check_native(AirTarget target, const AirMachineCode *code) {
#if defined(__x86_64__) || defined(__aarch64__) || defined(__riscv)
#if defined(__x86_64__)
  if (target != AIR_TARGET_X64_WIN64 && target != AIR_TARGET_X64_SYSV) return;
#elif defined(__aarch64__)
  if (target != AIR_TARGET_AARCH64) return;
#elif defined(__riscv)
  if (target != AIR_TARGET_RV64) return;
#endif
  void *p = mmap(0, code->size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  memcpy(p, code->bytes, code->size);
  __builtin___clear_cache(p, (char *)p + code->size);
  assert(mprotect(p, code->size, PROT_READ | PROT_EXEC) == 0);
  uint64_t (*fn)(uint64_t) = p;
#if defined(__x86_64__)
  uint64_t (__attribute__((ms_abi)) *win_fn)(uint64_t) = p;
  if (target == AIR_TARGET_X64_WIN64) {
    for (uint64_t i = 0; i < 80; i++) assert(win_fn(i) == i * 7 + 5);
  } else
#endif
    for (uint64_t i = 0; i < 80; i++) assert(fn(i) == i * 7 + 5);
  assert(munmap(p, code->size) == 0);
#else
  (void)target;
  (void)code;
#endif
}
#endif

#if defined(__linux__) && defined(__GNUC__) && defined(__x86_64__)
static uint64_t combine_sysv(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
  return 1000*a+100*b+10*c+d;
}
static uint64_t __attribute__((ms_abi))
combine_win(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
  return combine_sysv(a,b,c,d);
}

/* Incoming arguments occupy ABI registers: rotate the first three, and
 * overwrite the indirect target register with a literal fourth argument.
 * With live_after, one of the source values must still survive the call. */
static void check_call_moves(AirTarget target, int live_after) {
  AirValue v[40] = {
    {.op=AIR_ARG}, {.op=AIR_ARG,.imm=1}, {.op=AIR_ARG,.imm=2}, {.op=AIR_ARG,.imm=3},
    {.op=AIR_IMM,.imm=7}, {.op=AIR_CALL,.a=3}, {.op=AIR_ADD,.a=5,.b=0},
  };
  if (live_after == 2) {
    v[39] = v[5];
    v[5] = v[6] = (AirValue){.op=AIR_NOP};
  }
  AirCallArg args[] = {{.val=1},{.val=2},{.val=0},{.val=4}};
  AirCall calls[] = {{.nargs=4}};
  AirBlock b[] = {{.end=live_after == 2 ? 40 : 7,.exit=AIR_RET,.result=live_after == 2 ? 0 : live_after ? 6 : 5}};
  uint8_t abi[4]={0};
  AirFunction f = {.v=v,.nv=b[0].end,.block=b,.nb=1,.argc=4,.param_f64=abi,.calls=calls,.ncalls=1,
                   .call_args=args,.ncall_args=4};
  AirMachineCode code={0};
  assert(air_compile(target,&f,&code));
  void *p=mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);
  memcpy(p,code.bytes,code.size);
  assert(!mprotect(p,code.size,PROT_READ|PROT_EXEC));
  uint64_t (*sysv)(uint64_t,uint64_t,uint64_t,uintptr_t)=p;
  uint64_t (__attribute__((ms_abi)) *win)(uint64_t,uint64_t,uint64_t,uintptr_t)=p;
  for (uint64_t x=1;x<33;x++) {
    uint64_t got=target==AIR_TARGET_X64_WIN64 ?
      win(x,x+1,x+2,(uintptr_t)&combine_win) :
      sysv(x,x+1,x+2,(uintptr_t)&combine_sysv);
    assert(got==(live_after == 2 ? x : combine_sysv(x+1,x+2,x,7)+(live_after ? x : 0)));
  }
  munmap(p,code.size);
  air_machine_code_dispose(&code);
}
#endif

int main(void) {
#if defined(__linux__) && defined(__GNUC__) && defined(__x86_64__)
  for (int target = AIR_TARGET_X64_SYSV; target <= AIR_TARGET_X64_WIN64; target++)
    for (int live = 0; live <= 2; live++) check_call_moves((AirTarget)target, live);
#endif
  for (int target = AIR_TARGET_X64_SYSV; target <= AIR_TARGET_RV64; target++) {
    uint8_t param_f64[] = {0};
    AirValue v[] = {
      {.op=AIR_ARG},
      {.op=AIR_IMM, .imm=7},
      {.op=AIR_MUL, .a=0, .b=1},
      {.op=AIR_IMM, .imm=5},
      {.op=AIR_ADD, .a=2, .b=3},
    };
    AirBlock b[] = {{.end=5, .exit=AIR_RET, .result=4}};
    AirFunction f = {AIR_LITERAL(v,b), .argc=1, .param_f64=param_f64};
    AirMachineCode code = {0};
    assert(air_compile(target,&f,&code) && code.size && f.v == v && f.block == b);
    assert(!air_compile(target,&f,&code));
#if defined(__linux__) && defined(__GNUC__)
    check_native(target,&code);
#endif
    air_machine_code_dispose(&code);
    assert(!code.bytes && !code.size);
    /* A blob relocation must never escape the self-contained API. */
    v[4] = (AirValue){.op=AIR_DATA_ADDR};
    assert(!air_compile(target,&f,&code));
    assert(!code.bytes && !code.size);
  }
  AirValue v[] = {{.op=AIR_IMM,.imm=5},{.op=AIR_IMM,.imm=7},
                  {.op=AIR_ADD,.a=0,.b=1}};
  AirBlock b[] = {{.end=3,.exit=AIR_RET,.result=2}};
  AirFunction f = {AIR_LITERAL(v,b)};
  for (int target = AIR_TARGET_X64_SYSV; target <= AIR_TARGET_RV64; target++) {
    AirMachineCode code = {0};
    assert(air_compile_copy(target,&f,&code) && code.size);
    assert(v[2].op == AIR_ADD && v[2].a == 0 && v[2].b == 1);
    assert(b[0].result == 2 && f.v == v && f.block == b);
    air_machine_code_dispose(&code);
  }
  AirMachineCode code = {0};
  assert(air_compile(AIR_TARGET_X64_SYSV,&f,&code) && v[2].op == AIR_IMM);
  assert(v[2].imm == 12);
  air_machine_code_dispose(&code);

  /* Regression: air_compile_copy must deep-copy switches, switch_cases, and
   * param_f64 instead of borrowing caller pointers or leaking/double-freeing. */
  {
    AirValue sv[] = {
      {.op=AIR_ARG,.type=AIR_I64,.imm=0},
      {.op=AIR_IMM,.type=AIR_I64,.imm=10},
      {.op=AIR_IMM,.type=AIR_I64,.imm=20},
      {.op=AIR_IMM,.type=AIR_I64,.imm=30},
    };
    AirBlock sb[] = {
      {.start=0,.end=1,.exit=AIR_SWITCH,.result=0,.target=0},
      {.start=1,.end=2,.exit=AIR_RET,.result=1},
      {.start=2,.end=3,.exit=AIR_RET,.result=2},
      {.start=3,.end=4,.exit=AIR_RET,.result=3},
    };
    AirSwitch sw[] = {{.start=0,.count=2,.default_block=3}};
    AirSwitchCase sc[] = {{.key=1,.block=1,.span=0},{.key=2,.block=2,.span=0}};
    uint8_t pf[] = {0};
    AirFunction sf = {
      AIR_LITERAL(sv, sb),
      .switches=sw, .nswitches=1, .switchcap=1,
      .switch_cases=sc, .nswitch_cases=2, .switch_casecap=2,
      .param_f64=pf, .argc=1, .param_cap=1,
    };
    for (int target = AIR_TARGET_X64_SYSV; target <= AIR_TARGET_S390X; target++) {
      if (target == AIR_TARGET_WASM64 || target == AIR_TARGET_WASM32 ||
          target == AIR_TARGET_WASM64_AUX)
        continue;
#if !defined(AIR_ENABLE_E2K_BACKEND) || !AIR_ENABLE_E2K_BACKEND
      if (target == AIR_TARGET_E2K) continue;
#endif
      AirMachineCode smc = {0};
      assert(air_compile_copy(target, &sf, &smc) && smc.size > 0);
      assert(sf.switches == sw && sf.switch_cases == sc && sf.param_f64 == pf);
      assert(sw[0].default_block == 3 && sc[0].block == 1 && sc[1].block == 2);
      air_machine_code_dispose(&smc);
    }
  }
  return 0;
}
