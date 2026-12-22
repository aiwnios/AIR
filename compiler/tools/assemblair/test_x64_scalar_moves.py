#!/usr/bin/env python3
"""Compare scalar move roles/shortest VEX alias and execute native mask/lane tests."""
import argparse
import os
from pathlib import Path
import platform
import shutil
import subprocess as sp
import tempfile

from test_x64_fma3 import command
from test_x64_generated_vectors import object_text, require_bytes

PROBE = """
.text
scalar_moves_probe:
    vmovups 0(%rdi),%zmm21
    vmovups 64(%rdi),%zmm22
    vmovss %xmm22,%xmm21,%xmm21{%k2}
    vmovups %zmm21,0(%rcx)
    vmovups 0(%rdi),%zmm21
    vmovss (%rsi),%xmm21{%k2}
    vmovups %zmm21,64(%rcx)
    vmovups 0(%rdi),%zmm21
    vmovss (%rsi),%xmm21{%k2}{z}
    vmovups %zmm21,128(%rcx)
    vmovss %xmm22,(%r8){%k2}
    vmovups 128(%rdi),%zmm21
    vmovups 192(%rdi),%zmm22
    vmovsd %xmm22,%xmm21,%xmm21{%k2}
    vmovups %zmm21,192(%rcx)
    vmovups 128(%rdi),%zmm21
    vmovsd (%rdx),%xmm21{%k2}
    vmovups %zmm21,256(%rcx)
    vmovups 128(%rdi),%zmm21
    vmovsd (%rdx),%xmm21{%k2}{z}
    vmovups %zmm21,320(%rcx)
    vmovsd %xmm22,8(%r8){%k2}
    ret
"""

SHIM = """
.text
.globl run_probe
run_probe:
    kmovw %r9d,%k2
    jmp scalar_moves_probe
"""

ORACLE = r"""
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
extern void run_probe(const void *, const void *, const void *, void *, void *, unsigned);

int main(void) {
    if (!__builtin_cpu_supports("avx512f")) {
        puts("SKIP hardware AVX512F execution");
        return 0;
    }
    const long page = sysconf(_SC_PAGESIZE);
    if (page < 64) return 1;
    char *p = mmap(0, 2 * page, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED || mprotect(p + page, page, PROT_NONE)) return 2;
    const float f = 13.f;
    float f_read;
    const double d = 19.;
    memcpy(p+page-8, &d, 8);
    memcpy(&f_read, p+page-4, sizeof f_read);
    struct { float f[2][16]; double d[2][8]; } in = {{{7.f, 2.f, 3.f, 4.f}, {f}}, {{8., 3.}, {d}}};
    struct { float f[3][16]; double d[3][8]; } out;
    for (int i=4; i<16; ++i) in.f[0][i] = -9.f;
    for (int i=2; i<8; ++i) in.d[0][i] = -8.;
    for (int live=0; live<=1; ++live) {
        char *end=p+page;
        memset(&out, 0xa5, sizeof out);
        memset(end-16, 0x5a, 8);
        run_probe(&in, live ? end-4 : end, live ? end-8 : end, &out, live ? end-16 : end,
                  live ? 1u : 0xfffeu);
        for (int mode=0; mode<3; ++mode) {
            for (int i=0; i<16; ++i) {
                float exp = i ? (!mode && i<4 ? in.f[0][i] : 0.f) :
                    (live ? (!mode ? f : f_read) : mode==2 ? 0.f : in.f[0][0]);
                if (out.f[mode][i] != exp) return 3;
            }
            for (int i=0; i<8; ++i) {
                double exp = i ? (!mode && i<2 ? in.d[0][i] : 0.) :
                    (live ? d : mode==2 ? 0. : in.d[0][0]);
                if (out.d[mode][i] != exp) return 4;
            }
        }
        if (live) {
            float fs; double ds;
            memcpy(&fs, end-16, 4); memcpy(&ds, end-8, 8);
            if (fs != f || ds != d || memcmp(end-12, "ZZZZ", 4)) return 5;
        }
    }
    puts("PASS scalar move masks, guard pages, store width and vvvv/zeroed upper lanes");
}
"""

BAD = (
    "vmovss %xmm3,%xmm4",
    "vmovsd %xmm3,%xmm4{%k1}",
    "vmovss (%r13),%xmm3,%xmm4",
    "vmovss %xmm3,%xmm4,(%r13)",
    "vmovsd %xmm3,(%r13){%k1}{z}",
    "vmovsd %xmm3{%k1},(%r13)",
    "vmovss (%r13){%k1},%xmm4",
    "vmovsd (%r13),%xmm4{%k0}",
    "vmovss (%r13),%xmm4{z}",
    "vmovss (%r13){1to4},%xmm4{%k1}",
    "vmovss %ymm2,%ymm3,%ymm4",
)


