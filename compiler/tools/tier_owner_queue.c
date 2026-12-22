#include "tier_owner_queue.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

typedef enum { EMPTY, QUEUED, RUNNING, READY } JobState;

typedef struct {
  AirFunction snapshot;
  AirTier1Body body;
  AirT1Ticket ticket;
  uint64_t serial; /* FIFO request order, distinct from entry generation */
  JobState state;
  int sched_mode, prepared, cancelled;
} Job;

/* Only this subobject is passed to the worker. Do not put an entry pointer,
 * runtime handle, or owner callback into a job or into this subobject. */
struct AirT1Worker {
  pthread_mutex_t lock;
  pthread_cond_t available;
  pthread_t thread;
  unsigned cap;
  int registered, active, stopped;
  Job jobs[AIR_T1Q_MAX_WORK];
};

typedef struct { AirTierEntry *entry; uint64_t generation; } Binding;
struct AirT1Queue {
  pthread_t owner;
  uint64_t serial;
  int closed, applying;
  Binding entries[AIR_T1Q_MAX_ENTRIES];
  AirT1Worker worker;
};

/* Allocate generations across queues too. A ticket from a destroyed
 * owner queue must not accidentally name the same slot in a new queue. */
static _Atomic uint64_t last_generation;
static uint64_t fresh_generation(void) {
  uint64_t old = atomic_load_explicit(&last_generation, memory_order_relaxed);
  do {
    if (old == UINT64_MAX) return 0;
  } while (!atomic_compare_exchange_weak_explicit(&last_generation, &old, old + 1,
                                                    memory_order_relaxed, memory_order_relaxed));
  return old + 1;
}

static int owns(const AirT1Queue *q) {
  return q && pthread_equal(pthread_self(), q->owner);
}

static int matches(const Job *j, AirT1Ticket t) {
  return j->state != EMPTY && !j->cancelled && j->ticket.slot == t.slot &&
         j->ticket.generation == t.generation;
}

static Binding *binding(AirT1Queue *q, AirT1Ticket t) {
  if (t.slot >= AIR_T1Q_MAX_ENTRIES || !t.generation) return NULL;
  Binding *b = &q->entries[t.slot];
  return b->entry && b->generation == t.generation ? b : NULL;
}

static void clear_job(Job *j) {
  air_function_free(&j->snapshot);
  air_tier1_body_dispose(&j->body);
  *j = (Job){0};
}

static void cancel_job(Job *j) {
  if (j->state == RUNNING) {
    /* The worker owns a detached snapshot. Keep its slot occupied until
     * it finishes, but no binding or entry need wait for the worker. */
    j->cancelled = 1;
  } else {
    clear_job(j);
  }
}

AirT1Queue *air_t1q_create(unsigned cap) {
  if (!cap || cap > AIR_T1Q_MAX_WORK) return NULL;
  AirT1Queue *q = calloc(1, sizeof *q);
  if (!q) return NULL;
  q->owner = pthread_self();
  q->worker.cap = cap;
  if (pthread_mutex_init(&q->worker.lock, NULL)) {
    free(q);
    return NULL;
  }
  if (pthread_cond_init(&q->worker.available, NULL)) {
    pthread_mutex_destroy(&q->worker.lock);
    free(q);
    return NULL;
  }
  return q;
}

AirT1Worker *air_t1q_worker(AirT1Queue *q) {
  return owns(q) && !q->closed ? &q->worker : NULL;
}

AirT1QueueStatus air_t1q_bind(AirT1Queue *q, unsigned slot, AirTierEntry *entry,
                              AirT1Ticket *out) {
  if (!owns(q)) return AIR_T1Q_WRONG_OWNER;
  if (q->closed) return AIR_T1Q_CLOSED;
  if (q->applying) return AIR_T1Q_BUSY;
  if (!entry || !out || slot >= AIR_T1Q_MAX_ENTRIES) return AIR_T1Q_INELIGIBLE;
  if (q->entries[slot].entry) return AIR_T1Q_DUPLICATE;
  for (unsigned i = 0; i < AIR_T1Q_MAX_ENTRIES; ++i)
    if (q->entries[i].entry == entry) return AIR_T1Q_DUPLICATE;
  uint64_t generation = fresh_generation();
  if (!generation) return AIR_T1Q_FULL;
  q->entries[slot] = (Binding){entry, generation};
  *out = (AirT1Ticket){generation, slot};
  return AIR_T1Q_OK;
}

