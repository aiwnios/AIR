#!/usr/bin/env python3
"""Check all pinned EVEX MOV roles without deriving a reverse register alias."""
import argparse
import csv
from pathlib import Path
import shutil
import subprocess as sp
import tempfile

from test_x64_generated_vectors import CSV, command, object_text, require_bytes


def cases():
    with CSV.open(newline="") as src:
        eligible = [r for r in csv.DictReader(src) if (r["source"] == "verified:evex" and r["name"].startswith("VMOV") and
                        r["tuple"].startswith("full") and not r["op2"] and not r["op3"])]
    if not eligible:
        raise SystemExit("no verified EVEX transfer rows")
    for row in eligible:
        name = row["name"].lower()
        l = int(row["vex_l"])
        vec, width = ("xmm", "ymm", "zmm")[l], 16 << l
        limit = 127 * width
        if row["op0"].startswith("MEM:"):
            yield (f"{name} %{vec}30,{limit}(%r13,%r12,4)", f"{name} [r13+r12*4+{limit}],{vec}30", True)
            yield (f"{name} %{vec}30,{limit+width}(%r13){{%k1}}", f"{name} [r13+{limit+width}]{{k1}},{vec}30", True)
        else:
            yield f"{name} %{vec}30,%{vec}31", f"{name} {vec}31,{vec}30", True
            yield (f"{name} {-limit-width}(%r13),%{vec}31{{%k7}}{{z}}",
                   f"{name} {vec}31{{k7}}{{z}},[r13-{limit+width}]", True)
    for vec in ("xmm", "ymm"):
        yield f"vmovups %{vec}3,%{vec}9", f"vmovups {vec}9,{vec}3", False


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
        "vmovdqu32 %zmm4,(%r13){%k1}{z}",
        "vmovdqu32 %zmm4,(%r13){%k0}",
        "vmovdqu32 %zmm4{%k1},(%r13)",
        "vmovdqu32 (%r13){%k1},%zmm4",
        "vmovdqu32 (%r13){1to16},%zmm4{%k1}{z}",
        "vmovdqu32 (%r13),(%r12)",
        "vmovdqu32 %ymm4,%zmm4{%k1}",
        "vmovdqu32 %zmm4,%zmm5{z}",
    )
    with tempfile.TemporaryDirectory() as name:
        d = Path(name)
        (d / "moves.s").write_text(".text\n" + "\n".join(att for att, hc, evex in forms) + "\n")
        command([args.gnu_as, "--64", "-o", "gnu.o", "moves.s"], d)
        expected = object_text(args.objcopy, "gnu.o", d)
        if args.llvm_mc:
            command([args.llvm_mc, "-triple", "x86_64-pc-linux-gnu", "-filetype=obj",
                     "-o", "llvm.o", "moves.s"], d)
            require_bytes(object_text(args.objcopy, "llvm.o", d), expected, "GNU versus LLVM EVEX transfers")
        if args.assemblair:
            tool = args.assemblair.resolve()
            for dialect, pos in (("att", 0), ("holyc", 1)):
                actual = bytearray()
                offsets = []
                for item in forms:
                    encoded = bytes.fromhex(command([tool, dialect, item[pos]], d).decode())
                    if not encoded or (encoded[0] == 0x62) != item[2]:
                        raise SystemExit("did not preserve expected transfer prefix: " + item[pos])
                    if item[2] and (encoded[2] & 0x78 != 0x78 or encoded[3] & 8 == 0):
                        raise SystemExit("EVEX transfer does not reserve vvvv/V': " + item[pos])
                    actual.extend(encoded)
                    offsets.append((len(actual), item[pos]))
                require_bytes(actual, expected, dialect + " EVEX transfer versus GNU", offsets)
            for s in bad:
                err = sp.run([tool, "att", s], cwd=d, capture_output=True, timeout=30)
                if not err.returncode or err.stdout:
                    raise SystemExit("invalid EVEX transfer accepted: " + s)
        if args.aircc:
            tool = args.aircc.resolve()
            command([tool, "-fintegrated-as", "-c", "moves.s", "-o", "air.o"], d)
            require_bytes(object_text(args.objcopy, "air.o", d), expected,
                          "integrated AIRcc EVEX transfers versus GNU")
            for s in bad:
                (d / "bad.s").write_text(".text\n" + s + "\n")
                err = sp.run([tool, "-fintegrated-as", "-c", "bad.s", "-o", "bad.o"],
                             cwd=d, capture_output=True, timeout=30)
                if not err.returncode or (d / "bad.o").exists():
                    raise SystemExit("invalid integrated EVEX transfer accepted: " + s)
    print(f"{sum(f[2] for f in forms)} exact EVEX MOV cases; 2 canonical VEX cases; {len(bad)} refusals")


if __name__ == "__main__":
    main()
