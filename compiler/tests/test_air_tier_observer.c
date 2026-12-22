/* Tier observer lifecycle: accept after RX, reject/unmap, retire before free,
 * relocation retry never observes the discarded allocation, and abandonment
 * before seal fires no callbacks. */
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air/tier.h"
#include "air/tier_observe.h"

typedef struct {
  unsigned begins, accepts, retires, allocs, frees;
  unsigned begin_tier, accept_tier, retire_tier;
  void *accepted;
  int accept_rc;
  int patch_calls, patch_rc, patch_fail_first;
  char events[64];
  unsigned nev;
  void *live[8];
  unsigned nlive;
} State;

static void ev(State *st, char c) {
  if (st->nev < sizeof st->events - 1) st->events[st->nev++] = c;
}

static void *host_alloc(void *ctx, size_t size, size_t align, uint8_t **rw, void **exec) {
  State *st = ctx;
  (void)align;
  void *p = NULL;
  if (posix_memalign(&p, 64, size ? size : 1) != 0) return NULL;
  memset(p, 0, size);
  st->allocs++;
  if (st->nlive < 8) st->live[st->nlive++] = p;
  *rw = (uint8_t *)p;
  *exec = p;
  return p;
}

static void host_free(void *ctx, void *handle) {
  State *st = ctx;
  st->frees++;
  ev(st, 'F');
  for (unsigned i = 0; i < st->nlive; i++)
    if (st->live[i] == handle) { st->live[i] = st->live[--st->nlive]; break; }
  free(handle);
}

static int host_patch(void *ctx, uint8_t *base_rw, const void *exec, size_t code_off,
                      size_t veneer_off, size_t data_off, const AirReloc *relocs,
                      size_t nrelocs, AirTierDataBlob *blobs, size_t nblobs,
                      size_t *extra_veneer, int *need_retry) {
  State *st = ctx;
  (void)base_rw; (void)exec; (void)code_off; (void)veneer_off; (void)data_off;
  (void)relocs; (void)nrelocs; (void)blobs; (void)nblobs;
  st->patch_calls++;
  if (st->patch_fail_first && st->patch_calls == 1) {
    *extra_veneer = 64;
    *need_retry = 1;
    return 0;
  }
  return st->patch_rc;
}

static void obs_begin(void *ctx, unsigned tier, AirTierSinks *sinks) {
  State *st = ctx;
  st->begins++;
  st->begin_tier = tier;
  (void)sinks; /* no CFI/debug sink needed for this lifecycle test */
}

static int obs_accept(void *ctx, unsigned tier, void *handle, const void *body, size_t size) {
  State *st = ctx;
  assert(body && size);
  st->accepts++;
  st->accept_tier = tier;
  st->accepted = handle;
  ev(st, 'A');
  return st->accept_rc;
}

static void obs_retire(void *ctx, unsigned tier, void *handle) {
  State *st = ctx;
  assert(handle == st->accepted);
  st->retires++;
  st->retire_tier = tier;
  ev(st, 'R');
}

static void add_fn(AirFunction *f, AirValue v[3], AirBlock b[1], uint8_t abi[2]) {
  v[0] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 0};
  v[1] = (AirValue){.op = AIR_ARG, .type = AIR_I64, .imm = 1};
  v[2] = (AirValue){.op = AIR_ADD, .type = AIR_I64, .a = 0, .b = 1};
  b[0] = (AirBlock){.start = 0, .end = 3, .result = 2, .exit = AIR_RET};
  abi[0] = abi[1] = 0;
  *f = (AirFunction){.v = v, .nv = 3, .block = b, .nb = 1, .argc = 2,
                     .param_f64 = abi};
}

static void data_fn(AirFunction *f, AirValue v[1], AirBlock b[1]) {
  v[0] = (AirValue){.op = AIR_DATA_ADDR, .type = AIR_I64, .aux = 0};
  b[0] = (AirBlock){.start = 0, .end = 1, .result = 0, .exit = AIR_RET};
  *f = (AirFunction){.v = v, .nv = 1, .block = b, .nb = 1};
}

static AirTierHost host_of(State *st) {
  return (AirTierHost){.ctx = st,
                       .alloc_code = host_alloc,
                       .free_code = host_free,
                       .patch_relocs = host_patch};
}

static AirTierObserver observer_of(State *st) {
  return (AirTierObserver){.ctx = st,
                           .begin = obs_begin,
                           .accept = obs_accept,
                           .retire = obs_retire};
}

static void test_accept_and_retire(void) {
  State st = {.accept_rc = 1, .patch_rc = 1};
  AirTierHost host = host_of(&st);
  AirTierObserver obs = observer_of(&st);
  AirTierConfig cfg = {0};
  AirValue v[3];
  AirBlock b[1];
  uint8_t abi[2];
  AirFunction f;
  add_fn(&f, v, b, abi);
  AirCompileError e = {0};
  AirTierEntry *te = air_tier_compile_x64_observed(AIR_TARGET_X64_SYSV, &f, NULL, 0,
                                                   &cfg, &host, &e, &obs);
  if (!te) fprintf(stderr, "tier compile failed: %s\n", e.message ? e.message : "(no message)");
  assert(te && st.begins == 1 && st.accepts == 1 && st.retires == 0);
  assert(st.begin_tier == 0 && st.accept_tier == 0);
  air_tier_entry_free(te);
  assert(st.retires == 1 && st.retire_tier == 0);
  /* Retire happens immediately before freeing the accepted allocation. */
  assert(st.nev >= 2 && st.events[st.nev - 2] == 'R' && st.events[st.nev - 1] == 'F');
  assert(st.allocs == st.frees && st.nlive == 0);
}

