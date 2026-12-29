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

/* Dense constant returns make a small bounded lookup. A hole, an action
   in an arm or a result wider than a byte must keep ordinary dispatch. */
#define GROUPS case 0: case 4: case 8: case 12: return 255; \
               case 1: case 5: case 9: case 13: return 0; \
               case 2: case 6: case 10: case 14: return 17; \
               case 3: case 7: case 11:
static inline int category(unsigned x) {
  switch (x) { GROUPS case 15: return 128; default: return -1; }
}
int classify(unsigned x) { return category(x); }
int hole(int x) {
  switch (x) { GROUPS case 16: return 128; default: return -1; }
}
int wide(int x) {
  switch (x) { GROUPS case 15: return 256; default: return -1; }
}
int action(int *p) {
  switch ((*p)++) { GROUPS case 15: return ++*p; default: return -1; }
}
int post(int *p) {
  switch ((*p)++) { GROUPS case 15: return 128; default: return -1; }
}
#undef GROUPS
_Bool predicate(int a, int b, int *p) { return a && (b || ++*p); }
_Bool truth(int a, double v) { return a || v; }

#define SEGMENTS(x) \
  if (x >= 1 && x <= 10) return x - 11; \
  if (x >= 9 && x <= 20) return x + 1; \
  if (x >= 200 && x <= 255) return x - 128;
static int segment(unsigned char x) { SEGMENTS(x) return -128; }
static int too_wide(unsigned char x) { SEGMENTS(x) return 128; }
static int observable(volatile unsigned char x) { SEGMENTS(x) return -128; }
#undef SEGMENTS
int single(int x) { return segment(x); }
int segments(int x, int n) {
  for (int i = 0; i < n; ++i) {
    int v = x & 255;
    int want = v >= 1 && v <= 10 ? v - 11 :
               v >= 11 && v <= 20 ? v + 1 : v >= 200 ? v - 128 : -128;
    int a = segment(x++);
    if (a != want || segment(v) != want || (x & 255) != ((v + 1) & 255)) return 1;
  }
  return 0;
}
int rejected(int x, int n) {
  int sum = 0;
  while (n--) sum += too_wide(x) + observable(x);
  return sum;
}

int main(void) {
  if (segments(-512, 1024) || rejected(77, 3) || single(255) != 127) return 15;
  int values[] = {255, 0, 17, 128};
  for (int i = -1; i <= 16; ++i) {
    int want = i < 0 || i >= 16 ? -1 : values[i % 4];
    int k = i;
    if (classify(i) != want || post(&k) != want || k != i + 1) return 11;
  }
  int k = 15;
  if (hole(15) != -1 || hole(16) != 128 || wide(15) != 256 ||
      action(&k) != 17 || k != 17) return 12;
  k = -1;
  if (predicate(0, 0, &k) || !predicate(1, 2, &k) || k != -1 ||
      predicate(1, 0, &k) || k || !predicate(1, 0, &k) || k != 1) return 13;
  if (truth(0, -0.0) || !truth(0, -0.5) || !truth(2, 0.0)) return 14;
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
        if flags[0] in ("-O2", "-O3"):
            assert body("segments").count("@.Lc23_map.") == (2 if small else 0), flags
            assert text.count("object @.Lc23_map.") == int(small), flags
            assert "@.Lc23_map." not in body("single") + body("rejected"), flags
            for name in ("category", "post"):
                assert "load u8" in body(name) and "switch " not in body(name), body(name)
            for name in ("hole", "wide", "action"):
                assert "switch " in body(name), body(name)
            assert (body("predicate").count("return ") == 3) == small, flags
        assert "@volatile_fetch" in body("test_volatile"), flags
        sp.run([cc, *flags, src, "-o", exe], check=True)
        sp.run([exe], check=True)

