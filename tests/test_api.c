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

int main(void) {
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
  return 0;
}