def cases():
    for name, scale in (("vmovss", 4), ("vmovsd", 8)):
        for b, v, d in ((3, 2, 4), (9, 2, 3), (3, 2, 9), (9, 2, 11), (29, 30, 31)):
            yield f"{name} %xmm{b},%xmm{v},%xmm{d}", f"{name} xmm{d},xmm{v},xmm{b}", d>15
        yield f"{name} %xmm2,%xmm3,%xmm4{{%k1}}{{z}}", f"{name} xmm4{{k1}}{{z}},xmm3,xmm2", True
        for off in (-128*scale, 127*scale, 128*scale, 1):
            yield f"{name} {off}(%r13),%xmm4", f"{name} xmm4,[r13{off:+d}]", False
            yield f"{name} %xmm4,{off}(%r13)", f"{name} [r13{off:+d}],xmm4", False
            yield (f"{name} {off}(%r13,%r12,4),%xmm31{{%k7}}{{z}}",
                   f"{name} xmm31{{k7}}{{z}},[r13+r12*4{off:+d}]", True)
            yield (f"{name} %xmm31,{off}(%r13){{%k2}}",
                   f"{name} [r13{off:+d}]{{k2}},xmm31", True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--assemblair", type=Path)
    parser.add_argument("--aircc", type=Path)
    parser.add_argument("--cc", default=shutil.which("cc"))
    parser.add_argument("--as", dest="gnu_as", default=shutil.which("as"))
    parser.add_argument("--objcopy", default=shutil.which("objcopy"))
    parser.add_argument("--llvm-mc", default=shutil.which("llvm-mc"))
    args = parser.parse_args()
    if not (args.assemblair or args.aircc) or not args.gnu_as or not args.objcopy:
        parser.error("requires GNU as, objcopy, and Assemblair or AIRcc")
    forms = list(cases())
    env = dict(os.environ, AIRCC_AS="/bin/false")
    stand = args.assemblair.resolve() if args.assemblair else None
    air = args.aircc.resolve() if args.aircc else None
    with tempfile.TemporaryDirectory() as name:
        d = Path(name)
        (d / "forms.s").write_text(".text\n" + "\n".join(f[0] for f in forms) + "\n")
        command([args.gnu_as, "--64", "-o", "gnu.o", "forms.s"], d)
        expected = object_text(args.objcopy, "gnu.o", d)
        if args.llvm_mc:
            command([args.llvm_mc, "-triple", "x86_64-pc-linux-gnu", "-filetype=obj",
                     "-o", "llvm.o", "forms.s"], d)
            require_bytes(object_text(args.objcopy, "llvm.o", d), expected, "scalar move LLVM versus GNU")
        if stand:
            for dialect, pos in (("att", 0), ("holyc", 1)):
                actual, offsets = bytearray(), []
                for item in forms:
                    encoded = bytes.fromhex(command([stand, dialect, item[pos]], d).decode())
                    if not encoded or (encoded[0] == 0x62) != item[2]:
                        raise SystemExit("wrong scalar move prefix: " + item[pos])
                    actual.extend(encoded)
                    offsets.append((len(actual), item[pos]))
                require_bytes(actual, expected, f"scalar move {dialect} versus GNU", offsets)
        if air:
            command([air, "-fintegrated-as", "-c", "forms.s", "-o", "air.o"], d, env)
            require_bytes(object_text(args.objcopy, "air.o", d), expected, "scalar move AIRcc versus GNU")
        for bad in BAD:
            if stand:
                p = sp.run([stand, "att", bad], cwd=d, capture_output=True, timeout=30)
                if not p.returncode or p.stdout:
                    raise SystemExit(f"accepted invalid standalone scalar move: {bad}")
            if air:
                (d / "bad.s").write_text(".text\n" + bad + "\n")
                p = sp.run([air, "-fintegrated-as", "-c", "bad.s", "-o", "bad.o"],
                           env=env, cwd=d, capture_output=True, timeout=30)
                if not p.returncode or (d / "bad.o").exists():
                    raise SystemExit(f"accepted invalid AIRcc scalar move: {bad}")
        print(f"{len(forms)} scalar move statements exact; {len(BAD)} refusals")
        if not args.cc or platform.system() != "Linux" or platform.machine() != "x86_64":
            print("SKIP ELF runtime fixture outside native Linux x86-64 with cc")
            return
        (d / "run.c").write_text(ORACLE)
        (d / "shim.s").write_text(SHIM)
        jobs = []
        if stand:
            (d / "probe.s").write_text(PROBE)
            jobs.append(("stand", [stand, "att", "probe.s", "--elf",
                                   "--export", "scalar_moves_probe", "-o", "stand.o"]))
        if air:
            (d / "native.s").write_text(".globl scalar_moves_probe\n" + PROBE)
            jobs.append(("air", [air, "-fintegrated-as", "-c", "native.s", "-o", "air.o"]))
        for target, assembler in jobs:
            command(assembler, d, env)
            command([args.cc, "-O2", "run.c", "shim.s", target + ".o", "-Wl,-z,noexecstack", "-o", target], d)
            print(f"{target}: {command([d / target], d).decode().strip()}")


if __name__ == "__main__":
    main()
