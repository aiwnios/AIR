#!/usr/bin/env python3
"""Exercise every RV64 standalone-enabled generated row and both aliases."""
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

TABLE = Path(__file__).resolve().parents[2] / "include/air/generated/rv64_storage_opcodes.inc"
ROW = re.compile(
    r'\{"([A-Z0-9]+)", AIR_RV64_TABLE_(\w+), UINT32_C\((0x[0-9a-f]+)\), '
    r'UINT32_C\((0x[0-9a-f]+)\), true\},'
)
OPERANDS = {
    "RR": ("x0,x0,x0", "x31,fp,x16", "a1,ra,zero"),
    "RI": ("x0,x0,0", "x31,fp,-2048", "a1,ra,2047"),
    "SHIFT": ("x0,x0,0", "x31,fp,63", "a1,ra,32"),
    "LOAD": ("x0,0(x0)", "x31,-2048(fp)", "a1,2047(ra)"),
    "STORE": ("x0,0(x0)", "x31,-2048(fp)", "a1,2047(ra)"),
    "BRANCH": ("x0,x0,0", "x31,fp,-4096", "a1,ra,4094"),
    "UPPER": ("x0,0", "x31,1048575", "a1,983041"),
    "JAL": ("x0,0", "x31,-1048576", "a1,1048574"),
    "JALR": ("x0,0(x0)", "x31,-2048(fp)", "a1,2047(ra)"),
}


def statements():
    name_to_fields = {}
    out = []
    for line in TABLE.read_text().splitlines():
        # Guest-only and compatibility rows are not standalone admissions.
        if not line.rstrip().endswith(", true},"):
            continue
        row = ROW.fullmatch(line.strip())
        if row is None:
            raise ValueError(f"unrecognized generated RV64 row: {line}")
        name, shape, raw_mask, raw_match = row.groups()
        name = name.lower()
        mask, match = int(raw_mask, 16), int(raw_match, 16)
        if name in name_to_fields or shape not in OPERANDS:
            raise ValueError(f"duplicate or unsupported standalone descriptor: {line}")
        name_to_fields[name] = mask, match
        for i, operands in enumerate(OPERANDS[shape]):
            # GNU as applies relocations for numeric branch/jump targets.
            # For its object-byte comparison only, use the self target.
            text = f"{name} {operands}"
            gnu = text if shape not in ("BRANCH", "JAL") else None
            if gnu is None and i == 0:
                gnu = text.rsplit(",", 1)[0] + ",."
            out.append((text, gnu, mask, match))
    if len(name_to_fields) != 40:
        raise ValueError("the supported standalone RV64 physical selector inventory changed")
    for alias, physical, expansion in (("nop", "addi", "addi x0,x0,0"),
                                       ("ret", "jalr", "jalr x0,0(ra)")):
        mask, match = name_to_fields[physical]
        out.extend(((alias, alias, mask, match), (expansion, expansion, mask, match)))
    return out


def run(argv, work):
    return sp.check_output(argv, cwd=work, timeout=30)


def main():
    tool = Path(sys.argv[1]).resolve()
    cases = statements()
    with tempfile.TemporaryDirectory() as name:
        work = Path(name)
        (work / "catalog.s").write_text("\n".join(text for text, *_ in cases) + "\n")
        run([tool, "rv64", "catalog.s", "-o", "catalog.bin"], work)
        candidate = (work / "catalog.bin").read_bytes()
        if len(candidate) != 4 * len(cases):
            raise SystemExit("RV64 catalog did not emit exactly one 32-bit word per statement")
        chunks = [candidate[i:i+4] for i in range(0, len(candidate), 4)]
        for ((text, _, mask, match), encoded) in zip(cases, chunks, strict=True):
            if int.from_bytes(encoded, "little") & mask != match:
                raise SystemExit(f"generated RV64 fixed fields disagree: {text} -> {encoded.hex()}")
        if chunks[-4] != chunks[-3] or chunks[-2] != chunks[-1]:
            raise SystemExit("NOP or RET no longer equals its explicit physical encoding")

        for text in ("nop x0", "ret ra", "ret 0(ra)", "mul a0,a1,a2", "addw a0,a1,a2",
                     "slli x1,x2,64", "beq x1,x2,1", "jal x0,1048576"):
            result = sp.run([tool, "rv64", text], cwd=work, capture_output=True, timeout=10)
            if result.returncode == 0 or result.stdout:
                raise SystemExit(f"unsupported RV64 spelling emitted bytes: {text}")

        if llvm := shutil.which("llvm-mc"):
            raw = run([llvm, "-triple=riscv64", "-show-encoding", "catalog.s"], work)
            fields = re.findall(rb"\bencoding:\s*\[([^]]+)\]", raw)
            expected = [bytes(int(b, 16) for b in f.split(b",")) for f in fields]
            if expected != chunks:
                raise SystemExit("complete standalone RV64 inventory differs from LLVM")
            print(f"{len(chunks)} exact LLVM words")

        gas, objcopy = shutil.which("riscv64-linux-gnu-as"), shutil.which("riscv64-linux-gnu-objcopy")
        if gas and objcopy:
            gnu = [(text, encoded) for (_, text, _, _), encoded in zip(cases, chunks) if text]
            (work / "gnu.s").write_text(".option norvc\n.option norelax\n" +
                                        "\n".join(text for text, _ in gnu) + "\n")
            run([gas, "-march=rv64i", "-mabi=lp64", "-o", "gnu.o", "gnu.s"], work)
            run([objcopy, "-O", "binary", "--only-section=.text", "gnu.o", "gnu.bin"], work)
            if (work / "gnu.bin").read_bytes() != b"".join(w for _, w in gnu):
                raise SystemExit("standalone RV64 inventory differs from GNU as")
            print(f"{len(gnu)} exact GNU words")
    print("40 generated standalone forms and 2 zero-operand aliases verified")


if __name__ == "__main__":
    main()
