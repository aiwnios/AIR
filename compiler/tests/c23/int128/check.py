#!/usr/bin/env python3
"""End-to-end __int128 / unsigned __int128 checks against the host compiler.

Covers the GCC-compatible __int128_t/__uint128_t aliases, arithmetic,
bitwise operations, shifts, signed division and right shift, conversions,
and the SysV argument/return ABI (including variadics and aggregates).
"""
import subprocess as sp
import sys
import tempfile
from pathlib import Path

ARITH = r'''
#include <stdio.h>
typedef unsigned __int128 u128;
typedef __int128 i128;
static void pu(const char *tag, u128 x) {
  printf("%s %016llx%016llx\n", tag,
         (unsigned long long)(x >> 64), (unsigned long long)x);
}
static void pi(const char *tag, i128 x) { pu(tag, (u128)x); }
static u128 vals[] = {
  0, 1, 2, 0xffffffffffffffffULL, ((u128)1) << 64, (((u128)1) << 64) - 1,
  (((u128)1) << 127) | 1, ~(u128)0,
  ((u128)0x123456789abcdef0) << 64 | 0xfedcba9876543210,
};
static u128 mix(u128 a, u128 b) {
  u128 r = a;
  r += b; pu("add", r); r -= b / 3; pu("sub", r); r *= b | 1; pu("mul", r);
  r /= (b | 1); pu("div", r); r %= (b | 7); pu("mod", r);
  r <<= (unsigned)(b & 63); pu("shl", r); r >>= (unsigned)(b & 63); pu("shr", r);
  r ^= b; r &= ~b; r |= a; pu("bits", r);
  return r;
}
int main(void) {
  for (unsigned i = 0; i < sizeof(vals) / sizeof(*vals); ++i)
    for (unsigned j = 0; j < sizeof(vals) / sizeof(*vals); ++j) {
      pu("lt", (u128)(vals[i] < vals[j]));
      (void)mix(vals[i], vals[j] ^ 1);
    }
  i128 s = (i128)vals[7];
  pi("sdiv", s / 3); pi("smod", s % 7); pi("sshr", s >> 70); pi("sshl", s << 70);
  pi("scmp", (i128)(s < 0));
  double d = (double)(((u128)1) << 100);
  printf("f64 %.17g\n", d);
  pu("back", (u128)d);
  printf("trunc %lld\n", (long long)((((u128)1) << 90)));
  return 0;
}
'''

ABI = r'''
#include <stdio.h>
#include <stdarg.h>
typedef unsigned __int128 u128;
typedef __int128 i128;
static void pu(const char *tag, u128 x) {
  printf("%s %016llx%016llx\n", tag,
         (unsigned long long)(x >> 64), (unsigned long long)x);
}
u128 f0(u128 a) { return a * 3 + 1; }
u128 f1(int a, u128 b, long c) { return b + a + c; }
u128 f2(double a, u128 b, float c, u128 d) { return b + d + (u128)a + (u128)c; }
u128 f3(u128 a, u128 b, u128 c, u128 d, u128 e, u128 f, u128 g) {
  return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 + g * 7;
}
struct S { u128 a; char tag; u128 b; };
u128 fs(struct S s) { return s.a + s.b + s.tag; }
struct S rs(int k) { struct S s = {(u128)k, 7, ((u128)k) << 64}; return s; }
u128 vsum(int n, ...) {
  va_list ap; va_start(ap, n);
  u128 r = 0; while (n--) r += va_arg(ap, u128);
  va_end(ap); return r;
}
i128 sret(i128 a, i128 b) { return a - b; }
int main(void) {
  u128 x = ((u128)0x1234) << 64 | 0x5678;
  pu("f0", f0(x));
  pu("f1", f1(3, x, 5));
  pu("f2", f2(1.5, x, 2.5, x + 1));
  pu("f3", f3(x, 1, 2, 3, 4, 5, 6));
  struct S s = {x, 9, x + 2};
  pu("fs", fs(s));
  struct S r = rs(5);
  pu("rs.a", r.a); pu("rs.b", r.b);
  pu("vsum", vsum(3, x, x + 1, x + 2));
  pu("sret", (u128)sret(-(((i128)1) << 99), 3));
  return 0;
}
'''

ALIAS = r'''
typedef __uint128_t u128;
typedef __int128_t i128;
_Static_assert(sizeof(u128) == 16 && sizeof(i128) == 16, "alias size");
_Static_assert(_Alignof(u128) == 16, "alias alignment");
int main(void) {
  u128 u = (u128)1 << 100;
  i128 s = -(i128)u;
  if ((u >> 100) != 1 || s >= 0) return 1;
  if ((__uint128_t)-1 != ~(u128)0) return 2;
  if ((__int128_t)-1 != (i128)-1) return 3;
  return 0;
}
'''

