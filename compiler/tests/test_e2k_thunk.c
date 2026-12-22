/* Compile with e2k lcc: tests real generated thunks against the C ABI, not
 * a model of one. No Aiwnios process or external shared objects required. */
#define _GNU_SOURCE
#include "../src/e2k_bridge.h"
#include "../src/e2k_thunk.h"

#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static _Alignas(16) uint8_t stacks[2][16384];
static void *inner_thunk;
static uint64_t callback_marker;

static int64_t invoke(void *pc, size_t n, const int64_t *words, int status) {
  AirE2kThread *t = air_e2k_thread();
  AirE2kEntry e;
  size_t depth = t->active ? 1 : 0;
  uintptr_t sp = (uintptr_t)(stacks[depth] + sizeof(stacks[0]));
  assert(air_e2k_entry_begin(&e, t, (uintptr_t)pc, sp, 0,
                            (uintptr_t)air_e2k_guest_leave, n, words));
  int64_t result = air_e2k_gateway(&e);
  assert(air_e2k_entry_end(&e) == status);
  return result;
}

static int64_t eight(int64_t a, int64_t b, int64_t c, int64_t d,
                     int64_t e, int64_t f, int64_t g, int64_t h) {
  return a - 2*b + 3*c - 4*d + 5*e - 6*f + 7*g - 8*h;
}

static int64_t raw(int64_t *args) {
  return eight(args[0], args[1], args[2], args[3],
               args[4], args[5], args[6], args[7]);
}

static double mixed(int64_t a, double b, int64_t c, double d) {
  return (double)a * b + (double)c * d;
}

static void drop(int64_t *args) {
  callback_marker = args[0] + args[1];
}

static int64_t nullary(void) {
  return INT64_C(0x456789abcdef0123);
}

static int64_t callback(int64_t arg) {
  AirE2kThread *t = air_e2k_thread();
  AirE2kEntry *outer = t->active;
  int64_t value = invoke(inner_thunk, 0, NULL, AIR_E2K_ENTRY_DONE);
  assert(outer == t->active && !t->pending.pc);
  return value + arg;
}

static unsigned poll_count;
static void check_poll(AirE2kEntry *e) {
  AirE2kThread *t = air_e2k_thread();
  assert(t->active == e && t->polling == 1 && !t->stop);
  uint64_t bits = air_e2k_take_events(t);
  ++poll_count;
  if (poll_count == 1) {
    assert(bits == AIR_E2K_EVENT_INTERRUPT);
    /* Arrives while handling an interrupt. A nested FFI return must
     * leave this event for the next safepoint, not re-enter the hook. */
    air_e2k_request(t, AIR_E2K_EVENT_PROFILE);
    assert(invoke(inner_thunk, 0, NULL, AIR_E2K_ENTRY_DONE) == nullary());
    assert(t->active == e && t->polling == 1 && poll_count == 1);
    t->fs = 111;
    t->gs = 222;
  } else if (poll_count == 2) {
    assert(bits == AIR_E2K_EVENT_PROFILE && t->fs == 111 && t->gs == 222);
  } else {
    assert(poll_count == 3 && bits == AIR_E2K_EVENT_STOP);
    t->stop = 1;
  }
}

static int64_t escape(void) {
  AirE2kThread *t = air_e2k_thread();
  AirE2kEntry *outer = t->active;
  AirE2kContext saved = {outer->pc, outer->sp, outer->fp, outer->scope, outer->stack_hi};
  int64_t arg = (uintptr_t)&saved;
  assert(!invoke((void *)air_e2k_guest_longjmp, 1, &arg, AIR_E2K_ENTRY_UNWIND));
  assert(t->active == outer && t->pending.pc == saved.pc);
  memset(&saved, 0, sizeof(saved));
  callback_marker = 77; /* Must run before the guest resumes. */
  return -2;
}

static void *make(uint8_t *base, unsigned index, uintptr_t target,
                  unsigned arity, unsigned flags) {
  uint8_t *code = base + 256*index;
  uint64_t gate = (uintptr_t)air_e2k_native_thunk;
  size_t n = air_e2k_thunk(NULL, 0, gate, target, arity, flags);
  assert(n && n <= AIR_E2K_THUNK_MAX && !(n & 7));
  memset(code, 0xa5, 256);
  assert(!air_e2k_thunk(code, n - 1, gate, target, arity, flags));
  for (size_t i = 0; i < 256; ++i)
    assert(code[i] == 0xa5);
  assert(n == air_e2k_thunk(code, 256, gate, target, arity, flags));
  assert(code[n] == 0xa5);
  return code;
}

