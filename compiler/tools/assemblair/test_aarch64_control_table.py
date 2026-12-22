"""Generated AArch64 control-flow rows versus independent bytes and execution."""
import csv
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

tool = Path(sys.argv[1]).resolve()
legacy = os.environ.get("ASSEMBLAIR_A64_LEGACY")
root = Path(__file__).resolve().parents[3]
generator = root / "tools/gen_aarch64_assemblair.py"
source = root / "compiler/holyc/asm/AArch64_ops.csv"
output = root / "compiler/tools/assemblair/aarch64_forms.inc"
oracle = shutil.which("llvm-mc")
linker, qemu = shutil.which("ld.lld"), shutil.which("qemu-aarch64")
good, bad = [], []


def attempt(*argv, **kwargs):
    return sp.run(argv, capture_output=True, timeout=30, **kwargs)


def checked(*argv, **kwargs):
    result = attempt(*argv, **kwargs)
    assert result.returncode == 0, (argv, result)
    return result.stdout


def displacements(operands, bits):
    limit = 1 << (bits - 1)
    good.extend(f"{operands}#{delta}" for delta in (-limit, -4, 0, 4, limit - 4))
    bad.extend(f"{operands}{arg}" for arg in
               (f"#{-limit - 4}", f"#{limit}", "#-2", "#2", "#4, #0", "local_label"))


for op in ("b", "bl"):
    displacements(op + " ", 28)
for cond in "eq ne cs hs cc lo mi pl vs vc hi ls ge lt gt le al nv".split():
    displacements(f"b.{cond} ", 21)
for op in ("cbz", "cbnz"):
    for width in ("w", "x"):
        for reg in ("0", "13", "30", "zr"):
            displacements(f"{op} {width}{reg}, ", 21)
    bad.extend(f"{op} {reg}, #4" for reg in ("sp", "wsp", "w31", "x31", "w32", "x-1"))
    bad.extend((f"{op} x0 #4", f"{op} #4"))
for op in ("br", "blr", "ret"):
    good.extend(f"{op} x{reg}" for reg in range(31))
    bad.extend(f"{op} {reg}" for reg in ("x31", "w0", "xzr", "sp", "lr", "x30, x1"))
good.extend(("ret", "  ReT  ", "B.EQ #+4", "BL #0x10", "cbz w1, 0"))
bad.extend(("br", "blr", "b", "bl", "b. #4", "b.zz #4", "b.eqz #4", "b.eq", "tbz x0,#0,#4"))

actual = []
for stmt in good + bad:
    run = attempt(tool, "aarch64", stmt)
    if legacy:
        old = attempt(legacy, "aarch64", stmt)
        assert (old.returncode, old.stdout, old.stderr) == (run.returncode, run.stdout, run.stderr), (
            stmt, old, run)
    if stmt in good:
        assert run.returncode == 0, (stmt, run)
        actual.append(bytes.fromhex(run.stdout.decode()))
    else:
        assert run.returncode != 0 and not run.stdout, (stmt, run)

if oracle:
    printed = checked(oracle, "-triple=aarch64", "-show-encoding",
                      input=("\n".join(good) + "\n").encode())
    expected = [bytes(int(b, 16) for b in re.findall(rb"0x[0-9a-f]+", enc)) for enc in
                re.findall(rb"encoding: \[([^\]]+)\]", printed)]
    assert len(expected) == len(actual), (len(expected), len(actual))
    assert expected == actual, [(s, a.hex(), b.hex()) for s, a, b in zip(good, actual, expected) if a != b]
for stmt, gold in (("b #-134217728", "00000016"), ("bl #134217724", "ffffff95"),
                   ("b.hs #1048572", "e2ff7f54"), ("b.nv #-1048576", "0f008054"),
                   ("cbnz xzr, #0", "1f0000b5"), ("ret", "c0035fd6")):
    assert actual[good.index(stmt)].hex() == gold

with tempfile.TemporaryDirectory(prefix="assemblair-aarch64-control-") as directory:
    work = Path(directory)
    with source.open(newline="") as stream:
        table = list(csv.reader(stream))
    header, rows = table[0], table[1:]
    opcode, suffix, binary = map(header.index, ("Opcode", "appendage", "Binary"))
    first = next(i for i, row in enumerate(rows)
                 if len(row) > suffix and row[opcode] == "CBNZ" and row[suffix] == "x")
    csv_path, emitted = work/"source.csv", work/"table.inc"
    def generate(values):
        with csv_path.open("w", newline="") as stream:
            csv.writer(stream, lineterminator="\n").writerows([header, *values])
        return attempt(sys.executable, generator, "--input", csv_path, "--output", emitted)
    assert generate(rows).returncode == 0 and emitted.read_bytes() == output.read_bytes()
    for where, value, diagnostic in (
        (binary, "0xb5000001", b"fixed bits"),
        (header.index("23"), "imm26", b"operand field role"),
        (header.index("22"), "1", b"operand field role"),
        (header.index("24"), "", b"non-fixed opcode bit"),
    ):
        changed = [r[:] for r in rows]
        changed[first][where] = value
        run = generate(changed)
        assert run.returncode and diagnostic in run.stderr, run
    run = generate(rows + [rows[first]])
    assert run.returncode and b"duplicate form" in run.stderr, run
    run = generate(rows[:first] + rows[first+1:])
    assert run.returncode and b"missing branch forms" in run.stderr, run

    if oracle and linker and qemu:
        guest, driver, driver_src, src, exe = (work/name for name in
            ("guest.o", "driver.o", "driver.s", "guest.s", "exec"))
        src.write_text("""\
entry:
    mov x19,x30
    mov x20,x1
    cbnz w2,bad
    blr x0
    cmp x0,#42
    b.ne bad
    br x20
bad:
    movz x0,#1
    ret x19
""")
        driver_src.write_text("""\
.globl _start
_start:
    adr x0,leaf
    adr x1,finish
    mov w2,wzr
    bl entry
    mov x8,#93
    svc #0
leaf:
    mov x0,#42
    ret
finish:
    mov x0,xzr
    ret x19
""")
        checked(tool, "aarch64", src, "--elf", "--export", "entry", "-o", guest)
        checked(oracle, "-triple=aarch64", "-filetype=obj", driver_src, "-o", driver)
        checked(linker, "-static", driver, guest, "-o", exe)
        checked(qemu, exe)
        print("PASS: executed actual CB branch, condition, BLR, BR and RET x19 under QEMU")

print(f"AArch64 control table: {len(good)} accepted, {len(bad)} rejected"
      f"{', exact old CLI parity' if legacy else ''}"
      f"{', LLVM exact bytes' if oracle else ''}; deterministic C and malformed CSV gates passed")