ATOMIC = r'''
#include <stdio.h>
typedef unsigned __int128 u128;
_Atomic u128 a = 1;
static void p(const char *tag, u128 x) {
  printf("%s %016llx%016llx\n", tag,
         (unsigned long long)(x >> 64), (unsigned long long)x);
}
int main(void) {
  u128 v = a;
  p("init", v);
  a = ((u128)3) << 64 | 5;
  v = a; p("stored", v);
  u128 old = __atomic_exchange_n(&a, 7, __ATOMIC_SEQ_CST);
  p("xchg_old", old);
  u128 e = 7;
  int ok = __atomic_compare_exchange_n(&a, &e, 9, 0,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
  printf("cas ok=%d exp=%016llx%016llx\n", ok,
         (unsigned long long)(e >> 64), (unsigned long long)e);
  old = __atomic_fetch_add(&a, ((u128)1) << 64, __ATOMIC_SEQ_CST);
  p("fadd_old", old); v = a; p("after", v);
  old = __atomic_fetch_sub(&a, 2, __ATOMIC_SEQ_CST);
  p("fsub_old", old);
  old = __atomic_fetch_and(&a, ((u128)-1) << 1, __ATOMIC_SEQ_CST);
  p("fand_old", old); v = a; p("after_and", v);
  old = __atomic_fetch_or(&a, 1, __ATOMIC_SEQ_CST);
  p("for_old", old);
  old = __atomic_fetch_xor(&a, 3, __ATOMIC_SEQ_CST);
  p("fxor_old", old); v = a; p("final", v);
  return 0;
}
'''

BITFIELD = r'''
#include <stdio.h>
typedef unsigned __int128 u128;
typedef __int128 i128;
static void pu(const char *tag, u128 x) {
  printf("%s %016llx%016llx\n", tag,
         (unsigned long long)(x >> 64), (unsigned long long)x);
}
static void pi(const char *tag, i128 x) { pu(tag, (u128)x); }
struct A { unsigned __int128 a:100; unsigned __int128 b:28; };
struct B { unsigned long long x:40; unsigned __int128 y:100; };
struct C { signed __int128 s:127; unsigned __int128 u:1; };
struct D { unsigned __int128 p:70; unsigned long long q:58; unsigned __int128 r:64; };
struct E { unsigned char c; unsigned __int128 v:120; };
union U { unsigned __int128 all; struct { unsigned __int128 lo:65, hi:63; } parts; };
int main(void) {
  struct A a = {0};
  a.a = ((u128)0x123456789abcdef0) << 32 | 0xdeadbeef; a.b = 0xa5a5a5a;
  pu("A.a", a.a); pu("A.b", a.b);
  struct B b = {0};
  b.x = 0x123456789aULL; b.y = (((u128)1) << 99) | 0x55;
  pu("B.x", b.x); pu("B.y", b.y);
  struct C c = {0};
  c.s = -(i128)(((u128)1) << 120); c.u = 1;
  pi("C.s", c.s); pu("C.u", c.u);
  struct D d = {0};
  d.p = ((u128)1) << 69; d.q = 0x3ffffffffULL; d.r = ~(unsigned long long)0;
  pu("D.p", d.p); pu("D.q", d.q); pu("D.r", d.r);
  struct E e = {0};
  e.c = 0xAB; e.v = ~((u128)0) >> 8;
  pu("E.c", e.c); pu("E.v", e.v);
  union U u; u.all = ~((u128)0);
  pu("U.lo", u.parts.lo); pu("U.hi", u.parts.hi);
  u.parts.lo = 0; pu("U.all", u.all);
  struct A2 { unsigned __int128 a:60; unsigned __int128 b:68; } a2 = {0};
  a2.a = ~((u128)0); a2.b = ((u128)0xdead) << 60;
  pu("A2.a", a2.a); pu("A2.b", a2.b);
  a2.a = 0; pu("A2.a0", a2.a); pu("A2.b2", a2.b);
  return 0;
}
'''

LITERAL = 'unsigned __int128 x = 18446744073709551616;\nint main(void) { return (int)(x >> 64); }\n'


def invoke(argv):
    return sp.run(argv, capture_output=True, text=True, timeout=180)


def build_and_run(cc, source, output, opt, extra=()):
    p = invoke([cc, "-std=gnu11", opt, str(source), "-o", str(output), *extra])
    if p.returncode:
        raise SystemExit(f"{cc} {opt} failed for {source.name}:\n{p.stderr}")
    r = invoke([str(output)])
    if r.returncode:
        raise SystemExit(f"{cc} {opt} {source.name} exited {r.returncode}")
    return r.stdout


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: check.py AIRCC HOST_CC")
    aircc, host = sys.argv[1], sys.argv[2]
    probe = invoke([host, "-dM", "-E", "-x", "c", "/dev/null"])
    if "__SIZEOF_INT128__" not in probe.stdout:
        return 77
    with tempfile.TemporaryDirectory(prefix="air-int128-") as work:
        d = Path(work)
        for name, text in (("arith", ARITH), ("abi", ABI), ("alias", ALIAS),
                           ("atomic", ATOMIC), ("bitfield", BITFIELD)):
            src = d / f"{name}.c"
            src.write_text(text)
            for opt in ("-O0", "-O2"):
                air = build_and_run(aircc, src, d / f"{name}-air{opt}", opt)
                ref = build_and_run(host, src, d / f"{name}-host{opt}", opt,
                                    ("-latomic",))
                if air != ref:
                    raise SystemExit(f"{name} {opt}: AIRcc output differs from {host}:\n"
                                     f"--- host\n{ref}\n--- aircc\n{air}")
        src = d / "literal.c"
        src.write_text(LITERAL)
        p = invoke([aircc, "-std=gnu11", "-c", str(src), "-o", str(d / "literal.o")])
        if p.returncode == 0 or "integer literal exceeds standard integer range" not in p.stderr:
            raise SystemExit(f"128-bit literal diagnostic changed: rc={p.returncode} {p.stderr!r}")
    print("__int128 aliases, arithmetic, conversions and ABI match the host compiler")
    return 0


if __name__ == "__main__":
    sys.exit(main())
