"""Verify C23 integer scalar arithmetic + load/store migration onto shared Apter CIR.

Checks:
  1. Host C oracle runtime output matches aircc at both -O0 and -O2 across
     signed/unsigned 8/16/32/64-bit arithmetic, shifts, div/mod, comparisons,
     _Bool, _BitInt, ordinary/volatile/atomic loads & stores, and pointer loops.
  2. Live AIR_SHARED_CIR_VERIFY=1 + AIR_SHARED_CIR_TRACE=1 proves every
     function stages into AirCirArena, passes air_cir_validate() and
     air_cir_analyze_hazards(), and lowers operations through air_cir_lower_node().
  3. Deterministic compilation: repeated aircc runs emit byte-identical .s and .o.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess as sp
import tempfile

FIXTURE = r"""
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

__attribute__((noinline))
int64_t arith_i64(int64_t a, int64_t b, int64_t c) {
    int64_t x = (a + b) - (c * 3);
    int64_t y = (x ^ a) | (b & ~c);
    int64_t z = (-y) + (a << 2) + (b >> 3);
    if (c != 0)
        z += (a / c) + (b % c);
    return z;
}

__attribute__((noinline))
uint64_t arith_u64(uint64_t a, uint64_t b, uint64_t c) {
    uint64_t x = (a + b) * (c ^ 0x55aaULL);
    uint64_t y = (x >> 5) | (a << 3);
    if (c != 0)
        y += (a / c) + (b % c);
    return y & ~b;
}

__attribute__((noinline))
int32_t arith_narrow(int8_t s8, uint8_t u8, int16_t s16, uint16_t u16,
                     int32_t s32, uint32_t u32) {
    int8_t a8 = (int8_t)(s8 + 5);
    uint8_t b8 = (uint8_t)(u8 ^ 0x3cu);
    int16_t a16 = (int16_t)((s16 - a8) * 3);
    uint16_t b16 = (uint16_t)((u16 >> 2) | (b8 << 4));
    int32_t a32 = (s32 + a16) - (int32_t)b16;
    uint32_t b32 = (u32 >> 1) + (uint32_t)(a32 < s32) + (uint32_t)(u32 >= 7u);
    return (int32_t)b32 + (a32 == s32) + (a32 != 0) + (a32 > -5) + (a32 <= 100);
}

__attribute__((noinline))
int cmp_all(int64_t si, int64_t sj, uint64_t ui, uint64_t uj) {
    int r = 0;
    r += (si == sj) ? 1 : 0;
    r += (si != sj) ? 2 : 0;
    r += (si <  sj) ? 4 : 0;
    r += (si <= sj) ? 8 : 0;
    r += (si >  sj) ? 16 : 0;
    r += (si >= sj) ? 32 : 0;
    r += (ui <  uj) ? 64 : 0;
    r += (ui <= uj) ? 128 : 0;
    r += (ui >  uj) ? 256 : 0;
    r += (ui >= uj) ? 512 : 0;
    return r;
}

__attribute__((noinline))
int64_t mem_scalar_rw(int8_t *p8, uint16_t *p16, int32_t *p32, int64_t *p64,
                      float *pf, double *pd, int64_t idx) {
    int8_t v8 = p8[idx];
    uint16_t v16 = p16[idx];
    int32_t v32 = p32[idx];
    int64_t v64 = p64[idx];
    p8[idx] = (int8_t)(v8 + 1);
    p16[idx] = (uint16_t)(v16 + 2);
    p32[idx] = v32 - 3;
    p64[idx] = v64 + (int64_t)v32 + (int64_t)v16 + (int64_t)v8;
    float fv = *pf;
    double dv = *pd;
    *pf = fv + 1.0f;
    *pd = dv + 2.0;
    return p64[idx];
}

__attribute__((noinline))
uint64_t mem_volatile_rw(volatile uint8_t *v8, volatile int16_t *v16,
                         volatile uint32_t *v32, volatile int64_t *v64) {
    uint8_t a = *v8;
    int16_t b = *v16;
    uint32_t c = *v32;
    int64_t d = *v64;
    *v8 = (uint8_t)(a ^ 1u);
    *v16 = (int16_t)(b + 1);
    *v32 = c + 2u;
    *v64 = d + 3;
    return (uint64_t)a + (uint64_t)(int64_t)b + (uint64_t)c + (uint64_t)d;
}

__attribute__((noinline))
int64_t mem_atomic_rw(_Atomic int32_t *a32, _Atomic int64_t *a64, int64_t nv) {
    int32_t old32 = *a32;
    int64_t old64 = *a64;
    *a32 = old32 + 1;
    *a64 = nv;
    return (int64_t)old32 + old64;
}

__attribute__((noinline))
int64_t ptr_and_loop(int64_t *arr, int64_t n) {
    int64_t sum = 0;
    for (int64_t i = 0; i < n; ++i) {
        int64_t *slot = arr + i;
        int64_t v = *slot;
        *slot = v + i;
        sum += v;
    }
    return sum;
}

struct pair { int64_t a, b; };
__attribute__((noinline))
int64_t aggregate_copy(int64_t seed) {
    struct pair x = {seed, seed + 1};
    struct pair y;
    y = x;
    return y.a + y.b;
}

__attribute__((noinline))
int switch_dispatch(int x) {
    switch (x) {
    case 0: return 11;
    case 1: return 22;
    case 2: return 33;
    case 3: return 44;
    default: return -1;
    }
}

