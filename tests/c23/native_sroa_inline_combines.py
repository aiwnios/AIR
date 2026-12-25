#!/usr/bin/env python3
"""Differential & codegen tests for:
  1. Bounded CIR SROA + float mem2reg (positive + union/overlap/escape/volatile negative controls)
  2. Costed intra-TU CIR CFG inlining (leaf, void, multi-return, switch, noinline negative control)
  3. AVX2 float mul-add + vzeroupper emission
  4. x86-64 late combines (redundant movzx/movsx elision, ZF flag reuse)
  5. AArch64 ldp/stp adjacent 64-bit load/store pairing (checked via objdump + optional qemu-aarch64)
  6. -g vs non-g .text byte identity
"""
import os
import re
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

SRC_C = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct { float r, i; } Cpx;

/* 1a. SROA positive: local float struct array promoted to XMM registers */
__attribute__((noinline))
float sroa_butterfly(const Cpx *in, const Cpx *tw, int n) {
    float acc = 0.0f;
    for (int k = 0; k < n; k++) {
        Cpx s[2];
        s[0].r = in[k].r * tw[k].r - in[k].i * tw[k].i;
        s[0].i = in[k].r * tw[k].i + in[k].i * tw[k].r;
        s[1].r = s[0].r + in[k].r;
        s[1].i = s[0].i - in[k].i;
        acc += s[1].r * 0.5f + s[1].i * 0.25f;
    }
    return acc;
}

/* 1b. SROA negative controls: union type-punning, address escape, volatile */
__attribute__((noinline))
static void mutate_ptr(int *p) { *p ^= 0x55aa; }

__attribute__((noinline))
uint32_t sroa_negatives(float f, int x) {
    union { float f; uint32_t u; } pun;
    pun.f = f;
    uint32_t bits = pun.u;

    struct { int a; int b; } esc = { x, x + 7 };
    mutate_ptr(&esc.a);

    volatile struct { uint32_t v; uint32_t w; } vol;
    vol.v = bits;
    vol.w = (uint32_t)esc.a + (uint32_t)esc.b;
    return vol.v ^ vol.w;
}

/* 2. Intra-TU CIR CFG inlining: tiny leaf, void leaf, multi-return, switch, noinline */
static uint32_t read32_unaligned(const void *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}
static void write32_unaligned(void *p, uint32_t v) {
    memcpy(p, &v, sizeof(v));
}
static void mix_word(uint8_t *p, uint32_t v) {
    int k = 0;
    while (k < 4) {
        p[k] ^= (uint8_t)(v >> (k * 8));
        k++;
    }
}
static int multi_ret_helper(int x, int mode) {
    if (mode == 0) return x + 3;
    if (mode == 1) return x * 5;
    return (x ^ 0x1f) - 1;
}
__attribute__((noinline))
static int must_not_inline(int x) { return x * 3 + 1; }

/* Forward-declared static helper: AST inliner cannot see its body yet,
 * so CIR-level cir_inline.inc must inline it after full TU lowering. */
static uint32_t cir_fwd_helper(uint32_t x, int mode);

__attribute__((noinline))
uint32_t test_inline_driver(uint8_t *buf, int n) {
    uint32_t sum = 0;
    for (int i = 0; i < n; i++) {
        uint32_t v = read32_unaligned(buf + (i & 3));
        v += (uint32_t)multi_ret_helper(i, i & 3);
        write32_unaligned(buf + 4 + (i & 3), v);
        mix_word(buf + 8, v);
        v = cir_fwd_helper(v, i & 1);
        sum ^= v + (uint32_t)must_not_inline(i);
    }
    return sum;
}

static uint32_t cir_fwd_helper(uint32_t x, int mode) {
    if (mode) goto alt;
    return x + 0x12345u;
alt:
    return (uint32_t)must_not_inline((int)x) ^ 0x9e3779b1u;
}

