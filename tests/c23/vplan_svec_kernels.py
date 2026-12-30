#!/usr/bin/env python3
"""End-to-end C23 + GCC oracle + AArch64 NEON QEMU test for Pillar 4C:
  - stb-style u8/i8/u16 -> f32 widening + scale loops via AIR_SVEC
  - xxhash-style 4-lane u32 & u64 accumulator loops via AIR_SVEC
  - kissfft-style 2x complex f32 multiply, radix-2 butterfly, and 4x f32 SLP
"""
import os
import shutil
import subprocess as sp
import sys
import tempfile

KERNELS = r"""
#include <stdint.h>
#include <stddef.h>

typedef struct { float r, i; } cpx;

static inline uint32_t rotl32(uint32_t x, int r) { return (x << r) | (x >> (32 - r)); }
static inline uint64_t rotl64(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }

void stbir_decode_u8(float *restrict dst, const uint8_t *restrict src, size_t n, float scale) {
    for (size_t i = 0; i < n; ++i)
        dst[i] = (float)src[i] * scale;
}

void stbir_decode_u8_div255(float *restrict dst, const uint8_t *restrict src, size_t n) {
    for (size_t i = 0; i < n; ++i)
        dst[i] = (float)src[i] / 255.0f;
}

void stbir_decode_i8(float *restrict dst, const int8_t *restrict src, size_t n, float scale) {
    for (size_t i = 0; i < n; ++i)
        dst[i] = (float)src[i] * scale;
}

void stbir_decode_u16(float *restrict dst, const uint16_t *restrict src, size_t n, float scale) {
    for (size_t i = 0; i < n; ++i)
        dst[i] = (float)src[i] * scale;
}

uint32_t xxh32_stripe(const uint32_t *p, size_t n4, uint32_t seed) {
    uint32_t v1 = seed + 0x9E3779B1u + 0x85EBCA77u;
    uint32_t v2 = seed + 0x85EBCA77u;
    uint32_t v3 = seed;
    uint32_t v4 = seed - 0x9E3779B1u;
    for (size_t i = 0; i < n4; ++i) {
        v1 = rotl32(v1 + p[i * 4 + 0] * 0x85EBCA77u, 13) * 0x9E3779B1u;
        v2 = rotl32(v2 + p[i * 4 + 1] * 0x85EBCA77u, 13) * 0x9E3779B1u;
        v3 = rotl32(v3 + p[i * 4 + 2] * 0x85EBCA77u, 13) * 0x9E3779B1u;
        v4 = rotl32(v4 + p[i * 4 + 3] * 0x85EBCA77u, 13) * 0x9E3779B1u;
    }
    return rotl32(v1, 1) + rotl32(v2, 7) + rotl32(v3, 12) + rotl32(v4, 18);
}

uint64_t xxh64_stripe(const uint64_t *p, size_t n4, uint64_t seed) {
    const uint64_t P1 = 0x9E3779B185EBCA87ULL;
    const uint64_t P2 = 0xC2B2AE3D27D4EB4FULL;
    uint64_t v1 = seed + P1 + P2;
    uint64_t v2 = seed + P2;
    uint64_t v3 = seed;
    uint64_t v4 = seed - P1;
    for (size_t i = 0; i < n4; ++i) {
        v1 = rotl64(v1 + p[i * 4 + 0] * P2, 31) * P1;
        v2 = rotl64(v2 + p[i * 4 + 1] * P2, 31) * P1;
        v3 = rotl64(v3 + p[i * 4 + 2] * P2, 31) * P1;
        v4 = rotl64(v4 + p[i * 4 + 3] * P2, 31) * P1;
    }
    return rotl64(v1, 1) + rotl64(v2, 7) + rotl64(v3, 12) + rotl64(v4, 18);
}

void kiss_cmul2(cpx *restrict out, const cpx *restrict b, const cpx *restrict w) {
    out[0].r = b[0].r * w[0].r - b[0].i * w[0].i;
    out[0].i = b[0].r * w[0].i + b[0].i * w[0].r;
    out[1].r = b[1].r * w[1].r - b[1].i * w[1].i;
    out[1].i = b[1].r * w[1].i + b[1].i * w[1].r;
}

void kiss_bfly2(cpx *restrict a, cpx *restrict b, const cpx *restrict w) {
    float t0r = b[0].r * w[0].r - b[0].i * w[0].i;
    float t0i = b[0].r * w[0].i + b[0].i * w[0].r;
    float a0r = a[0].r, a0i = a[0].i;
    b[0].r = a0r - t0r; b[0].i = a0i - t0i;
    a[0].r = a0r + t0r; a[0].i = a0i + t0i;

    float t1r = b[1].r * w[1].r - b[1].i * w[1].i;
    float t1i = b[1].r * w[1].i + b[1].i * w[1].r;
    float a1r = a[1].r, a1i = a[1].i;
    b[1].r = a1r - t1r; b[1].i = a1i - t1i;
    a[1].r = a1r + t1r; a[1].i = a1i + t1i;
}

void kiss_bfly2_shared(cpx *restrict a, cpx *restrict b, const cpx *restrict tw) {
    float t0r = b[0].r * tw->r - b[0].i * tw->i;
    float t0i = b[0].r * tw->i + b[0].i * tw->r;
    float a0r = a[0].r, a0i = a[0].i;
    b[0].r = a0r - t0r; b[0].i = a0i - t0i;
    a[0].r = a0r + t0r; a[0].i = a0i + t0i;

    float t1r = b[1].r * tw->r - b[1].i * tw->i;
    float t1i = b[1].r * tw->i + b[1].i * tw->r;
    float a1r = a[1].r, a1i = a[1].i;
    b[1].r = a1r - t1r; b[1].i = a1i - t1i;
    a[1].r = a1r + t1r; a[1].i = a1i + t1i;
}

void cpx_add2(cpx *restrict dst, const cpx *restrict a, const cpx *restrict b) {
    dst[0].r = a[0].r + b[0].r; dst[0].i = a[0].i + b[0].i;
    dst[1].r = a[1].r + b[1].r; dst[1].i = a[1].i + b[1].i;
}
"""

