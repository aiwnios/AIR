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
static inline __attribute__((always_inline)) int forced_loop(int x) {
  int sum = 0;
  for (int j = 0; j < x; ++j) sum += j;
  return sum;
}
static inline __attribute__((always_inline)) int forced_recursive(int x) {
  if (x == 0) return 1;
  return x + forced_recursive(x - 1);
}
static int tiny(int x) { return x * 3 + 1; }
static __attribute__((noinline)) int pinned(int x) { return x + 3; }
static __attribute__((noipa)) int opaque(int x) { return x + 4; }
static int heavy(int x) { int sum = 0; for (int j = 0; j < x; ++j) sum += j; return sum; }
static long volatile_fetch(volatile long *p) { return *p; }
struct cell { unsigned key; };
static unsigned peek(const struct cell *p) { return p->key; }

int test_forced(int *p) { return forced_nested((*p)++) + 1; }
int test_escaping(int x) { return forced_escaping(x); }
int test_loop(int x) { return forced_loop(x); }
int test_recursion(int x) { return forced_recursive(x); }
int test_tiny(int x) { return tiny(x) + 1; }
int test_boundaries(int x) { return pinned(x) + opaque(x) + heavy(x); }
long test_volatile(volatile long *p) { return volatile_fetch(p); }
unsigned test_field(const struct cell *p) { return peek(p); }

int main(void) {
  int x = 5;
  volatile long val = 99L;
  struct cell cell = {1234};
  if (test_forced(&x) != 14 || x != 6) return 1;
  if (test_escaping(33) != 35 || test_loop(5) != 10) return 2;
  if (test_recursion(4) != 11 || test_tiny(5) != 17) return 3;
  if (test_boundaries(5) != 27 || test_volatile(&val) != 99L) return 4;
  if (test_field(&cell) != 1234) return 5;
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
                            ("test_loop", "forced_loop")]:
            assert "@" + callee not in body(fun), (flags, body(fun))
        assert "@forced_recursive" in body("forced_recursive"), flags
        assert ("@tiny" not in body("test_tiny")) == small, flags
        assert ("@peek" not in body("test_field")) == small, flags
        for callee in ("pinned", "opaque", "heavy"):
            assert "@" + callee in body("test_boundaries"), (flags, callee)
        assert "@volatile_fetch" in body("test_volatile"), flags
        sp.run([cc, *flags, src, "-o", exe], check=True)
        sp.run([exe], check=True)

