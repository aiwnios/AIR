#!/usr/bin/env python3
"""Mixed AIR/Clang link over 128-bit integer calls, arithmetic, atomics,
variadics and aggregate arguments.

Some units are lowered by AIRcc to LLVM IR and assembled by Clang, the
others go through the native AIR backend; the linked program's output must
match an all-Clang build. The two link combinations swap which side is
LLVM-emitted, so calls cross the boundary in both directions.
"""
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

COMMON = r'''
typedef unsigned __int128 u128;
typedef __int128 i128;
struct S16 { u128 a, b; };
struct M { u128 a; char c; u128 b; };
extern _Atomic u128 shared_word;
'''

UNITS = {
    "air_leaf.c": COMMON + r'''
u128 air_sq(u128 x) { return x * x + 1; }
i128 air_mix(i128 a, double b, u128 c) { return a + (i128)b + (i128)c; }
u128 air_global = ((u128)0x0123456789abcdef) << 64 | 0xfedcba9876543210;
u128 air_vsum(int n, ...) {
    __builtin_va_list ap; __builtin_va_start(ap, n);
    u128 r = 0; while (n--) r += __builtin_va_arg(ap, u128);
    __builtin_va_end(ap); return r;
}
u128 air_aggdef(struct S16 s, struct M m) {
    return s.a * s.b + m.a - m.b + (u128)m.c;
}
u128 air_atomic(u128 v) {
    _Atomic u128 *p = &shared_word;
    shared_word = v;                  /* C11 atomic store */
    u128 seen = shared_word;          /* C11 atomic load */
    u128 old = __atomic_fetch_add((u128 *)p, v, __ATOMIC_SEQ_CST);
    u128 expected = old;
    __atomic_compare_exchange_n((u128 *)p, &expected, v, 0,
                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return seen + old + expected;
}
''',
    "clang_leaf.c": COMMON + r'''
u128 clang_halve(u128 x) { return x >> 1; }
double clang_scale(u128 x, double k) { return (double)(x >> 64) * k; }
extern u128 air_global;
u128 clang_read_global(void) { return air_global; }
u128 clang_vsum(int n, ...) {
    __builtin_va_list ap; __builtin_va_start(ap, n);
    u128 r = 0; while (n--) r += __builtin_va_arg(ap, u128);
    __builtin_va_end(ap); return r;
}
u128 clang_aggdef(struct S16 s, struct M m) {
    return s.a * s.b + m.a - m.b + (u128)m.c;
}
u128 clang_atomic(u128 v) {
    _Atomic u128 *p = &shared_word;
    shared_word = v;
    u128 seen = shared_word;
    u128 old = __atomic_fetch_add((u128 *)p, v, __ATOMIC_SEQ_CST);
    u128 expected = old;
    __atomic_compare_exchange_n((u128 *)p, &expected, v, 0,
                                __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return seen + old + expected;
}
''',
    "air_entry.c": COMMON + r'''
extern u128 clang_halve(u128), clang_vsum(int, ...), clang_atomic(u128);
extern double clang_scale(u128, double);
extern u128 clang_aggdef(struct S16, struct M);
extern u128 host_agg(struct S16, struct M);
u128 air_entry(u128 x) { return clang_halve(x) + 3; }
double air_fp(u128 x, double k) { return clang_scale(x, k) + 0.5; }
u128 air_variadic(u128 x) { return clang_vsum(3, x, x + 1, x + 2); }
u128 air_aggregate(u128 a, u128 b) {
    struct S16 s = {a, b}; struct M m = {a, 1, b};
    return host_agg(s, m);
}
u128 air_atomics(u128 x) { return clang_atomic(x); }
u128 air_aggregate_def(u128 a, u128 b) {
    struct S16 s = {a, b}; struct M m = {a, 1, b};
    return clang_aggdef(s, m);
}
''',
    "clang_entry.c": COMMON + r'''
extern u128 air_sq(u128), air_vsum(int, ...), air_atomic(u128);
extern i128 air_mix(i128, double, u128);
extern u128 air_aggdef(struct S16, struct M);
extern u128 air_global, host_agg(struct S16, struct M);
u128 clang_entry(u128 x) { return air_sq(x) ^ air_global; }
i128 clang_mix(i128 a, double b, u128 c) { return air_mix(a, b, c) + 1; }
u128 clang_global(void) { return air_global; }
u128 clang_variadic(u128 x) { return air_vsum(3, x, x + 1, x + 2); }
u128 clang_aggregate(u128 a, u128 b) {
    struct S16 s = {a, b}; struct M m = {a, 1, b};
    return host_agg(s, m);
}
u128 clang_atomics(u128 x) { return air_atomic(x); }
u128 clang_aggregate_def(u128 a, u128 b) {
    struct S16 s = {a, b}; struct M m = {a, 1, b};
    return air_aggdef(s, m);
}
''',
    "main.c": COMMON + r'''
#include <stdio.h>
extern u128 air_entry(u128), clang_entry(u128), clang_global(void);
extern double air_fp(u128, double);
extern i128 clang_mix(i128, double, u128);
extern u128 air_variadic(u128), clang_variadic(u128);
extern u128 air_aggregate(u128, u128), clang_aggregate(u128, u128);
extern u128 air_atomics(u128), clang_atomics(u128);
extern u128 air_aggregate_def(u128, u128), clang_aggregate_def(u128, u128);
_Atomic u128 shared_word = 1;
u128 host_agg(struct S16 s, struct M m) { return s.a + s.b + m.a + m.b + (u128)m.c; }
static void pu(const char *tag, u128 x) {
    printf("%s %016llx%016llx\n", tag,
           (unsigned long long)(x >> 64), (unsigned long long)x);
}
int main(void) {
    u128 xs[] = {0, 1, 0xffffffffffffffffULL, ((u128)1) << 64, ((u128)1) << 100,
                 ((u128)0xdeadbeef) << 64 | 0x1234, ~(u128)0};
    for (unsigned i = 0; i < sizeof xs / sizeof *xs; ++i) {
        pu("air_entry", air_entry(xs[i]));
        pu("clang_entry", clang_entry(xs[i]));
        printf("air_fp %.6f\n", air_fp(xs[i], 1.0 + (double)i));
        pu("clang_mix", (u128)clang_mix(-(i128)xs[i], 0.25 * (double)i, xs[i]));
        pu("air_variadic", air_variadic(xs[i]));
        pu("clang_variadic", clang_variadic(xs[i]));
        pu("air_aggregate", air_aggregate(xs[i], i));
        pu("clang_aggregate", clang_aggregate(xs[i], i));
        pu("air_atomics", air_atomics(i + 1));
        pu("clang_atomics", clang_atomics(i + 1));
        pu("air_aggregate_def", air_aggregate_def(xs[i], i));
        pu("clang_aggregate_def", clang_aggregate_def(xs[i], i));
    }
    pu("clang_global", clang_global());
    pu("shared_word", shared_word);
    return 0;
}
''',
}


