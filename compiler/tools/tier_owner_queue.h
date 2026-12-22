#ifndef AIR_TOOLS_TIER_OWNER_QUEUE_H
#define AIR_TOOLS_TIER_OWNER_QUEUE_H

/* Linux x86-64 cooperative-host prototype, not an installed API.
 * Bind/submit/install/retire/close run only on the creating pthread. The host
 * supplies a real safe point (no concurrent entry mutation/promotion during
 * snapshot or install, and no callers left at retirement). The worker never
 * owns entries, executable mappings, or any host callback. */
#include "../src/tier_prepare.h"

enum { AIR_T1Q_MAX_WORK = 4, AIR_T1Q_MAX_ENTRIES = 16 };

typedef struct AirT1Queue AirT1Queue;
typedef struct AirT1Worker AirT1Worker;
typedef struct { uint64_t generation; unsigned slot; } AirT1Ticket;

typedef enum {
  AIR_T1Q_OK, AIR_T1Q_WAITING, AIR_T1Q_DUPLICATE, AIR_T1Q_FULL, AIR_T1Q_STALE,
  AIR_T1Q_WRONG_OWNER, AIR_T1Q_CLOSED, AIR_T1Q_INELIGIBLE, AIR_T1Q_FAILED,
  AIR_T1Q_SUPERSEDED, AIR_T1Q_BUSY,
} AirT1QueueStatus;

typedef struct {
  AirFunction snapshot;
  AirTier1Body body;
  uint64_t serial;
  unsigned index;
  int sched_mode;
  int prepared;
} AirT1Work;

AirT1Queue *air_t1q_create(unsigned capacity);
AirT1Worker *air_t1q_worker(AirT1Queue *q);

/* Bind takes ownership only on success. Retire invalidates all work for this
 * generation and frees its entry via its owner (after callers quiesce). */
AirT1QueueStatus air_t1q_bind(AirT1Queue *q, unsigned slot, AirTierEntry *entry,
                              AirT1Ticket *out);
AirT1QueueStatus air_t1q_submit(AirT1Queue *q, AirT1Ticket ticket);
AirT1QueueStatus air_t1q_install(AirT1Queue *q, AirT1Ticket ticket);
AirT1QueueStatus air_t1q_retire(AirT1Queue *q, AirT1Ticket ticket);

/* Close cancels outstanding work and retires all entries without waiting for
 * the worker. Join the worker before calling destroy. */
AirT1QueueStatus air_t1q_close(AirT1Queue *q);
void air_t1q_destroy(AirT1Queue *q);

/* One worker only. Take moves an owned snapshot into a zeroed work object:
 * 1 = work, 0 = stopped, -1 = wrong worker or invalid call. Prepare emits
 * bytes without an entry; complete returns or discards ownership. Completing
 * without a prepared body records failure. */
int air_t1q_worker_take(AirT1Worker *w, AirT1Work *out);
int air_t1q_worker_prepare(AirT1Work *work);
int air_t1q_worker_complete(AirT1Worker *w, AirT1Work *work);

#endif
