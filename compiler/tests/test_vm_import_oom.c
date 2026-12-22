/* air_vm_create must never report success with a partially registered host
 * import table. Link with
 *   -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free
 * and fail exactly the k-th allocation for every k, then require either a
 * clean NO_MEMORY result or a complete 16-import address space. */
#include "air/bc_vm.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static long fail_at = -1;
static long attempts;

void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void __real_free(void *);

static int should_fail(void) {
  if (fail_at < 0) return 0;
  if (++attempts == fail_at) { fail_at = -1; return 1; }
  return 0;
}
void *__wrap_malloc(size_t n) { return should_fail() ? NULL : __real_malloc(n); }
void *__wrap_calloc(size_t a, size_t b) { return should_fail() ? NULL : __real_calloc(a, b); }
void *__wrap_realloc(void *p, size_t n) { return should_fail() ? NULL : __real_realloc(p, n); }
void __wrap_free(void *p) { __real_free(p); }

#define CHECK(cond) do { \
    if (!(cond)) { \
      fprintf(stderr, "check failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      return 1; \
    } \
  } while (0)

int main(void) {
  enum { EXPECTED_IMPORTS = 16 };
  int saw_oom = 0;
  for (long k = 1; k <= 64; ++k) {
    fail_at = k;
    attempts = 0;
    AirVmConfig config = {.mem_bytes = 4u << 20};
    AirInterpretStatus status = AIR_INTERPRET_OK;
    AirBcVm *vm = air_vm_create(&config, &status);
    fail_at = -1;
    if (vm) {
      /* A successful create owns every builtin import. */
      CHECK(vm->shared->nimports == EXPECTED_IMPORTS);
      air_vm_free(vm);
    } else {
      /* The only acceptable failure is a reported allocation failure. */
      CHECK(status == AIR_INTERPRET_NO_MEMORY ||
            status == AIR_INTERPRET_MEMORY_BOUNDS);
      saw_oom = 1;
    }
  }
  CHECK(saw_oom);
  puts("AIR_VM_IMPORT_OOM_PASS");
  return 0;
}
