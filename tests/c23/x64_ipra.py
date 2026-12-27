"""Differential and structural checks for x86-64 SysV interprocedural register
allocation (IPRA) across TU-internal direct calls."""
import os
import pathlib
import platform
import subprocess as sp
import sys
import tempfile

SOURCE = r"""
#include <stdint.h>

/* Integer-only non-inlined static helper: touches zero XMM registers. */
__attribute__((noinline))
static uint32_t int_step(uint32_t s, uint32_t k) {
    uint32_t x = s ^ (k * 0x9e3779b1u);
    x ^= x >> 16;
    x *= 0x85ebca6bu;
    x ^= x >> 13;
    return x + k;
}

/* Transitive integer-only static helper calling int_step. */
__attribute__((noinline))
static uint32_t int_step2(uint32_t s, uint32_t k) {
    return int_step(s + 3u, k ^ 7u) ^ int_step(s ^ 11u, k + 5u);
}

/* FP-clobbering non-inlined static helper: DOES clobber XMM registers. */
__attribute__((noinline))
static double fp_clobber_helper(double a, double b, double c, double d) {
    double s0 = a * 1.125 + b * 0.875;
    double s1 = c * 1.375 - d * 0.625;
    double s2 = s0 * s1 + a * c;
    double s3 = s0 - s1 * b + d * 0.25;
    double s4 = s2 * 0.5 + s3 * 0.75;
    double s5 = (s4 + s2) * (s3 - s1);
    return s5 + s0 * 0.125;
}

/* Negative control: weak function (may be overridden in another TU). */
__attribute__((weak, noinline))
uint32_t weak_int_step(uint32_t s) {
    return s + 1u;
}

/* Live XMM values across integer-only private calls (IPRA preserves XMMs). */
double ipra_xmm_across_int_call(const float *arr, uint32_t n, uint32_t seed) {
    double a0 = 1.25, a1 = -0.75, a2 = 2.5, a3 = 0.5;
    double a4 = 3.125, a5 = -1.5, a6 = 0.875, a7 = 1.625;
    uint32_t st = seed;
    for (uint32_t i = 0; i < n; i++) {
        st = int_step2(st, i);
        double x = (double)arr[st & 15u];
        a0 += x * 0.25;
        a1 -= x * 0.125;
        a2 += (a0 - a1) * 0.0625;
        a3 = a3 * 0.9375 + x;
        a4 += a2 * 0.03125;
        a5 -= a3 * 0.0625;
        a6 += (a4 + a5) * 0.015625;
        a7 += (double)(st & 255u) * 0.00390625;
    }
    return a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7;
}

/* Live XMM values across FP-clobbering private call AND weak call (must save!). */
double ipra_neg_controls(double x, double y, uint32_t n) {
    double acc0 = x + 1.5, acc1 = y - 0.5, acc2 = x * y + 0.25;
    uint32_t st = 17u;
    for (uint32_t i = 0; i < n; i++) {
        double h = fp_clobber_helper(acc0, acc1, acc2, (double)i);
        st = weak_int_step(st ^ i);
        acc0 = acc0 * 0.5 + h * 0.0625 + (double)(st & 15u) * 0.125;
        acc1 = acc1 * 0.75 - h * 0.03125;
        acc2 = acc2 * 0.875 + (acc0 - acc1) * 0.125;
    }
    return acc0 + acc1 + acc2;
}
"""

CALLER = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>

double ipra_xmm_across_int_call(const float *, uint32_t, uint32_t);
double ipra_neg_controls(double, double, uint32_t);

/* Override weak_int_step and deliberately clobber XMM registers via FP math! */
uint32_t weak_int_step(uint32_t s) {
    volatile double d0 = (double)s * 1.75 + 0.5;
    volatile double d1 = d0 * d0 - (double)(s ^ 9u);
    return (s * 3u + 19u) ^ (uint32_t)((int64_t)d1);
}

int main(void) {
    float arr[16];
    for (int i = 0; i < 16; i++) arr[i] = (float)(i - 7) * 0.375f + 0.125f;
    double r1 = ipra_xmm_across_int_call(arr, 64u, 0x12345678u);
    double r2 = ipra_neg_controls(1.25, -0.75, 16u);
    uint64_t b1 = 0, b2 = 0;
    memcpy(&b1, &r1, sizeof b1);
    memcpy(&b2, &r2, sizeof b2);
    printf("%016llx %016llx\n", (unsigned long long)b1, (unsigned long long)b2);
    return 0;
}
"""


def main() -> int:
    if platform.system() != "Linux" or platform.machine() not in ("x86_64", "AMD64"):
        return 77
    aircc, host_cc = sys.argv[1], sys.argv[2]
    env = dict(os.environ)
    env["AIR_ALLOC_VERIFY"] = "1"
    env["AIR_IPRA_TRACE"] = "1"
    with tempfile.TemporaryDirectory() as td:
        tmp = pathlib.Path(td)
        src = tmp / "unit.c"
        caller = tmp / "caller.c"
        src.write_text(SOURCE)
        caller.write_text(CALLER)

        ref_bin = tmp / "ref"
        sp.run([host_cc, "-O2", str(src), str(caller), "-o", str(ref_bin)], check=True)
        expected = sp.check_output([str(ref_bin)], text=True).strip()

        for opt in ("-O3", "-O3-aggressive"):
            obj = tmp / f"unit_{opt.strip('-')}.o"
            binp = tmp / f"test_{opt.strip('-')}"
            res = sp.run([aircc, opt, "-c", str(src), "-o", str(obj)],
                         check=True, env=env, capture_output=True, text=True)
            assert "AIR_IPRA_TRACE" in res.stderr, f"IPRA trace missing under {opt}: {res.stderr}"
            sp.run([host_cc, "-O2", str(obj), str(caller), "-o", str(binp)], check=True)
            got = sp.check_output([str(binp)], text=True).strip()
            assert got == expected, f"IPRA mismatch under {opt}: got={got!r} expected={expected!r}"
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
