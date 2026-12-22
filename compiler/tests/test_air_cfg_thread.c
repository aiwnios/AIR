/* Bounded CFG jump threading.
 *
 * Pins the opt-in pass that retargets edges entering transparent forwarder
 * blocks (including switch case maps) and drops emptied trampolines:
 *   1. CFG fixture: case/default trampolines are retargeted and pruned.
 *   2. The rewrite budget caps how many edges change.
 *   3. Executed switch code returns identical values with and without it.
 *   4. The threaded object is shorter.
 */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/block_cfg.h"

static void switch_fixture(AirValue *v, AirBlock *b, AirSwitch *sw,
                           AirSwitchCase *cases, AirFunction *f) {
  /* 0: switch -- 1/2/3: empty trampolines -- 4/5/6: return bodies. */
  v[0] = (AirValue){.op=AIR_ARG, .type=AIR_I64, .imm=0};
  v[1] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=7};
  v[2] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=42};
  v[3] = (AirValue){.op=AIR_IMM, .type=AIR_I64, .imm=99};
  b[0] = (AirBlock){.start=0, .end=1, .exit=AIR_SWITCH, .result=0, .target=0};
  b[1] = (AirBlock){.start=1, .end=1, .exit=AIR_JMP, .target=4};
  b[2] = (AirBlock){.start=1, .end=1, .exit=AIR_JMP, .target=5};
  b[3] = (AirBlock){.start=1, .end=1, .exit=AIR_JMP, .target=6};
  b[4] = (AirBlock){.start=1, .end=2, .exit=AIR_RET, .result=1};
  b[5] = (AirBlock){.start=2, .end=3, .exit=AIR_RET, .result=2};
  b[6] = (AirBlock){.start=3, .end=4, .exit=AIR_RET, .result=3};
  *sw = (AirSwitch){.start=0, .count=2, .default_block=3};
  cases[0] = (AirSwitchCase){.key=1, .span=0, .block=1};
  cases[1] = (AirSwitchCase){.key=2, .span=0, .block=2};
  static uint8_t abi[1] = {0};
  *f = (AirFunction){
    .v=v, .nv=4, .block=b, .nb=7, .switches=sw, .nswitches=1,
    .switch_cases=cases, .nswitch_cases=2, .argc=1, .param_f64=abi,
  };
}

static void thread_switch_fixture(void) {
  AirValue v[4]; AirBlock b[7]; AirSwitch sw; AirSwitchCase cases[2];
  AirFunction f;
  switch_fixture(v,b,&sw,cases,&f);
  assert(air_valid(&f));
  unsigned pruned = 0;
  assert(air_cfg_thread_jumps(&f,64,&pruned) == 3);
  assert(sw.default_block == 6 && cases[0].block == 4 && cases[1].block == 5);
  assert(pruned == 3);
  assert(b[1].exit == AIR_NEXT && b[2].exit == AIR_NEXT && b[3].exit == AIR_NEXT);
  assert(b[4].exit == AIR_RET && b[5].exit == AIR_RET && b[6].exit == AIR_RET);
  assert(air_valid(&f));
}

static void thread_budget(void) {
  AirValue v[4]; AirBlock b[7]; AirSwitch sw; AirSwitchCase cases[2];
  AirFunction f;
  switch_fixture(v,b,&sw,cases,&f);
  unsigned pruned = 0;
  assert(air_cfg_thread_jumps(&f,2,&pruned) == 2);
  /* Default is visited first, then case 1; case 2 stays on its trampoline. */
  assert(sw.default_block == 6 && cases[0].block == 4 && cases[1].block == 2);
  assert(pruned == 2);
  assert(b[3].exit == AIR_NEXT && b[1].exit == AIR_NEXT && b[2].exit == AIR_JMP);

  /* Zero budget is a no-op even on an unthreaded CFG. */
  switch_fixture(v,b,&sw,cases,&f);
  assert(air_cfg_thread_jumps(&f,0,&pruned) == 0);
  assert(sw.default_block == 3 && cases[0].block == 1 && cases[1].block == 2);
}

static void jmp_chain(void) {
  AirValue v[] = {
    {.op=AIR_IMM, .type=AIR_I64, .imm=5},
    {.op=AIR_IMM, .type=AIR_I64, .imm=9},
  };
  AirBlock b[] = {
    {.start=0, .end=1, .exit=AIR_JMP, .target=1},
    {.start=1, .end=1, .exit=AIR_JMP, .target=2},
    {.start=1, .end=2, .exit=AIR_RET, .result=1},
  };
  AirFunction f = {.v=v, .nv=2, .block=b, .nb=3};
  assert(air_valid(&f));
  unsigned pruned = 0;
  assert(air_cfg_thread_jumps(&f,64,&pruned) == 1);
  assert(b[0].target == 2 && b[1].exit == AIR_NEXT && pruned == 1);
  assert(air_valid(&f));
}

#if defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>

static uint64_t run_switch(uint8_t flags, uint64_t selector, unsigned *len_out) {
  AirValue v[4]; AirBlock b[7]; AirSwitch sw; AirSwitchCase cases[2];
  AirFunction f;
  switch_fixture(v,b,&sw,cases,&f);
  uint8_t abi[] = {0};
  f.argc = 1; f.param_f64 = abi; f.x64_opt_flags = flags;
  assert(air_valid(&f));
  AirMachineCode code = {0};
  AirCompileError error = {0};
  assert(air_compile_detailed(AIR_TARGET_X64_SYSV,&f,&code,NULL,&error));
  if (len_out) *len_out = code.size;
  void *page = mmap(NULL,code.size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(page != MAP_FAILED);
  memcpy(page,code.bytes,code.size);
  assert(!mprotect(page,code.size,PROT_READ|PROT_EXEC));
  uint64_t (*fn)(uint64_t) = page;
  uint64_t r = fn(selector);
  assert(!munmap(page,code.size));
  air_machine_code_dispose(&code);
  return r;
}

static void execute_identical(void) {
  unsigned plain_len = 0, thread_len = 0;
  for (uint64_t sel = 0; sel < 4; sel++) {
    uint64_t plain = run_switch(0, sel, &plain_len);
    uint64_t thread = run_switch(AIR_X64_OPT_CFG_THREAD, sel, &thread_len);
    assert(plain == thread);
    assert(plain == (sel == 1 ? 7 : sel == 2 ? 42 : 99));
  }
  assert(thread_len < plain_len);
}
#endif

int main(void) {
  thread_switch_fixture();
  thread_budget();
  jmp_chain();
#if defined(__linux__) && defined(__x86_64__)
  execute_identical();
#endif
  puts("air_cfg_thread: ok");
  return 0;
}
