/* Benchmark for AIRBC validation cost on repeated runs.
 *
 * A large, valid function is encoded once and decoded once; then the same
 * decoded program is run many times with a small fuel budget. Compare the
 * public air_bytecode_run (validates on every run) with the internal
 * air_bytecode_run_validated (relies on the decode-time proof):
 *
 *   bench_air_bytecode_run [blocks] [values/block] [iters] [fuel] [fast]
 *
 * On the 5000-value fixture, 2000 runs with fuel=10 drop from 1.73G to
 * 5.4M instructions, and a full fuel=20000 run drops from 1.02G to 157M.
 * This is an executable, not a ctest: it prints one timing line. */
#include "air/air.h"
#include "air/bytecode.h"
#include "../src/bytecode_private.h" /* air_bytecode_run_validated */

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
  unsigned blocks = argc > 1 ? (unsigned)atoi(argv[1]) : 100;
  unsigned per = argc > 2 ? (unsigned)atoi(argv[2]) : 50;
  unsigned iters = argc > 3 ? (unsigned)atoi(argv[3]) : 2000;
  unsigned fuel = argc > 4 ? (unsigned)atoi(argv[4]) : 10;
  int use_fast = argc > 5 ? atoi(argv[5]) : 0;

  unsigned nv = blocks * per;
  AirValue *v = calloc(nv, sizeof *v);
  AirBlock *b = calloc(blocks, sizeof *b);
  if (!v || !b) return 1;
  for (unsigned k = 0; k < blocks; ++k) {
    for (unsigned j = 0; j < per; ++j) {
      unsigned i = k * per + j;
      v[i] = j < 2
           ? (AirValue){.op = AIR_IMM, .type = AIR_U64, .imm = i}
           : (AirValue){.op = AIR_COPY, .type = AIR_U64, .a = i - 1};
    }
    b[k] = (AirBlock){.start = k * per, .end = (k + 1) * per,
                      .exit = k + 1 < blocks ? AIR_NEXT : AIR_RET,
                      .result = k + 1 < blocks ? 0 : nv - 1};
  }
  AirFunction f = {.v = v, .nv = nv, .block = b, .nb = blocks};
  AirBytecodeBuffer buf = {0};
  AirBytecodeError err;
  if (air_bytecode_encode(&f, &buf, &err) != AIR_BYTECODE_OK) {
    fprintf(stderr, "encode failed: %s\n", err.message ? err.message : "?");
    return 1;
  }
  AirBytecodeProgram *p = air_bytecode_decode(buf.bytes, buf.size, &err);
  if (!p) { fprintf(stderr, "decode failed\n"); return 1; }
  uint64_t result = 0;
  double t0 = now();
  for (unsigned i = 0; i < iters; ++i) {
    AirInterpretStatus st = use_fast
        ? air_bytecode_run_validated(p, NULL, 0, fuel, AIR_BYTECODE_INTERPRET_ONLY, &result, NULL)
        : air_bytecode_run(p, NULL, 0, fuel, AIR_BYTECODE_INTERPRET_ONLY, &result, NULL);
    if (st != AIR_INTERPRET_OK && st != AIR_INTERPRET_FUEL_EXHAUSTED) {
      fprintf(stderr, "run failed %d\n", (int)st);
      return 1;
    }
  }
  double dt = now() - t0;
  printf("nv=%u blocks=%u fuel=%u x %u [%s]: %.4f s (%.3f us/run)\n",
         nv, blocks, fuel, iters, use_fast ? "validated" : "public", dt, dt / iters * 1e6);
  air_bytecode_program_free(p);
  air_bytecode_buffer_dispose(&buf);
  free(v);
  free(b);
  return 0;
}
