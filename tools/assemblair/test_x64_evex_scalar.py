#!/usr/bin/env python3
"""Check all pinned scalar EVEX NDS forms, exact bytes and masked execution."""
import argparse
import os
from pathlib import Path
import platform
import shutil
import subprocess as sp
import tempfile

from test_x64_generated_vectors import CSV, object_text, read_forms, require_bytes
from test_x64_fma3 import command

PROBE = """
.text
evex_scalar_probe:
    vmovups (%rdi),%zmm4
    vmovups (%rsi),%xmm21
    vaddss (%rdx),%xmm21,%xmm4{%k2}
    vmovups %zmm4,0(%r8)
    vmovups (%rdi),%zmm4
    vaddss (%rdx),%xmm21,%xmm4{%k2}{z}
    vmovups %zmm4,64(%r8)
    vmovups 64(%rdi),%zmm4
    vmovups 16(%rsi),%xmm21
    vaddsd (%rcx),%xmm21,%xmm4{%k2}
    vmovups %zmm4,128(%r8)
    vmovups 64(%rdi),%zmm4
    vaddsd (%rcx),%xmm21,%xmm4{%k2}{z}
    vmovups %zmm4,192(%r8)
    ret
"""

# The scalar slice does not implement KMOVW. This reference shim sets the
# opmask supplied by the test and jumps into the actual candidate object.
SHIM = """
.text
.globl run_probe
run_probe:
    kmovw %r9d,%k2
    jmp evex_scalar_probe
"""

ORACLE = r"""
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
extern void run_probe(const void *, const void *, const float *, const double *, void *, unsigned);

int main(void) {
    if (!__builtin_cpu_supports("avx512f")) {
        puts("SKIP hardware AVX512F execution");
        return 0;
    }
    const long page = sysconf(_SC_PAGESIZE);
    if (page < 16) return 1;
    char *p = mmap(0, 2 * page, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED || mprotect(p + page, page, PROT_NONE)) return 2;
    float *f = (float *)(p+page-4);
    double *d = (double *)(p+page-8);
    *d = 1.0; /* Its top bytes can also be loaded as a finite float. */
    float float_input;
    memcpy(&float_input, f, sizeof float_input);
    struct { float f[16]; double d[8]; } initial;
    struct { float f[4]; double d[2]; } source = {{2.f,3.f,4.f,5.f},{6.,7.}};
    struct { float f[2][16]; double d[2][8]; } out;
    for (int i=0; i<16; ++i) initial.f[i] = -9.f;
    for (int i=0; i<8; ++i) initial.d[i] = -8.;
    for (int live=0; live<=1; ++live) {
        memset(&out, 0xa5, sizeof out);
        /* Disabled low bit + enabled high bits: no memory access, low
           element merges/zeros, upper 128-bit lanes still copy vvvv. */
        run_probe(&initial, &source, live ? f : (float *)(p+page),
                  live ? d : (double *)(p+page), &out, live ? 1u : 0xfffeu);
        for (int z=0; z<=1; ++z) {
            for (int i=0; i<16; ++i) {
                float exp = i ? (i<4 ? source.f[i] : 0.f) :
                    (live ? source.f[0]+float_input : z ? 0.f : initial.f[0]);
                if (out.f[z][i] != exp) return 3;
            }
            for (int i=0; i<8; ++i) {
                double exp = i ? (i<2 ? source.d[i] : 0.) :
                    (live ? source.d[0]+*d : z ? 0. : initial.d[0]);
                if (out.d[z][i] != exp) return 4;
            }
        }
    }
    puts("PASS scalar m32/m64 guard pages, masked merge/zero, copied XMM upper lanes and cleared ZMM tail");
}
"""

BAD = (
    "vaddss %ymm2,%ymm3,%ymm4{%k1}",
    "vaddss %xmm32,%xmm3,%xmm4{%k1}",
    "vaddss %xmm2,%xmm3,%xmm4{%k0}",
    "vaddss %xmm2,%xmm3,%xmm4{z}",
    "vaddss %xmm2{%k1},%xmm3,%xmm4",
    "vaddss (%r13){1to4},%xmm3,%xmm4{%k1}",
    "vaddss {rn-sae},(%rax),%xmm3,%xmm4{%k1}",
    "vgetmantss {sae},$1,%xmm2,%xmm3,%xmm4{%k1}",
)


