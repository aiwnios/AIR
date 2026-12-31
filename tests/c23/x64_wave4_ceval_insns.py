#!/usr/bin/env python3
"""Regression test for Wave-4B x86-64 CPython ceval / pyhash / long / dict codegen wins."""

import os
import platform
import re
import subprocess as sp
import sys
import tempfile
from pathlib import Path

SRC = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint64_t g_null_ref = UINT64_C(0x123456789abcdef0);
static uint64_t g_cmp_ref  = UINT64_C(0x0fedcba987654321);
static uint64_t g_sink     = 0;

/* 1. RIP-relative AIR_DATA_ADDR folding (load, store, cmp, 8B struct copy). */
typedef struct { uint64_t bits; } StackRef;
static const StackRef kNullRef = { UINT64_C(0xdeadbeefcafebabe) };

__attribute__((noinline))
uint64_t rip_fold_ops(StackRef *slot, uint64_t x) {
    uint64_t r = g_null_ref;
    if (x == g_cmp_ref) r ^= 0x55aa55aaULL;
    g_sink = r + x;
    *slot = kNullRef;
    return r;
}

/* 2. Direct memory-indirect JMPI + 16-bit bytecode dispatch + negative index SEXT(SUB32/NEG32). */
__attribute__((noinline))
int64_t dispatch_neg_index(const uint16_t *code, int64_t *stack_base) {
    static void *const jt[4] = { &&op0, &&op1, &&op2, &&op3 };
    int64_t *sp = stack_base + 16;
    const uint16_t *ip = code;
    uint16_t word = *ip++;
    unsigned op = word & 0xffu;
    int oparg = (int)(word >> 8);
    int64_t acc = 0;
    goto *jt[op];
op0:
    /* Exercises stack[-1 - oparg], stack[-2 - oparg], stack[-oparg] SEXT(SUB32/NEG32)! */
    acc += sp[-1 - oparg] * 3 + sp[-2 - oparg] * 5 + sp[-oparg];
    word = *ip++; op = word & 0xffu; oparg = (int)(word >> 8);
    goto *jt[op];
op1:
    sp[0] = acc ^ (int64_t)oparg;
    sp += 1;
    word = *ip++; op = word & 0xffu; oparg = (int)(word >> 8);
    goto *jt[op];
op2:
    sp -= 1;
    acc += sp[0];
    word = *ip++; op = word & 0xffu; oparg = (int)(word >> 8);
    goto *jt[op];
op3:
    return acc + sp[-1 - oparg];
}

/* 3. SipHash-1-3 style 64-bit rotate folding (ror/rorx) + 32-bit rotate. */
#define ROTL64(x, b) (((x) << (b)) | ((x) >> (64 - (b))))
__attribute__((noinline))
uint64_t sipround_fn(uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3) {
    v0 += v1; v1 = ROTL64(v1, 13); v1 ^= v0; v0 = ROTL64(v0, 32);
    v2 += v3; v3 = ROTL64(v3, 16); v3 ^= v2;
    v0 += v3; v3 = ROTL64(v3, 21); v3 ^= v0;
    v2 += v1; v1 = ROTL64(v1, 17); v1 ^= v2; v2 = ROTL64(v2, 32);
    return v0 ^ v1 ^ v2 ^ v3;
}

/* 4. Exact u32 div/mod by 10 and 10^9 (long_to_decimal_string_internal pattern). */
__attribute__((noinline))
uint64_t u32_decimal_check(uint32_t x) {
    uint32_t q10 = x / 10u;
    uint32_t r10 = x % 10u;
    uint32_t q9  = x / 1000000000u;
    uint32_t r9  = x % 1000000000u;
    return ((uint64_t)q10 << 32) ^ ((uint64_t)r10 << 24) ^ ((uint64_t)q9 << 16) ^ (uint64_t)r9;
}

/* 5. Indirect call direct callee + RMW decref + js/jns SF reuse + zero store + dead self-store. */
typedef uint64_t (*fn1_t)(uint64_t);
typedef uint64_t (*fn3_t)(uint64_t, uint64_t, uint64_t);
struct Obj { uint32_t refcnt; fn1_t dealloc; fn3_t call3; uint64_t payload; };

__attribute__((noinline))
uint64_t decref_and_icall(struct Obj *o, uint64_t *sp_slot, int32_t cnt) {
    uint64_t sp = *sp_slot;
    *sp_slot = sp; /* dead load->self-store */
    uint64_t out = 0;
    if (--o->refcnt == 0) {
        out = o->dealloc(o->payload);
    }
    int32_t n = cnt - 1;
    if (n < 0) out ^= 0x1111ULL;
    o->payload = 0;
    return out + o->call3(sp, (uint64_t)(uint32_t)n, out);
}

__attribute__((noinline)) static uint64_t cb1(uint64_t x) { return x * 17ULL + 3ULL; }
__attribute__((noinline)) static uint64_t cb3(uint64_t a, uint64_t b, uint64_t c) {
    return (a ^ (b << 5)) + c * 7ULL;
}

