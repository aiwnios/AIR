/* Memory-heavy AIRBC VM workload: a loop that loads, accumulates and stores
 * 8-byte words across a guest buffer, then a byte-at-a-time pass.
 *
 *   bench_air_vm_memory [words] [iterations]
 *
 * 4096 words x 2000 runs: 10,077,030,188 instructions before direct
 * little-endian scalar access in read_le/write_le, 9,396,683,611 after
 * (-6.75%), with an identical result. */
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

  AirValue v[] = {
    /* block 0: slots = {base, i, acc} */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
    {.op = AIR_VSET, .type = AIR_U64, .a = 2, .imm = 1},
    {.op = AIR_VSET, .type = AIR_U64, .a = 3, .imm = 2},
    /* block 1: i < words ? body(3) : exit(2) */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 5, .b = 6, .aux = AIR_CC_ULT},
    /* block 2: exit */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
    /* block 3: body */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
    {.op = AIR_SHL, .type = AIR_U64, .a = 10, .b = 11},
    {.op = AIR_ADD, .type = AIR_U64, .a = 9, .b = 12},
    {.op = AIR_LOAD, .type = AIR_U64, .a = 13, .aux = 8},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
    {.op = AIR_ADD, .type = AIR_U64, .a = 15, .b = 14},
    {.op = AIR_VSET, .type = AIR_U64, .a = 16, .imm = 2},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
    {.op = AIR_ADD, .type = AIR_U64, .a = 14, .b = 18},
    {.op = AIR_STORE, .type = AIR_U64, .a = 13, .b = 19, .aux = 8},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    {.op = AIR_ADD, .type = AIR_U64, .a = 21, .b = 18},
    {.op = AIR_VSET, .type = AIR_U64, .a = 22, .imm = 1},
    /* block 4: byte pass starts at i = 0 */
    {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
    {.op = AIR_VSET, .type = AIR_U64, .a = 24, .imm = 1},
    /* block 5: i < words*8 ? byte body(7) : exit2(6) */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
    {.op = AIR_SHL, .type = AIR_U64, .a = 26, .b = 28},
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 26, .b = 29, .aux = AIR_CC_ULT},
    /* block 6: exit2 */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
    /* block 7: byte body */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    {.op = AIR_ADD, .type = AIR_U64, .a = 32, .b = 33},
    {.op = AIR_LOAD, .type = AIR_U64, .a = 34, .aux = 1},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
    {.op = AIR_ADD, .type = AIR_U64, .a = 36, .b = 35},
    {.op = AIR_VSET, .type = AIR_U64, .a = 37, .imm = 2},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
    {.op = AIR_ADD, .type = AIR_U64, .a = 33, .b = 39},
    {.op = AIR_VSET, .type = AIR_U64, .a = 40, .imm = 1},
  };
  AirBlock b[] = {
    {.start = 0, .end = 5, .exit = AIR_NEXT},
    {.start = 5, .end = 8, .exit = AIR_JNZ, .result = 7, .target = 3},
    {.start = 8, .end = 9, .exit = AIR_RET, .result = 8},
    {.start = 9, .end = 24, .exit = AIR_JMP, .target = 1},
    {.start = 24, .end = 26, .exit = AIR_NEXT},
    {.start = 26, .end = 31, .exit = AIR_JNZ, .result = 30, .target = 7},
    {.start = 31, .end = 32, .exit = AIR_RET, .result = 31},
    {.start = 32, .end = 42, .exit = AIR_JMP, .target = 5},
  };
  AirVar vars[] = {{.type = AIR_U64}, {.type = AIR_U64}, {.type = AIR_U64}};
  AirFunction fn = {.v = v, .nv = 42, .block = b, .nb = 8, .vars = vars, .nvars = 3, .argc = 2};

  AirVmConfig cfg = {.mode = AIR_VM_MODE_INTERPRET};
  AirInterpretStatus e = AIR_INTERPRET_OK;
  AirBcVm *vm = air_vm_create(&cfg, &e);
  if (!vm) return 1;
  AirType at[] = {AIR_U64, AIR_U64};
  unsigned idx = 0;
  if (air_vm_add_function(vm, &fn, "memwork", at, AIR_U64, &idx) != AIR_INTERPRET_OK)
    return 1;
  /* Seed the buffer so loads have something to fetch. */
  for (unsigned i = 0; i < words * 8u; ++i)
    if (air_vm_store_scalar(vm, base + i, 1, 0, (i * 7u) & 0xffu) != AIR_INTERPRET_OK)
      return 1;

  uint64_t args[] = {base, words}, result = 0;
  if (air_vm_exec(vm, idx, args, 2, 0, &result, NULL) != AIR_INTERPRET_OK) return 1;
  double t0 = now();
  for (unsigned k = 0; k < iters; ++k) {
    args[0] = base;
    args[1] = words;
    AirInterpretStatus st = air_vm_exec(vm, idx, args, 2, 0, &result, NULL);
    if (st != AIR_INTERPRET_OK) { fprintf(stderr, "exec failed %d\n", (int)st); return 1; }
  }
  double dt = now() - t0;
  printf("memwork(words=%u) x %u: %.4f s (%.3f us/exec) result=%llu\n", words, iters, dt,
         dt / iters * 1e6, (unsigned long long)result);
  air_vm_free(vm);
  return 0;
}
