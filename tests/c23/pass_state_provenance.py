#!/usr/bin/env python3
"""C23 regression test for CIR-to-AIR provenance carry-through (AirObjFact +
AirCallEffect) and AirPassState cache reuse across x86-64 -O2/-O3 pipelines."""
import os
import pathlib
import platform
import re
import subprocess as sp
import sys
import tempfile

SRC = r"""
#include <stdio.h>

static int escaped_val = 0;
__attribute__((noinline))
static void sink_ptr(int *p) {
    escaped_val += *p;
}

/* Static read-only + nocapture helper: writes zero observable memory and
 * returns an int (never captures its pointer parameter). */
__attribute__((noinline))
static int pure_bias(const int *p, int k) {
    return (p[0] ^ k) + (p[1] & 7);
}

/* Restrict pointers passed into a pure/readonly/nocapture helper inside a loop
 * writing to dst[i] while reading loop-invariant *src:
 * CIR populates AirObjFact (NOALIAS) + AirCallEffect (PURE|READONLY|NOCAPTURE)
 * so AIR AA/LICM preserves restrict cleanliness across the call. */
__attribute__((noinline))
int restrict_pure_loop(int *restrict dst, const int *restrict src, int n) {
    int sum = 0;
    for (int i = 0; i < n; i++) {
        int b = pure_bias(src, i);
        int base = src[0] + src[1];
        dst[i] = base + b;
        sum += dst[i] + src[0];
    }
    return sum;
}

/* One local escapes via sink_ptr(&esc), while priv never escapes:
 * per-object AirObjFact (AIR_OBJ_NON_ESCAPED) keeps priv private even when
 * function-wide frame_no_escape is 0. */
__attribute__((noinline))
int mixed_escape_locals(int *p, int n) {
    int esc = n + 3;
    int priv = 17;
    sink_ptr(&esc);
    for (int i = 0; i < n; i++) {
        p[i] = esc + priv + i;
    }
    return priv + esc + p[n - 1];
}

/* Multi-variable nested loop: triggers frame/var promotion, global RA block
 * weights, var home reuse, and AA/LICM within one x64 compilation, exercising
 * AirPassState cache reuse across passes. */
__attribute__((noinline))
int multi_var_nested_loop(int *restrict dst, const int *restrict src, int n) {
    int a0 = src[0], a1 = src[1], a2 = src[2], a3 = src[3];
    int a4 = 1, a5 = 2, a6 = 3, a7 = 4;
    for (int i = 0; i < n; i++) {
        int b = pure_bias(src, i);
        for (int j = 0; j < 4; j++) {
            a0 += src[j] + b;
            a1 ^= a0 + j;
            a2 += a1 - a3;
            a3 ^= a2 + a4;
            a4 += a3 & 15;
            a5 += a4 ^ a6;
            a6 += a5 - a7;
            a7 ^= a6 + i;
        }
        dst[i] = a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7;
    }
    return dst[n - 1];
}

/* Regression for scheduler transitive-collapse WAR preservation:
 * esc escapes (-> frame_no_escape == 0), while separated stays frame_private
 * via per-object AIR_OBJ_NON_ESCAPED. An opaque non-frame byte store between
 * loading separated and resetting separated=0 must NOT evict the prior load
 * of separated and let the scheduler hoist separated=0 above its load. */
typedef struct { unsigned char kind; unsigned char flags; int payload; } MiniTok;

__attribute__((noinline))
int mixed_escape_war_barrier(MiniTok *d, int n) {
    int esc = n;
    sink_ptr(&esc);
    unsigned char separated = 0;
    int w = 1;
    for (int j = 1; j < n; j++) {
        if (d[j].kind == 8) { separated = 1; continue; }
        d[j].flags = (unsigned char)((d[j].flags & 0xfe) | ((d[j].flags | separated) & 1));
        separated = 0;
        d[w++] = d[j];
    }
    return w + esc + (int)d[2].flags * 100 + (int)d[3].flags * 1000;
}

int main(void) {
    int src[4] = {11, 29, 3, 5};
    int dst[16] = {0};
    MiniTok toks[5] = {
        {1, 0, 10}, {1, 0, 20}, {1, 0, 30}, {8, 0, 40}, {1, 0, 50},
    };
    int r1 = restrict_pure_loop(dst, src, 16);
    int r2 = mixed_escape_locals(dst, 16);
    int r3 = multi_var_nested_loop(dst, src, 16);
    int r4 = mixed_escape_war_barrier(toks, 5);
    printf("%d %d %d %d %d %d\n", r1, r2, r3, r4, dst[0], dst[15]);
    return 0;
}
"""


def main() -> int:
    if platform.system() != "Linux" or platform.machine() not in ("x86_64", "amd64", "AMD64"):
        return 77
    if len(sys.argv) < 2:
        print("usage: pass_state_provenance.py <aircc>", file=sys.stderr)
        return 2
    aircc = sys.argv[1]

    with tempfile.TemporaryDirectory(prefix="air_pass_state_prov_") as tmp:
        c_path = pathlib.Path(tmp) / "prog.c"
        c_path.write_text(SRC)
        gcc_bin = pathlib.Path(tmp) / "prog_gcc"
        sp.check_call(["gcc", "-O2", str(c_path), "-o", str(gcc_bin)])
        expected = sp.check_output([str(gcc_bin)], text=True).strip()

        for opt in ("-O2", "-O3"):
            air_bin = pathlib.Path(tmp) / f"prog_air_{opt[1:]}"
            env = dict(
                os.environ,
                AIR_ALLOC_VERIFY="1",
                AIR_EFFECT_TRACE="1",
                AIR_PASS_STATE_TRACE="1",
                AIR_RA_TRACE="1",
            )
            res = sp.run(
                [aircc, opt, str(c_path), "-o", str(air_bin)],
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            if res.returncode != 0:
                print(res.stderr, file=sys.stderr)
                raise AssertionError(f"aircc {opt} failed ({res.returncode})")

            # Verify CIR readonly/pure callee effect analysis fired for pure_bias
            if "AIR_EFFECT_TRACE readonly_callees=" not in res.stderr:
                raise AssertionError(f"missing AIR_EFFECT_TRACE in {opt}:\n{res.stderr}")

            # Verify AirPassState achieved real cache hits across the x64 pipeline
            total_hits = 0
            total_rebuilds = 0
            for m in re.finditer(r"AIR_PASS_STATE x64 .*?hits=(\d+) rebuilds=(\d+)", res.stderr):
                total_hits += int(m.group(1))
                total_rebuilds += int(m.group(2))
            if total_hits == 0:
                raise AssertionError(
                    f"expected >0 AirPassState cache hits in {opt}, got hits={total_hits} rebuilds={total_rebuilds}:\n{res.stderr}"
                )

            # Verify bit-exact execution parity against GCC oracle
            got = sp.check_output([str(air_bin)], text=True).strip()
            if got != expected:
                raise AssertionError(f"{opt} mismatch: got {got!r}, expected {expected!r}")

    print(f"pass_state_provenance: PASS ({expected})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
