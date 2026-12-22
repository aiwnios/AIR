"""Offline AArch64 scalar and data descriptors plus standalone byte parity."""
import csv
import os
from pathlib import Path
import random
import re
import shutil
import subprocess as sp
import sys
import tempfile

tool = Path(sys.argv[1]).resolve()
root = Path(__file__).resolve().parents[3]
gen = root / "tools/gen_aarch64_assemblair.py"
source = root / "compiler/holyc/asm/AArch64_ops.csv"
output = root / "compiler/tools/assemblair/aarch64_forms.inc"
base = os.environ.get("ASSEMBLAIR_A64_LEGACY")
if base:
    base = Path(base).resolve(strict=True)
good, bad = [], []
for reg, zr, stack, mixed in (("x", "xzr", "sp", "w"), ("w", "wzr", "wsp", "x")):
    for op in ("add", "sub", "adds", "subs", "and", "orr", "eor"):
        for (d, n, m) in ((0, 0, 0), (3, 18, 30), (30, 20, 1)):
            good.append(f"{op} {reg}{d},{reg}{n},{reg}{m}")
        good.append(f"{op} {zr},{zr},{zr}")
        bad.extend([f"{op} {reg}0,{reg}0,{mixed}0", f"{op} {stack},{reg}0,{reg}1",
                    f"{op} {reg}0,{reg}1,{stack}"])
    good.extend([f"cmp {reg}30,{reg}7", f"cmp {zr},{zr}"])
    for op in ("add", "sub", "adds", "subs", "cmp"):
        dst = stack if op in ("add", "sub") else zr
        if op == "cmp":
            ops = (f"{stack},", f"{reg}30,")
        else:
            ops = (f"{dst},{stack},", f"{reg}30,{reg}9,")
            wrong = zr if op in ("add", "sub") else stack
            bad.append(f"{op} {wrong},{stack},#1")
        for operands in ops:
            good.extend(f"{op} {operands}#{n}{shift}"
                        for n in (0, 1, 4095) for shift in ("", ",lsl #12"))
            bad.extend(f"{op} {operands}{imm}" for imm in ("#-1", "#4096", "#1,lsl #8"))
    bad.extend([f"and {reg}0,{reg}1,#1", f"cmp {zr},#1", f"cmp {stack},{reg}0"])
good.extend(("nop", "ret", "  Nop  "))
bad.extend(("nop #0", "nop;nop", "hint #0", "movn x0,#1", "ldr x0, label"))
for reg, zr, stack, mixed in (("x", "xzr", "sp", "w"), ("w", "wzr", "wsp", "x")):
    scale = 8 if reg == "x" else 4
    for op in ("ldr", "str"):
        for data in (f"{reg}0", f"{reg}30", zr):
            for base_reg in ("x0", "x30", "sp"):
                good.extend([f"{op} {data},[{base_reg}]",
                             *(f"{op} {data},[{base_reg},#{n * scale}]" for n in (0, 1, 21, 4095))])
        bad.extend((f"{op} {stack},[sp]", f"{op} {reg}1,[xzr]", f"{op} {reg}1,[w0]",
                    f"{op} {reg}1,[wsp]", f"{op} {reg}1,[x0,x1]",
                    f"{op} {reg}1,[x0],#8", f"{op} {reg}1,[x0,#8]!",
                    f"{op} {reg}1,[x0,#8", f"{op} {reg}1,[x0,#{4096 * scale}]",
                    f"{op} {reg}1,[x0,#-{scale}]", f"{op} {reg}1,[x0,#{scale - 1}]"))
    for op in ("movz", "movk"):
        for data in (f"{reg}0", f"{reg}30", zr):
            good.extend(f"{op} {data},#{value}{shift}" for value in (0, 1, 0x8000, 0xffff)
                        for shift in ["", *(f",lsl #{n}" for n in range(0, 8 * scale, 16))])
        bad.extend((f"{op} {stack},#1", f"{op} {reg}1,#-1", f"{op} {reg}1,#65536",
                    f"{op} {reg}1,#1,lsl #8", f"{op} {reg}1,#1,lsl #-16",
                    f"{op} {reg}1,#1,lsl #{scale * 8}", f"{op} {reg}1,#1,asr #16"))
    data = (f"{reg}0", f"{reg}30", zr, stack)
    good.extend(f"mov {dst},{src}" for dst in data for src in data
                if {dst, src} != {stack, zr})
    bad.extend((f"mov {stack},{zr}", f"mov {zr},{stack}", f"mov {reg}1,{mixed}1",
                f"mov {stack},{mixed}1", f"mov {reg}1,#0", f"mov {reg}1,{reg}3,lsl #1"))


