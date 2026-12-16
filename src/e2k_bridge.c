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
CHECK(AirE2kEntry, stack_hi, AIR_E2K_E_STACK_HI);
CHECK(AirE2kThread, fs, AIR_E2K_T_FS);
CHECK(AirE2kThread, gs, AIR_E2K_T_GS);
CHECK(AirE2kThread, pending, AIR_E2K_T_PENDING);
CHECK(AirE2kThread, events, AIR_E2K_T_EVENTS);
CHECK(AirE2kThread, poll, AIR_E2K_T_POLL);
CHECK(AirE2kThread, stop, AIR_E2K_T_STOP);
CHECK(AirE2kThread, polling, AIR_E2K_T_POLLING);
CHECK(AirE2kContext, pc, AIR_E2K_C_PC);
CHECK(AirE2kContext, sp, AIR_E2K_C_SP);
CHECK(AirE2kContext, fp, AIR_E2K_C_FP);
CHECK(AirE2kContext, scope, AIR_E2K_C_SCOPE);
CHECK(AirE2kContext, stack_hi, AIR_E2K_C_STACK_HI);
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

int air_e2k_entry_begin(AirE2kEntry *entry, AirE2kThread *thread,
                        uint64_t pc, uint64_t sp, uint64_t fp, uint64_t leave,
                        size_t argc, const int64_t *argv) {
  if (!entry || !thread || !pc || !sp || !leave || ((pc | leave) & 7) ||
      ((sp | fp) & 15) || (argc && !argv) || thread->pending.pc)
    return 0;
  for (AirE2kEntry *p = thread->active; p; p = p->parent)
    if (p == entry)
      return 0;
  size_t n = argc < AIR_E2K_ARG_WORDS ? argc : AIR_E2K_ARG_WORDS;
  *entry = (AirE2kEntry){
    .thread = thread, .scope = entry_scope(), .leave = leave,
    .pc = pc, .sp = sp, .fp = fp, .stack_hi = sp,
    .tail = argc > n ? argv + n : NULL, .parent = thread->active
  };
  if (n)
    memcpy(entry->words, argv, n * sizeof(*argv));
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
    if (p->scope == thread->pending.scope)
      return AIR_E2K_ENTRY_UNWIND;
  /* A stale, cross-thread, or otherwise invalid target cannot be resumed.
   * In particular, never turn it into a jump through a native frame. */
  thread->pending = (AirE2kContext){0};
  return AIR_E2K_ENTRY_INVALID;
}

void air_e2k_make_context(void *dest, uint64_t pc, uint64_t sp) {
  const AirE2kContext ctx = {.pc = pc, .sp = sp, .stack_hi = sp};
  memcpy(dest, &ctx, sizeof(ctx));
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
