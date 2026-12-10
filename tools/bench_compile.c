/* Compile pre-generated AIR text, excluding I/O, parsing and output disposal.
 * cc -O2 -Iinclude tools/bench_compile.c BUILD/libair.a -o bench-compile
 * bench-compile REPETITIONS x64-sysv corpus/*.air
 */
#define _POSIX_C_SOURCE 200809L
#include "air/air.h"
#include "air/text.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { char *bytes; size_t len; } Input;

static int load(const char *path, Input *in) {
  FILE *fp = fopen(path, "rb");
  if (!fp) return 0;
  if (fseek(fp, 0, SEEK_END)) { fclose(fp); return 0; }
  long len = ftell(fp);
  if (len <= 0 || (unsigned long)len > AIR_TEXT_MAX_BYTES ||
      fseek(fp, 0, SEEK_SET)) { fclose(fp); return 0; }
  in->len = (size_t)len;
  in->bytes = malloc(in->len);
  int ok = in->bytes && fread(in->bytes, 1, in->len, fp) == in->len;
  fclose(fp);
  return ok;
}

static uint64_t now(void) {
  struct timespec t;
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t)) abort();
  return (uint64_t)t.tv_sec * 1000000000U + (uint64_t)t.tv_nsec;
}

int main(int argc, char **argv) {
  if (argc < 4) return 2;
  char *end;
  long reps = strtol(argv[1], &end, 10);
  if (*end || reps < 1 || reps > 10000) return 2;
  const char *names[] = {"x64-sysv", "x64-win64", "aarch64", "rv64"};
  unsigned target = 0;
  while (target < sizeof(names)/sizeof(*names) && strcmp(names[target], argv[2])) target++;
  if (target == sizeof(names)/sizeof(*names)) return 2;
  size_t count = (size_t)(argc - 3);
  Input *inputs = calloc(count, sizeof(*inputs));
  if (!inputs) return 1;
  for (size_t j = 0; j < count; j++) {
    if (!load(argv[j + 3], &inputs[j])) {
      fprintf(stderr, "cannot load %s\n", argv[j + 3]);
      return 1;
    }
  }
  uint64_t ns = 0, bytes = 0, relocations = 0;
  for (long i = 0; i <= reps; i++) {
    for (size_t j = 0; j < count; j++) {
      AirTextError diagnostic;
      AirTextProgram *p = air_text_parse(inputs[j].bytes, inputs[j].len, &diagnostic);
      if (!p) {
        fprintf(stderr, "%s:%u: %s\n", argv[j + 3], diagnostic.line, diagnostic.message);
        return 1;
      }
      AirMachineCode code = {0};
      AirRelocs relocs = {0};
      AirCompileError error = {0};
      uint64_t start = now();
      int ok = air_compile_detailed((AirTarget)target, air_text_function(p), &code, &relocs, &error);
      uint64_t elapsed = now() - start;
      if (!ok) {
        fprintf(stderr, "%s:%u: %s\n", argv[j + 3], error.line, error.message);
        return 1;
      }
      if (i) { ns += elapsed; bytes += code.size; relocations += relocs.count; }
      air_machine_code_dispose(&code);
      air_relocs_dispose(&relocs);
      air_text_free(p);
    }
  }
  printf("{\"functions\":%zu,\"repeats\":%ld,\"compile_cpu_ms\":%.6f,"
         "\"bytes_per_corpus\":%llu,\"relocations_per_corpus\":%llu}\n",
         count, reps, ns / (1e6 * reps), (unsigned long long)(bytes / reps),
         (unsigned long long)(relocations / reps));
  for (size_t j = 0; j < count; j++) free(inputs[j].bytes);
  free(inputs);
  return 0;
}
