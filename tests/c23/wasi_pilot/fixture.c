/* Freestanding C23 fixture for the Wasm-hosted AIRcc WASI pilot.
 * Exercises target-ABI predefines, internal & external function calls,
 * conditional branches, loops, and a global counter without host headers. */

#if !defined(__x86_64__) || !defined(__LP64__) || !defined(__ELF__)
#error "Expected x86-64 LP64 ELF target predefines from WASI-hosted airc23-fe"
#endif

_Static_assert(sizeof(long) == 8, "x86-64 SysV LP64 long must be 8 bytes");
_Static_assert(sizeof(void *) == 8, "x86-64 SysV LP64 pointer must be 8 bytes");

extern int air_pilot_host_bias(int x);

int air_pilot_calls = 0;

static int mix_step(int acc, int idx) {
  if ((idx & 1) == 0) {
    return acc + idx * 3 + 1;
  } else if ((idx % 3) == 0) {
    return acc - idx;
  } else {
    return acc ^ (idx * 5);
  }
}

int air_pilot_adjust(int x) {
  int v = x;
  if (v < 0) {
    v = -v + 7;
  } else if (v > 50) {
    v = v / 2 + 11;
  } else {
    v = v * 2 + 3;
  }
  return v;
}

int air_pilot_eval(int n, int seed) {
  air_pilot_calls = air_pilot_calls + 1;
  int acc = air_pilot_adjust(seed);
  if (n <= 0) {
    return acc + air_pilot_host_bias(seed);
  }
  for (int i = 0; i < n; ++i) {
    acc = mix_step(acc, i);
  }
  int tail = n;
  while (tail > 0) {
    acc += (tail & 3);
    tail -= 2;
  }
  return acc + air_pilot_host_bias(acc & 15);
}
