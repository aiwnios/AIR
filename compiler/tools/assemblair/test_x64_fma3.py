#!/usr/bin/env python3
"""Check exact FMA3 role bytes, refused shapes and linked fused execution."""
import argparse
import os
from pathlib import Path
import platform
import shutil
import subprocess as sp
import tempfile

from test_x64_generated_vectors import CSV, cases, object_text, read_forms, require_bytes

ASSEMBLY = """
.text
fma_probe:
    vmovups (%rdi),%xmm0
    vmovups (%rsi),%xmm1
    vfmadd132ss (%rdx),%xmm1,%xmm0
    vmovups %xmm0,(%rcx)
    vmovups 32(%rdi),%ymm0
    vmovups (%rsi),%ymm1
    vfmadd213ps 32(%rsi),%ymm1,%ymm0
    vmovups %ymm0,32(%rcx)
    vmovups 32(%rsi),%ymm0
    vmovups (%rsi),%ymm1
    vfmadd231ps 32(%rdi),%ymm1,%ymm0
    vmovups %ymm0,64(%rcx)
    ret
"""

C = r"""
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
extern void fma_probe(const float *x, const float *aux, const float *y, float *out);
int main(void) {
    if (!__builtin_cpu_supports("avx") || !__builtin_cpu_supports("fma")) {
        puts("SKIP hardware AVX/FMA execution");
        return 0;
    }
    const long page = sysconf(_SC_PAGESIZE);
    if (page < 16) return 1;
    unsigned char *buf = mmap(0, 2 * page, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED || mprotect(buf + page, page, PROT_NONE)) return 2;
    float *y = (float *)(buf + page - sizeof(float));
    y[0] = 0x1.fffffcp-1f;
    float x[16] = {0x1.000002p0f, 4.f, 8.f, 12.f};
    float aux[16] = {-1.f};
    float out[24] = {0};
    for (int i = 0; i < 8; ++i) {
        x[i+8] = (float)(i+3);
        if (i) aux[i] = (float)(2*i+7);
        aux[i+8] = (float)(i+11);
    }
    fma_probe(x, aux, y, out);
    if (out[0] != -0x1p-46f || out[1] != x[1] || out[2] != x[2] || out[3] != x[3]) {
        fprintf(stderr, "wrong scalar fused result or upper lanes: %a %a %a %a\n",
                out[0], out[1], out[2], out[3]);
        return 3;
    }
    for (int i = 0; i < 8; ++i) {
        const float expect = x[i+8] * aux[i] + aux[i+8]; /* exact small integers */
        if (out[i+8] != expect || out[i+16] != expect) {
            fprintf(stderr, "wrong 213/231 result in lane %d: %a %a != %a\n",
                    i, out[i+8], out[i+16], expect);
            return 4;
        }
    }
    puts("PASS fused scalar cancellation, preserved upper lanes and packed 213/231 roles");
}
"""

NEGATIVES = {
    "att": (
        "vfmadd123ps %xmm1,%xmm2,%xmm3",
        "vfmadd132ss %ymm1,%ymm2,%ymm3",
        "vfmadd231pd %xmm1,%ymm2,%ymm3",
        "vfmadd213ps $1,%xmm2,%xmm3",
        "vfmadd213ps %xmm1,(%rax),%xmm3",
        "vfmadd132sd %xmm1,%xmm2,(%rax)",
        "vfmsubadd132ss %xmm1,%xmm2,%xmm3",
    ),
    "holyc": ("VFMADD132SS YMM3,YMM2,YMM1", "VFMADD213PS XMM3,[RAX],XMM1"),
}


def command(args, work, env=None):
    return sp.check_output(args, cwd=work, timeout=30, env=env)


