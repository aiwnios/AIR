/* Bounded robustness fuzzer for AIR's untrusted input decoders.
 *
 * One entry point feeds the same mutated bytes to:
 *   0. air_text_parse            (AIR 3 / 3.1 text)
 *   1. air_bytecode_decode       (AIRBC 1.0 scalar, 1.1 private memory)
 *   2. air_bytecode_bundle_decode(AIRBC 1.2 bundle envelope)
 *   3. air_vm_load_bundle        (AIRBC profile 4 VM over a decoded bundle)
 *   4. air_reflect_decode_section(.air.reflect, reflection builds only)
 *
 * Build modes:
 *   - default: a bounded deterministic mutator main() over seed files, used by
 *     CTest.  No libFuzzer dependency.
 *   - -DAIR_FUZZ_LIBFUZZER: only LLVMFuzzerTestOneInput is defined, for
 *     -fsanitize=fuzzer.
 * The decoders own everything they return; a successful parse is freed here.
 */
#include "air/bc_vm.h"
#include "air/bytecode.h"
#include "air/interpret.h"
#include "air/text.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(AIR_ENABLE_REFLECTION) && AIR_ENABLE_REFLECTION
#include "air/reflect.h"
#define AIR_FUZZ_REFLECT 1
#else
#define AIR_FUZZ_REFLECT 0
#endif

enum { AIR_FUZZ_MODES = 5 };

static uint32_t fuzz_rd32(const uint8_t **p, const uint8_t *end) {
  uint32_t v = 0;
  for (int i = 0; i < 4; i++) {
    v |= (uint32_t)((*p < end) ? *(*p)++ : 0) << (8 * i);
  }
  return v;
}

static void fuzz_text(const uint8_t *data, size_t size) {
  AirTextError error;
  AirTextProgram *program = air_text_parse((const char *)data, size, &error);
  if (!program) return;
  /* Force every lazily consumed accessor while the parse is still owned. */
  AirFunction *fn = air_text_function(program);
  const char *name = air_text_name(program);
  volatile size_t sink = 0;
  if (fn) {
    sink += fn->nb + fn->nv + fn->nvars + fn->ncalls + fn->argc +
            fn->ncall_args + fn->nasms;
    if (fn->nb) sink += fn->block[fn->nb - 1].exit;
  }
  if (name) sink += strlen(name);
  (void)sink;
  air_text_free(program);
}

static void fuzz_bytecode(const uint8_t *data, size_t size) {
  AirBytecodeError error;
  AirBytecodeProgram *program = air_bytecode_decode(data, size, &error);
  if (!program) return;
  const AirFunction *fn = air_bytecode_function(program);
  volatile size_t sink = 0;
  if (fn) sink += fn->nb + fn->nv + fn->argc;
  (void)sink;
  air_bytecode_program_free(program);
}

static void fuzz_vm(const uint8_t *data, size_t size) {
  AirBytecodeError error;
  AirScalarBundle *bundle = air_bytecode_bundle_decode(data, size, &error);
  if (!bundle) return;
  AirVmConfig config;
  memset(&config, 0, sizeof config);
  config.mem_bytes = 64 * 1024;
  config.stack_bytes = 16 * 1024;
  config.max_depth = 8;
  config.mode = AIR_VM_MODE_INTERPRET;
  AirInterpretStatus status;
  AirBcVm *vm = air_vm_create(&config, &status);
  if (vm) {
    (void)air_vm_load_bundle(vm, bundle);
    volatile int sink = air_vm_find_function(vm, "sum");
    (void)sink;
    air_vm_free(vm);
  }
  air_scalar_bundle_free(bundle);
}

static void fuzz_bundle(const uint8_t *data, size_t size) {
  AirBytecodeError error;
  AirScalarBundle *bundle = air_bytecode_bundle_decode(data, size, &error);
  if (bundle) air_scalar_bundle_free(bundle);
}

static void fuzz_reflect(const uint8_t *data, size_t size) {
#if AIR_FUZZ_REFLECT
  AirReflectRegistry registry;
  air_reflect_init(&registry);
  (void)air_reflect_decode_section(&registry, data, size);
  air_reflect_free(&registry);
#else
  (void)data;
  (void)size;
#endif
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 2) return 0;
  const uint8_t *p = data + 1;
  size_t n = size - 1;
  switch (data[0] % AIR_FUZZ_MODES) {
    case 0: fuzz_text(p, n); break;
    case 1: fuzz_bytecode(p, n); break;
    case 2: fuzz_bundle(p, n); break;
    case 3: fuzz_vm(p, n); break;
    case 4: fuzz_reflect(p, n); break;
    default: break;
  }
  return 0;
}

#ifndef AIR_FUZZ_LIBFUZZER
/* ---- Bounded deterministic mutator for CTest -------------------------- */

typedef struct {
  uint64_t state;
} FuzzRng;

static uint32_t fuzz_next(FuzzRng *rng) {
  rng->state ^= rng->state << 13;
  rng->state ^= rng->state >> 7;
  rng->state ^= rng->state << 17;
  return (uint32_t)(rng->state >> 16);
}

typedef struct {
  uint8_t *data;
  size_t size;
} FuzzSeed;