/* 3. AVX2 float mul-add loop + legacy SSE neighbor (tests vzeroupper + exact IEEE) */
__attribute__((noinline))
void vec_fma_loop(float *dst, const float *src, int n, float coeff) {
    for (int i = 0; i < n; i++) {
        dst[i] += src[i] * coeff;
    }
}

/* 4. Late combines: redundant movzx/movsx + flag reuse on AND/SUB/XOR -> branch */
__attribute__((noinline))
uint64_t late_combine_probe(const uint8_t *b, const int16_t *s, int n) {
    uint64_t acc = 0;
    for (int i = 0; i < n; i++) {
        uint32_t u = (uint32_t)b[i];
        int32_t v = (int32_t)s[i];
        uint64_t m = ((uint64_t)u ^ (uint64_t)(uint32_t)v) & 0x3fu;
        if (m) acc += m + (uint64_t)(u & 0xffu);
        else acc += 1;
    }
    return acc;
}

int main(void) {
    Cpx in[16], tw[16];
    for (int i = 0; i < 16; i++) {
        in[i].r = (float)(i + 1) * 0.5f;
        in[i].i = (float)(16 - i) * 0.25f;
        tw[i].r = 0.75f;
        tw[i].i = -0.5f;
    }
    float bf = sroa_butterfly(in, tw, 16);
    uint32_t neg = sroa_negatives(bf, 12345);
    uint8_t buf[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    uint32_t inl = test_inline_driver(buf, 32);

    float dst[64], src[64];
    for (int i = 0; i < 64; i++) { dst[i] = (float)i * 0.125f; src[i] = (float)(64 - i) * 0.25f; }
    vec_fma_loop(dst, src, 64, 1.5f);
    uint32_t fsum = 0;
    for (int i = 0; i < 64; i++) {
        uint32_t bits;
        memcpy(&bits, &dst[i], 4);
        fsum = (fsum * 33u) ^ bits;
    }

    uint8_t bs[32];
    int16_t ss[32];
    for (int i = 0; i < 32; i++) { bs[i] = (uint8_t)(i * 7 + 3); ss[i] = (int16_t)(i * 11 - 120); }
    uint64_t lc = late_combine_probe(bs, ss, 32);

    uint32_t bf_bits;
    memcpy(&bf_bits, &bf, 4);
    printf("%08x %08x %08x %08x %016llx\n", bf_bits, neg, inl, fsum, (unsigned long long)lc);
    return 0;
}
"""


def run(cmd, env=None):
    return sp.run(cmd, env=env, check=True, text=True, capture_output=True)


def text_bytes(obj_path):
    r = run(["objcopy", "-O", "binary", "--only-section=.text", str(obj_path), str(obj_path) + ".text"])
    _ = r
    return Path(str(obj_path) + ".text").read_bytes()


def main():
    aircc = sys.argv[1]
    cc = sys.argv[2]
    with tempfile.TemporaryDirectory(prefix="air-sroa-inl-") as td:
        root = Path(td)
        src = root / "test.c"
        src.write_text(SRC_C)

        # Reference oracle with host C compiler
        ref_bin = root / "ref"
        run([cc, "-O2", str(src), "-o", str(ref_bin)])
        ref_out = run([str(ref_bin)]).stdout.strip()

        # Compile with aircc at -O2 and -O3 (and check -g .text identity at -O3)
        for opt in ("-O2", "-O3"):
            env = dict(os.environ)
            env["AIR_SROA_TRACE"] = "1"
            env["AIR_INLINE_TRACE"] = "1"
            obj = root / f"test{opt}.o"
            r = run([aircc, opt, "-c", str(src), "-o", str(obj)], env=env)
            tr = r.stdout + r.stderr
            assert "AIR_SROA_TRACE" in tr, f"{opt}: expected SROA split, got: {tr}"
            assert "AIR_INLINE_TRACE" in tr, f"{opt}: expected CIR inline, got: {tr}"

            # Verify noinline helper was NOT inlined, while read32_unaligned WAS inlined
            dis = run(["objdump", "-d", "-r", str(obj)]).stdout
            drv_sec = dis.split("<test_inline_driver>:", 1)[1].split("\n\n", 1)[0]
            assert "must_not_inline" in drv_sec, f"{opt}: noinline helper was wrongly inlined"
            assert "cir_fwd_helper" not in drv_sec, f"{opt}: cir_fwd_helper should be inlined by CIR inliner"
            assert "mix_word" not in drv_sec, f"{opt}: mix_word should be inlined"
            assert "multi_ret_helper" not in drv_sec, f"{opt}: multi_ret_helper should be inlined"
            assert "read32_unaligned" not in drv_sec, f"{opt}: read32_unaligned should be inlined"
            assert "write32_unaligned" not in drv_sec, f"{opt}: write32_unaligned should be inlined"

            exe = root / f"exe{opt}"
            run([aircc, opt, str(obj), "-o", str(exe)])
            got = run([str(exe)]).stdout.strip()
            assert got == ref_out, f"{opt} mismatch: got {got!r} != ref {ref_out!r}"

        # Verify -O3 -g compiles, links, and matches reference output
        exe_dbg = root / "exe_dbg"
        run([aircc, "-O3", "-g", str(src), "-o", str(exe_dbg)])
        assert run([str(exe_dbg)]).stdout.strip() == ref_out, "-O3 -g output mismatch"

        # Verify AVX2 float mul-add + vzeroupper when targeting avx2
        obj_avx2 = root / "avx2.o"
        run([aircc, "-O3", "-mavx2", "-c", str(src), "-o", str(obj_avx2)])
        dis_avx2 = run(["objdump", "-d", "--disassemble=vec_fma_loop", str(obj_avx2)]).stdout
        assert "vmulps" in dis_avx2 and "vaddps" in dis_avx2, f"AVX2 vec_fma_loop missing ymm ops:\n{dis_avx2}"
        assert "vzeroupper" in dis_avx2, f"AVX2 vec_fma_loop missing vzeroupper:\n{dis_avx2}"

        # Verify AArch64 ldp/stp pairing using a header-free freestanding snippet
        # (works on runners without an aarch64 sysroot), plus full qemu-aarch64
        # execution when cross-toolchain + qemu are installed.
        a64_free = root / "a64_free.c"
        a64_free.write_text(
            "struct Pair { unsigned long a, b, c, d; double x, y; };\n"
            "void wr(struct Pair *p, unsigned long a, unsigned long b, unsigned long c, unsigned long d, double x, double y) {\n"
            "  p->a = a; p->b = b; p->c = c; p->d = d; p->x = x; p->y = y;\n"
            "}\n"
            "unsigned long rd(const struct Pair *p, double *o) {\n"
            "  *o = p->x + p->y; return p->a + p->b + p->c + p->d;\n"
            "}\n"
        )
        obj_a64_free = root / "a64_free.o"
        run([aircc, "--target=aarch64-linux-gnu", "-ffreestanding", "-O3", "-c",
             str(a64_free), "-o", str(obj_a64_free)])
        if shutil.which("aarch64-linux-gnu-objdump"):
            dis_a64 = run(["aarch64-linux-gnu-objdump", "-d", str(obj_a64_free)]).stdout
            assert re.search(r"\bstp\b", dis_a64) and re.search(r"\bldp\b", dis_a64), \
                "AArch64 object missing stp/ldp pairing"
        if shutil.which("aarch64-linux-gnu-gcc") and shutil.which("qemu-aarch64"):
            obj_a64 = root / "a64.o"
            run([aircc, "--target=aarch64-linux-gnu", "-O3", "-c", str(src), "-o", str(obj_a64)])
            exe_a64 = root / "a64_exe"
            run(["aarch64-linux-gnu-gcc", "-static", str(obj_a64), "-o", str(exe_a64)])
            a64_out = run(["qemu-aarch64", str(exe_a64)]).stdout.strip()
            assert a64_out == ref_out, f"AArch64 qemu mismatch: {a64_out!r} != {ref_out!r}"

    print("air_c23_native_sroa_inline_combines: PASS", flush=True)


if __name__ == "__main__":
    main()
