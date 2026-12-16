#include "../src/e2k_bridge.h"

#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static void check_args(void) {
  AirE2kThread t = {0};
  AirE2kEntry e;
  int64_t args[10] = { -9, 0, 3, 5, 6, 7, 42, INT64_MIN, 93, -100 };
  for (size_t count = 0; count <= 10; ++count) {
    assert(air_e2k_entry_begin(&e, &t, 8, 1024, 0, 16, count, count ? args : NULL));
    assert(e.thread == &t && e.scope && t.active == &e && !e.parent);
    for (size_t i = 0; i < 8; ++i)
      assert(e.words[i] == (count > i ? args[i] : 0));
    assert(e.tail == (count > 8 ? &args[8] : NULL));
    assert(air_e2k_entry_end(&e) == AIR_E2K_ENTRY_DONE && !t.active);
    assert(air_e2k_entry_end(&e) == AIR_E2K_ENTRY_INVALID);
  }
  assert(!air_e2k_entry_begin(&e, &t, 0, 16, 0, 16, 0, NULL));
  assert(!air_e2k_entry_begin(&e, &t, 9, 16, 0, 16, 0, NULL));
  assert(!air_e2k_entry_begin(&e, &t, 8, 8, 0, 16, 0, NULL));
  assert(!air_e2k_entry_begin(&e, &t, 8, 16, 8, 16, 0, NULL));
  assert(!air_e2k_entry_begin(&e, &t, 8, 16, 0, 16, 1, NULL));
  assert(!t.active);
}

static void check_callbacks(void) {
  AirE2kThread *t = air_e2k_thread();
  AirE2kEntry outer, mid, inner;
  int64_t args[] = {7, 8};
  assert(air_e2k_entry_begin(&outer, t, 8, 0x4000, 0, 16, 2, args));
  t->fs = 5;
  t->gs = 6;
  uint64_t old_scope = outer.scope;
  assert(air_e2k_entry_begin(&mid, t, 24, 0x3000, 0, 16, 0, NULL));
  assert(air_e2k_entry_begin(&inner, t, 32, 0x2000, 0, 16, 0, NULL));
  assert(!air_e2k_entry_begin(&outer, t, 8, 0x1000, 0, 16, 0, NULL));
  assert(air_e2k_entry_end(&outer) == AIR_E2K_ENTRY_INVALID);
  assert(t->active == &inner && inner.parent == &mid && mid.parent == &outer);
  t->fs = 10;
  t->pending = (AirE2kContext){40, 0x3e00, 0x3ff0, outer.scope, 0x4000};
  assert(air_e2k_entry_end(&inner) == AIR_E2K_ENTRY_UNWIND);
  assert(!air_e2k_entry_begin(&inner, t, 8, 0x2000, 0, 16, 0, NULL));
  assert(air_e2k_entry_end(&mid) == AIR_E2K_ENTRY_UNWIND);
  assert(t->active == &outer && t->pending.pc == 40 && t->fs == 10 && t->gs == 6);
  assert(outer.words[0] == 7 && outer.words[1] == 8);
  t->pending.pc = 0; /* Normally consumed in e2k_gateway.S. */
  assert(air_e2k_entry_end(&outer) == AIR_E2K_ENTRY_DONE);
  assert(air_e2k_entry_begin(&outer, t, 8, 0x4000, 0, 16, 0, NULL));
  assert(outer.scope != old_scope);
  t->pending = (AirE2kContext){40, 0x3e00, 0x3ff0, old_scope, 0x4000};
  assert(air_e2k_entry_end(&outer) == AIR_E2K_ENTRY_INVALID);
  assert(!t->pending.pc && !t->active);
}

static void check_frames(void) {
  _Alignas(16) AirE2kFrame frames[3];
  uint64_t lo = (uintptr_t)frames, hi = lo + sizeof(frames);
  AirE2kEntry e = {.pc = 8, .fp = lo, .leave = 64};
  frames[0] = (AirE2kFrame){lo + 16, 16};
  frames[1] = (AirE2kFrame){lo + 32, 24};
  frames[2] = (AirE2kFrame){0, 64};
#if AIR_E2K_PROFILE
  AirE2kThread t = {0};
  AirE2kEntry sample;
  assert(air_e2k_entry_begin(&sample, &t, 8, hi, 0, 64, 0, NULL));
  sample.sp = sample.fp = lo;
  t.sample(&sample);
  assert(t.stats.ffi == 1 && t.stats.depth[3] == 1);
  assert(t.stats.ffi_max_depth == 3 && t.stats.ffi_max_stack == sizeof(frames));
  sample.fp = lo - 16;
  t.sample(&sample);
  assert(t.stats.ffi == 2 && t.stats.incomplete_walks == 1 && t.stats.depth[0] == 1);
  assert(air_e2k_entry_end(&sample) == AIR_E2K_ENTRY_DONE);
#endif
  assert(air_e2k_caller(&e, 0, lo, hi) == 8);
  assert(air_e2k_caller(&e, 1, lo, hi) == 16);
  assert(air_e2k_caller(&e, 2, lo, hi) == 24);
  assert(!air_e2k_caller(&e, 3, lo, hi));
  assert(!air_e2k_caller(&e, 1, lo, lo + 15));
  assert(!air_e2k_caller(&e, 1, lo + 16, hi));
  frames[1].caller_fp = lo;
  assert(!air_e2k_caller(&e, SIZE_MAX, lo, hi));
  e.fp = UINT64_MAX - 15;
  assert(!air_e2k_caller(&e, 1, lo, UINT64_MAX));
  e.fp = lo + 1;
  assert(!air_e2k_caller(&e, 1, lo, hi));
}