def command_path(exe, text):
    return sp.run([exe, "aarch64", text], capture_output=True, timeout=10)

actual = []
for stmt in good + bad:
    run = command_path(tool, stmt)
    if base:
        old = command_path(base, stmt)
        assert (old.returncode, old.stdout, old.stderr) == (run.returncode, run.stdout, run.stderr), (
            stmt, old, run)
    if stmt in good:
        assert run.returncode == 0, (stmt, run)
        actual.append(bytes.fromhex(run.stdout.decode()))
    else:
        assert run.returncode != 0 and not run.stdout, (stmt, run)

oracle = shutil.which("llvm-mc")
if oracle:
    printed = sp.run([oracle, "-triple=aarch64", "-show-encoding"],
                     input=("\n".join(good) + "\n").encode(),
                     check=True, capture_output=True, timeout=30).stdout
    expected = [bytes(int(b, 16) for b in re.findall(rb"0x[0-9a-f]+", enc)) for enc in
                re.findall(rb"encoding: \[([^\]]+)\]", printed)]
    assert len(expected) == len(actual)
    assert expected == actual, [(s, a.hex(), b.hex()) for s, a, b in zip(good, actual, expected) if a != b]
for stmt, golden in (("nop", "1f2003d5"), ("ldr x0,[sp]", "e00340f9"),
                     ("str w30,[x30,#16380]", "deff3fb9"), ("mov sp,x0", "1f000091"),
                     ("mov x0,xzr", "e0031faa"), ("movk w0,#65535,lsl #16", "e0ffbf72")):
    assert actual[good.index(stmt)].hex() == golden

with tempfile.TemporaryDirectory(prefix="assemblair-aarch64-alu-") as directory:
    work = Path(directory)
    with source.open(newline="") as stream:
        table = list(csv.reader(stream))
    header, rows = table[0], table[1:]
    opcode, suffix, binary = map(header.index, ("Opcode", "appendage", "Binary"))
    first = next(i for i, row in enumerate(rows)
                 if len(row) > suffix and row[opcode] == "ADD" and row[suffix] == "w")
    csv_path, out = work/"source.csv", work/"table.inc"
    def save(values):
        with csv_path.open("w", newline="") as stream:
            csv.writer(stream, lineterminator="\n").writerows([header, *values])
    def generate(check=False):
        return sp.run([sys.executable, gen, "--input", csv_path, "--output", out,
                       *(["--check"] if check else [])], capture_output=True, timeout=20)
    save(rows)
    assert generate().returncode == 0 and out.read_bytes() == output.read_bytes()
    shuffle = rows[:]
    random.Random(12).shuffle(shuffle)
    save(shuffle)
    assert generate(check=True).returncode == 0
    for where, value, diagnostic in (
        (binary, "0x0b000001", b"fixed bits"),
        (header.index("20"), "Rd", b"operand field role"),
    ):
        changed = [r[:] for r in rows]
        changed[first][where] = value
        save(changed)
        assert diagnostic in generate().stderr
    save(rows + [rows[first]])
    assert b"duplicate form" in generate().stderr
    for name, tag, role, value in (("HINT", "", "7", "CR_m"),
                                   ("LDR", "immx", "21", "imm9"), ("MOVK", "w", "22", "1")):
        row_idx = next(i for i, row in enumerate(rows)
                       if len(row) > suffix and row[opcode] == name and row[suffix] == tag)
        changed = [r[:] for r in rows]
        changed[row_idx][header.index(role)] = value
        save(changed)
        run = generate()
        assert run.returncode and b"operand field role" in run.stderr, run

print(f"AArch64 scalar/data table: {len(good)} accepted, {len(bad)} rejected"
      f"{', exact old CLI parity' if base else ''}"
      f"{', LLVM exact bytes' if oracle else ''}; deterministic C and malformed CSV gates passed")