static void test_accept_rejection(void) {
  State st = {.accept_rc = 0, .patch_rc = 1};
  AirTierHost host = host_of(&st);
  AirTierObserver obs = observer_of(&st);
  AirTierConfig cfg = {0};
  AirValue v[3];
  AirBlock b[1];
  uint8_t abi[2];
  AirFunction f;
  add_fn(&f, v, b, abi);
  AirCompileError e = {0};
  AirTierEntry *te = air_tier_compile_x64_observed(AIR_TARGET_X64_SYSV, &f, NULL, 0,
                                                   &cfg, &host, &e, &obs);
  assert(!te);
  assert(e.message && strstr(e.message, "host rejected final tier allocation"));
  assert(st.accepts == 1 && st.retires == 0);
  assert(st.allocs == st.frees && st.nlive == 0);
  /* The rejected allocation is unmapped; it is never retired. */
  assert(st.nev >= 2 && st.events[st.nev - 2] == 'A' && st.events[st.nev - 1] == 'F');
}

static void test_pre_seal_abandonment(void) {
  State st = {.accept_rc = 1, .patch_rc = 1};
  AirTierHost host = host_of(&st);
  AirTierObserver obs = observer_of(&st);
  AirTierConfig cfg = {0};
  AirValue v[3];
  AirBlock b[1];
  uint8_t abi[2];
  AirFunction f;
  add_fn(&f, v, b, abi);
  AirCompileError e = {0};
  /* Wrong target for the x64 observer: rejected before any allocation. */
  AirTierEntry *te = air_tier_compile_x64_observed(AIR_TARGET_AARCH64, &f, NULL, 0,
                                                   &cfg, &host, &e, &obs);
  assert(!te && e.message);
  assert(st.begins == 0 && st.accepts == 0 && st.retires == 0);
  assert(st.allocs == 0 && st.frees == 0);

  /* Invalid input abandons before seal as well. */
  te = air_tier_compile_x64_observed(AIR_TARGET_X64_SYSV, NULL, NULL, 0,
                                    &cfg, &host, &e, &obs);
  assert(!te && st.begins == 0 && st.accepts == 0 && st.retires == 0);
  assert(st.allocs == 0 && st.frees == 0);
}

static void test_relocation_rejection(void) {
  State st = {.accept_rc = 1, .patch_rc = 0};
  AirTierHost host = host_of(&st);
  AirTierObserver obs = observer_of(&st);
  AirTierConfig cfg = {0};
  AirTierDataBlob blob = {.kind = 0, .len = 0, .align = 8, .bytes = NULL,
                          .user = (void *)(uintptr_t)0x1234};
  AirValue v[1];
  AirBlock b[1];
  AirFunction f;
  data_fn(&f, v, b);
  AirCompileError e = {0};
  AirTierEntry *te = air_tier_compile_x64_observed(AIR_TARGET_X64_SYSV, &f, &blob, 1,
                                                   &cfg, &host, &e, &obs);
  if (te || st.patch_calls != 1) fprintf(stderr, "reloc-reject te=%p patch=%d msg=%s\n", (void*)te, st.patch_calls, e.message ? e.message : "");
  assert(!te && st.patch_calls == 1);
  assert(st.accepts == 0 && st.retires == 0);
  assert(st.allocs == st.frees && st.nlive == 0);
}

static void test_relocation_retry(void) {
  State st = {.accept_rc = 1, .patch_rc = 1, .patch_fail_first = 1};
  AirTierHost host = host_of(&st);
  AirTierObserver obs = observer_of(&st);
  AirTierConfig cfg = {0};
  AirTierDataBlob blob = {.kind = 0, .len = 0, .align = 8, .bytes = NULL,
                          .user = (void *)(uintptr_t)0x1234};
  AirValue v[1];
  AirBlock b[1];
  AirFunction f;
  data_fn(&f, v, b);
  AirCompileError e = {0};
  AirTierEntry *te = air_tier_compile_x64_observed(AIR_TARGET_X64_SYSV, &f, &blob, 1,
                                                   &cfg, &host, &e, &obs);
  assert(te && st.patch_calls == 2);
  /* The discarded first allocation was freed and never observed. */
  assert(st.allocs == 2 && st.frees == 1);
  assert(st.accepts == 1 && st.retires == 0);
  air_tier_entry_free(te);
  assert(st.retires == 1 && st.allocs == st.frees && st.nlive == 0);
}

int main(void) {
  test_accept_and_retire();
  test_accept_rejection();
  test_pre_seal_abandonment();
  test_relocation_rejection();
  test_relocation_retry();
  puts("tier observer lifecycle: ok");
  return 0;
}
