#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#undef NDEBUG
#include "../tools/tier_owner_queue.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

typedef struct {
  uint8_t *map;
  size_t size;
} Code;

typedef struct {
  pthread_t owner;
  unsigned attempts, allocs, frees, flushes, patches, promotions;
  int deny;
  uint8_t body[1024];
  size_t body_size;
  AirT1Queue *reenter;
  AirT1Ticket ticket;
} Host;

typedef struct {
  AirT1Worker *worker;
  pthread_mutex_t lock;
  pthread_cond_t cv;
  unsigned claimed, completed, permit, fail_at, produced;
} Gate;

static void owner(const Host *h) { assert(pthread_equal(h->owner, pthread_self())); }

static void *alloc_code(void *ctx, size_t size, size_t align, uint8_t **rw, void **rx) {
  Host *h = ctx;
  owner(h);
  ++h->attempts;
  if (h->deny) return NULL;
  Code *c = malloc(sizeof *c);
  assert(c && align <= 4096);
  c->map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(c->map != MAP_FAILED);
  c->size = size;
  *rw = c->map;
  *rx = c->map;
  ++h->allocs;
  return c;
}

static void free_code(void *ctx, void *handle) {
  Host *h = ctx;
  owner(h);
  Code *c = handle;
  assert(munmap(c->map, c->size) == 0);
  free(c);
  ++h->frees;
}

static void flush_code(void *ctx, uint8_t *rw, void *rx, size_t size) {
  Host *h = ctx;
  owner(h);
  assert(rw == rx && !mprotect(rw, size, PROT_READ | PROT_EXEC));
  ++h->flushes;
}

static int patch(void *ctx, uint8_t *rw, const void *rx, size_t code_off,
                 size_t veneer_off, size_t data_off, const AirReloc *relocs,
                 size_t nrelocs, AirTierDataBlob *blobs, size_t nblobs,
                 size_t *veneer, int *retry) {
  Host *h = ctx;
  owner(h);
  assert(rw == rx && !nrelocs && !nblobs);
  assert(code_off <= veneer_off && veneer_off <= data_off);
  (void)relocs;
  (void)blobs;
  ++h->patches;
  *veneer = 0;
  *retry = 0;
  return 1;
}

static void promoted(void *ctx, const char *name, uint8_t from, uint8_t to,
                     void *exec, const AirTierPromoteStats *st) {
  Host *h = ctx;
  owner(h);
  assert(!strcmp(name, "owner-queue") && from == 0 && to == 1);
  assert(st->code_bytes && st->code_bytes <= sizeof h->body);
  h->body_size = st->code_bytes;
  memcpy(h->body, (uint8_t *)exec + 32, h->body_size); /* x64 T1 prefix */
  ++h->promotions;
  if (h->reenter) assert(air_t1q_retire(h->reenter, h->ticket) == AIR_T1Q_BUSY);
}

static AirTierEntry *make(Host *h, uint64_t add, int pgo) {
  AirValue val[] = {
    {.op=AIR_ARG, .type=AIR_U64},
    {.op=AIR_IMM, .type=AIR_U64, .imm=add},
    {.op=AIR_ADD, .type=AIR_U64, .a=0, .b=1},
  };
  AirBlock blk[] = {{.end=3, .exit=AIR_RET, .result=2}};
  uint8_t abi[] = {0};
  AirFunction f = {AIR_LITERAL(val, blk), .argc=1, .param_f64=abi};
  AirTierConfig cfg = {.t0_threshold=10000, .t1_threshold=10000,
                       .enable_live_pgo=pgo, .name="owner-queue"};
  AirTierHost host = {.ctx=h, .alloc_code=alloc_code, .free_code=free_code,
                      .flush_code=flush_code, .patch_relocs=patch, .on_promote=promoted};
  AirTierEntry *te = air_tier_compile(AIR_TARGET_X64_SYSV, &f, NULL, 0, &cfg, &host, NULL);
  assert(te);
  return te;
}

static uint64_t call(AirTierEntry *te, uint64_t arg) {
  void *stub = air_tier_entry_code(te);
  uint64_t (*fn)(uint64_t);
  assert(sizeof fn == sizeof stub);
  memcpy(&fn, &stub, sizeof fn);
  return fn(arg);
}

static void waiting(Gate *g, unsigned *which, unsigned target) {
  pthread_mutex_lock(&g->lock);
  while (*which < target) pthread_cond_wait(&g->cv, &g->lock);
  pthread_mutex_unlock(&g->lock);
}

static void allow(Gate *g, unsigned target) {
  pthread_mutex_lock(&g->lock);
  g->permit = target;
  pthread_cond_broadcast(&g->cv);
  pthread_mutex_unlock(&g->lock);
}

