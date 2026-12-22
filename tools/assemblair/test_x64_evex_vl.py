#!/usr/bin/env python3
"""Check real AVX512VL bytes and preserve canonical VEX on low registers."""
import argparse
import csv
from pathlib import Path
import shutil
import subprocess as sp
import tempfile

from test_x64_generated_vectors import CSV, command, object_text, require_bytes


def cases():
    with CSV.open(newline="") as src:
        rows = [r for r in csv.DictReader(src) if r["source"] == "verified:evex" and
                "+b" in r["tuple"] and r["vex_l"] in ("0", "1")]
    if not rows:
        raise SystemExit("no verified EVEX VL broadcast rows")
    for row in rows:
        name = row["name"].lower()
        kind, width = ("xmm", 128) if row["vex_l"] == "0" else ("ymm", 256)
        nds = row["op1"].startswith("VVVV:")
        pre, post = ("$0x1b,", ",0x1b") if "IMM8" in (row["op2"], row["op3"]) else ("", "")
        att_mid = f"%{kind}30," if nds else ""
        hc_mid = f",{kind}30" if nds else ""
        yield (f"{name} {pre}%{kind}29,{att_mid}%{kind}31",
               f"{name} {kind}31{hc_mid},{kind}29{post}", True)
        bits = int(row["tuple"].split("+b")[-1])
        count = width // bits
        disp = 127 * (bits // 8)
        att_mid = f"%{kind}8," if nds else ""
        hc_mid = f",{kind}8" if nds else ""
        yield (f"{name} {pre}{disp}(%r13,%r12,4){{1to{count}}},{att_mid}%{kind}9{{%k1}}{{z}}",
               f"{name} {kind}9{{k1}}{{z}}{hc_mid},[r13+r12*4+{disp}]{{1to{count}}}{post}", True)
    for kind in ("xmm", "ymm"):
        yield (f"vaddps %{kind}3,%{kind}8,%{kind}9", f"vaddps {kind}9,{kind}8,{kind}3", False)
        yield (f"vaddpd (%r13),%{kind}8,%{kind}9", f"vaddpd {kind}9,{kind}8,[r13]", False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--assemblair", type=Path)
    parser.add_argument("--aircc", type=Path)
    parser.add_argument("--as", dest="gnu_as", default=shutil.which("as"))
    parser.add_argument("--objcopy", default=shutil.which("objcopy"))
    parser.add_argument("--llvm-mc", default=shutil.which("llvm-mc"))
    args = parser.parse_args()
    if not (args.assemblair or args.aircc) or not args.gnu_as or not args.objcopy:
        parser.error("requires GNU as, objcopy, and Assemblair or AIRcc")
    forms = list(cases())
    bad = (
        "vaddps %xmm29,%xmm30,%xmm32",
        "vaddps %ymm16,%xmm30,%xmm31",
        "vaddss %ymm16,%xmm1,%xmm3",
        "vcvtpd2ps (%r13),%xmm31",  # No guessed memory width for narrowing conversion.
        "vblendps $3,%xmm16,%xmm2,%xmm3",
        "vaddps (%r13){1to16},%xmm30,%xmm31{%k7}{z}",
        "vaddpd (%r13){1to8},%ymm30,%ymm31{%k7}{z}",
        "vaddpd (%r13){1to4},%ymm30,%ymm31{%k0}{z}",
        "vaddps %xmm4{%k1},%xmm5,%xmm31",
    )
    with tempfile.TemporaryDirectory() as name:
        d = Path(name)
        (d / "forms.s").write_text(".text\n" + "\n".join(att for att, hc, evex in forms) + "\n")
        command([args.gnu_as, "--64", "-o", "gnu.o", "forms.s"], d)
        expected = object_text(args.objcopy, "gnu.o", d)
        if args.llvm_mc:
            command([args.llvm_mc, "-triple", "x86_64-pc-linux-gnu", "-filetype=obj",
                     "-o", "llvm.o", "forms.s"], d)
            require_bytes(object_text(args.objcopy, "llvm.o", d), expected, "GNU versus LLVM AVX512VL")
        if args.assemblair:
            tool = args.assemblair.resolve()
            for dialect, pos in (("att", 0), ("holyc", 1)):
                actual = bytearray()
                offsets = []
                for item in forms:
                    encoded = bytes.fromhex(command([tool, dialect, item[pos]], d).decode())
                    if not encoded or (encoded[0] == 0x62) != item[2]:
                        raise SystemExit("did not preserve the expected prefix family: " + item[pos])
                    actual.extend(encoded)
                    offsets.append((len(actual), item[pos]))
                require_bytes(actual, expected, dialect + " EVEX VL versus GNU", offsets)
            for s in bad:
                err = sp.run([tool, "att", s], cwd=d, capture_output=True, timeout=30)
                if not err.returncode or err.stdout:
                    raise SystemExit("invalid VL form accepted: " + s)

        if args.aircc:
            tool = args.aircc.resolve()
            command([tool, "-fintegrated-as", "-c", "forms.s", "-o", "air.o"], d)
            require_bytes(object_text(args.objcopy, "air.o", d), expected, "integrated AIRcc VL versus GNU")
            for s in bad:
                (d / "bad.s").write_text(".text\n" + s + "\n")
                err = sp.run([tool, "-fintegrated-as", "-c", "bad.s", "-o", "bad.o"],
                             cwd=d, capture_output=True, timeout=30)
                if not err.returncode or (d / "bad.o").exists():
                    raise SystemExit("invalid integrated VL form accepted: " + s)
    print(f"{sum(f[2] for f in forms)} exact EVEX VL cases; {sum(not f[2] for f in forms)} canonical VEX cases; {len(bad)} refusals")


if __name__ == "__main__":
    main()
