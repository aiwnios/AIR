#!/usr/bin/env python3
"""Execution differential for the opt-in x64 graph-coloring allocator.

Every program is built three ways - host cc, aircc with the per-block scan,
aircc with --air-graph-regalloc - and must print the same output and exit
status. One verbose-asm build also proves the graph path actually committed,
so the test cannot pass vacuously by falling back.
"""
import argparse
import pathlib
import platform
import re
import subprocess as sp
import sys
import tempfile

CASES = {
"dispatch": r"""
#include <stdio.h>
__attribute__((noinline)) unsigned mix(unsigned x) { return x * 33u + 17u; }
__attribute__((noinline)) unsigned dispatch(const unsigned *ops, unsigned n,
                                            unsigned seed, double bias) {
  static void *const target[] = { &&add, &&mul, &&call };
  unsigned x = seed;
  double y = bias;
  while (n) {
    goto *target[*ops++ % 3];
    add:  x += (unsigned)y; y += 0.25; goto next;
    mul:  x = x * 7u + seed; y += 0.5; goto next;
    call: x = mix(x) ^ (unsigned)y; y += 0.75;
    next: --n;
  }
  return x + (unsigned)y;
}
int main(void) {
  unsigned ops[23], h = 0;
  for (unsigned j = 0; j < 257; j++) {
    for (unsigned i = 0; i < 23; i++) ops[i] = mix(i + j) ^ (i * j);
    h = mix(h) + dispatch(ops, j % 24, j, j * 0.25);
  }
  printf("%u\n", h);
  return 0;
}
""",
"loops": r"""
#include <stdio.h>
int main(void) {
  unsigned long acc = 0;
  for (int i = 0; i < 200; i++) {
    unsigned x = (unsigned)i * 2654435761u;
    for (int j = 0; j < 7; j++) acc += (x >> (j * 3)) ^ (unsigned long)j;
    if (i % 13 == 0) acc ^= acc >> 11;
  }
  printf("%lu\n", acc);
  return 0;
}
""",
"calls": r"""
#include <stdio.h>
static long fib(int n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
static long keep(long x) { return x * 3 + 1; }
static long apply(long (*fn)(long), long v) { return fn(v) + fn(v + 1); }
int main(void) {
  long a = keep(7);
  long b = fib(15);
  long c = apply(keep, a);
  long d = keep(b) + a * b - c;
  printf("%ld %ld %ld %ld\n", a, b, c, d);
  return (int)((a + b + c + d) & 7);
}
""",
"pressure": r"""
#include <stdio.h>
int main(void) {
  unsigned a = 1, b = 2, c = 3, d = 4, e = 5, f = 6, g = 7, h = 8;
  unsigned i = 9, j = 10, k = 11, l = 12, m = 13, n = 14, o = 15, p = 16;
  unsigned long s = 0;
  for (int r = 0; r < 50; r++) {
    a = a * 3 + b; b = b ^ c; c += d; d = d * 5 - e; e ^= f; f += g;
    g = g * 7 + h; h ^= i; i += j; j = j * 11 - k; k ^= l; l += m;
    m = m * 13 + n; n ^= o; o += p; p = p * 17 - a;
    s += a + b + c + d + e + f + g + h + i + j + k + l + m + n + o + p;
  }
  printf("%lu\n", s);
  return 0;
}
""",
"floats": r"""
#include <stdio.h>
int main(void) {
  double x = 1.0, y = 2.5, z = -0.5;
  for (int i = 0; i < 40; i++) {
    x = x * 1.25 + y;
    y = y - z * 0.5;
    z = z + x / (y + 3.0);
  }
  printf("%.6f %.6f %.6f\n", x, y, z);
  return 0;
}
""",
"fixed_regs": r"""
#include <stdio.h>
int main(void) {
  unsigned long h = 0;
  unsigned v = 123456789u;
  for (int i = 1; i < 60; i++) {
    h += v / (unsigned)i + v % (unsigned)(i | 1);
    h ^= v << (i & 31);
    h += (unsigned long)(v >> (i & 15));
    v = v * 1664525u + 1013904223u;
  }
  printf("%lx\n", h);
  return 0;
}
""",
"switch": r"""
#include <stdio.h>
static int classify(int x) {
  switch (x & 15) {
  case 0: return 11; case 1: return 22; case 2: return 33; case 3: return 44;
  case 4: return 55; case 5: return 66; case 6: return 77; case 7: return 88;
  case 8: return 99; case 9: return 110; default: return x;
  }
}
int main(void) {
  long s = 0;
  for (int i = 0; i < 100; i++) s += classify(i * 7 + 3);
  printf("%ld\n", s);
  return 0;
}
""",
"memory": r"""
#include <stdio.h>
#include <string.h>
int main(void) {
  unsigned char buf[512];
  for (unsigned i = 0; i < sizeof buf; i++) buf[i] = (unsigned char)(i * 7);
  memset(buf, 0x5a, 17);
  memmove(buf + 32, buf, 129);
  for (int i = 0; i < 64; i++) buf[i] = (unsigned char)(buf[i] + i);
  unsigned h = 0;
  for (unsigned i = 0; i < sizeof buf; i++) h = h * 31 + buf[i];
  printf("%u\n", h);
  return 0;
}
""",
"args": r"""
#include <stdio.h>
static long many(long a, long b, long c, long d, long e, long f,
                 long g, long h, long i, long j) {
  return a + 2*b + 3*c + 4*d + 5*e + 6*f + 7*g + 8*h + 9*i + 10*j;
}
int main(void) {
  long r = many(1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
  printf("%ld\n", r);
  return 0;
}
""",
}