static void *run(void *arg) {
  Gate *g = arg;
  AirT1Work job = {0};
  int take;
  while ((take = air_t1q_worker_take(g->worker, &job)) > 0) {
    pthread_mutex_lock(&g->lock);
    unsigned n = ++g->claimed;
    pthread_cond_broadcast(&g->cv);
    while (g->permit < n) pthread_cond_wait(&g->cv, &g->lock);
    pthread_mutex_unlock(&g->lock);

    if (n != g->fail_at) {
      assert(air_t1q_worker_prepare(&job));
      assert(job.body.code.size); /* even retired snapshots compile safely */
      ++g->produced;
    }
    assert(air_t1q_worker_complete(g->worker, &job));
    assert(!job.serial && !job.snapshot.v && !job.body.code.bytes);
    pthread_mutex_lock(&g->lock);
    ++g->completed;
    pthread_cond_broadcast(&g->cv);
    pthread_mutex_unlock(&g->lock);
  }
  assert(take == 0);
  return NULL;
}

typedef struct { AirT1Queue *q; AirT1Ticket ticket; } WrongOwner;
static void *wrong_owner(void *arg) {
  WrongOwner *w = arg;
  assert(!air_t1q_worker(w->q));
  assert(air_t1q_submit(w->q, w->ticket) == AIR_T1Q_WRONG_OWNER);
  assert(air_t1q_install(w->q, w->ticket) == AIR_T1Q_WRONG_OWNER);
  assert(air_t1q_retire(w->q, w->ticket) == AIR_T1Q_WRONG_OWNER);
  assert(air_t1q_close(w->q) == AIR_T1Q_WRONG_OWNER);
  return NULL;
}

static void ready(Gate *g, unsigned n) {
  waiting(g, &g->claimed, n);
  allow(g, n);
  waiting(g, &g->completed, n);
}

static void baseline(AirTierEntry *te, uint64_t value) {
  assert(air_tier_entry_level(te) == 0 && air_tier_entry_state(te) == AIR_TIER_STATE_T0);
  for (uint64_t i = 0; i < 32; ++i) assert(call(te, UINT64_MAX - i) == value - 1 - i);
}

