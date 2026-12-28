#!/usr/bin/env python3
"""Compare every verified vector CSV form with external assembler bytes."""
import argparse
import csv
from pathlib import Path
import re
import shutil
import subprocess as sp
import tempfile

CSV = Path(__file__).resolve().parents[2] / "specs" / "isa" / "X64_ops_extra.csv"


def command(argv, cwd):
    return sp.check_output(argv, cwd=cwd, timeout=60)


def read_forms(data):
    with data.open(newline="") as src:
        rows = [r for r in csv.DictReader(src) if r["source"] in ("verified:vex", "verified:evex")]
    if not rows:
        raise ValueError(f"{data}: no vector rows")
    return rows


def cases(rows):
    for row in rows:
        reg = ("xmm", "ymm", "zmm")[int(row["vex_l"])]
        # VEX: high vvvv but low r/m preserves C5 source order across GNU and
        # LLVM even when the operation commutes. EVEX checks every high bit.
        (dest, lhs, rhs) = ((31, 30, 29) if row["source"] == "verified:evex" else (9, 8, 3))
        table = {
            "REG": (f"%{reg}{dest}", f"{reg}{dest}"),
            "VVVV": (f"%{reg}{lhs}", f"{reg}{lhs}"),
            "RM": (f"%{reg}{rhs}", f"{reg}{rhs}"),
            "IMM8": ("$0x1b", "0x1b"),
        }
        operands = [row[f"op{i}"] for i in range(4) if row[f"op{i}"]]
        semantic = [r.partition(":")[0] for r in operands]
        mnemonic = row["name"].lower()
        if any(":GPR" in op for op in operands) or ("MEM" in semantic and "IMM8" in semantic):
            yield from mixed_cases(mnemonic, operands, reg)
            continue
        if "RMREG" in semantic and "EXT" not in semantic:
            # Scalar move register routes: VEX's reverse alias is reachable
            # only when an originally high r/m can trade places with a low
            # destination, giving C5. EVEX routes always choose forward.
            if row["source"] == "verified:evex":
                numbers = ((31, 30, 29), (3, 18, 19), (7, 9, 21))
            elif operands[0].startswith("RMREG:"):
                numbers = ((3, 4, 9), (7, 15, 8), (2, 1, 15))
            else:
                numbers = ((9, 8, 3), (4, 8, 3), (9, 10, 11))
            for d, v, b in numbers:
                yield f"{mnemonic} %{reg}{b},%{reg}{v},%{reg}{d}", f"{mnemonic} {reg}{d},{reg}{v},{reg}{b}"
            continue
        if "RMREG" in semantic:
            # EXT is a descriptor selector, not a third register operand.
            # Exercise inverted vvvv and the C5/C4 split independently.
            for d, src, imm in ((1, 2, 0), (11, 3, 5), (3, 12, 255)):
                yield (f"{mnemonic} ${imm},%{reg}{src},%{reg}{d}",
                       f"{mnemonic} {reg}{d},{reg}{src},{imm}")
            continue
        memory = (
            ("-8192(%r13,%r12,4)", "[r13+r12*4-8192]"),
            ("127(%r13)", "[r13+127]"),
        )
        operand = "MEM" if "MEM" in semantic else "RM"
        addresses = memory if operand == "MEM" else (table["RM"], *memory)
        for addr, local in addresses:
            table[operand] = addr, local
            att = mnemonic + " " + ",".join(table[x][0] for x in reversed(semantic))
            hc = mnemonic + " " + ",".join(table[x][1] for x in semantic)
            yield att, hc



def mixed_cases(mnemonic, operands, vector):
    pairs = ((1, 2, 3, 0), (12, 14, 11, 0xff))
    memory = (("-8192(%r13,%r12,4)", "[r13+r12*4-8192]"),
              ("127(%r13)", "[r13+127]"))
    has_memory = any("/M" in op or op.startswith("MEM:") for op in operands)
    has_reg = all(not op.startswith("MEM:") for op in operands)
    for (r, v, b, imm), address in zip(pairs, memory):
        for use_memory in (False, True):
            if (use_memory and not has_memory) or (not use_memory and not has_reg):
                continue
            args = []
            for token in operands:
                role, _, kind = token.partition(":")
                if role == "IMM8":
                    args.append((f"${imm}", str(imm)))
                elif use_memory and (role == "MEM" or "/M" in kind):
                    args.append(address)
                else:
                    n = {"REG": r, "VVVV": v, "RM": b, "RMREG": b}[role]
                    integer = kind.split("/", 1)[0]
                    if integer == "GPR32":
                        name = ("eax", "ecx", "edx", "ebx")[n] if n < 4 else f"r{n}d"
                    elif integer == "GPR64":
                        name = ("rax", "rcx", "rdx", "rbx")[n] if n < 4 else f"r{n}"
                    else:
                        name = f"{vector}{n}"
                    args.append(("%" + name, name))
            yield (mnemonic + " " + ",".join(a for a, _ in reversed(args)),
                   mnemonic + " " + ",".join(b for _, b in args))

