/* Every Wasm compile failure must release all allocations it made.
 *
 * The test sweeps a one-shot allocation failure over each allocation ordinal
 * of air_compile(AIR_TARGET_WASM64, ...). Allocations made while armed are
 * tracked; after the compile and the AIR program cleanup the tracked set must
 * be empty. Before the fix, the local-index map (wasm.c ssa_loc) was left
 * behind on several `goto fail` paths.
 *
 * Linked with -Wl,--wrap=malloc,calloc,realloc,free.
 */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/air.h"
#include "air/text.h"

void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void __real_free(void *);

#define TRACK_MAX (1u << 16)
static void *tracked[TRACK_MAX];
static size_t ntracked;
static int armed;
static long alloc_no, fail_at;

static int hit(void) {
  if (!armed) return 0;
  return ++alloc_no == fail_at;
}
static void track_add(void *p) {
  if (ntracked == TRACK_MAX) {
    fprintf(stderr, "allocation tracker overflow\n");
    abort();
  }
  tracked[ntracked++] = p;
}
static void track_del(void *p) {
  for (size_t i = 0; i < ntracked; i++)
    if (tracked[i] == p) {
      tracked[i] = tracked[--ntracked];
      return;
    }
}
void *__wrap_malloc(size_t n) {
  if (hit()) return NULL;
  void *p = __real_malloc(n);
  if (armed && p) track_add(p);
  return p;
}
void *__wrap_calloc(size_t a, size_t b) {
  if (hit()) return NULL;
  void *p = __real_calloc(a, b);
  if (armed && p) track_add(p);
  return p;
}
void *__wrap_realloc(void *p, size_t n) {
  if (hit()) return NULL;
  if (n == 0) { /* glibc frees p and returns NULL */
    if (armed && p) track_del(p);
    return __real_realloc(p, 0);
  }
  void *q = __real_realloc(p, n);
  if (armed && q) {
    if (p) track_del(p);
    track_add(q);
  }
  return q;
}
void __wrap_free(void *p) {
  if (armed && p) track_del(p);
  __real_free(p);
}

/* Small function that the Wasm backend accepts and that needs locals. */
static const char source[] =
    "air 3\n"
    "fn f u64 u64\n"
    "block 0\n"
    "0 = arg u64 0 0 0 0 0\n"
    "1 = imm u64 0 0 0 0 1\n"
    "2 = add u64 0 1 0 0 0\n"
    "3 = mul u64 0 2 0 0 0\n"
    "ret 3\n";

int main(void) {
  int reached_success = 0;
  for (long n = 1; n <= 5000 && !reached_success; n++) {
    AirTextProgram *p = air_text_parse(source, sizeof source - 1, NULL);
    assert(p);
    AirFunction *f = air_text_function(p);
    ntracked = 0;
    alloc_no = 0;
    fail_at = n;
    armed = 1;
    AirMachineCode mc = {0};
    int ok = air_compile(AIR_TARGET_WASM64, f, &mc);
    air_machine_code_dispose(&mc);
    air_text_free(p);
    armed = 0;
    if (ntracked) {
      fprintf(stderr, "fault %ld: %zu allocation(s) still live after cleanup\n",
              n, ntracked);
      return 1;
    }
    /* Once the fault no longer fires the whole compile succeeded. */
    if (ok) reached_success = 1;
  }
  assert(reached_success && "allocation sweep never reached a clean compile");
  puts("air_wasm_oom_cleanup: ok");
  return 0;
}
