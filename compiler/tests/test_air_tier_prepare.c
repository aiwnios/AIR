#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#undef NDEBUG
#if defined(__linux__) && defined(__x86_64__) && !defined(__ILP32__)
#include "../src/tier_prepare.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

typedef struct {
  uint8_t *base;
  size_t size;
} Code;

typedef struct {
  pthread_t owner;
  const AirTier1Body *expected;
  unsigned attempts, allocs, frees, flushes, compares, promotes;
  int deny_alloc;
} Host;

typedef struct {
  AirFunction snapshot;
  AirTier1Body body;
  atomic_int ready;
  atomic_int go;
  int sched_mode;
} Work;

static void *alloc_code(void *ctx, size_t size, size_t align,
                         uint8_t **rw_out, void **exec_out) {
  Host *h = ctx;
  assert(pthread_equal(h->owner, pthread_self()));
  ++h->attempts;
  if (h->deny_alloc) return NULL;
  Code *c = malloc(sizeof *c);
  assert(c && align <= 4096);
  c->size = size;
  c->base = mmap(NULL, size, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(c->base != MAP_FAILED);
  ++h->allocs;
  *rw_out = c->base;
  *exec_out = c->base;
  return c;
}

static void free_code(void *ctx, void *handle) {
  Host *h = ctx;
  assert(pthread_equal(h->owner, pthread_self()));
  Code *c = handle;
  assert(munmap(c->base, c->size) == 0);
  free(c);
  ++h->frees;
}

static void flush_code(void *ctx, uint8_t *rw, void *exec, size_t size) {
  Host *h = ctx;
  assert(pthread_equal(h->owner, pthread_self()));
  assert(rw == exec && mprotect(rw, size, PROT_READ | PROT_EXEC) == 0);
  ++h->flushes;
}

static int patch_relocs(void *ctx, uint8_t *base, const void *exec,
                        size_t code_off, size_t veneer_off, size_t data_off,
                        const AirReloc *relocs, size_t nrelocs,
                        AirTierDataBlob *blobs, size_t nblobs,
                        size_t *extra_veneer, int *need_retry) {
  Host *h = ctx;
  assert(pthread_equal(h->owner, pthread_self()));
  *extra_veneer = 0;
  *need_retry = 0;
  (void)exec;
  (void)veneer_off;
  if (!h->expected) return 1;
  const AirTier1Body *body = h->expected;
  assert(body->relocs.count == nrelocs && body->code.size <= 1024);
  uint8_t expected[1024];
  memcpy(expected, body->code.bytes, body->code.size);
  for (size_t i = 0; i < nrelocs; ++i) {
    const AirReloc *r = &relocs[i], *w = &body->relocs.items[i];
    assert(r->kind == w->kind && r->site == w->site && r->id == w->id &&
           r->addend == w->addend && r->count == w->count);
    assert(r->kind == AIR_RELOC_X64_DATA && r->id < nblobs &&
           body->code.size >= 4 && r->site <= body->code.size - 4);
    /* tier_publish has already applied the one internal RIP relocation.
     * Reconstruct it independently, then compare every body byte. */
    int64_t d = (int64_t)data_off + (int64_t)blobs[r->id].off + r->addend
                - (int64_t)code_off - (int64_t)r->site - 4;
    assert(d >= INT32_MIN && d <= INT32_MAX);
    uint32_t bits = (uint32_t)d;
    for (unsigned j = 0; j < 4; ++j) expected[r->site + j] = (uint8_t)(bits >> (j * 8));
  }
  assert(memcmp(expected, base + code_off, body->code.size) == 0);
  ++h->compares;
  return 1;
}

static void promoted(void *ctx, const char *name, uint8_t from, uint8_t to,
                     void *exec, const AirTierPromoteStats *stats) {
  Host *h = ctx;
  assert(pthread_equal(h->owner, pthread_self()));
  assert(from == 0 && to == 1 && exec && !strcmp(name, "frozen-t1"));
  assert(h->allocs == 2 && h->flushes == 2 && h->compares == 1);
  assert(h->expected && stats->code_bytes == h->expected->stats.code_bytes);
  assert(stats->ssa.folds == h->expected->stats.ssa.folds &&
         stats->sched.blocks_reordered == h->expected->stats.sched.blocks_reordered);
  ++h->promotes;
}

static void *prepare(void *arg) {
  Work *w = arg;
  atomic_store_explicit(&w->ready, 1, memory_order_release);
  while (!atomic_load_explicit(&w->go, memory_order_acquire)) sched_yield();
  assert(air_tier1_prepare_body(AIR_TARGET_X64_SYSV, w->sched_mode,
                               &w->snapshot, &w->body));
  return NULL;
}

static uint64_t call(void *entry, uint64_t arg) {
  uint64_t (*fn)(uint64_t);
  assert(sizeof fn == sizeof entry);
  memcpy(&fn, &entry, sizeof fn);
  return fn(arg);
}

static void check(int use_blob, int sched_mode, int deny_owner_publication) {
  const uint64_t magic = UINT64_C(0xe4340183facba421);
  AirValue val[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=magic},
    {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=1},
    {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=2},
  };
  if (use_blob) {
    val[1] = (AirValue){.op=AIR_DATA_ADDR, .type=AIR_U64};
    val[2] = (AirValue){.op=AIR_LOAD, .type=AIR_U64, .a=1, .aux=8};
  }
  AirBlock blk[] = {{.end=use_blob ? 4u : 3u, .exit=AIR_RET,
                     .result=use_blob ? 3u : 2u}};
  uint8_t pf64[1] = {0};
  AirFunction f = {AIR_LITERAL(val, blk), .param_f64=pf64, .argc=1};
  f.nv = blk[0].end;
  AirTierDataBlob blob = {.len=sizeof magic, .align=8, .bytes=(const uint8_t *)&magic};
  AirTierConfig cfg = {.t0_threshold=10000, .t1_threshold=10000, .name="frozen-t1",
                       .t1_sched_mode=sched_mode, .enable_live_pgo=-1};
  Host h = {.owner=pthread_self()};
  AirTierHost host = {.ctx=&h, .alloc_code=alloc_code, .free_code=free_code,
                      .flush_code=flush_code, .patch_relocs=patch_relocs,
                      .on_promote=promoted};
  AirTierEntry *te = air_tier_compile(AIR_TARGET_X64_SYSV, &f, use_blob ? &blob : NULL,
                                      use_blob ? 1u : 0u, &cfg, &host, NULL);
  assert(te && h.allocs == 1 && h.flushes == 1 && h.promotes == 0);
  void *stub = air_tier_entry_code(te), *old_target = air_tier_entry_target(te);
  Work w = {.sched_mode=sched_mode};
  atomic_init(&w.ready, 0);
  atomic_init(&w.go, 0);
  assert(air_function_clone(&f, &w.snapshot));
  pthread_t worker;
  assert(pthread_create(&worker, NULL, prepare, &w) == 0);
  while (!atomic_load_explicit(&w.ready, memory_order_acquire)) sched_yield();
  for (unsigned i = 0; i < 32; ++i) assert(call(stub, i) == magic + i);
  atomic_store_explicit(&w.go, 1, memory_order_release);
  for (unsigned i = 0; i < 32; ++i) assert(call(stub, UINT64_MAX - i) == magic - i - 1);
  assert(pthread_join(worker, NULL) == 0);
  assert(w.body.code.size && w.body.relocs.count == (use_blob ? 1u : 0u));
  assert(air_tier_entry_level(te) == 0 && air_tier_entry_target(te) == old_target);
  assert(h.allocs == 1 && h.flushes == 1 && h.promotes == 0); /* no host calls on worker */
  air_function_free(&w.snapshot);

  /* Keep the production path synchronous. It regenerates and publishes
   * the same body through its own call, and only the owner may invoke hooks. */
  h.expected = &w.body;
  h.deny_alloc = deny_owner_publication;
  assert(air_tier_promote(te, 1) == !deny_owner_publication);
  assert(h.attempts == 2);
  assert(h.allocs == (deny_owner_publication ? 1u : 2u));
  assert(h.compares == (deny_owner_publication ? 0u : 1u));
  assert(h.promotes == (deny_owner_publication ? 0u : 1u));
  assert(air_tier_entry_level(te) == (deny_owner_publication ? 0u : 1u));
  for (unsigned i = 0; i < 64; ++i) assert(call(stub, i) == magic + i);
  air_tier_entry_free(te);
  assert(h.frees == h.allocs);
  air_tier1_body_dispose(&w.body);
}

int main(void) {
  for (int use_blob = 0; use_blob <= 1; ++use_blob) {
    check(use_blob, -1, 0);
    check(use_blob, 0, 0);
    check(use_blob, AIR_SCHED_MODE_EGRAPH, 0);
    check(use_blob, 0, 1);
  }
  puts("Tier-1 prepare/owner finish: independent worker, bytes/relocs, and failure parity");
  return 0;
}
#else
int main(void) { return 0; }
#endif