HARNESS = r"""
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

typedef struct { float r, i; } cpx;

extern void stbir_decode_u8(float *dst, const uint8_t *src, size_t n, float scale);
extern void stbir_decode_u8_div255(float *dst, const uint8_t *src, size_t n);
extern void stbir_decode_i8(float *dst, const int8_t *src, size_t n, float scale);
extern void stbir_decode_u16(float *dst, const uint16_t *src, size_t n, float scale);
extern uint32_t xxh32_stripe(const uint32_t *p, size_t n4, uint32_t seed);
extern uint64_t xxh64_stripe(const uint64_t *p, size_t n4, uint64_t seed);
extern void kiss_cmul2(cpx *out, const cpx *b, const cpx *w);
extern void kiss_bfly2(cpx *a, cpx *b, const cpx *w);
extern void kiss_bfly2_shared(cpx *a, cpx *b, const cpx *tw);
extern void cpx_add2(cpx *dst, const cpx *a, const cpx *b);

static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

int main(void) {
    uint8_t u8[65]; int8_t s8[65]; uint16_t u16[65]; float out[65];
    for (int i = 0; i < 65; ++i) {
        u8[i] = (uint8_t)((i * 37 + 13) & 255);
        s8[i] = (int8_t)(i * 3 - 97);
        u16[i] = (uint16_t)((i * 1021 + 7) & 65535);
    }
    uint64_t h = 1469598103934665603ULL;
    for (size_t n = 0; n <= 65; ++n) {
        stbir_decode_u8(out, u8, n, 0.125f);
        for (size_t i = 0; i < n; ++i) h = (h ^ fbits(out[i])) * 1099511628211ULL;
        stbir_decode_u8_div255(out, u8, n);
        for (size_t i = 0; i < n; ++i) h = (h ^ fbits(out[i])) * 1099511628211ULL;
        stbir_decode_i8(out, s8, n, 0.5f);
        for (size_t i = 0; i < n; ++i) h = (h ^ fbits(out[i])) * 1099511628211ULL;
        stbir_decode_u16(out, u16, n, 0.0625f);
        for (size_t i = 0; i < n; ++i) h = (h ^ fbits(out[i])) * 1099511628211ULL;
    }

    uint32_t b32[132]; uint64_t b64[132];
    for (int i = 0; i < 132; ++i) {
        b32[i] = (uint32_t)(i * 2654435761u ^ 0xdeadbeefu);
        b64[i] = ((uint64_t)b32[i] << 32) | (b32[i] ^ 0x12345678u);
    }
    for (size_t n = 0; n <= 33; ++n) {
        h = (h ^ xxh32_stripe(b32, n, 0x12345678u)) * 1099511628211ULL;
        h = (h ^ xxh64_stripe(b64, n, 0x123456789abcdef0ULL)) * 1099511628211ULL;
    }

    cpx a0[2] = {{1.5f, -2.25f}, {3.0f, 4.5f}};
    cpx b0[2] = {{-0.5f, 1.25f}, {2.0f, -1.5f}};
    cpx w0[2] = {{0.75f, -0.5f}, {-0.25f, 0.875f}};
    cpx res[2], a[2], b[2];
    kiss_cmul2(res, b0, w0);
    for (int k = 0; k < 2; ++k) h = (h ^ fbits(res[k].r) ^ ((uint64_t)fbits(res[k].i) << 32)) * 1099511628211ULL;
    memcpy(a, a0, sizeof a); memcpy(b, b0, sizeof b);
    kiss_bfly2(a, b, w0);
    for (int k = 0; k < 2; ++k) h = (h ^ fbits(a[k].r) ^ fbits(a[k].i) ^ fbits(b[k].r) ^ fbits(b[k].i)) * 1099511628211ULL;
    memcpy(a, a0, sizeof a); memcpy(b, b0, sizeof b);
    kiss_bfly2_shared(a, b, &w0[0]);
    for (int k = 0; k < 2; ++k) h = (h ^ fbits(a[k].r) ^ fbits(a[k].i) ^ fbits(b[k].r) ^ fbits(b[k].i)) * 1099511628211ULL;
    cpx_add2(res, a0, b0);
    for (int k = 0; k < 2; ++k) h = (h ^ fbits(res[k].r) ^ fbits(res[k].i)) * 1099511628211ULL;

    printf("%016llx\n", (unsigned long long)h);
    return 0;
}
"""