int main(void) {
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  assert(page >= 4096);
  uint8_t *base = mmap(NULL, page, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(base != MAP_FAILED);
  for (unsigned arity = 0; arity <= 8; ++arity)
    for (unsigned flags = 0; flags < 4; ++flags)
      assert(air_e2k_thunk(NULL, 0, 8, 16, arity, flags));
  assert(!air_e2k_thunk(NULL, 0, 8, 16, 9, 0));
  assert(!air_e2k_thunk(NULL, 0, 8, 16, 1, 4));
  assert(!air_e2k_thunk(NULL, 0, 8, 0, 1, 0));
  assert(!air_e2k_thunk(NULL, 0, 9, 16, 1, 0));
  void *a = make(base, 0, (uintptr_t)eight, 8, 0);
  void *b = make(base, 1, (uintptr_t)raw, 8, AIR_E2K_THUNK_STK);
  void *c = make(base, 2, (uintptr_t)mixed, 4, 0);
  void *d = make(base, 3, (uintptr_t)drop, 2, AIR_E2K_THUNK_STK | AIR_E2K_THUNK_VOID);
  void *e = make(base, 4, (uintptr_t)callback, 1, 0);
  void *f = make(base, 5, (uintptr_t)escape, 0, 0);
  inner_thunk = make(base, 6, (uintptr_t)nullary, 0, 0);
  __builtin___clear_cache((char *)base, (char *)base + page);
  assert(!mprotect(base, page, PROT_READ | PROT_EXEC));
  int64_t args[] = {7, 4, 11, -9, 27, -31, 8, 220};
  int64_t expected = raw(args);
  assert(invoke(a, 8, args, 0) == expected);
  assert(invoke(b, 8, args, 0) == expected);
  assert(!invoke(d, 2, args, 0) && callback_marker == 11);
  assert(invoke(e, 1, args, 0) == nullary() + 7);
  assert(invoke(f, 0, NULL, 0) == 1 && callback_marker == 77);
  assert(!air_e2k_thread()->pending.pc && !air_e2k_thread()->active);
  const double y = 1.25, z = -0.5;
  memcpy(&args[1], &y, sizeof(y));
  memcpy(&args[3], &z, sizeof(z));
  int64_t bits = invoke(c, 4, args, 0);
  double actual;
  memcpy(&actual, &bits, sizeof(actual));
  assert(actual == mixed(7, y, 11, z));
  AirE2kThread *t = air_e2k_thread();
  args[1] = 4;
  args[3] = -9;
  t->poll = check_poll;
  air_e2k_request(t, AIR_E2K_EVENT_INTERRUPT);
  assert(invoke(a, 8, args, 0) == raw(args));
  assert(poll_count == 1 && !t->polling);
  assert(invoke(inner_thunk, 0, NULL, 0) == nullary());
  assert(poll_count == 2 && !t->polling && !air_e2k_take_events(t));
  air_e2k_request(t, AIR_E2K_EVENT_STOP);
  /* Stop in the inner callback must unwind all native frames normally. */
  assert(!invoke(e, 1, args, 0));
  assert(poll_count == 3 && t->stop && !t->polling && !t->active);
  t->poll = NULL;
  t->stop = 0;
  AirE2kTaskContext pad = {0};
  int64_t dest = (uintptr_t)&pad;
  assert(!invoke((void *)air_e2k_guest_task_save, 1, &dest, 0));
  assert(pad.task == t->fs && pad.owner == t->owner && pad.guest.scope);
  assert(pad.guest.pc == (uintptr_t)air_e2k_guest_leave);
  assert(pad.guest.sp == pad.guest.stack_hi && !pad.guest.fp);
#if AIR_E2K_PROFILE
  const AirE2kProfile *p = &t->stats;
  assert(p->entries == 14 && p->callbacks == 4 && p->active_peak == 2);
  assert(p->ffi == 12 && p->depth[0] == 12 && !p->incomplete_walks);
  assert(p->saves == 1 && p->task_saves == 1 && p->jumps == 1);
  assert(p->transfers == 2 && p->propagated == 1 && !p->stale);
  assert(p->polls == 3 && p->stops == 2);
#endif
  assert(!munmap(base, page));
  puts("e2k generated thunks: int64, mixed F64, STK, void, callback, unwind, safepoint and stop passed");
  return 0;
}
