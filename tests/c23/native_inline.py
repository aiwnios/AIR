#!/usr/bin/env python3
"""Check bounded static C inlining and its value/home semantics."""
import re
import subprocess as sp
import sys
import tempfile
from pathlib import Path

source = r"""
static inline __attribute__((always_inline)) int forced_read(int x) {
  return x + 7;
}
static inline __attribute__((always_inline)) int forced_nested(int x) {
  int adjusted = x + 1;
  return forced_read(adjusted);
}
static inline __attribute__((always_inline)) int forced_escaping(int x) {
  int *p = &x;
  *p += 2;
  return x;
}
static inline __attribute__((always_inline)) int forced_shadowed(int x, int *p) {
  int *home = &x;
  *home += *p;
  { int x = *home + 1; *p = x; }
  return *home + *p;
}
static inline __attribute__((always_inline)) int forced_loop(int x) {
  int sum = 0;
  for (int j = 0; j < x; ++j) sum += j;
  return sum;
}
static inline __attribute__((always_inline)) unsigned long long load_word(const void *p) {
  unsigned long long value;
  __builtin_memcpy(&value, p, sizeof value);
  return value;
}
static inline __attribute__((always_inline)) unsigned char narrow_tail(unsigned x) {
  unsigned value = x;
  if (x & 1) value ^= 3;
  return value + 257u;
}
static inline __attribute__((always_inline)) unsigned early_tail(unsigned x) {
  if (!x) return 7;
  return 256 + narrow_tail(x);
}
static inline __attribute__((always_inline)) int forced_recursive(int x) {
  if (x == 0) return 1;
  return x + forced_recursive(x - 1);
}
static int tiny(int x) { return x * 3 + 1; }
static __attribute__((noinline)) int pinned(int x) { return x + 3; }
static __attribute__((noipa)) int opaque(int x) { return x + 4; }
static int small_loop(int x) { int sum = 0; for (int j = 0; j < x; ++j) sum += j; return sum; }
/* The ordinary body-cost bound must still reject a larger, otherwise
   eligible static scalar helper. Unsigned arithmetic is defined for all x. */
#define MIX x = (x ^ (x >> 7)) * 33u + 17u;
#define MIX4 MIX MIX MIX MIX
static unsigned short_mix(unsigned x) { MIX4 return x; }
static unsigned oversized(unsigned x) { MIX4 MIX4 MIX4 MIX4 return x; }
#undef MIX4
#undef MIX
static long volatile_fetch(volatile long *p) { return *p; }
struct cell { unsigned key; };
static unsigned peek(const struct cell *p) { return p->key; }

int test_forced(int *p) { return forced_nested((*p)++) + 1; }
int test_escaping(int x) { return forced_escaping(x); }
int test_shadowed(int x, int *p) { return forced_shadowed(x, p); }
int test_loop(int x) { return forced_loop(x); }
unsigned long long test_unaligned(const void *p) { return load_word(p) + 1; }
unsigned test_early(unsigned x) { return early_tail(x); }
int test_recursion(int x) { return forced_recursive(x); }
int test_tiny(int x) { return tiny(x) + 1; }
int test_boundaries(int x) { return pinned(x) + opaque(x) + small_loop(x); }
unsigned test_short_mix(unsigned x) { return short_mix(x); }
unsigned test_oversized(unsigned x) { return oversized(x); }
long test_volatile(volatile long *p) { return volatile_fetch(p); }
unsigned test_field(const struct cell *p) { return peek(p); }

int main(void) {
  int x = 5;
  volatile long val = 99L;
  struct cell cell = {1234};
  int state = 3;
  if (test_shadowed(4, &state) != 15 || state != 8) return 8;
  if (test_shadowed(5, &state) != 27 || state != 14) return 9;
  if (test_forced(&x) != 14 || x != 6) return 1;
  if (test_escaping(33) != 35 || test_loop(5) != 10) return 2;
  if (test_recursion(4) != 11 || test_tiny(5) != 17) return 3;
  if (test_boundaries(5) != 27 || test_volatile(&val) != 99L) return 4;
  if (test_field(&cell) != 1234) return 5;
  for (unsigned v = 0; v <= 31; ++v) {
    unsigned expected = v;
    for (unsigned i = 0; i < 16; ++i) {
      expected = (expected ^ (expected >> 7)) * 33u + 17u;
      if (i == 3 && test_short_mix(v) != expected) return 10;
    }
    int n = (int)v;
    if (test_oversized(v) != expected ||
        test_boundaries(n) != 2*n + 7 + n*(n-1)/2) return 10;
  }
  _Alignas(8) unsigned char storage[9] = {0, 1, 2, 3, 4, 5, 6, 7, 8};
  if (test_unaligned(storage + 1) != 0x0807060504030202ULL) return 6;
  if (test_early(0) != 7 || test_early(254) != 511 || test_early(255) != 509) return 7;
  return 0;
}
"""
cc = sys.argv[1]
with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "inline.c"
    ir = src.with_suffix(".cir")
    exe = src.with_suffix(".exe")
    src.write_text(source)
    for flags, small in [
        (["-O0"], False),
        (["-O1"], False),
        (["-O2"], True),
        (["-O3"], True),
        (["-O2", "-fno-inline"], False),
        (["-O2", "-fno-inline-small-functions"], False),
        (["-O0", "-finline-small-functions"], True),
    ]:
        sp.run([cc, *flags, "--emit-cir", "-o", ir, src], check=True)
        text = ir.read_text()

        def body(name):
            m = re.search(r"^function @" + name + r"\([^{}]*\{\n(.*?)^\}", text, re.M | re.S)
            assert m, (flags, name, text)
            return m[1]

        for fun, callee in [("test_forced", "forced_nested"),
                            ("test_forced", "forced_read"),
                            ("test_escaping", "forced_escaping"),
                            ("test_shadowed", "forced_shadowed"),
                            ("test_loop", "forced_loop")]:
            assert "@" + callee not in body(fun), (flags, body(fun))
        # A scalar returned by a sole tail statement stays a value. The
        # memcpy source may be unaligned, but no synthetic join is needed.
        loaded = body("test_unaligned")
        assert "@load_word" not in loaded and "jump " not in loaded, (flags, loaded)
        # Multiple returns still go through the structured inline join.
        early = body("test_early")
        assert "@early_tail" not in early and "@narrow_tail" not in early, (flags, early)
        assert "branch " in early and "jump " in early, (flags, early)
        assert "@forced_recursive" in body("forced_recursive"), flags
        assert ("@tiny" not in body("test_tiny")) == small, flags
        assert ("@peek" not in body("test_field")) == small, flags
        # Ordinary inlining includes bounded structured loops now; the
        # old triangular helper is small. Keep real rejection controls.
        assert ("@small_loop" not in body("test_boundaries")) == small, flags
        assert ("@short_mix" not in body("test_short_mix")) == small, flags
        assert "@oversized" in body("test_oversized"), flags
        for callee in ("pinned", "opaque"):
            assert "@" + callee in body("test_boundaries"), (flags, callee)
        assert "@volatile_fetch" in body("test_volatile"), flags
        sp.run([cc, *flags, src, "-o", exe], check=True)
        sp.run([exe], check=True)