def run_cmd(cmd, env=None):
    r = sp.run(cmd, capture_output=True, text=True, env=env)
    if r.returncode != 0:
        raise RuntimeError(f"command failed ({r.returncode}): {cmd}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}")
    return r


def main():
    if len(sys.argv) < 3:
        sys.exit("usage: vplan_svec_kernels.py <aircc> <cc>")
    aircc, host_cc = sys.argv[1], sys.argv[2]
    if not os.path.exists(aircc):
        sys.exit(77)

    with tempfile.TemporaryDirectory() as td:
        kf = os.path.join(td, "kernels.c")
        hf = os.path.join(td, "harness.c")
        with open(kf, "w") as f:
            f.write(KERNELS)
        with open(hf, "w") as f:
            f.write(HARNESS)

        # 1. GCC oracle hash
        gcc_o = os.path.join(td, "gcc.o")
        gcc_exe = os.path.join(td, "gcc.exe")
        run_cmd([host_cc, "-O2", "-fno-fast-math", "-ffp-contract=off", "-c", kf, "-o", gcc_o])
        run_cmd([host_cc, "-O2", hf, gcc_o, "-o", gcc_exe])
        oracle = run_cmd([gcc_exe]).stdout.strip()

        env = dict(os.environ, AIR_CV_TRACE="1")
        # 2. x86-64 AIRcc arms (-O2 SSE2, -O2 -march=native, -O3)
        arms = [("x64-O2", ["-O2"]), ("x64-O3", ["-O3"]), ("x64-native", ["-O2", "-march=native"])]
        objdump = shutil.which("objdump")
        for label, flags in arms:
            of = os.path.join(td, f"{label}.o")
            exe = os.path.join(td, f"{label}.exe")
            res = run_cmd([aircc] + flags + ["-c", kf, "-o", of], env=env)
            assert "shape=lane4-accum" in res.stderr, f"{label}: missing lane4-accum trace:\n{res.stderr}"
            run_cmd([host_cc, "-O2", hf, of, "-o", exe])
            got = run_cmd([exe]).stdout.strip()
            assert got == oracle, f"{label} hash mismatch: got={got} oracle={oracle}"
            if objdump:
                dis = run_cmd([objdump, "-d", of]).stdout
                assert "cvtdq2ps" in dis, f"{label}: missing cvtdq2ps"
                assert "shufps" in dis, f"{label}: missing shufps"
                assert "mulps" in dis and "addps" in dis and "subps" in dis, f"{label}: missing f32 SIMD"
                if label == "x64-native" and "avx2" in res.stderr:
                    assert "vpmovzxbd" in dis, f"{label}: missing vpmovzxbd"
                    assert "vpmuludq" in dis, f"{label}: missing vpmuludq"

        # 3. AArch64 NEON codegen + optional live qemu-aarch64 bit-exact execution
        a64_o = os.path.join(td, "a64.o")
        res = run_cmd([aircc, "-O2", "--target=aarch64", "-c", kf, "-o", a64_o], env=env)
        assert "shape=lane4-accum" in res.stderr, f"aarch64: missing lane4-accum trace:\n{res.stderr}"
        a64_objdump = shutil.which("aarch64-linux-gnu-objdump")
        if a64_objdump:
            dis = run_cmd([a64_objdump, "-d", a64_o]).stdout
            for mnem in ("uxtl", "scvtf", "usra", "umull", "umlal", "trn1", "trn2", "rev64", "fmul"):
                assert mnem in dis, f"aarch64: missing NEON instruction {mnem}"
        a64_gcc = shutil.which("aarch64-linux-gnu-gcc")
        qemu = shutil.which("qemu-aarch64")
        if a64_gcc and qemu and os.path.isdir("/usr/aarch64-linux-gnu"):
            a64_exe = os.path.join(td, "a64.exe")
            run_cmd([a64_gcc, "-O2", hf, a64_o, "-o", a64_exe])
            got = run_cmd([qemu, "-L", "/usr/aarch64-linux-gnu", a64_exe]).stdout.strip()
            assert got == oracle, f"aarch64-qemu hash mismatch: got={got} oracle={oracle}"

    print(f"vplan_svec_kernels passed (oracle={oracle})")


if __name__ == "__main__":
    main()
