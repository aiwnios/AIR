#!/usr/bin/env python3
"""Verify mixed VEX shapes reject wrong operands and execute a linked AVX object."""
import argparse
import os
from pathlib import Path
import platform
import shutil
import subprocess as sp
import tempfile

ASSEMBLY = """
.text
mixed:
    vpxor %xmm1,%xmm1,%xmm1
    vpinsrb $3,7(%rdi),%xmm1,%xmm2
    vpinsrw $2,6(%rdi),%xmm2,%xmm2
    vpinsrq $1,%rdx,%xmm2,%xmm3
    vpextrq $1,%xmm3,(%rsi)
    vpextrw $2,%xmm2,%eax
    vpmovmskb %xmm3,%ecx
    movl %ecx,-4(%rsi)
    ret
"""

C = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
extern uint64_t mixed(const void *in, void *out, uint64_t v);
int main(void) {
    if (!__builtin_cpu_supports("avx")) {
        puts("SKIP hardware AVX execution");
        return 0;
    }
    const long page = sysconf(_SC_PAGESIZE);
    if (page < 16) return 1;
    unsigned char *in = mmap(0, 2 * page, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    unsigned char *out = mmap(0, 2 * page, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (in == MAP_FAILED || out == MAP_FAILED ||
        mprotect(in + page, page, PROT_NONE) || mprotect(out + page, page, PROT_NONE)) return 2;
    in += page - 8;
    out += page - 8;
    memset(out - 8, 0x7f, 16);
    in[6] = 0xe0;
    in[7] = 0x80;
    const uint64_t inserted = UINT64_C(0x8000000000000000);
    uint64_t result = mixed(in, out, inserted);
    uint64_t stored;
    uint32_t mask, canary;
    memcpy(&stored, out, sizeof stored);
    memcpy(&mask, out - 4, sizeof mask);
    memcpy(&canary, out - 8, sizeof canary);
    if (result != 0x80e0 || stored != inserted || mask != 0x8038 ||
        canary != UINT32_C(0x7f7f7f7f)) return 3;
    puts("PASS guard-page lane reads, extracted word and qword, and vector sign mask");
}
"""

NEGATIVES = {
    "att": (
        "vpinsrb $1,%al,%xmm2,%xmm3",
        "vpinsrb $1,%r8,%xmm2,%xmm3",
        "vpinsrq $1,%edx,%xmm2,%xmm3",
        "vpinsrw $256,%r8d,%xmm2,%xmm3",
        "vpinsrw $1,(%rax),%ymm2,%xmm3",
        "vpextrw $1,%xmm2,%r9w",
        "vpextrq $1,%xmm2,%r9d",
        "vpextrd $1,%xmm2,(%r8,%rsp,2)",
        "vpmovmskb (%rax),%edx",
        "vmovmskpd %ymm2,%xmm3",
        "vpinsrd $1,%edx,%xmm2,%xmm3{%k1}",
    ),
    "holyc": ("VPINSRB XMM3,XMM2,AL,1", "VPEXTRQ R9D,XMM2,1", "VPMOVMSKB EDX,[RAX]"),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--assemblair", type=Path)
    parser.add_argument("--aircc", type=Path)
    parser.add_argument("--cc", default=shutil.which("cc"))
    args = parser.parse_args()
    if not (args.assemblair or args.aircc):
        parser.error("supply at least one candidate assembler")
    with tempfile.TemporaryDirectory() as name:
        work = Path(name)
        if args.assemblair:
            for dialect, cases in NEGATIVES.items():
                for text in cases:
                    p = sp.run([args.assemblair.resolve(), dialect, text], cwd=work,
                               timeout=15, capture_output=True)
                    if not p.returncode or p.stdout:
                        raise SystemExit(f"{dialect} admitted an invalid mixed form: {text}")
        if args.aircc:
            for text in NEGATIVES["att"]:
                (work / "bad.s").write_text(".text\n" + text + "\n")
                p = sp.run([args.aircc.resolve(), "-fintegrated-as", "-c", "bad.s", "-o", "bad.o"],
                           env=dict(os.environ, AIRCC_AS="/bin/false"), cwd=work,
                           timeout=15, capture_output=True)
                if not p.returncode or (work / "bad.o").exists():
                    raise SystemExit(f"AIRcc admitted an invalid mixed form: {text}")

        if not args.cc or platform.system() != "Linux" or platform.machine() != "x86_64":
            print("SKIP ELF runtime fixture outside native Linux x86-64 with cc")
            return
        (work / "mixed.s").write_text(ASSEMBLY)
        (work / "main.c").write_text(C)
        jobs = []
        if args.assemblair:
            jobs.append(("stand", [args.assemblair.resolve(), "att", "mixed.s",
                                  "--elf", "--export", "mixed", "-o", "stand.o"]))
        if args.aircc:
            (work / "integrated.s").write_text(".globl mixed\n" + ASSEMBLY)
            jobs.append(("air", [args.aircc.resolve(), "-fintegrated-as", "-c", "integrated.s", "-o", "air.o"]))
        for target, assembler in jobs:
            sp.run(assembler, cwd=work, timeout=30, check=True, env=dict(os.environ, AIRCC_AS="/bin/false"))
            sp.run([args.cc, "-O2", "main.c", target + ".o", "-Wl,-z,noexecstack", "-o", target],
                   cwd=work, timeout=30, check=True)
            print(f"{target}: {sp.check_output([work / target], cwd=work, timeout=30, text=True).strip()}")


if __name__ == "__main__":
    main()
