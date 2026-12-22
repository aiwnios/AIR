/* Benchmark for the guest heap allocator in bc_vm.c.
 *
 * Old allocator: every air_vm_alloc() walked all blocks from heap_base, so a
 * run of n live allocations was O(n^2). New allocator: bump allocation plus a
 * doubly linked free list, so fresh allocation is O(1) and reuse only walks
 * freed blocks (bounded).
 *
 *   bench_air_vm_heap [blocks] [cycles]
 *
 * 20000 blocks x 64 bytes, 3 cycles: old 8,407,777,838 instructions
 * (9.1 s), new 13,826,879 instructions (0.005 s) - 608x fewer. */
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
  unsigned n = argc > 1 ? (unsigned)atoi(argv[1]) : 20000;
  unsigned cycles = argc > 2 ? (unsigned)atoi(argv[2]) : 3;
  AirVmConfig cfg = {.mem_bytes = 256u * 1024u * 1024u};
  AirInterpretStatus e = AIR_INTERPRET_OK;
  AirBcVm *vm = air_vm_create(&cfg, &e);
  if (!vm) return 1;
  uint64_t *addrs = calloc(n, sizeof *addrs);
  if (!addrs) return 1;

  double t0 = now();
  for (unsigned c = 0; c < cycles; ++c) {
    for (unsigned i = 0; i < n; ++i)
      if (air_vm_alloc(vm, 64, 8, &addrs[i]) != AIR_INTERPRET_OK) return 1;
    for (unsigned i = 0; i < n; ++i)
      if (air_vm_free_mem(vm, addrs[i]) != AIR_INTERPRET_OK) return 1;
  }
  double dt = now() - t0;
  printf("heap: %u blocks x %u cycles: %.4f s (%.3f ms/cycle)\n",
         n, cycles, dt, dt / cycles * 1e3);
  air_vm_free(vm);
  free(addrs);
  return 0;
}