enum { FUZZ_MAX_SEEDS = 1024 };
static FuzzSeed fuzz_seeds[FUZZ_MAX_SEEDS];
static size_t fuzz_nseeds;

static void fuzz_seed_add(unsigned mode, const void *data, size_t size) {
  if (fuzz_nseeds == FUZZ_MAX_SEEDS || size > (1u << 20)) return;
  uint8_t *copy = (uint8_t *)malloc(size + 1);
  if (!copy) return;
  copy[0] = (uint8_t)mode;
  if (size) memcpy(copy + 1, data, size);
  fuzz_seeds[fuzz_nseeds++] = (FuzzSeed){copy, size + 1};
}

static void fuzz_seed_file(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return;
  if (fseek(f, 0, SEEK_END)) { fclose(f); return; }
  long end = ftell(f);
  if (end < 0 || end > (long)(1u << 20) || fseek(f, 0, SEEK_SET)) { fclose(f); return; }
  uint8_t *buffer = (uint8_t *)malloc((size_t)end ? (size_t)end : 1);
  if (buffer && (!end || fread(buffer, 1, (size_t)end, f) == (size_t)end)) {
    fuzz_seed_add(0, buffer, (size_t)end);  /* AIR text */
    /* Derive valid AIRBC 1.0/1.1 seeds so the bytecode, bundle and VM modes
     * start from a real header instead of arbitrary text. */
    AirTextError error;
    AirTextProgram *program = air_text_parse((const char *)buffer, (size_t)end, &error);
    if (program) {
      AirFunction *fn = air_text_function(program);
      AirBytecodeBuffer out = {0};
      if (fn && air_bytecode_encode(fn, &out, NULL) == AIR_BYTECODE_OK) {
        for (unsigned mode = 1; mode <= 3; mode++) fuzz_seed_add(mode, out.bytes, out.size);
        air_bytecode_buffer_dispose(&out);
      }
      air_text_free(program);
    }
  }
  free(buffer);
  fclose(f);
}

static void fuzz_seed_reflect(void) {
#if AIR_FUZZ_REFLECT
  AirReflectRegistry reg;
  air_reflect_init(&reg);
  AirReflectTypeId t = air_reflect_add_type(&reg, "struct Seed", AIR_REFLECT_STRUCT,
                                           AIR_STORAGE_INTEGER, 16, 8, 0, 0);
  AirReflectMember m = {"field", 0, 8, 8, 0, 0, t, 0};
  if (t) air_reflect_add_members(&reg, t, &m, 1);
  uint8_t *buf = NULL;
  size_t len = 0;
  if (air_reflect_encode_section(&reg, &buf, &len)) fuzz_seed_add(4, buf, len);
  free(buf);
  air_reflect_free(&reg);
#endif
}

int main(int argc, char **argv) {
  long iterations = 20000;
  uint64_t seed = 0x9e3779b97f4a7c15ULL;
  const char *paths[64];
  int npaths = 0;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--iterations") && i + 1 < argc) iterations = strtol(argv[++i], NULL, 0);
    else if (!strcmp(argv[i], "--seed") && i + 1 < argc) seed = strtoull(argv[++i], NULL, 0);
    else if (npaths < (int)(sizeof paths / sizeof paths[0])) paths[npaths++] = argv[i];
  }
  if (iterations < 0) iterations = 0;
  for (int i = 0; i < npaths; i++) fuzz_seed_file(paths[i]);
  fuzz_seed_reflect();
  if (!fuzz_nseeds) {
    static const char minimal[] = "AIR 3\nfn @seed() {\n}\n";
    fuzz_seed_add(0, minimal, sizeof minimal - 1);
  }
  FuzzRng rng = {seed ? seed : 1};
  for (long it = 0; it < iterations; it++) {
    FuzzSeed *base = &fuzz_seeds[fuzz_next(&rng) % fuzz_nseeds];
    size_t cap = base->size + 16;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) break;
    memcpy(buf, base->data, base->size);
    size_t len = base->size;
    unsigned mutations = 1 + fuzz_next(&rng) % 8;
    for (unsigned m = 0; m < mutations; m++) {
      uint32_t r = fuzz_next(&rng);
      switch (r % 5) {
        case 0: buf[1 + r % (len - 1 + 1) % len] ^= (uint8_t)(1u << ((r >> 8) & 7)); break;
        case 1: buf[1 + (r >> 8) % len] = (uint8_t)(r >> 16); break;
        case 2: if (len > 2) len = 2 + (r >> 8) % (len - 1); break;
        case 3: if (len < cap) buf[len++] = (uint8_t)(r >> 16); break;
        default: if (len > 3) { size_t at = 1 + (r >> 8) % (len - 1); memmove(buf + at, buf + at + 1, len - at - 1); len--; } break;
      }
    }
    LLVMFuzzerTestOneInput(buf, len);
    free(buf);
  }
  printf("air_fuzz_input_formats: %ld bounded runs over %zu seed(s), seed %llu\n",
         iterations, fuzz_nseeds, (unsigned long long)seed);
  for (size_t i = 0; i < fuzz_nseeds; i++) free(fuzz_seeds[i].data);
  return 0;
}
#endif