def object_text(objcopy, obj, cwd):
    text = cwd / (obj + ".text")
    command([objcopy, "-O", "binary", "--only-section=.text", obj, text], cwd)
    return text.read_bytes()


def require_bytes(actual, expected, what, statements=()):
    if actual == expected:
        return
    offset = next((i for i, (a, b) in enumerate(zip(actual, expected)) if a != b),
                  min(len(actual), len(expected)))
    detail = next((name for end, name in statements if offset < end), "at end of stream")
    raise SystemExit(f"{what}: bytes differ at offset {offset} in {detail}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--csv", type=Path, default=CSV)
    parser.add_argument("--assemblair", type=Path)
    parser.add_argument("--aircc", type=Path)
    parser.add_argument("--as", dest="gnu_as", default=shutil.which("as"), required=False)
    parser.add_argument("--objcopy", default=shutil.which("objcopy"), required=False)
    parser.add_argument("--llvm-mc", default=shutil.which("llvm-mc"))
    args = parser.parse_args()
    if not (args.assemblair or args.aircc) or not args.gnu_as or not args.objcopy:
        parser.error("supply candidate Assemblair or AIRcc, plus GNU as and objcopy")

    forms = read_forms(args.csv)
    rows = list(cases(forms))
    for group in (r for r in forms if r["op3"].startswith("EXT:")):
        mnemonic=group["name"].lower()
        reg=("xmm","ymm")[int(group["vex_l"])]
        # VEX cannot take this memory input; AVX-512VL EVEX can.
        rows.append((f"{mnemonic} $1,(%rax),%{reg}2",f"{mnemonic} {reg}2,[rax],1"))
    with tempfile.TemporaryDirectory() as name:
        work = Path(name)
        (work / "forms.s").write_text(".text\n" + "\n".join(att for att, hc in rows) + "\n")
        command([args.gnu_as, "--64", "-o", "gnu.o", "forms.s"], work)
        expected = object_text(args.objcopy, "gnu.o", work)

        boundaries = []
        if args.assemblair:
            exact = {}
            for dialect, pos in (("att", 0), ("holyc", 1)):
                encoded = bytearray()
                for pair in rows:
                    ans = command([args.assemblair.resolve(), dialect, pair[pos]], work).strip()
                    if not re.fullmatch(rb"(?:[a-f0-9]{2}){1,15}", ans):
                        raise SystemExit(f"{dialect}: invalid byte output for {pair[pos]}: {ans}")
                    vector = bytes.fromhex(ans.decode())
                    encoded.extend(vector)
                    if dialect == "att":
                        boundaries.append((len(encoded), pair[0]))
                    else:
                        require_bytes(vector, exact[pair[0]], f"HolyC-style {pair[1]}")
                    exact[pair[0]] = vector
                require_bytes(encoded, expected, dialect + " Assemblair versus GNU", boundaries)

        if args.assemblair:
            first_group = next((r for r in forms if r["op3"].startswith("EXT:")), None)
            if first_group:
                mnemonic = first_group["name"].lower()
                reg = ("xmm", "ymm")[int(first_group["vex_l"])]
                other = "ymm" if reg == "xmm" else "xmm"
                for line in (f"{mnemonic} $1,%{reg}2,(%rax)",
                             f"{mnemonic} $256,%{reg}3,%{reg}2",
                             f"{mnemonic} $1,%{other}3,%{reg}2"):
                    bad = sp.run([args.assemblair.resolve(), "att", line], cwd=work,
                                 timeout=60, capture_output=True, check=False)
                    if not bad.returncode or bad.stdout:
                        raise SystemExit(f"invalid grouped immediate was admitted: {line}")

        if args.llvm_mc:
            command([args.llvm_mc, "-triple", "x86_64-pc-linux-gnu", "-filetype=obj",
                     "-o", "llvm.o", "forms.s"], work)
            require_bytes(object_text(args.objcopy, "llvm.o", work), expected,
                          "LLVM versus GNU", boundaries)

        if args.aircc:
            command([args.aircc.resolve(), "-fintegrated-as", "-c", "forms.s", "-o", "air.o"], work)
            require_bytes(object_text(args.objcopy, "air.o", work), expected,
                          "integrated AIRcc versus GNU", boundaries)

    print(f"{len(forms)} verified descriptor rows, {len(rows)} exact source statements")


if __name__ == "__main__":
    main()
