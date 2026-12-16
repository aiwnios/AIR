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
  pthread_t id;
  assert(!pthread_create(&id, NULL, check_tls, air_e2k_thread()));
  air_e2k_request(air_e2k_thread(), AIR_E2K_EVENT_STOP);
  assert(!pthread_join(id, NULL));
  assert(air_e2k_take_events(air_e2k_thread()) ==
         (AIR_E2K_EVENT_STOP | AIR_E2K_EVENT_INTERRUPT | AIR_E2K_EVENT_PROFILE));
  assert(!air_e2k_take_events(air_e2k_thread()));
  assert(air_e2k_thread()->fs == 10);
  puts("e2k bridge: args, frames, context copy, nested unwind and TLS passed");
  return 0;
}
