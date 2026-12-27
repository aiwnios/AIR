#!/usr/bin/env python3
"""Differential regression test for x86-64 AIR_U2F rounding and false-dep breaking."""

import os
import pathlib
import platform
import subprocess as sp
import sys
import tempfile

SRC = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>

__attribute__((noinline)) double u64_to_f64_rt(uint64_t x) { return (double)x; }
__attribute__((noinline)) float  u64_to_f32_rt(uint64_t x) { return (float)x; }
__attribute__((noinline)) float  u8_ptr_to_f32(const uint8_t *p) { return (float)*p; }
__attribute__((noinline)) double u16_ptr_to_f64(const uint16_t *p) { return (double)*p; }
__attribute__((noinline)) double u32_ptr_to_f64(const uint32_t *p) { return (double)*p; }
__attribute__((noinline)) double shr1_to_f64(uint64_t x) { return (double)(x >> 1); }
__attribute__((noinline)) double mask_to_f64(uint64_t x) {
    return (double)(x & UINT64_C(0x7fffffffffffffff));
}

static uint64_t f64_bits(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }
static uint32_t f32_bits(float f)  { uint32_t u; memcpy(&u, &f, 4); return u; }

int main(void) {
    static const uint64_t cases[] = {
        0, 1, 2, 255, 65535,
        (UINT64_C(1) << 24) - 1, (UINT64_C(1) << 24), (UINT64_C(1) << 24) + 1,
        (UINT64_C(1) << 24) + 2, (UINT64_C(1) << 24) + 3,
        (UINT64_C(1) << 31) - 1, (UINT64_C(1) << 31), (UINT64_C(1) << 32) - 1,
        (UINT64_C(1) << 32), (UINT64_C(1) << 32) + 1,
        (UINT64_C(1) << 53) - 1, (UINT64_C(1) << 53), (UINT64_C(1) << 53) + 1,
        (UINT64_C(1) << 53) + 2, (UINT64_C(1) << 53) + 3,
        (UINT64_C(1) << 54), (UINT64_C(1) << 54) + 1, (UINT64_C(1) << 54) + 2,
        (UINT64_C(1) << 54) + 3, (UINT64_C(1) << 54) + 4, (UINT64_C(1) << 54) + 5,
        (UINT64_C(1) << 55) + 5, (UINT64_C(1) << 55) + 6, (UINT64_C(1) << 55) + 7,
        (UINT64_C(1) << 62) - 1, (UINT64_C(1) << 62), (UINT64_C(1) << 62) + 1,
        (UINT64_C(1) << 63) - 1, (UINT64_C(1) << 63), (UINT64_C(1) << 63) + 1,
        (UINT64_C(1) << 63) + 1023, (UINT64_C(1) << 63) + 1024,
        (UINT64_C(1) << 63) + 1025, (UINT64_C(1) << 63) + 1026,
        (UINT64_C(1) << 63) + 2047, (UINT64_C(1) << 63) + 2048,
        (UINT64_C(1) << 63) + 3071, (UINT64_C(1) << 63) + 3072,
        (UINT64_C(1) << 63) + 3073,
        UINT64_MAX - 2048, UINT64_MAX - 1024, UINT64_MAX - 1, UINT64_MAX,
    };
    const size_t n = sizeof(cases) / sizeof(cases[0]);
    for (size_t i = 0; i < n; i++) {
        uint64_t x = cases[i];
        printf("%016llx %08x %016llx %016llx\n",
               (unsigned long long)f64_bits(u64_to_f64_rt(x)),
               (unsigned)f32_bits(u64_to_f32_rt(x)),
               (unsigned long long)f64_bits(shr1_to_f64(x)),
               (unsigned long long)f64_bits(mask_to_f64(x)));
    }
    /* Deterministic pseudo-random sweep covering upper-half sticky bits. */
    uint64_t rng = UINT64_C(0x9e3779b97f4a7c15);
    for (int i = 0; i < 128; i++) {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        printf("%016llx %08x\n",
               (unsigned long long)f64_bits(u64_to_f64_rt(rng)),
               (unsigned)f32_bits(u64_to_f32_rt(rng)));
    }
    uint8_t b = 255;
    uint16_t h = 65535;
    uint32_t w = 0xffffffffu;
    printf("%08x %016llx %016llx\n",
           (unsigned)f32_bits(u8_ptr_to_f32(&b)),
           (unsigned long long)f64_bits(u16_ptr_to_f64(&h)),
           (unsigned long long)f64_bits(u32_ptr_to_f64(&w)));
    return 0;
}
"""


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
        src = root / "u2f.c"
        ref_exe = root / "ref"
        src.write_text(SRC)
        sp.check_call([host, "-O2", src, "-o", ref_exe], timeout=30)
        expected = sp.check_output([ref_exe], text=True, timeout=30)

        for flags in (["-O0"], ["-O2"], ["-O3"], ["-O3-aggressive"], ["-O3", "-mavx2"]):
            exe = root / ("air_" + "_".join(f.lstrip("-") for f in flags))
            sp.check_call([cc, *flags, src, "-o", exe], env=env, timeout=30)
            got = sp.check_output([exe], text=True, timeout=30)
            assert got == expected, f"mismatch for flags={flags}"

            for fn in ("u8_ptr_to_f32", "u16_ptr_to_f64", "u32_ptr_to_f64", "shr1_to_f64", "mask_to_f64"):
                asm = disasm_fn(exe, fn)
                assert "jns" not in asm, f"unexpected unsigned branch in {fn} ({flags}):\n{asm}"
                assert "xorps" in asm or "vxorps" in asm, (
                    f"missing false-dep clear in {fn} ({flags}):\n{asm}"
                )

            asm_u64 = disasm_fn(exe, "u64_to_f64_rt")
            assert "xorps" in asm_u64 or "vxorps" in asm_u64, (
                f"missing false-dep clear in u64_to_f64_rt ({flags}):\n{asm_u64}"
            )
    return 0


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