int main(void) {
    StackRef sr = { 0 };
    uint64_t r1 = rip_fold_ops(&sr, g_cmp_ref);
    uint64_t r2 = rip_fold_ops(&sr, 42ULL);
    printf("rip:%016llx %016llx %016llx %016llx\n",
           (unsigned long long)r1, (unsigned long long)r2,
           (unsigned long long)sr.bits, (unsigned long long)g_sink);

    int64_t stack[32];
    for (int i = 0; i < 32; i++) stack[i] = (int64_t)(i * 101 - 777);
    uint16_t prog[] = {
        (uint16_t)(0 | (0 << 8)),
        (uint16_t)(0 | (3 << 8)),
        (uint16_t)(1 | (7 << 8)),
        (uint16_t)(0 | (5 << 8)),
        (uint16_t)(2 | (0 << 8)),
        (uint16_t)(3 | (2 << 8)),
    };
    printf("disp:%lld\n", (long long)dispatch_neg_index(prog, stack));

    uint64_t h = sipround_fn(0x736f6d6570736575ULL, 0x646f72616e646f6dULL,
                             0x6c7967656e657261ULL, 0x7465646279746573ULL);
    printf("sip:%016llx\n", (unsigned long long)h);

    static const uint32_t div_edges[] = {
        0u, 1u, 9u, 10u, 11u, 99u, 100u, 999999999u, 1000000000u,
        1000000001u, 2147483647u, 2147483648u, 4294967294u, 4294967295u
    };
    uint64_t dacc = 0;
    for (size_t i = 0; i < sizeof(div_edges) / sizeof(div_edges[0]); i++)
        dacc = dacc * 131ULL + u32_decimal_check(div_edges[i]);
    uint32_t rng = 0x12345678u;
    for (int i = 0; i < 4096; i++) {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        dacc = dacc * 131ULL + u32_decimal_check(rng);
    }
    printf("div:%016llx\n", (unsigned long long)dacc);

    struct Obj obj = { 2u, cb1, cb3, 99ULL };
    uint64_t spv = 0x5555ULL;
    uint64_t c1 = decref_and_icall(&obj, &spv, 0);
    obj.payload = 123ULL;
    uint64_t c2 = decref_and_icall(&obj, &spv, 5);
    obj.refcnt = 1u; obj.payload = 77ULL;
    uint64_t c3 = decref_and_icall(&obj, &spv, INT32_MIN);
    printf("icall:%016llx %016llx %016llx %u %llu\n",
           (unsigned long long)c1, (unsigned long long)c2, (unsigned long long)c3,
           obj.refcnt, (unsigned long long)obj.payload);
    return 0;
}
"""


def disasm(obj, fn):
    return sp.check_output(
        ["objdump", "-d", "--no-show-raw-insn", f"--disassemble={fn}", str(obj)],
        text=True,
    )


def main():
    if sys.platform != "linux" or platform.machine() != "x86_64":
        return 77
    aircc = Path(sys.argv[1]).resolve()
    host_cc = sys.argv[2]
    env = dict(os.environ, AIR_ALLOC_VERIFY="1")

    with tempfile.TemporaryDirectory(prefix="air-wave4b-") as td:
        d = Path(td)
        src = d / "test.c"
        src.write_text(SRC)

        ref_exe = d / "ref"
        sp.run([host_cc, "-O2", str(src), "-o", str(ref_exe)], check=True)
        expected = sp.check_output([str(ref_exe)], text=True)

        for flags in (["-O2"], ["-O3"], ["-O3", "-g", "-fno-omit-frame-pointer"]):
            obj = d / ("air_" + "_".join(f.lstrip("-") for f in flags) + ".o")
            exe = d / ("air_" + "_".join(f.lstrip("-") for f in flags))
            sp.run([str(aircc), *flags, "-c", str(src), "-o", str(obj)], check=True, env=env)
            sp.run([host_cc, "-no-pie", str(obj), "-o", str(exe)], check=True)
            got = sp.check_output([str(exe)], text=True)
            assert got == expected, f"mismatch for {flags}:\ngot:\n{got}\nexpected:\n{expected}"

            if "-O3" in flags:
                # 1. RIP-relative load/store/cmp folding (no `lea 0x0(%rip)`).
                asm_rip = disasm(obj, "rip_fold_ops")
                assert "lea" not in asm_rip, f"expected RIP-folded load/store/cmp:\n{asm_rip}"

                # 2. Direct memory-indirect `jmp *(%r1,%r2,8)` for dispatch.
                asm_disp = disasm(obj, "dispatch_neg_index")
                assert re.search(r"\bjmp\s+\*\(", asm_disp), f"expected jmp *(mem):\n{asm_disp}"

                # 3. Native rotate folding (`ror`/`rorx`) in SipHash round.
                asm_sip = disasm(obj, "sipround_fn")
                rots = re.findall(r"\b(?:ror|rorx)\b", asm_sip)
                assert len(rots) >= 6, f"expected >=6 rotates in sipround_fn, got {len(rots)}:\n{asm_sip}"

                # 4. Exact u32 magic multiply for /10 and /10^9 (no `div` insn!).
                asm_div = disasm(obj, "u32_decimal_check")
                assert not re.search(r"\bdiv[lq]?\b", asm_div), f"unexpected div in u32_decimal_check:\n{asm_div}"

                # 5. RMW `decl` + SF `js`/`jns` reuse + direct zero store in decref_and_icall.
                asm_ic = disasm(obj, "decref_and_icall")
                assert re.search(r"\bdecl\b", asm_ic), f"expected decl RMW:\n{asm_ic}"
                assert re.search(r"\bmovq\s+\$0x0,", asm_ic), f"expected direct movq $0 store:\n{asm_ic}"
                assert not re.search(r"\bmov\s+%r[a-z0-9]+,%r11\b", asm_ic), (
                    f"unexpected redundant reg->r11 callee copy:\n{asm_ic}"
                )

    print("Wave-4B x86-64 ceval/pyhash/long/dict regression passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