def all_fma_bytes(rows, args, work, env):
    active = list(cases(rows))
    (work / "forms.s").write_text(".text\n" + "\n".join(att for att, hc in active) + "\n")
    expected = None
    if args.gnu_as and args.objcopy:
        command([args.gnu_as, "--64", "-o", "gnu.o", "forms.s"], work)
        expected = object_text(args.objcopy, "gnu.o", work)
        if args.llvm_mc:
            command([args.llvm_mc, "-triple", "x86_64-pc-linux-gnu", "-filetype=obj",
                     "-o", "llvm.o", "forms.s"], work)
            require_bytes(object_text(args.objcopy, "llvm.o", work), expected, "FMA3 LLVM versus GNU")
    if args.assemblair:
        att = [command([args.assemblair.resolve(), "att", a], work).strip() for a, _ in active]
        hc = [command([args.assemblair.resolve(), "holyc", h], work).strip() for _, h in active]
        for (src, _), a, h in zip(active, att, hc):
            if a != h or not a:
                raise SystemExit(f"standalone FMA3 dialect bytes differ: {src}")
        if expected is not None:
            require_bytes(bytes.fromhex(b"".join(att).decode()), expected, "FMA3 standalone versus GNU")
    if args.aircc and expected is not None:
        command([args.aircc.resolve(), "-fintegrated-as", "-c", "forms.s", "-o", "air.o"], work, env)
        require_bytes(object_text(args.objcopy, "air.o", work), expected, "FMA3 AIRcc versus GNU")
    print(f"{len(rows)} VEX FMA3 descriptors, {len(active)} exact operand/address statements")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--assemblair", type=Path)
    parser.add_argument("--aircc", type=Path)
    parser.add_argument("--cc", default=shutil.which("cc"))
    parser.add_argument("--as", dest="gnu_as", default=shutil.which("as"))
    parser.add_argument("--objcopy", default=shutil.which("objcopy"))
    parser.add_argument("--llvm-mc", default=shutil.which("llvm-mc"))
    args = parser.parse_args()
    if not (args.assemblair or args.aircc):
        parser.error("supply at least one candidate assembler")
    rows = [r for r in read_forms(CSV) if r["source"] == "verified:vex" and r["feature"] == "FMA"]
    if len(rows) != 96:
        raise SystemExit(f"expected all 96 pinned FMA3 forms, found {len(rows)}")
    env = dict(os.environ, AIRCC_AS="/bin/false")
    with tempfile.TemporaryDirectory() as name:
        work = Path(name)
        all_fma_bytes(rows, args, work, env)
        if args.assemblair:
            for dialect, expressions in NEGATIVES.items():
                for text in expressions:
                    p = sp.run([args.assemblair.resolve(), dialect, text], cwd=work,
                               timeout=15, capture_output=True)
                    if not p.returncode or p.stdout:
                        raise SystemExit(f"{dialect} admitted an invalid FMA3 form: {text}")
        if args.aircc:
            for text in NEGATIVES["att"]:
                (work / "bad.s").write_text(".text\n" + text + "\n")
                p = sp.run([args.aircc.resolve(), "-fintegrated-as", "-c", "bad.s", "-o", "bad.o"],
                           env=env, cwd=work, timeout=15, capture_output=True)
                if not p.returncode or (work / "bad.o").exists():
                    raise SystemExit(f"AIRcc admitted an invalid FMA3 form: {text}")

        if not args.cc or platform.system() != "Linux" or platform.machine() != "x86_64":
            print("SKIP ELF runtime fixture outside native Linux x86-64 with cc")
            return
        (work / "probe.c").write_text(C)
        jobs = []
        if args.assemblair:
            (work / "probe.s").write_text(ASSEMBLY)
            jobs.append(("stand", [args.assemblair.resolve(), "att", "probe.s", "--elf",
                                   "--export", "fma_probe", "-o", "stand.o"]))
        if args.aircc:
            (work / "native.s").write_text(".globl fma_probe\n" + ASSEMBLY)
            jobs.append(("air", [args.aircc.resolve(), "-fintegrated-as", "-c", "native.s", "-o", "air.o"]))
        for target, assembler in jobs:
            command(assembler, work, env)
            command([args.cc, "-O2", "probe.c", target + ".o", "-Wl,-z,noexecstack", "-o", target], work)
            print(f"{target}: {command([work / target], work).decode().strip()}")


if __name__ == "__main__":
    main()