int main(void) {
  assert(!air_t1q_create(0) && !air_t1q_create(AIR_T1Q_MAX_WORK+1));
  AirT1Queue *q = air_t1q_create(2);
  assert(q);
  Gate g = {.worker=air_t1q_worker(q), .lock=PTHREAD_MUTEX_INITIALIZER,
            .cv=PTHREAD_COND_INITIALIZER, .fail_at=3};
  pthread_t worker;
  assert(!pthread_create(&worker, NULL, run, &g));

  Host a={.owner=pthread_self()}, b={.owner=pthread_self()}, c={.owner=pthread_self()};
  AirTierEntry *old=make(&a,12,-1), *queued=make(&b,13,-1), *third=make(&c,14,-1);
  AirT1Ticket old_t, queued_t, third_t, fresh_t, unused;
  assert(air_t1q_bind(q,0,old,&old_t)==AIR_T1Q_OK);
  assert(air_t1q_bind(q,1,old,&unused)==AIR_T1Q_DUPLICATE);
  assert(air_t1q_bind(q,1,queued,&queued_t)==AIR_T1Q_OK);
  assert(air_t1q_bind(q,2,third,&third_t)==AIR_T1Q_OK);
  assert(air_t1q_submit(q,old_t)==AIR_T1Q_OK);
  waiting(&g,&g.claimed,1);
  baseline(old,12);
  AirT1Work stolen={0};
  assert(air_t1q_worker_take(g.worker,&stolen)==-1 && !stolen.serial);
  assert(air_t1q_install(q,old_t)==AIR_T1Q_WAITING);
  assert(air_t1q_submit(q,old_t)==AIR_T1Q_DUPLICATE);
  assert(air_t1q_submit(q,queued_t)==AIR_T1Q_OK);
  assert(air_t1q_submit(q,third_t)==AIR_T1Q_FULL);
  baseline(third,14);
  WrongOwner other={q,old_t};
  pthread_t intruder;
  assert(!pthread_create(&intruder,NULL,wrong_owner,&other));
  assert(!pthread_join(intruder,NULL));

  /* Retire one entry while the worker holds its frozen IR, and destroy a
   * different queued entry without waking it. Rebind the first slot. */
  assert(air_t1q_retire(q,old_t)==AIR_T1Q_OK && a.frees==1);
  assert(air_t1q_retire(q,queued_t)==AIR_T1Q_OK && b.frees==1);
  AirTierEntry *fresh=make(&a,37,-1);
  assert(air_t1q_bind(q,0,fresh,&fresh_t)==AIR_T1Q_OK);
  assert(fresh_t.generation!=old_t.generation && fresh_t.slot==old_t.slot);
  assert(air_t1q_submit(q,fresh_t)==AIR_T1Q_OK);
  assert(air_t1q_submit(q,third_t)==AIR_T1Q_FULL); /* cancelled running job still occupies */
  assert(air_t1q_install(q,old_t)==AIR_T1Q_STALE);
  ready(&g,1);
  waiting(&g,&g.claimed,2);
  baseline(fresh,37);
  assert(!a.promotions && a.allocs==2 && a.frees==1);
  ready(&g,2);
  assert(air_t1q_submit(q,fresh_t)==AIR_T1Q_DUPLICATE); /* READY deduplicated too */
  a.reenter=q; a.ticket=fresh_t;
  assert(air_t1q_install(q,fresh_t)==AIR_T1Q_OK);
  a.reenter=NULL;
  assert(air_tier_entry_level(fresh)==1 && call(fresh,5)==42);
  assert(a.promotions==1 && a.patches==3 && a.flushes==3);
  assert(air_t1q_install(q,fresh_t)==AIR_T1Q_STALE);
  assert(air_t1q_submit(q,fresh_t)==AIR_T1Q_INELIGIBLE);
  Host legacy={.owner=pthread_self()};
  AirTierEntry *sync=make(&legacy,37,-1);
  assert(air_tier_promote(sync,1) && call(sync,5)==42);
  assert(legacy.body_size==a.body_size && !memcmp(legacy.body,a.body,a.body_size));
  air_tier_entry_free(sync);

  /* Worker failure and owner allocation failure both preserve retryable
   * baseline state, unlike terminal failure on the legacy path. */
  void *original=air_tier_entry_target(third);
  assert(air_t1q_submit(q,third_t)==AIR_T1Q_OK);
  ready(&g,3); /* test worker deliberately produces no body */
  assert(air_t1q_install(q,third_t)==AIR_T1Q_FAILED && c.attempts==1);
  assert(air_tier_entry_target(third)==original);
  baseline(third,14);
  assert(air_t1q_submit(q,third_t)==AIR_T1Q_OK);
  ready(&g,4);
  c.deny=1;
  assert(air_t1q_install(q,third_t)==AIR_T1Q_FAILED && c.attempts==2);
  assert(!c.promotions && air_tier_entry_target(third)==original);
  baseline(third,14);
  c.deny=0;

  /* An ordinary legacy promotion can win independently. Its newer body
   * is not overwritten by an owner attempting to install a stale result. */
  assert(air_t1q_submit(q,third_t)==AIR_T1Q_OK);
  waiting(&g,&g.claimed,5);
  assert(air_tier_promote(third,1) && c.promotions==1);
  void *current=air_tier_entry_target(third);
  ready(&g,5);
  assert(air_t1q_install(q,third_t)==AIR_T1Q_SUPERSEDED);
  assert(c.promotions==1 && air_tier_entry_target(third)==current && call(third,8)==22);

  Host ready_host={.owner=pthread_self()}, close_host={.owner=pthread_self()};
  Host pgo_host={.owner=pthread_self()};
  AirT1Ticket ready_t, close_t, pgo_t;
  assert(air_t1q_bind(q,3,make(&ready_host,23,-1),&ready_t)==AIR_T1Q_OK);
  assert(air_t1q_submit(q,ready_t)==AIR_T1Q_OK);
  ready(&g,6);
  assert(air_t1q_retire(q,ready_t)==AIR_T1Q_OK && ready_host.frees==1 && !ready_host.promotions);
  assert(air_t1q_install(q,ready_t)==AIR_T1Q_STALE);
  assert(air_t1q_bind(q,4,make(&pgo_host,55,0),&pgo_t)==AIR_T1Q_OK);
  assert(air_t1q_submit(q,pgo_t)==AIR_T1Q_INELIGIBLE); /* no live/external PGO */
  assert(air_t1q_bind(q,5,make(&close_host,63,-1),&close_t)==AIR_T1Q_OK);
  assert(air_t1q_submit(q,close_t)==AIR_T1Q_OK);
  waiting(&g,&g.claimed,7);
  assert(air_t1q_close(q)==AIR_T1Q_OK && close_host.frees==1 && !close_host.promotions);
  assert(air_t1q_install(q,close_t)==AIR_T1Q_CLOSED);
  allow(&g,7);
  assert(!pthread_join(worker,NULL));
  assert(g.completed==7 && g.produced==6);
  assert(!pthread_cond_destroy(&g.cv));
  assert(!pthread_mutex_destroy(&g.lock));
  air_t1q_destroy(q);

  /* The next queue, even with the same logical slot, must not accept a
   * ticket retained from a closed owner. */
  q=air_t1q_create(1);
  assert(q);
  Host recreated={.owner=pthread_self()};
  AirT1Ticket other_ticket;
  assert(air_t1q_bind(q,0,make(&recreated,82,-1),&other_ticket)==AIR_T1Q_OK);
  assert(other_ticket.generation!=fresh_t.generation);
  assert(air_t1q_submit(q,fresh_t)==AIR_T1Q_STALE);
  assert(air_t1q_close(q)==AIR_T1Q_OK);
  air_t1q_destroy(q);
  assert(a.allocs==a.frees && b.allocs==b.frees && c.allocs==c.frees &&
         ready_host.allocs==ready_host.frees && close_host.allocs==close_host.frees &&
         pgo_host.allocs==pgo_host.frees && legacy.allocs==legacy.frees &&
         recreated.allocs==recreated.frees);
  puts("Tier-1 owner queue: generations, cancellation, legacy parity, and owner-only publication");
  return 0;
}
