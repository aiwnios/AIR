#include "e2k_bridge.h"
#include <stdatomic.h>
#include <string.h>

#if UINTPTR_MAX == UINT64_MAX
#define CHECK(type, member, offset) \
  _Static_assert(offsetof(type, member) == (offset), "gateway offset: " #member)
CHECK(AirE2kEntry, thread, AIR_E2K_E_THREAD);
CHECK(AirE2kEntry, scope, AIR_E2K_E_SCOPE);
CHECK(AirE2kEntry, leave, AIR_E2K_E_LEAVE);
CHECK(AirE2kEntry, pc, AIR_E2K_E_PC);
CHECK(AirE2kEntry, sp, AIR_E2K_E_SP);
CHECK(AirE2kEntry, fp, AIR_E2K_E_FP);
CHECK(AirE2kEntry, tail, AIR_E2K_E_TAIL);
CHECK(AirE2kEntry, words, AIR_E2K_E_WORDS);
#if AIR_E2K_LINK_BYPASS
CHECK(AirE2kEntry, sentinel, AIR_E2K_E_SENTINEL);
#endif
CHECK(AirE2kEntry, stack_hi, AIR_E2K_E_STACK_HI);
CHECK(AirE2kEntry, saved_g, AIR_E2K_E_SAVED_G);
CHECK(AirE2kThread, tls[0], AIR_E2K_T_TLS0);
CHECK(AirE2kThread, tls[1], AIR_E2K_T_TLS1);
CHECK(AirE2kThread, fs, AIR_E2K_T_FS);
CHECK(AirE2kThread, gs, AIR_E2K_T_GS);
CHECK(AirE2kThread, pending, AIR_E2K_T_PENDING);
CHECK(AirE2kThread, events, AIR_E2K_T_EVENTS);
CHECK(AirE2kThread, poll, AIR_E2K_T_POLL);
CHECK(AirE2kThread, stop, AIR_E2K_T_STOP);
CHECK(AirE2kThread, polling, AIR_E2K_T_POLLING);
CHECK(AirE2kThread, owner, AIR_E2K_T_OWNER);
#if AIR_E2K_PROFILE
CHECK(AirE2kThread, sample, AIR_E2K_T_SAMPLE);
CHECK(AirE2kThread, stats.saves, AIR_E2K_T_SAVES);
CHECK(AirE2kThread, stats.task_saves, AIR_E2K_T_TASK_SAVES);
CHECK(AirE2kThread, stats.jumps, AIR_E2K_T_JUMPS);
CHECK(AirE2kThread, stats.transfers, AIR_E2K_T_TRANSFERS);
CHECK(AirE2kThread, stats.polls, AIR_E2K_T_POLLS);
CHECK(AirE2kThread, stats.stops, AIR_E2K_T_STOPS);
#endif
CHECK(AirE2kTaskContext, owner, AIR_E2K_TASK_OWNER);
CHECK(AirE2kTaskContext, task, AIR_E2K_TASK_FS);
CHECK(AirE2kContext, pc, AIR_E2K_C_PC);
CHECK(AirE2kContext, sp, AIR_E2K_C_SP);
CHECK(AirE2kContext, fp, AIR_E2K_C_FP);
CHECK(AirE2kContext, scope, AIR_E2K_C_SCOPE);
CHECK(AirE2kContext, stack_hi, AIR_E2K_C_STACK_HI);
CHECK(AirE2kContext, g, AIR_E2K_C_G26);
#undef CHECK
#endif

AirE2kThread *air_e2k_thread(void) {
  static _Thread_local AirE2kThread thread;
  return &thread;
}

void air_e2k_request(AirE2kThread *thread, uint64_t events) {
  __atomic_fetch_or(&thread->events, events, __ATOMIC_RELEASE);
}

uint64_t air_e2k_take_events(AirE2kThread *thread) {
  return __atomic_exchange_n(&thread->events, 0, __ATOMIC_ACQ_REL);
}

/* Stack addresses alone are not activation IDs: C entry wrappers reuse
 * their stack slots. Reserve IDs in batches to avoid a shared cache line
 * on hot callbacks. Nothing on the guest-to-guest path uses an atomic. */
static uint64_t entry_scope(void) {
  static _Atomic uint64_t next = 4096;
  static _Thread_local uint64_t scope;
  if (!(scope & 4095))
    scope = atomic_fetch_add_explicit(&next, 4096, memory_order_relaxed);
  return scope++;
}

#if AIR_E2K_PROFILE
/* Called *before* each external C import, while the guest stack is still
 * live. This counts materialized frames, not leaf functions that never
 * created one. The upper bound and monotone links reject loops and a
 * custom profiling callback's foreign BP. */
static void sample_ffi(AirE2kEntry *e) {
  AirE2kProfile *p = &e->thread->stats;
  ++p->ffi;
  uint64_t fp = e->fp, hi = e->stack_hi, depth = 0;
  if (hi >= e->sp && hi - e->sp > p->ffi_max_stack)
    p->ffi_max_stack = hi - e->sp;
  while (fp) {
    AirE2kFrame frame;
    if ((fp & 15) || fp < e->sp || fp >= hi || hi - fp < sizeof(frame)) {
      ++p->incomplete_walks;
      break;
    }
    memcpy(&frame, (void *)(uintptr_t)fp, sizeof(frame));
    ++depth;
    if (frame.return_pc == e->leave || !frame.caller_fp)
      break;
    if (frame.caller_fp <= fp) {
      ++p->incomplete_walks;
      break;
    }
    fp = frame.caller_fp;
  }
  if (depth > p->ffi_max_depth)
    p->ffi_max_depth = depth;
  ++p->depth[depth < AIR_E2K_DEPTH_LAST ? depth : AIR_E2K_DEPTH_LAST];
}
#define COUNT(t, name) (++(t)->stats.name)
#else
#define COUNT(t, name) ((void)0)
#endif

int air_e2k_entry_begin(AirE2kEntry *entry, AirE2kThread *thread,
                        uint64_t pc, uint64_t sp, uint64_t fp, uint64_t leave,
                        size_t argc, const int64_t *argv) {
  if (!entry || !thread || !pc || !sp || !leave || ((pc | leave) & 7) ||
      ((sp | fp) & 15) || (argc && !argv) || thread->pending.pc)
    return 0;
  for (AirE2kEntry *p = thread->active; p; p = p->parent)
    if (p == entry)
      return 0;
  if (!thread->owner)
    thread->owner = entry_scope();
  size_t n = argc < AIR_E2K_ARG_WORDS ? argc : AIR_E2K_ARG_WORDS;
  *entry = (AirE2kEntry){
    .thread = thread, .scope = entry_scope(), .leave = leave,
    .pc = pc, .sp = sp, .fp = fp, .stack_hi = sp,
#if AIR_E2K_LINK_BYPASS
    .sentinel = {fp, leave},
#endif
    .tail = argc > n ? argv + n : NULL, .parent = thread->active
  };
  entry->native_scope = entry->scope;
  entry->native_top = sp;
  if (n)
    memcpy(entry->words, argv, n * sizeof(*argv));
#if AIR_E2K_PROFILE
  thread->sample = sample_ffi;
  ++thread->stats.entries;
  if (entry->parent)
    ++thread->stats.callbacks;
  uint64_t depth = 1;
  for (AirE2kEntry *p = entry->parent; p; p = p->parent)
    ++depth;
  if (depth > thread->stats.active_peak)
    thread->stats.active_peak = depth;
#endif
  thread->active = entry;
  return 1;
}

int air_e2k_entry_end(AirE2kEntry *entry) {
  if (!entry || !entry->thread || entry->thread->active != entry)
    return AIR_E2K_ENTRY_INVALID;
  AirE2kThread *thread = entry->thread;
  thread->active = entry->parent;
  entry->thread = NULL;
  if (!thread->pending.pc)
    return AIR_E2K_ENTRY_DONE;
  for (AirE2kEntry *p = thread->active; p; p = p->parent)
    if (p->scope == thread->pending.scope) {
      COUNT(thread, propagated);
      return AIR_E2K_ENTRY_UNWIND;
    }
  /* A stale, cross-thread, or otherwise invalid target cannot be resumed.
   * In particular, never turn it into a jump through a native frame. */
  COUNT(thread, stale);
  thread->pending = (AirE2kContext){0};
  return AIR_E2K_ENTRY_INVALID;
}

void air_e2k_make_context(void *dest, uint64_t pc, uint64_t sp) {
  const AirE2kContext ctx = {.pc = pc, .sp = sp, .stack_hi = sp};
  memcpy(dest, &ctx, sizeof(ctx));
}

static int valid_stack(const AirE2kContext *c, uint64_t lo, uint64_t hi) {
  return lo && lo < hi && c->stack_hi == hi && c->sp >= lo && c->sp <= hi &&
         !((c->sp | c->fp | hi) & 15) &&
         (!c->fp || (c->fp >= c->sp && c->fp < hi && hi - c->fp >= 16));
}

static int request_task(AirE2kEntry *e, const void *pad, uint64_t lo, uint64_t hi) {
  if (!e || !e->thread || e->thread->active != e || !pad)
    return 0;
  AirE2kThread *t = e->thread;
  if (t->pending.pc || t->stop || !t->tls[0])
    return 0;
  AirE2kContext c;
  memcpy(&c, pad, sizeof(c));
  if (!c.pc || (c.pc & 7))
    return 0;
  if (c.scope) {
    AirE2kTaskContext saved;
    memcpy(&saved, pad, sizeof(saved));
    if (saved.owner != t->owner || saved.task != t->tls[0])
      return 0;
  }
  /* Reusing an address does not revive an expired native activation. A
   * live ancestor can consume a transfer only after its C callees return.
   * In particular, never attach a new task to a nested callback stack. */
  for (AirE2kEntry *p = e; p; p = p->parent) {
    if (c.stack_hi == p->native_top) {
      if (c.scope != p->native_scope || !valid_stack(&c, p->native_lo, p->native_top))
        return 0;
      p->scope = c.scope;
      t->pending = c;
      return 1;
    }
    if (c.scope == p->native_scope || (p->native_lo && lo < p->native_top && hi > p->native_lo))
      return 0;
  }
  if (!valid_stack(&c, lo, hi))
    return 0;
  if (e->parent) {
    for (AirE2kEntry *p = e->parent; p; p = p->parent)
      if (p->scope == c.scope && p->stack_hi == hi) {
        t->pending = c;
        return 1;
      }
    return 0;
  }
  /* A heap stack may outlive the loader's IET_MAIN that first ran it.
   * Give it a logical scope on the first switch. Reinstall that identity
   * on subsequent switches so its own live exception pads remain valid. */
  if (!c.scope) {
    if (c.sp != hi || c.fp)
      return 0;
    c.scope = entry_scope();
    COUNT(t, fresh);
  } else if (c.scope != e->scope) {
    COUNT(t, rebinds);
  }
  e->scope = c.scope;
  t->pending = c;
  return 1;
}

int air_e2k_task_restore(AirE2kEntry *e, const void *pad, uint64_t lo, uint64_t hi) {
  int ok = request_task(e, pad, lo, hi);
#if AIR_E2K_PROFILE
  if (e && e->thread) {
    if (ok)
      ++e->thread->stats.switches;
    else
      ++e->thread->stats.rejected;
  }
#endif
  return ok;
}

uint64_t air_e2k_caller(const AirE2kEntry *entry, size_t depth,
                        uint64_t stack_lo, uint64_t stack_hi) {
  if (!entry)
    return 0;
  uint64_t pc = entry->pc, fp = entry->fp;
  for (size_t i = 0; i < depth; ++i) {
    AirE2kFrame frame;
    if (!fp || (fp & 15) || fp < stack_lo || fp >= stack_hi ||
        stack_hi - fp < sizeof(frame))
      return 0;
    memcpy(&frame, (const void *)(uintptr_t)fp, sizeof(frame));
    if (frame.return_pc == entry->leave)
      return 0;
    pc = frame.return_pc;
    if (frame.caller_fp <= fp)
      return i + 1 == depth ? pc : 0;
    fp = frame.caller_fp;
  }
  return pc;
}