def cases(rows):
    yield ("vaddss {rn-sae},%xmm2,%xmm3,%xmm4{%k1}", "vaddss xmm4{k1},xmm3,xmm2,{rn-sae}", True)
    for row in rows:
        mnemonic = row["name"].lower()
        scale = int(row["op2"].rsplit("/M", 1)[1]) // 8
        att_imm, hc_imm = ("$0x1b,", ",0x1b") if row["op3"] else ("", "")
        for att, hc, att_dest, hc_dest in (
            ("%xmm29", "xmm29", "%xmm31", "xmm31"),
            (f"{-128*scale}(%r13,%r12,4)", f"[r13+r12*4-{128*scale}]", "%xmm4{%k1}", "xmm4{k1}"),
            (f"{127*scale}(%r13)", f"[r13+{127*scale}]", "%xmm31{%k7}{z}", "xmm31{k7}{z}"),
            (f"{128*scale}(%r13)", f"[r13+{128*scale}]", "%xmm31{%k7}", "xmm31{k7}"),
            ("1(%r13)", "[r13+1]", "%xmm31{%k7}{z}", "xmm31{k7}{z}"),
        ):
            yield (f"{mnemonic} {att_imm}{att},%xmm30,{att_dest}",
                   f"{mnemonic} {hc_dest},xmm30,{hc}{hc_imm}", True)
    for name in ("vaddss", "vaddsd", "vfmadd132ss", "vfmadd231sd"):
        yield f"{name} %xmm2,%xmm3,%xmm4", f"{name} xmm4,xmm3,xmm2", False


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
    rows = [r for r in read_forms(CSV) if r["source"] == "verified:evex" and
            r["tuple"].startswith("scalar") and r["op2"].startswith("RM:XMM/")]
    if len(rows) != 52:
        raise SystemExit(f"expected all 52 pinned scalar EVEX forms, found {len(rows)}")
    forms = list(cases(rows))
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
            require_bytes(object_text(args.objcopy, "llvm.o", d), expected, "scalar EVEX LLVM versus GNU")
        if stand:
            for dialect, pos in (("att", 0), ("holyc", 1)):
                actual, offsets = bytearray(), []
                for item in forms:
                    encoded = bytes.fromhex(command([stand, dialect, item[pos]], d).decode())
                    if not encoded or (encoded[0] == 0x62) != item[2]:
                        raise SystemExit("did not preserve expected scalar prefix: " + item[pos])
                    if item[2] and (encoded[3] & 0x70)!=(0x10 if "rn-sae" in item[pos] else 0):
                        raise SystemExit("scalar EVEX enables unexpected L'L/EVEX.b: " + item[pos])
                    actual.extend(encoded)
                    offsets.append((len(actual), item[pos]))
                require_bytes(actual, expected, f"scalar EVEX {dialect} versus GNU", offsets)
        if air:
            command([air, "-fintegrated-as", "-c", "forms.s", "-o", "air.o"], d, env)
            require_bytes(object_text(args.objcopy, "air.o", d), expected, "scalar EVEX AIRcc versus GNU")
        for bad in BAD:
            if stand:
                p = sp.run([stand, "att", bad], cwd=d, capture_output=True, timeout=30)
                if not p.returncode or p.stdout:
                    raise SystemExit(f"accepted invalid standalone scalar EVEX: {bad}")
            if air:
                (d / "bad.s").write_text(".text\n" + bad + "\n")
                p = sp.run([air, "-fintegrated-as", "-c", "bad.s", "-o", "bad.o"],
                           env=env, cwd=d, capture_output=True, timeout=30)
                if not p.returncode or (d / "bad.o").exists():
                    raise SystemExit(f"accepted invalid AIRcc scalar EVEX: {bad}")
        print(f"{len(rows)} scalar descriptors, {len(forms)-4} EVEX statements exact; 4 VEX controls; {len(BAD)} refusals")
        if not args.cc or platform.system() != "Linux" or platform.machine() != "x86_64":
            print("SKIP ELF runtime fixture outside native Linux x86-64 with cc")
            return
        (d / "run.c").write_text(ORACLE)
        (d / "shim.s").write_text(SHIM)
        jobs = []
        if stand:
            (d / "probe.s").write_text(PROBE)
            jobs.append(("stand", [stand, "att", "probe.s", "--elf",
                                   "--export", "evex_scalar_probe", "-o", "stand.o"]))
        if air:
            (d / "native.s").write_text(".globl evex_scalar_probe\n" + PROBE)
            jobs.append(("air", [air, "-fintegrated-as", "-c", "native.s", "-o", "air.o"]))
        for target, assembler in jobs:
            command(assembler, d, env)
            command([args.cc, "-O2", "run.c", "shim.s", target + ".o", "-Wl,-z,noexecstack", "-o", target], d)
            print(f"{target}: {command([d / target], d).decode().strip()}")


if __name__ == "__main__":
    main()
