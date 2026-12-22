/* Profiling workload for the Profile-4 AIRBC VM (bc_vm.c).
 *
 * Runs a memoized recursive Fibonacci over guest linear memory: every
 * activation calls itself twice, loads/stores the memo table and touches
 * virtual slots, so the dispatch loop sees calls, memory and branches like
 * retained HCRT scalar IR does.
 *
 *   bench_air_vm_workload [n] [iterations]
 *
 * 30 / 200000 on this tree: 21.20G instructions and 6.67G cycles after the
 * dispatch optimization, versus 23.03G instructions and 8.25G cycles before
 * it (-7.9% instructions, -19% cycles). The profiled hotspots were the
 * per-value `fr->next_val` store, repeated block-descriptor reloads and the
 * tiering check on every call; all three are now hoisted or removed. */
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
  unsigned n = argc > 1 ? (unsigned)atoi(argv[1]) : 30;
  unsigned iters = argc > 2 ? (unsigned)atoi(argv[2]) : 200000;
  const uint64_t base = 64u * 1024u;

  AirValue v[] = {
    /* block 0: entry; n < 2 -> base block 1, else work block 2 */
    {.op = AIR_ARG, .type = AIR_U64, .imm = 0},
    {.op = AIR_ARG, .type = AIR_U64, .imm = 1},
    {.op = AIR_VSET, .type = AIR_U64, .a = 0, .imm = 0},
    {.op = AIR_VSET, .type = AIR_U64, .a = 1, .imm = 1},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 2},
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 0, .b = 4, .aux = AIR_CC_UGE},
    /* block 1: base return */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
    /* block 2: memo lookup at base + n*8 */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
    {.op = AIR_SHL, .type = AIR_U64, .a = 8, .b = 9},
    {.op = AIR_ADD, .type = AIR_U64, .a = 7, .b = 10},
    {.op = AIR_LOAD, .type = AIR_U64, .a = 11, .aux = 8},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 0},
    {.op = AIR_ICMP, .type = AIR_BOOL, .a = 12, .b = 13, .aux = AIR_CC_EQ},
    {.op = AIR_VSET, .type = AIR_U64, .a = 12, .imm = 2},
    /* block 3: memo hit return */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 2},
    /* block 4: two recursive calls, memo store */
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 1},
    {.op = AIR_SUB, .type = AIR_U64, .a = 17, .b = 18},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    {.op = AIR_CALL, .type = AIR_U64, .aux = 0},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 2},
    {.op = AIR_SUB, .type = AIR_U64, .a = 22, .b = 23},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    {.op = AIR_CALL, .type = AIR_U64, .aux = 1},
    {.op = AIR_ADD, .type = AIR_U64, .a = 21, .b = 26},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 1},
    {.op = AIR_VGET, .type = AIR_U64, .imm = 0},
    {.op = AIR_IMM, .type = AIR_U64, .imm = 3},
    {.op = AIR_SHL, .type = AIR_U64, .a = 29, .b = 30},
    {.op = AIR_ADD, .type = AIR_U64, .a = 28, .b = 31},
    {.op = AIR_STORE, .type = AIR_U64, .a = 32, .b = 27, .aux = 8},
  };
  AirBlock b[] = {
    {.start = 0, .end = 6, .exit = AIR_JNZ, .result = 5, .target = 2},
    {.start = 6, .end = 7, .exit = AIR_RET, .result = 6},
    {.start = 7, .end = 16, .exit = AIR_JNZ, .result = 14, .target = 4},
    {.start = 16, .end = 17, .exit = AIR_RET, .result = 16},
    {.start = 17, .end = 34, .exit = AIR_RET, .result = 27},
  };
  AirCall calls[] = {
    {.arg_start = 0, .nargs = 2, .is_short = 1, .short_data_idx = 0},
    {.arg_start = 2, .nargs = 2, .is_short = 1, .short_data_idx = 0},
  };
  AirCallArg ca[] = {{.val = 19}, {.val = 20}, {.val = 24}, {.val = 25}};
  AirVar vars[] = {{.type = AIR_U64}, {.type = AIR_U64}, {.type = AIR_U64}};
  AirFunction fibm = {
    .v = v, .nv = 34, .block = b, .nb = 5, .vars = vars, .nvars = 3,
    .calls = calls, .ncalls = 2, .call_args = ca, .ncall_args = 4, .argc = 2,
  };

  AirVmConfig cfg = {.mode = AIR_VM_MODE_INTERPRET};
  AirInterpretStatus e = AIR_INTERPRET_OK;
  AirBcVm *vm = air_vm_create(&cfg, &e);
  if (!vm) { fprintf(stderr, "vm create failed\n"); return 1; }
  AirType at[] = {AIR_U64, AIR_U64};
  unsigned idx = 0;
  if (air_vm_add_function(vm, &fibm, "fibm", at, AIR_U64, &idx) != AIR_INTERPRET_OK)
    return 1;

  double t0 = now();
  uint64_t result = 0;
  for (unsigned k = 0; k < iters; ++k) {
    /* Fresh memo table each run: the workload measures interpretation, not
     * a fully cached table. */
    if (air_vm_memset(vm, base, 0, (n + 1) * 8) != AIR_INTERPRET_OK) return 1;
    uint64_t args[] = {n, base};
    AirInterpretStatus st = air_vm_exec(vm, idx, args, 2, 0, &result, NULL);
    if (st != AIR_INTERPRET_OK) { fprintf(stderr, "exec failed %d (%s)\n", (int)st, air_interpret_status_name(st)); return 1; }
  }
  double dt = now() - t0;
  printf("fibm(%u) x %u: %.4f s (%.3f us/exec) result=%llu calls/exec=%llu\n", n, iters, dt,
         dt / iters * 1e6, (unsigned long long)result,
         (unsigned long long)vm->last_interp_calls);
  air_vm_free(vm);
  return 0;
}