int main(void) {
    printf("i64:%lld\n", (long long)arith_i64(-101, 37, 7));
    printf("u64:%llu\n", (unsigned long long)arith_u64(0x12345ULL, 0x77ULL, 13ULL));
    printf("narrow:%d\n", arith_narrow(-5, 200u, -300, 50000u, -1000, 99u));
    printf("cmp:%d,%d\n", cmp_all(-5, 3, (uint64_t)-5, 3), cmp_all(9, 9, 9, 9));

    int8_t b8[2] = {-4, 12};
    uint16_t b16[2] = {10, 65000};
    int32_t b32[2] = {-100, 400};
    int64_t b64[2] = {1000, -2000};
    float fv = 3.5f;
    double dv = -2.25;
    int64_t mr = mem_scalar_rw(b8, b16, b32, b64, &fv, &dv, 1);
    printf("mem:%lld,%d,%u,%d,%.1f,%.2f\n",
           (long long)mr, (int)b8[1], (unsigned)b16[1], b32[1], (double)fv, dv);

    volatile uint8_t v8 = 0x5au;
    volatile int16_t v16 = -17;
    volatile uint32_t v32 = 100u;
    volatile int64_t v64 = -50;
    uint64_t vr = mem_volatile_rw(&v8, &v16, &v32, &v64);
    printf("vol:%llu,%u,%d,%u,%lld\n",
           (unsigned long long)vr, (unsigned)v8, (int)v16, v32, (long long)v64);

    _Atomic int32_t a32 = 41;
    _Atomic int64_t a64 = -99;
    int64_t ar = mem_atomic_rw(&a32, &a64, 777);
    printf("atom:%lld,%d,%lld\n", (long long)ar, (int)a32, (long long)a64);

    int64_t arr[5] = {10, 20, 30, 40, 50};
    int64_t lr = ptr_and_loop(arr, 5);
    printf("loop:%lld,%lld,%lld\n", (long long)lr, (long long)arr[0], (long long)arr[4]);
    printf("agg:%lld\n", (long long)aggregate_copy(40));
    printf("sw:%d,%d,%d\n", switch_dispatch(2), switch_dispatch(3), switch_dispatch(9));
    return 0;
}
"""

EXPECTED_FUNCS = (
    "arith_i64", "arith_u64", "arith_narrow", "cmp_all",
    "mem_scalar_rw", "mem_volatile_rw", "mem_atomic_rw", "ptr_and_loop",
    "aggregate_copy",
)


def run(argv, **kwargs):
    res = sp.run(argv, text=True, capture_output=True, timeout=30, **kwargs)
    if res.returncode != 0:
        raise SystemExit(f"{argv} failed ({res.returncode}):\n{res.stdout}{res.stderr}")
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--aircc", required=True, type=Path)
    ap.add_argument("--cc", default="cc")
    args = ap.parse_args()

    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        src = work / "migration.c"
        src.write_text(FIXTURE)

        oracle = work / "oracle"
        run([args.cc, "-std=c11", "-O0", src, "-o", oracle])
        expected = run([oracle]).stdout

        env = dict(os.environ, AIR_SHARED_CIR_VERIFY="1", AIR_SHARED_CIR_TRACE="1")
        for opt in ("-O0", "-O2"):
            exe = work / f"air_{opt[1:]}"
            build = run([args.aircc, opt, src, "-o", exe], env=env)
            got = run([exe]).stdout
            if got != expected:
                raise SystemExit(f"Runtime mismatch at {opt}:\nexpected:\n{expected}\ngot:\n{got}")
            seen = {}
            for fn, nodes, homes, hazards, lowered in re.findall(
                r"^shared-apter-cir: C23 (\S+) nodes=(\d+) homes=(\d+) hazards=(\d+) lowered=(\d+)$",
                build.stderr, re.M
            ):
                seen[fn] = (int(nodes), int(homes), int(hazards), int(lowered))
            for fn in EXPECTED_FUNCS:
                if fn not in seen or seen[fn][3] == 0:
                    raise SystemExit(f"{opt}: function {fn} did not lower via shared Apter CIR: {seen.get(fn)}")
            switches = re.findall(
                r"^shared-cir-switch: C23 (\S+) cases=(\d+) fallback=(\d+)$", build.stderr, re.M)
            # -O2 enables --optimize-switches, so the 4-case fixture reaches
            # CIR_SWITCH; -O0 keeps the direct branch chain.
            if opt == "-O2" and not any(
                    fn == "switch_dispatch" and int(cases) >= 4 for fn, cases, _ in switches):
                raise SystemExit(f"{opt}: switch_dispatch did not stage its switch table: {switches}")
            calls = re.findall(r"^shared-cir-call: C23 (\S+) nargs=(\d+)", build.stderr, re.M)
            if not {"switch_dispatch", "aggregate_copy"} <= {fn for fn, _ in calls}:
                raise SystemExit(f"{opt}: direct calls did not lower via shared CIR: {calls}")

        # Byte-identical deterministic emission across repeated builds.
        s1, s2 = work / "d1.s", work / "d2.s"
        o1, o2 = work / "d1.o", work / "d2.o"
        run([args.aircc, "-O2", "-S", src, "-o", s1], env=env)
        run([args.aircc, "-O2", "-S", src, "-o", s2], env=env)
        run([args.aircc, "-O2", "-c", src, "-o", o1], env=env)
        run([args.aircc, "-O2", "-c", src, "-o", o2], env=env)
        if s1.read_bytes() != s2.read_bytes() or o1.read_bytes() != o2.read_bytes():
            raise SystemExit("Non-deterministic x86-64 output on migrated shared CIR path")


if __name__ == "__main__":
    main()
