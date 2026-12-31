#undef NDEBUG
#include "air/ir.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static unsigned attempts, fail_on, live;
static void *trial_malloc(size_t n) {
  if (++attempts == fail_on) return NULL;
  void *p = malloc(n);
  assert(p);
  ++live;
  return p;
}
static void trial_free(void *p) {
  if (p) {
    assert(live);
    --live;
    free(p);
  }
}

#define malloc trial_malloc
#define free   trial_free
#include "air/loop_call_tables.h"
#undef malloc
#undef free

static void exercise(unsigned nc, unsigned na, unsigned fail, int commit) {
  const unsigned map[] = {9, 2, 6};
  AirCall calls[3] = {
    {.has_vargc_val = 1, .vargc_val = 2, .is_vararg = 1},
    {.vargc_val = ~0u, .ipra_valid = 1}, {.nargs = 77}
  };
  AirCallArg args[4] = {
    {.val = 1, .is_f64 = 1}, {.val = ~0u},
    {.val = 0, .on_stack = {8, 8}}, {.val = 53}
  };
  AirFunction src = {
    .calls = calls, .ncalls = nc, .callcap = 3,
    .call_args = args, .ncall_args = na, .call_argcap = 4, .nv = 3
  };
  AirFunction trial = src;
  AirCall expected_calls[3], before_calls[3];
  AirCallArg expected_args[4], before_args[4];
  memcpy(expected_calls, calls, sizeof calls);
  memcpy(before_calls, calls, sizeof calls);
  memcpy(expected_args, args, sizeof args);
  memcpy(before_args, args, sizeof args);
  if (nc) expected_calls[0].vargc_val = 6;
  if (na) {
    expected_args[0].val = 2;
    expected_args[2].val = 9;
  }

  attempts = 0;
  fail_on = fail;
  int ok = air_loop_stage_calls(&trial, &src, map);
  unsigned allocations = (nc != 0) +(na != 0);
  assert(ok == (!fail || fail > allocations));
  assert(attempts == (ok ? allocations : fail));
  assert(!memcmp(calls, before_calls, sizeof calls));
  assert(!memcmp(args, before_args, sizeof args));
  assert((trial.calls != src.calls) == (ok && nc));
  assert((trial.call_args != src.call_args) == (ok && na));
  assert(trial.callcap == src.callcap && trial.call_argcap == src.call_argcap);
  assert(live == (ok ? allocations : 0));
  if (ok) {
    assert(!memcmp(trial.calls, expected_calls, nc * sizeof *calls));
    assert(!memcmp(trial.call_args, expected_args, na * sizeof *args));
  }
  if (ok && commit) air_loop_commit_calls(&src, &trial);
  else air_loop_discard_calls(&trial, &src);
  assert(src.calls == calls && trial.calls == calls);
  assert(src.call_args == args && trial.call_args == args && !live);
  assert(!memcmp(calls, ok && commit ? expected_calls : before_calls, sizeof calls));
  assert(!memcmp(args, ok && commit ? expected_args : before_args, sizeof args));
}

int main(void) {
  for (unsigned nc = 0; nc <= 2; nc += 2)
  for (unsigned na = 0; na <= 3; na += 3)
  for (unsigned fail = 0; fail <= 2; ++fail)
  for (int commit = 0; commit <= 1; ++commit) exercise(nc, na, fail, commit);
  return 0;
}
