/* AIRBC VM workload with calls, memory and atomics: a loop that does an
 * atomic add on guest memory, reloads the word, calls a helper and folds the
 * result into an accumulator.
 *
 *   bench_air_vm_atomics [words] [iterations]
 *
 * 4096 words x 2000 runs: 15,985,366,595 -> 15,682,153,894 instructions
 * (-1.90%) after caching per-function frame geometry in AirVmFuncEntry.
 */
#include "air/air.h"
#include "air/bc_vm.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
  unsigned words = argc > 1 ? (unsigned)atoi(argv[1]) : 4096;
  unsigned iters = argc > 2 ? (unsigned)atoi(argv[2]) : 20000;
  const uint64_t base = 64u * 1024u;

  /* mix(x) = x*3 + 1 */
  AirValue mix_v[] = {
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
    {.op = AIR_MUL, .type = AIR_U64, .a = 0, .b = 1},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
    {.op = AIR_ADD, .type = AIR_U64, .a = 2, .b = 3},
  };
  AirBlock mix_b[] = {{.start = 0, .end = 5, .exit = AIR_RET, .result = 4}};
  AirFunction mix = {.v = mix_v, .nv = 5, .block = mix_b, .nb = 1, .argc = 1};

  AirValue v[] = {
    /* block 0: slots = {base, i, acc} */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
    {.op = AIR_VSET, .type = AIR_U64, .a = 3, .imm = 1},
    {.op = AIR_VSET, .type = AIR_U64, .a = 3, .imm = 2},
    /* block 1: i < words ? body(3) : exit(2) */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 6, .b = 7, .aux = AIR_CC_ULT},
    /* block 2: exit */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
    /* block 3: body */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
    {.op = AIR_SHL, .type = AIR_U64, .a = 11, .b = 12},
    {.op = AIR_ADD, .type = AIR_U64, .a = 10, .b = 13},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
    {.op = AIR_ATOMIC_RMW, .type = AIR_U64, .a = 14, .b = 15, .aux = 8},
    {.op = AIR_LOAD, .type = AIR_U64, .a = 14, .aux = 8},
    {.op = AIR_CALL, .type = AIR_U64, .aux = 0},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
    {.op = AIR_ADD, .type = AIR_U64, .a = 19, .b = 18},
    {.op = AIR_VSET, .type = AIR_U64, .a = 20, .imm = 2},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
    {.op = AIR_ADD, .type = AIR_U64, .a = 11, .b = 22},
    {.op = AIR_VSET, .type = AIR_U64, .a = 23, .imm = 1},
  };
  AirBlock b[] = {
    {.start = 0, .end = 6, .exit = AIR_NEXT},
    {.start = 6, .end = 9, .exit = AIR_JNZ, .result = 8, .target = 3},
    {.start = 9, .end = 10, .exit = AIR_RET, .result = 9},
    {.start = 10, .end = 25, .exit = AIR_JMP, .target = 1},
  };
  AirCall calls[] = {{.arg_start = 0, .nargs = 1, .is_short = 1, .short_data_idx = 0}};
  AirCallArg ca[] = {{.val = 17}};
  AirVar vars[] = {{.type = AIR_U64}, {.type = AIR_U64}, {.type = AIR_U64}};
  AirFunction fn = {.v = v, .nv = 25, .block = b, .nb = 4, .vars = vars, .nvars = 3,
                    .calls = calls, .ncalls = 1, .call_args = ca, .ncall_args = 1,
                    .argc = 2};

  AirVmConfig cfg = {.mode = AIR_VM_MODE_INTERPRET};
  AirInterpretStatus e = AIR_INTERPRET_OK;
  AirBcVm *vm = air_vm_create(&cfg, &e);
  if (!vm) return 1;
  unsigned mix_idx = 0, idx = 0;
  if (air_vm_add_function(vm, &mix, "mix", NULL, AIR_U64, &mix_idx) != AIR_INTERPRET_OK ||
      air_vm_add_function(vm, &fn, "atloop", NULL, AIR_U64, &idx) != AIR_INTERPRET_OK)
    return 1;
  uint64_t args[] = {base, words}, result = 0;
  double t0 = now();
  for (unsigned k = 0; k < iters; ++k) {
    args[0] = base;
    args[1] = words;
    AirInterpretStatus st = air_vm_exec(vm, idx, args, 2, 0, &result, NULL);
    if (st != AIR_INTERPRET_OK) { fprintf(stderr, "exec failed %d\n", (int)st); return 1; }
  }
  double dt = now() - t0;
  printf("atloop(words=%u) x %u: %.4f s (%.3f us/exec) result=%llu\n", words, iters, dt,
         dt / iters * 1e6, (unsigned long long)result);
  air_vm_free(vm);
  return 0;
}