static void check_tasks(void) {
  AirE2kThread t = {.fs = 111};
  AirE2kEntry e, child;
  AirE2kTaskContext root, park;
  assert(air_e2k_entry_begin(&e, &t, 8, 0x3000, 0, 16, 0, NULL));
  e.native_lo = 0x2000;
  root = (AirE2kTaskContext){{24, 0x2f00, 0x2f80, e.scope, 0x3000}, t.owner, t.fs};
  t.fs = 222;
  memset(&park, 0xff, sizeof(park)); /* only the base pad exists on a fresh task */
  air_e2k_make_context(&park, 32, 0x8000);
  assert(!air_e2k_task_restore(&e, &park, 0, 0x8000));
  assert(!air_e2k_task_restore(&e, &park, 0x1000, 0x8000)); /* overlaps root */
  assert(!air_e2k_task_restore(&e, &park, 0x7000, 0x8010));
  assert(air_e2k_task_restore(&e, &park, 0x7000, 0x8000));
  assert(t.pending.scope == e.scope && e.scope != e.native_scope);
  uint64_t task_scope = e.scope;
  assert(!air_e2k_task_restore(&e, &park, 0x7000, 0x8000)); /* already pending */
  e.stack_hi = t.pending.stack_hi;
  t.pending.pc = 0; /* model the gateway's same-scope CT */
  park = (AirE2kTaskContext){{40, 0x7f20, 0x7f30, task_scope, 0x8000}, t.owner, t.fs};

  /* A callback may unwind to a live task, never to an unrelated one. */
  assert(air_e2k_entry_begin(&child, &t, 8, 0x5000, 0, 16, 0, NULL));
  child.native_lo = 0x4000;
  AirE2kTaskContext unrelated = park;
  unrelated.guest.scope++;
  assert(!air_e2k_task_restore(&child, &unrelated, 0x7000, 0x8000));
  assert(air_e2k_task_restore(&child, &park, 0x7000, 0x8000));
  assert(air_e2k_entry_end(&child) == AIR_E2K_ENTRY_UNWIND);
  assert(t.pending.scope == task_scope);
  t.pending.pc = 0;
  t.fs = 111;
  assert(air_e2k_task_restore(&e, &root, 0, 0));
  assert(e.scope == e.native_scope && t.pending.scope == root.guest.scope);
  t.pending.pc = 0;
  assert(air_e2k_entry_end(&e) == AIR_E2K_ENTRY_DONE);

  /* The loader reuses the same entry and mapping. The old native scope
   * expired, but the live heap task remains resumable on its own thread. */
  assert(air_e2k_entry_begin(&e, &t, 8, 0x3000, 0, 16, 0, NULL));
  e.native_lo = 0x2000;
  assert(!air_e2k_task_restore(&e, &root, 0x2000, 0x3000));
  assert(!air_e2k_task_restore(&e, &park, 0x7000, 0x8000)); /* wrong Fs */
  t.fs = 222;
  park.owner++;
  assert(!air_e2k_task_restore(&e, &park, 0x7000, 0x8000));
  park.owner--;
  park.guest.fp = 0x8010;
  assert(!air_e2k_task_restore(&e, &park, 0x7000, 0x8000));
  park.guest.fp = 0x7f30;
  assert(!air_e2k_task_restore(&e, &park, 0x7f40, 0x8000));
  assert(air_e2k_task_restore(&e, &park, 0x7000, 0x8000));
  assert(e.scope == task_scope && t.pending.scope == task_scope);
#if AIR_E2K_PROFILE
  assert(t.stats.switches == 4 && t.stats.fresh == 1 && t.stats.rebinds == 1);
  assert(t.stats.rejected == 10 && t.stats.propagated == 1);
#endif
  t.pending.pc = 0;
  assert(air_e2k_entry_end(&e) == AIR_E2K_ENTRY_DONE);
}

static void *check_tls(void *parent) {
  AirE2kThread *t = air_e2k_thread();
  assert(t != parent && t->fs == 0 && t->gs == 0 && !t->active);
  t->fs = 99;
  air_e2k_request(parent, AIR_E2K_EVENT_INTERRUPT | AIR_E2K_EVENT_PROFILE);
  assert(!air_e2k_take_events(t));
  return NULL;
}

int main(void) {
  unsigned char pad[2048], copy[2048];
  AirE2kContext ctx;
  memset(pad, 0xff, sizeof(pad));
  air_e2k_make_context(pad, 0x888, 0x1000);
  memcpy(copy, pad, sizeof(copy));
  memset(pad, 0, sizeof(pad));
  memcpy(&ctx, copy, sizeof(ctx));
  assert(ctx.pc == 0x888 && ctx.sp == 0x1000 && !ctx.fp && !ctx.scope);
  assert(ctx.stack_hi == 0x1000);
  assert(copy[sizeof(ctx)] == 0xff);
  check_args();
  check_frames();
  check_callbacks();
  check_tasks();
  pthread_t id;
  assert(!pthread_create(&id, NULL, check_tls, air_e2k_thread()));
  air_e2k_request(air_e2k_thread(), AIR_E2K_EVENT_STOP);
  assert(!pthread_join(id, NULL));
  assert(air_e2k_take_events(air_e2k_thread()) ==
         (AIR_E2K_EVENT_STOP | AIR_E2K_EVENT_INTERRUPT | AIR_E2K_EVENT_PROFILE));
  assert(!air_e2k_take_events(air_e2k_thread()));
  assert(air_e2k_thread()->fs == 10);
  puts("e2k bridge: args, frames, context copy, nested unwind, task ownership and TLS passed");
  return 0;
}