def run(cmd, **kw):
    return sp.run(cmd, text=True, capture_output=True, **kw)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--aircc", required=True, type=pathlib.Path)
    ap.add_argument("--cc", default="cc")
    args = ap.parse_args()
    if platform.system() != "Linux" or platform.machine().lower() not in ("x86_64", "amd64"):
        return 77
    aircc = args.aircc.resolve()
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        for name, src in CASES.items():
            (root / f"{name}.c").write_text(src)
            results = {}
            for tag, cmd in (
                ("host", [args.cc, "-O2", "-o", f"{name}-host", f"{name}.c"]),
                ("per", [aircc, "-O2", "-o", f"{name}-per", f"{name}.c"]),
                ("gc0", [aircc, "-O0", "--air-graph-regalloc", "-o", f"{name}-gc0", f"{name}.c"]),
                ("o3", [aircc, "-O3", "-o", f"{name}-o3", f"{name}.c"]),
                ("gc", [aircc, "-O2", "--air-graph-regalloc",
                        "-o", f"{name}-gc", f"{name}.c"]),
            ):
                b = run(cmd, cwd=root)
                if b.returncode != 0:
                    print(f"{name}: {tag} build failed:\n{b.stdout}{b.stderr}")
                    return 1
                r = run([root / f"{name}-{tag}"], cwd=root)
                results[tag] = (r.returncode, r.stdout)
            if any(value != results["host"] for value in results.values()):
                print(f"{name}: output mismatch: {results}")
                return 1
        # Non-vacuity: the graph allocator must commit for at least one
        # function of the corpus.
        asm = run([aircc, "-O2", "--air-graph-regalloc", "-fverbose-asm",
                   "-S", "pressure.c", "-o", "-"], cwd=root)
        if asm.returncode != 0 or "graph-regalloc" not in asm.stdout or \
                "colored" not in asm.stdout or not re.search(r"home-defs=[1-9]\d*", asm.stdout):
            print("graph allocator did not commit a VSET-home definition on pressure.c:\n" + asm.stdout + asm.stderr)
            return 1
        # -O3 selects graph globally, but its label-domain extension remains
        # independent from named homes, and -O3 defaults match the old emitter.
        for opts in ([],["--no-air-graph-labels"],["--air-var-home-reuse"],
                     ["--air-graph-labels","--no-air-graph-labels"]):
            probe=run([aircc,"-O3","--no-air-global-regalloc",*opts,"-fverbose-asm","-S","dispatch.c","-o","-"],cwd=root)
            if probe.returncode or "AIR graph-regalloc dispatch: declined" not in probe.stdout:
                print("unexpected default or home-only dispatch graph state",opts,probe.stderr)
                return 1
        dispatch = run([aircc, "-O3", "--no-air-global-regalloc", "--air-graph-labels", "-fverbose-asm", "-S", "dispatch.c", "-o", "-"], cwd=root)
        if dispatch.returncode or not re.search(r"AIR graph-regalloc dispatch: colored", dispatch.stdout):
            print("computed goto did not use graph allocation: " + dispatch.stderr)
            return 1
        # Check the emitted allocation decision, not just driver argv. With
        # no variables, shared SSA may not attach its own stats object.
        (root / "leaf.c").write_text("long f(long x,long y){return (x+y)*(x-y); }\n")
        on, off = "--air-graph-regalloc", "--no-air-graph-regalloc"
        pin = "--no-air-global-regalloc"
        policy = [((), False), (("-O0",), False), (("-O",), False), (("-O1",), False),
                  (("-O2",), False), (("-O3",), False), (("-Os",), False),
                  (("-Oz",), False), (("-Og",), False), (("-O3", "-O2"), False),
                  (("-O2", "-O3"), False), ((off, "-O3"), False), (("-O3", off), False),
                  (("-O0", on), True), ((on, "-O2"), True), ((on, off, "-O3"), False),
                  ((off, on, "-O0"), True), (("-O1", on), True),
                  (("-O3", "--air-schedule=fast"), False),
                  # The O3 global allocator supersedes graph coloring; opting
                  # out restores the graph policy above.
                  ((pin, "-O3"), True), (("-O3", pin, on), True),
                  (("-O3", pin, "--air-schedule=fast"), True)]
        for flags, expected in policy:
            asm = run([aircc, *flags, "-S", "-fverbose-asm", "leaf.c", "-o", "-"], cwd=root)
            colored = bool(re.search(r"AIR graph-regalloc f: colored", asm.stdout))
            if asm.returncode or colored != expected:
                print(f"wrong graph decision for {flags}:\n{asm.stdout}{asm.stderr}")
                return 1
        # The default and its equivalent explicit selection must produce the
        # same object, including non-graph optimization decisions.
        for level, override in [("-O0", off), ("-O2", off), ("-O3", on)]:
            blobs = []
            for flags in [[level], [override, level]]:
                build = run([aircc, *flags, "-c", "pressure.c", "-o", "same.o"], cwd=root)
                if build.returncode:
                    print(build.stderr)
                    return 1
                blobs.append((root / "same.o").read_bytes())
            if blobs[0] != blobs[1]:
                print(f"{level} object differs with equivalent override {override}")
                return 1
    print(f"graph-regalloc differential: {len(CASES)} programs identical")
    return 0


if __name__ == "__main__":
    sys.exit(main())
