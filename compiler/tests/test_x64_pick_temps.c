#undef NDEBUG
/* Scratch temporaries must never alias a pinned register. With the whole
 * preferred caller-saved set pinned, x64_pick_temps falls back to the
 * callee-saved bank and records it for the prologue; with no GPR left it
 * must refuse instead of silently clobbering a pin. */
#include "air/x64_layout.h"
#include <assert.h>

int main(void) {
  static const int ten[10] = {0, 11, 10, 1, 2, 9, 8, 6, 7, 3};
  AirFunction f = {0};
  f.npins = 10;
  for (int i = 0; i < 10; i++) f.pin_regs[i] = ten[i];
  X64Layout L = {0};
  assert(x64_pick_temps(&f, &L));
  unsigned temps[3] = {L.tmp0, L.tmp1, L.tmp2};
  for (int i = 0; i < 3; i++)
    assert(!((L.pinned_mask >> temps[i]) & 1u));
  /* The fallback comes from r12..r15 and is saved by the frame. */
  assert(L.tmp0 == 12 && L.tmp1 == 13 && L.tmp2 == 14);
  assert(L.temp_saved_mask == ((1u << 12) | (1u << 13) | (1u << 14)));

  /* No pins: the preferred order is unchanged and nothing extra is saved. */
  AirFunction g = {0};
  X64Layout M = {0};
  assert(x64_pick_temps(&g, &M));
  assert(M.tmp0 == 0 && M.tmp1 == 11 && M.tmp2 == 10);
  assert(M.temp_saved_mask == 0);

  /* One pinned preference shifts the choice without a callee-saved save. */
  AirFunction h = {0};
  h.npins = 1;
  h.pin_regs[0] = 0;
  X64Layout N = {0};
  assert(x64_pick_temps(&h, &N));
  assert(N.tmp0 == 11 && N.tmp1 == 10 && N.tmp2 == 1);
  assert(N.temp_saved_mask == 0);

  /* All pinnable GPRs reserved: refuse rather than alias a pin. */
  static const int all[14] = {0, 1, 2, 3, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  AirFunction x = {0};
  x.npins = 14;
  for (int i = 0; i < 14; i++) x.pin_regs[i] = all[i];
  X64Layout X = {0};
  assert(!x64_pick_temps(&x, &X));
  return 0;
}
