/* Freestanding ordinary arithmetic fixture for the WASI-hosted aircc driver.
 * Exercises target predefines, internal & external calls, branches, loops,
 * and mutable global state with zero host headers. */

#if !defined(__x86_64__) || !defined(__LP64__) || !defined(__ELF__)
#error "Expected x86-64 LP64 ELF target predefines from WASI-hosted aircc"
#endif

#ifndef DRIVER_BONUS
#define DRIVER_BONUS 0
#endif

_Static_assert(sizeof(long) == 8, "x86-64 SysV LP64 long must be 8 bytes");
_Static_assert(sizeof(void *) == 8, "x86-64 SysV LP64 pointer must be 8 bytes");

extern int driver_host_scale(int value);

int driver_invocations = 0;

static int step_fold(int acc, int idx) {
  if ((idx & 1) == 0) {
    return acc + idx * 5 + 3;
  } else if ((idx % 3) == 0) {
    return acc - (idx * 2);
  } else {
    return (acc ^ (idx * 7)) + 1;
  }
}

int driver_clamp_arith(int x) {
  if (x < -20) {
    return -x + 13;
  } else if (x > 40) {
    return (x / 2) + 9;
  }
  return x * 3 - 4;
}

int driver_compute(int count, int seed) {
  driver_invocations = driver_invocations + 1;
  int acc = driver_clamp_arith(seed) + DRIVER_BONUS;
  if (count <= 0) {
    return acc + driver_host_scale(seed);
  }
  for (int i = 0; i < count; ++i) {
    acc = step_fold(acc, i);
  }
  int rem = count;
  while (rem > 0) {
    acc += (rem & 7) - 1;
    rem -= 3;
  }
  return acc + driver_host_scale(acc & 31);
}