AirT1QueueStatus air_t1q_submit(AirT1Queue *q, AirT1Ticket t) {
  if (!owns(q)) return AIR_T1Q_WRONG_OWNER;
  if (q->closed) return AIR_T1Q_CLOSED;
  if (q->applying) return AIR_T1Q_BUSY;
  Binding *b = binding(q, t);
  if (!b) return AIR_T1Q_STALE;
  AirT1Worker *w = &q->worker;
  pthread_mutex_lock(&w->lock);
  Job *empty = NULL;
  for (unsigned i = 0; i < w->cap; ++i) {
    Job *j = &w->jobs[i];
    if (matches(j, t)) {
      pthread_mutex_unlock(&w->lock);
      return AIR_T1Q_DUPLICATE;
    }
    if (j->state == EMPTY && !empty) empty = j;
  }
  if (!empty || q->serial == UINT64_MAX) {
    pthread_mutex_unlock(&w->lock);
    return AIR_T1Q_FULL;
  }

  /* Bounded clone at the owner safe point, not at arbitrary guest entry.
   * Neither the clone nor a queued/ready job claims legacy COMPILING. */
  int ok = air_tier1_owner_snapshot(b->entry, &empty->snapshot, &empty->sched_mode);
  if (ok <= 0) {
    pthread_mutex_unlock(&w->lock);
    return ok ? AIR_T1Q_FAILED : AIR_T1Q_INELIGIBLE;
  }
  empty->ticket = t;
  empty->serial = ++q->serial;
  empty->state = QUEUED;
  pthread_cond_signal(&w->available);
  pthread_mutex_unlock(&w->lock);
  return AIR_T1Q_OK;
}

AirT1QueueStatus air_t1q_install(AirT1Queue *q, AirT1Ticket t) {
  if (!owns(q)) return AIR_T1Q_WRONG_OWNER;
  if (q->closed) return AIR_T1Q_CLOSED;
  if (q->applying) return AIR_T1Q_BUSY;
  Binding *b = binding(q, t);
  if (!b) return AIR_T1Q_STALE;
  AirT1Worker *w = &q->worker;
  AirTier1Body body = {0};
  int prepared = 0;
  pthread_mutex_lock(&w->lock);
  for (unsigned i = 0; i < w->cap; ++i) {
    Job *j = &w->jobs[i];
    if (!matches(j, t)) continue;
    if (j->state != READY) {
      pthread_mutex_unlock(&w->lock);
      return AIR_T1Q_WAITING;
    }
    body = j->body;
    prepared = j->prepared;
    j->body = (AirTier1Body){0};
    clear_job(j);
    pthread_mutex_unlock(&w->lock);
    if (!prepared) {
      air_tier1_body_dispose(&body);
      return AIR_T1Q_FAILED;
    }

    /* No worker lock or worker code on the owner publication path. The
     * current ticket is rechecked above; a legacy promotion may still
     * have superseded the snapshot, which the entry CAS checks below. */
    q->applying = 1;
    AirTier1OwnerPublish r = air_tier1_owner_publish(b->entry, &body);
    q->applying = 0;
    air_tier1_body_dispose(&body);
    return r == AIR_TIER1_OWNER_PUBLISHED ? AIR_T1Q_OK :
           r == AIR_TIER1_OWNER_SUPERSEDED ? AIR_T1Q_SUPERSEDED : AIR_T1Q_FAILED;
  }
  pthread_mutex_unlock(&w->lock);
  return AIR_T1Q_STALE;
}