def invoke(argv, cwd):
    p = sp.run(argv, cwd=cwd, capture_output=True, text=True, timeout=180)
    if p.returncode:
        raise SystemExit(f"{' '.join(map(str, argv))} failed ({p.returncode}):\n{p.stdout}{p.stderr}")
    return p.stdout


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: llvm_int128.py AIRCC")
    aircc = str(Path(sys.argv[1]).resolve())
    clang = shutil.which("clang")
    if not clang:
        return 77
    with tempfile.TemporaryDirectory(prefix="air-llvm-int128-") as work:
        d = Path(work)
        for name, text in UNITS.items():
            (d / name).write_text(text)
        names = list(UNITS)
        # Reference: everything compiled by Clang.
        ref = []
        for name in names:
            obj = d / (name + ".ref.o")
            invoke([clang, "-std=gnu11", "-O2", "-c", name, "-o", obj.name], d)
            ref.append(obj.name)
        invoke([clang, *ref, "-latomic", "-o", "reference"], d)
        expected = invoke([str(d / "reference")], d)
        # Mixed: half through AIRcc's LLVM IR -> Clang, the other half through
        # the native AIR backend. Swapping the halves crosses the boundary in
        # both directions for every feature used by the entries.
        for llvm_units in ("clang_leaf.c clang_entry.c", "air_leaf.c air_entry.c"):
            objects = []
            for name in names:
                obj = d / (name + (".llvm.o" if name in llvm_units else ".air.o"))
                if name in llvm_units:
                    ll = d / (name + ".ll")
                    invoke([aircc, "-std=gnu11", "-O2", "-emit-llvm", "-S", name, "-o", ll.name], d)
                    if "i128" not in ll.read_text():
                        raise SystemExit(f"{ll.name}: no i128 in the emitted LLVM IR")
                    invoke([clang, "-O2", "-c", ll.name, "-o", obj.name], d)
                else:
                    invoke([aircc, "-std=gnu11", "-O2", "-c", name, "-o", obj.name], d)
                objects.append(obj.name)
            invoke([clang, *objects, "-latomic", "-o", "mixed"], d)
            got = invoke([str(d / "mixed")], d)
            if got != expected:
                raise SystemExit(f"mixed AIR/Clang 128-bit output differs ({llvm_units}):\n"
                                 f"--- clang\n{expected}\n--- mixed\n{got}")
    print("mixed AIR/Clang __int128 calls, atomics, variadics and aggregates "
          "match the all-Clang build in both directions")
    return 0


if __name__ == "__main__":
    sys.exit(main())
