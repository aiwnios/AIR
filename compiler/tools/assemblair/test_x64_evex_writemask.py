#!/usr/bin/env python3
"""Verify the descriptor-proved, destination-only EVEX writemask modes."""
import argparse
import csv
import os
from pathlib import Path
import platform
import shutil
import subprocess as sp
import tempfile

from test_x64_generated_vectors import CSV, command, object_text, require_bytes


def run_new_shapes(work, args, env):
    if not args.cc or platform.system() != "Linux" or platform.machine() != "x86_64":
        return
    probe = """
.text
evex_readwrite_unary:
    vmovups (%rdi),%zmm31
    vmovups (%rsi),%zmm30
    vfmadd132ps (%rdx){1to16},%zmm30,%zmm31{%k2}{z}
    vmovups %zmm31,(%rcx)
    vgetmantps $0,(%rdx){1to16},%zmm30{%k2}
    vmovups %zmm30,64(%rcx)
    ret
"""
    # Test the candidate instructions, but use the reference assembler for
    # the surrounding mask setup (KMOV is not admitted by this catalog).
    (work / "shim.s").write_text("""
.text
.globl run_shape
run_shape:
    kmovw %r8d,%k2
    jmp evex_readwrite_unary
""")
    (work / "run.c").write_text(r"""
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
extern void run_shape(const float *, const float *, const float *, float *, unsigned);
int main(void) {
    if (!__builtin_cpu_supports("avx512f")) {
        puts("SKIP hardware AVX512F execution");
        return 0;
    }
    const long page=sysconf(_SC_PAGESIZE);
    if(page<16) return 1;
    char *m=mmap(0, 2*page, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if(m==MAP_FAILED || mprotect(m+page, page, PROT_NONE)) return 2;
    float *broadcast=(float *)(m+page-4);
    *broadcast=2.f;
    float x[16], add[16], out[32];
    for(int i=0;i<16;++i) {
        x[i]=(float)(i+3);
        add[i]=(float)(i+23);
    }
    for(unsigned live=0;live<2;++live) {
        unsigned mask=live?0xa5a5u:0;
        run_shape(x,add,live?broadcast:(float *)(m+page),out,mask);
        for(int i=0;i<16;++i) {
            unsigned active=(mask>>i)&1u;
            if(out[i]!=(active?x[i]*2.f+add[i]:0.f) ||
               out[i+16]!=(active?1.f:add[i])) return 3;
        }
    }
    puts("PASS EVEX read/write FMA and reserved-vvvv unary imm8; broadcast guard pages and mask policies");
}
""")
    jobs = []
    if args.assemblair:
        (work / "probe.s").write_text(probe)
        jobs.append(("stand", [args.assemblair.resolve(), "att", "probe.s", "--elf",
                               "--export", "evex_readwrite_unary", "-o", "stand.o"]))
    if args.aircc:
        (work / "native.s").write_text(".globl evex_readwrite_unary\n" + probe)
        jobs.append(("air", [args.aircc.resolve(), "-fintegrated-as", "-c", "native.s", "-o", "air.o"]))
    for label, argv in jobs:
        sp.run(argv, cwd=work, env=env, check=True, timeout=30)
        command([args.cc, "-O2", "run.c", "shim.s", label + ".o", "-Wl,-z,noexecstack", "-o", label], work)
        print(f"{label}: {command([work / label], work).decode().strip()}")



def cases():
    with CSV.open(newline="") as src:
        rows = [r for r in csv.DictReader(src) if r["source"] == "verified:evex" and r["op0"].startswith("REG:") and
                r["vex_l"] == "2" and r["tuple"].startswith("full+kz")]
    if not rows:
        raise SystemExit("no verified EVEX writemask forms")
    for row in rows:
        name = row["name"].lower()
        nds = row["op1"].startswith("VVVV:")
        att_mid, hc_mid = ("%zmm30,", ",zmm30") if nds else ("", "")
        # Cover the three enabled modes (absent, merge, zero) and both
        # physical second-source routes in one independent reference stream.
        for m, z, mem in ((0, False, False), (1, False, False), (7, True, True)):
            suffix = ("{%%k%d}" % m if m else "") + ("{z}" if z else "")
            attsrc, hcsrc = ("-8192(%r13,%r12,4)", "[r13+r12*4-8192]") if mem else ("%zmm29", "zmm29")
            prefix, postfix = ("$0x1b,", ",0x1b") if "IMM8" in (row["op2"], row["op3"]) else ("", "")
            yield (f"{name} {prefix}{attsrc},{att_mid}%zmm31{suffix}",
                   f"{name} zmm31{suffix.replace('%', '')}{hc_mid},{hcsrc}{postfix}")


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
    bad = (
        "vaddps %zmm4,%zmm5,%zmm6{%k0}",
        "vaddps %zmm4,%zmm5,%zmm6{%k8}",
        "vaddps %zmm4,%zmm5,%zmm6{z}",
        "vaddps %zmm4,%zmm5{%k7},%zmm6",
        "vaddps %zmm4{%k7},%zmm5,%zmm6{%k4}",
        "vaddps %zmm4,%zmm5,%zmm6{%k1}{%k2}",
        "vaddps %zmm4,%zmm5,%zmm6{%k1}{z}{z}",
        "vblendps $3,%xmm4,%xmm5,%xmm6{%k1}",
        "vaddps (%r13){1to8},%zmm30,%zmm31{%k1}{z}",
    )
    with tempfile.TemporaryDirectory() as name:
        d = Path(name)
        (d / "masks.s").write_text(".text\n" + "\n".join(att for att, hc in forms) + "\n")
        command([args.gnu_as, "--64", "-o", "gnu.o", "masks.s"], d)
        expected = object_text(args.objcopy, "gnu.o", d)
        if args.llvm_mc:
            command([args.llvm_mc, "-triple", "x86_64-pc-linux-gnu", "-filetype=obj",
                     "-o", "llvm.o", "masks.s"], d)
            require_bytes(object_text(args.objcopy, "llvm.o", d), expected, "GNU versus LLVM masks")

        if args.assemblair:
            tool = args.assemblair.resolve()
            for dialect, pos in (("att", 0), ("holyc", 1)):
                actual = bytearray()
                offsets = []
                for pair in forms:
                    actual.extend(bytes.fromhex(command([tool, dialect, pair[pos]], d).decode()))
                    offsets.append((len(actual), pair[pos]))
                require_bytes(actual, expected, dialect + " EVEX masks versus GNU", offsets)
            for s in bad:
                err = sp.run([tool, "att", s], cwd=d, capture_output=True, timeout=30)
                if not err.returncode or err.stdout:
                    raise SystemExit("invalid mask accepted: " + s)

        if args.aircc:
            tool = args.aircc.resolve()
            sp.run([tool, "-fintegrated-as", "-c", "masks.s", "-o", "air.o"],
                   cwd=d, env=env, check=True, timeout=30)
            require_bytes(object_text(args.objcopy, "air.o", d), expected, "integrated AIRcc masks versus GNU")
            for s in bad:
                (d / "bad.s").write_text(".text\n" + s + "\n")
                err = sp.run([tool, "-fintegrated-as", "-c", "bad.s", "-o", "bad.o"],
                             cwd=d, env=env, capture_output=True, timeout=30)
                if not err.returncode or (d / "bad.o").exists():
                    raise SystemExit("invalid integrated mask accepted: " + s)
        run_new_shapes(d, args, env)
    print(f"{len(forms)//3} verified mask-capable forms, {len(forms)} exact byte cases, {len(bad)} refusals")


if __name__ == "__main__":
    main()
