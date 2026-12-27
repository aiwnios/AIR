#!/usr/bin/env python3
"""Differential & codegen test for __branchless_choice / __builtin_branchless_choice."""

import os
import pathlib
import platform
import re
import subprocess as sp
import sys
import tempfile

SRC = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef __AIRCC__
#define __branchless_choice(c, a, b) ((c) ? (a) : (b))
#define __builtin_branchless_choice(c, a, b) ((c) ? (a) : (b))
#endif

__attribute__((noinline)) int64_t pick_i64(int cond, int64_t a, int64_t b) {
    return __branchless_choice(cond, a, b);
}

__attribute__((noinline)) uint64_t pick_u64(int cond, uint64_t a, uint64_t b) {
    return __builtin_branchless_choice(cond, a, b);
}

__attribute__((noinline)) const int *pick_ptr(int cond, const int *a, const int *b) {
    return __branchless_choice(cond, a, b);
}

__attribute__((noinline)) const int *pick_ptr_null(int cond, const int *a) {
    return __branchless_choice(cond, a, (const int *)0);
}

__attribute__((noinline)) float pick_f32(int cond, float a, float b) {
    return __branchless_choice(cond, a, b);
}

__attribute__((noinline)) double pick_f64(int cond, double a, double b) {
    return __builtin_branchless_choice(cond, a, b);
}

__attribute__((noinline)) uint64_t pick_on_f64_cond(double c, uint64_t a, uint64_t b) {
    return __branchless_choice(c, a, b);
}

__attribute__((noinline)) size_t bsearch_step(const int *arr, size_t lo, size_t half, int target) {
    size_t mid = lo + half;
    return __branchless_choice(arr[mid] < target, mid + 1, lo);
}

static size_t branchless_lower_bound(const int *arr, size_t n, int target) {
    size_t lo = 0;
    size_t len = n;
    while (len > 0) {
        size_t half = len >> 1;
        lo = bsearch_step(arr, lo, half, target);
        len -= half + 1;
    }
    return lo;
}

__attribute__((noinline)) int eager_eval(int cond, int *log) {
    int a = (*log += 10, 1);
    int b = (*log += 100, 2);
    return __branchless_choice(cond, a, b);
}

static uint64_t f64_bits(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static uint32_t f32_bits(float f)  { uint32_t u; memcpy(&u, &f, 4); return u; }

int main(void) {
    for (int c = 0; c <= 2; c++) {
        printf("i64=%lld u64=%llu\n",
               (long long)pick_i64(c, -1234567890123LL, 9876543210987LL),
               (unsigned long long)pick_u64(c, UINT64_C(0xfedcba9876543210), 42u));
        int x = 11, y = 22;
        const int *p = pick_ptr(c, &x, &y);
        const int *q = pick_ptr_null(c, &x);
        printf("ptr=%d null=%d\n", *p, q ? *q : -1);
        double neg0 = -0.0, pos0 = 0.0;
        float fn0 = -0.0f, fp0 = 0.0f;
        printf("f32=%08x f64=%016llx\n",
               (unsigned)f32_bits(pick_f32(c, fn0, fp0)),
               (unsigned long long)f64_bits(pick_f64(c, neg0, pos0)));
    }
    printf("fcond=%llu %llu %llu\n",
           (unsigned long long)pick_on_f64_cond(0.0, 1, 2),
           (unsigned long long)pick_on_f64_cond(-0.0, 1, 2),
           (unsigned long long)pick_on_f64_cond(1.5, 1, 2));

    static const int sorted[16] = {
        -10, -3, 0, 1, 4, 7, 9, 12, 15, 20, 25, 31, 40, 50, 99, 123
    };
    for (int q = -12; q <= 125; q += 3)
        printf("%zu ", branchless_lower_bound(sorted, 16, q));
    printf("\n");

    int log = 0;
#ifdef __AIRCC__
    int e1 = eager_eval(1, &log);
    int log1 = log;
    log = 0;
    int e0 = eager_eval(0, &log);
    printf("eager=%d:%d,%d:%d\n", e1, log1, e0, log);
#else
    printf("eager=1:110,2:110\n");
#endif
    return 0;
}
"""

JCC_RE = re.compile(r"\b(?:j[abeglnsz]|jo|jp|jnp|jno|jns|jnz|je|jne|jg|jge|jl|jle|ja|jae|jb|jbe|js|jz)\b")


def disasm_fn(exe, fn):
    return sp.check_output(
        ["objdump", "-d", "-Mintel", f"--disassemble={fn}", exe],
        text=True,
        timeout=30,
    )


def main(cc, host):
    if sys.platform != "linux" or platform.machine() != "x86_64":
        return 77
    env = dict(os.environ, AIR_ALLOC_VERIFY="1")
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        src = root / "bc.c"
        ref = root / "ref"
        src.write_text(SRC)
        sp.check_call([host, "-O2", src, "-o", ref], timeout=30)
        expected = sp.check_output([ref], text=True, timeout=30)

        for flags in (["-O0"], ["-O2"], ["-O3"], ["-O3-aggressive"]):
            exe = root / ("air_" + "_".join(f.lstrip("-") for f in flags))
            sp.check_call([cc, "-D__AIRCC__", *flags, src, "-o", exe], env=env, timeout=30)
            got = sp.check_output([exe], text=True, timeout=30)
            assert got == expected, f"mismatch for {flags}:\ngot={got}\nexp={expected}"

            for fn in ("pick_i64", "pick_u64", "pick_ptr", "pick_f32", "pick_f64", "bsearch_step"):
                asm = disasm_fn(exe, fn)
                assert "cmov" in asm, f"expected cmov in {fn} ({flags}):\n{asm}"
                body = [ln for ln in asm.splitlines() if ":" in ln and "\t" in ln]
                for ln in body:
                    assert not JCC_RE.search(ln), f"unexpected branch in {fn} ({flags}):\n{ln}\n{asm}"

        # Compile-time rejections for unselectable or incompatible types.
        for name, bad in (
            ("struct", "struct S { int x; }; struct S f(int c, struct S a, struct S b) { return __branchless_choice(c, a, b); }"),
            ("void", "void f(int c) { (void)__branchless_choice(c, (void)0, (void)0); }"),
            ("incompat_ptr", "int *f(int c, int *a, double *b) { return __branchless_choice(c, a, b); }"),
        ):
            bad_src = root / f"bad_{name}.c"
            bad_src.write_text(bad)
            r = sp.run([cc, "-c", bad_src, "-o", root / f"bad_{name}.o"],
                       capture_output=True, text=True, env=env, timeout=30)
            assert r.returncode != 0, f"expected compile error for {name}"
            assert "branchless choice" in (r.stderr + r.stdout), (
                f"expected clear diagnostic for {name}, got: {r.stderr + r.stdout}"
            )
    return 0


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
