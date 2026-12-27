"""Differential checks through the native driver and a separate host caller."""
import os
import pathlib
import platform
import subprocess as sp
import sys
import tempfile

CASES = r"""
#define LEAF static inline __attribute__((always_inline))
typedef void (*Action)(unsigned *, unsigned, int);
LEAF void apply(unsigned *p, unsigned x, int mode) {
    switch (mode) {
    case -1: { *p ^= x; return; }
    case 3 ... 5: *p += 9u;
    case 6: { *p += x; return; }
    default: { *p -= x; return; }
    }
}
Action exported(void) { return apply; }
LEAF void relay(unsigned *p, unsigned x, int m) { apply(p, x, m); }
extern unsigned next(unsigned);
#ifndef NEGATIVE_ONLY
LEAF void guarded(unsigned *p, unsigned x, int m) {
    if (x && m == 4) *p ^= 7;
    *p += (m != 4) ? x : 37;
}
void known(unsigned *p, unsigned x) {
    const int m = sizeof(void *) == 8 || next(x) ? 4 : -1;
    relay(p, next(x), m);
    guarded(p, x, m);
    apply(p, x, -1);
    apply(p, x, 12);
}
#endif
void variable(unsigned *p, unsigned x, int m) { apply(p, x, m); }
void changing(unsigned *p, unsigned x) {
    int m = 3;
    if (x & 1) m = 2;
    relay(p, x, m);
}
void observed(unsigned *p, unsigned x) {
    const volatile int m = 4;
    apply(p, x, m);
}
void narrowed(unsigned *p, unsigned x) { apply(p, x, (unsigned char)259); }
LEAF void opaque(unsigned *p, unsigned x, int m) {
    switch (m) { case 3: *p += next(x); return; default: *p = 0; }
}
void effect(unsigned *p, unsigned x) { opaque(p, x, 3); }
LEAF void modified(unsigned *p, unsigned x, int m) {
    switch (m) { case 3: m++; *p ^= m+x; return; default: *p = x; }
}
void write_param(unsigned *p, unsigned x) { modified(p, x, 3); }
LEAF void observe(volatile unsigned *p, unsigned x, int m) {
    switch (m) { case 3: *p = x; return; default: *p = 0; }
}
void volatile_arm(unsigned *p, unsigned x) { observe(p, x, 3); }
void dynamic_arg(unsigned *p, unsigned x) { apply(p, x, next(x) % 8); }
void atomic_arg(unsigned *p, unsigned x) {
    _Atomic int m = 4;
    apply(p, x, m);
}
LEAF void adjusted(unsigned *p, unsigned x, int m) {
    m += x & 1;
    apply(p, x, m);
    if (x && m == 4) *p ^= 7;
}
void rewrite(unsigned *p, unsigned x) { adjusted(p, x, 3); }
__attribute__((weak)) void overridable(unsigned *p, unsigned x, int m) {
    switch (m) { case 3: *p = 99; return; default: *p = x; }
}
void weak_call(unsigned *p, unsigned x) { overridable(p, x, 3); }
static void variadic(unsigned *p, unsigned x, int m, ...) {
    switch (m) { case 3: *p += x; return; default: *p = 0; }
}
void varargs_call(unsigned *p, unsigned x) { variadic(p, x, 3, 5); }
void indirect(Action f, unsigned *p, unsigned x) { f(p, x, 4); }
"""

CALLER = r"""
#include <stdio.h>
typedef void (*Action)(unsigned *, unsigned, int);
Action exported(void);
void variable(unsigned *, unsigned, int);
void indirect(Action, unsigned *, unsigned);
void known(unsigned *, unsigned), changing(unsigned *, unsigned);
void observed(unsigned *, unsigned), narrowed(unsigned *, unsigned);
void effect(unsigned *, unsigned), write_param(unsigned *, unsigned);
void volatile_arm(unsigned *, unsigned);
void rewrite(unsigned *, unsigned), weak_call(unsigned *, unsigned);
void dynamic_arg(unsigned *, unsigned), atomic_arg(unsigned *, unsigned);
void varargs_call(unsigned *, unsigned);
void overridable(unsigned *p, unsigned x, int m) { *p ^= x ^ m; }
static unsigned count;
unsigned next(unsigned x) { return x + ++count; }
int main(void) {
    unsigned seed = 919, sum = 0;
    for (unsigned i = 0; i < 10000; ++i) {
        seed = 1664525u * seed + 1013904223u;
        int m = (int)(seed % 11) - 3;
        unsigned p = seed;
        volatile_arm(&p, seed);
        known(&p, seed);
        exported()(&p, seed, m);
        indirect(exported(), &p, seed);
        variable(&p, seed, m);
        changing(&p, seed);
        observed(&p, seed);
        narrowed(&p, seed);
        effect(&p, seed);
        write_param(&p, seed);
        dynamic_arg(&p, seed);
        atomic_arg(&p, seed);
        rewrite(&p, seed);
        weak_call(&p, seed);
        varargs_call(&p, seed);
        sum = (sum * 31 + p) ^ count;
    }
    printf("%u %u\n", sum, count);
    return 0;
}
"""


def main(cc, host):
    if sys.platform != "linux" or platform.machine() != "x86_64":
        return 77
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        src, caller, obj, exe, asm = (root / f for f in
                                      ("cases.c", "caller.c", "cases.o", "app", "cases.s"))
        src.write_text(CASES)
        caller.write_text(CALLER)

        def run(*cmd):
            return sp.check_output(cmd, timeout=30, env=dict(os.environ, AIR_ALLOC_VERIFY="1"))

        def build(*opts, tier="-O3-aggressive"):
            run(cc, tier, *opts, "-c", src, "-o", obj)
            return obj.read_bytes()

        def result():
            run(host, "-O2", caller, obj, "-o", exe)
            return run(exe)

        on, off = "--air-inline-constant-dispatch", "--no-air-inline-constant-dispatch"
        run(host, "-O2", "-c", src, "-o", obj)
        reference = result()
        base = build()
        assert result() == reference
        assert base == build(on) == build(off, on)
        disabled = build(off)
        assert disabled == build(on, off)
        assert disabled != base and result() == reference
        assert build(tier="-O3") == build(on, tier="-O3")
        assert build("-DNEGATIVE_ONLY") == build(on, "-DNEGATIVE_ONLY")
        run(cc, "-O3-aggressive", on, "--air-opt-stats", "-S", src, "-o", asm)
        reports = [line for line in asm.read_text().splitlines() if "AIR constant dispatch" in line]
        assert len(reports) == 1 and " known: sites=3" in reports[0], reports
        assert build("-fno-inline") == build(on, "-fno-inline")
        assert " tests=2" in reports[0], reports
        assert build("-g") == build(on, "-g")
        src.write_text(CASES + "void many(unsigned *p, unsigned x) {" +
                       "apply(p, x, 3);" * 100 + "}")
        run(cc, "-O3-aggressive", on, "--air-opt-stats", "-S", src, "-o", asm)
        line = next(s for s in asm.read_text().splitlines() if "constant dispatch many:" in s)
        assert 0 < int(line.split("sites=")[1].split()[0]) < 100
        print(*reports, line, sep="\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
