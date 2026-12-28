#!/usr/bin/env python3
"""Check descriptor-selected EVEX broadcast syntax and displacement scaling."""
import argparse
import csv
from pathlib import Path
import shutil
import subprocess as sp
import tempfile

from test_x64_generated_vectors import CSV, command, object_text, require_bytes


def cases():
    with CSV.open(newline="") as src:
        rows = [r for r in csv.DictReader(src) if r["source"] == "verified:evex" and r["vex_l"] == "2" and "+b" in r["tuple"]]
    if not rows:
        raise SystemExit("no verified EVEX broadcast forms")
    for row in rows:
        bits = int(row["tuple"].split("+b")[-1])
        element, lanes = bits // 8, 512 // bits
        imm = "IMM8" in (row["op2"], row["op3"])
        nds = row["op1"].startswith("VVVV:")
        att_mid, hc_mid = ("%zmm30,", ",zmm30") if nds else ("", "")
        name = row["name"].lower()
        for displacement, mask in ((127 * element, 0), (-128 * element, 7)):
            decor = f"{{1to{lanes}}}"
            prefix = "$0x1b," if imm else ""
            postfix = ",0x1b" if imm else ""
            att_mask = "{%k7}{z}" if mask else ""
            hc_mask = "{k7}{z}" if mask else ""
            yield (f"{name} {prefix}{displacement}(%r13,%r12,4){decor},{att_mid}%zmm31{att_mask}",
                   f"{name} zmm31{hc_mask}{hc_mid},[r13+r12*4{displacement:+d}]{decor}{postfix}")
    for name, lanes, magnitude in (("vaddps",16,4),("vaddpd",8,8)):
        suffix=f"{{1to{lanes}}}"
        # Positive beyond disp8, a small nonmultiple, a no-base SIB, and RIP.
        for value in (128*magnitude, 127):
            yield (f"{name} {value}(%r13){suffix},%zmm11,%zmm15",
                   f"{name} zmm15,zmm11,[r13+{value}]{suffix}")
        yield (f"{name} 64(,%r12,2){suffix},%zmm11,%zmm15",
               f"{name} zmm15,zmm11,[r12*2+64]{suffix}")
        # Numeric RIP is intentionally only exposed by the AT&T adapter.
        yield f"{name} 64(%rip){suffix},%zmm11,%zmm15", None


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
        "vaddps (%r13){1to8},%zmm30,%zmm31",
        "vaddpd (%r13){1to16},%zmm30,%zmm31",
        "vaddps %zmm4{1to16},%zmm5,%zmm6",
        "vaddps (%r13),%zmm5{1to16},%zmm6",
        "vaddps (%r13),%zmm5,%zmm6{1to16}",
        "vaddps (%r13){1to16}{1to16},%zmm30,%zmm31",
        "vaddps (%r13){1to16}{%k7},%zmm30,%zmm31",
        "vaddps (%r13){1to16},%ymm2,%ymm3",
        "vaddps value@PLT(%rip){1to16},%zmm30,%zmm31",
        "vaddps (%r13){1to32},%zmm30,%zmm31",
        "vaddps (%r13){1to16},%zmm30,%zmm31{%k0}{z}",
        "vaddps (%r13){1to16},%zmm30,%zmm31{z}",
    )
    with tempfile.TemporaryDirectory() as name:
        d = Path(name)
        (d / "broadcast.s").write_text(".text\n" + "\n".join(att for att, hc in forms) + "\n")
        command([args.gnu_as, "--64", "-o", "gnu.o", "broadcast.s"], d)
        expected = object_text(args.objcopy, "gnu.o", d)
        if args.llvm_mc:
            command([args.llvm_mc, "-triple", "x86_64-pc-linux-gnu", "-filetype=obj",
                     "-o", "llvm.o", "broadcast.s"], d)
            require_bytes(object_text(args.objcopy, "llvm.o", d), expected, "GNU versus LLVM broadcasts")

        if args.assemblair:
            tool = args.assemblair.resolve()
            actual = bytearray()
            offsets = []
            for att, hc in forms:
                encoded = bytes.fromhex(command([tool, "att", att], d).decode())
                actual.extend(encoded)
                offsets.append((len(actual), att))
                if hc:
                    other = bytes.fromhex(command([tool, "holyc", hc], d).decode())
                    require_bytes(other, encoded, "HolyC broadcast: " + hc)
            require_bytes(actual, expected, "AT&T Assemblair broadcasts versus GNU", offsets)
            for s in bad:
                err = sp.run([tool, "att", s], cwd=d, capture_output=True, timeout=30)
                if not err.returncode or err.stdout:
                    raise SystemExit("invalid broadcast accepted: " + s)

        if args.aircc:
            tool = args.aircc.resolve()
            command([tool, "-fintegrated-as", "-c", "broadcast.s", "-o", "air.o"], d)
            require_bytes(object_text(args.objcopy, "air.o", d), expected, "integrated AIRcc broadcasts versus GNU")
            for s in bad:
                (d / "bad.s").write_text(".text\n" + s + "\n")
                err = sp.run([tool, "-fintegrated-as", "-c", "bad.s", "-o", "bad.o"],
                             cwd=d, capture_output=True, timeout=30)
                if not err.returncode or (d / "bad.o").exists():
                    raise SystemExit("invalid integrated broadcast accepted: " + s)
    print(f"{len(forms)} exact EVEX broadcast/disp8 cases, {len(bad)} refusals")


if __name__ == "__main__":
    main()