AirT1QueueStatus air_t1q_retire(AirT1Queue *q, AirT1Ticket t) {
  if (!owns(q)) return AIR_T1Q_WRONG_OWNER;
  if (q->closed) return AIR_T1Q_CLOSED;
  if (q->applying) return AIR_T1Q_BUSY;
  Binding *b = binding(q, t);
  if (!b) return AIR_T1Q_STALE;
  AirTierEntry *entry = b->entry;
  *b = (Binding){0};
  AirT1Worker *w = &q->worker;
  pthread_mutex_lock(&w->lock);
  for (unsigned i = 0; i < w->cap; ++i)
    if (matches(&w->jobs[i], t)) cancel_job(&w->jobs[i]);
  pthread_mutex_unlock(&w->lock);
  q->applying = 1;
  air_tier_entry_free(entry);
  q->applying = 0;
  return AIR_T1Q_OK;
}

AirT1QueueStatus air_t1q_close(AirT1Queue *q) {
  if (!owns(q)) return AIR_T1Q_WRONG_OWNER;
  if (q->applying) return AIR_T1Q_BUSY;
  if (q->closed) return AIR_T1Q_OK;
  q->closed = 1;
  AirT1Worker *w = &q->worker;
  pthread_mutex_lock(&w->lock);
  w->stopped = 1;
  for (unsigned i = 0; i < w->cap; ++i) cancel_job(&w->jobs[i]);
  pthread_cond_broadcast(&w->available);
  pthread_mutex_unlock(&w->lock);
  q->applying = 1;
  for (unsigned i = 0; i < AIR_T1Q_MAX_ENTRIES; ++i) {
    air_tier_entry_free(q->entries[i].entry);
    q->entries[i] = (Binding){0};
  }
  q->applying = 0;
  return AIR_T1Q_OK;
}

void air_t1q_destroy(AirT1Queue *q) {
  if (!owns(q) || !q->closed || q->applying) return;
  /* After join only. A worker that is still scheduled even if idle may
   * access its subobject; active alone is not a lifetime pin. */
  pthread_cond_destroy(&q->worker.available);
  pthread_mutex_destroy(&q->worker.lock);
  free(q);
}

int air_t1q_worker_take(AirT1Worker *w, AirT1Work *out) {
  if (!w || !out || out->serial) return -1;
  pthread_t me = pthread_self();
  pthread_mutex_lock(&w->lock);
  if ((w->registered && !pthread_equal(w->thread, me)) || w->active) {
    pthread_mutex_unlock(&w->lock);
    return -1;
  }
  w->registered = 1;
  w->thread = me;
  for (;;) {
    if (w->stopped) {
      pthread_mutex_unlock(&w->lock);
      return 0;
    }
    Job *first = NULL;
    for (unsigned i = 0; i < w->cap; ++i) {
      Job *j = &w->jobs[i];
      if (j->state == QUEUED && (!first || j->serial < first->serial)) first = j;
    }
    if (first) {
      *out = (AirT1Work){.snapshot = first->snapshot, .serial = first->serial,
                         .index = (unsigned)(first - w->jobs), .sched_mode = first->sched_mode};
      first->snapshot = (AirFunction){0};
      first->state = RUNNING;
      w->active = 1;
      pthread_mutex_unlock(&w->lock);
      return 1;
    }
    pthread_cond_wait(&w->available, &w->lock);
  }
}

int air_t1q_worker_prepare(AirT1Work *work) {
  if (!work || !work->serial || work->prepared) return 0;
  work->prepared = air_tier1_prepare_body(AIR_TARGET_X64_SYSV, work->sched_mode,
                                          &work->snapshot, &work->body) ? 1 : -1;
  return work->prepared > 0;
}

int air_t1q_worker_complete(AirT1Worker *w, AirT1Work *work) {
  if (!w || !work || !work->serial || work->index >= w->cap) return 0;
  pthread_mutex_lock(&w->lock);
  Job *j = &w->jobs[work->index];
  if (!w->registered || !pthread_equal(w->thread, pthread_self()) || !w->active ||
      j->state != RUNNING || j->serial != work->serial) {
    pthread_mutex_unlock(&w->lock);
    return 0;
  }
  if (j->cancelled || w->stopped) {
    clear_job(j);
  } else {
    j->body = work->body;
    work->body = (AirTier1Body){0};
    j->prepared = work->prepared > 0;
    j->state = READY;
  }
  w->active = 0;
  pthread_mutex_unlock(&w->lock);
  air_function_free(&work->snapshot);
  air_tier1_body_dispose(&work->body);
  *work = (AirT1Work){0};
  return 1;
}
