#!/usr/bin/env python3
"""Build a deterministic C snapshot from pinned riscv-opcodes definitions."""
import argparse
import csv
import hashlib
from pathlib import Path
import re
import sys

import rv64_holyc_catalog

ROOT = Path(__file__).resolve().parents[1]
SPEC = ROOT / "specs/riscv-opcodes"
OUT = ROOT / "include/air/generated/rv64_storage_opcodes.inc"
GUEST_OUT = ROOT / "holyc/asm/Rv64OpcodeCatalog.HC"
PIN = "a97ddb2afb310d34f681ef0e41845a4130b5decb"
SHA256 = {
    "rv_i": "146e297ddbe346f325d993aaf56d7006f1bfde39df584b888b221543def17b97",
    "rv64_i": "262cbd0884fe1383fcb7c42070cbc73e309d0452ff8d00b38452a4dee7cfa7f5",
    "rv_m": "1a53ea03820b7044de4f0f04d207c1e4fc0ced46deb2c6ed4a3ca268fa37ddbe",
    "rv64_m": "112bf223a31b7cc51761ce1572a8a35c2502ab2c5a6e318db80c0601b587480e",
    "rv_f": "1e6f67b38e8f5e0163695b9d8118578962fdd99d8ec1db1ed11da3dea179f093",
    "rv_a": "d9eaa988c4779ca352d9da9eabacf6c71771d0b81e04b234302627f69e0863d9",
    "rv64_a": "819e0487131bc97cfc0b6f3de62390f2f9936b43e80aef7c6cec14fbe7c7a1b6",
    "rv_d": "924de36aace5f0d50cb8b1a503cab161354f04ee90a62f760b97f22b107f0d23",
    "rv64_d": "2112d5ec2c20c7eb09406d8e3b3f9d258a264202f139aa4ba409e58ddb270218",
    "arg_lut.csv": "695a42cf3a52b4928385302a32a3f5d53569f8bacea663bb1326975b14f27c77",
    "LICENSE": "1b24700313c5720c31e52f914d80c3e652f4b0abd4410d37755165d73d79acc4",
}
# Admit only opcodes already supported by each consumer. The table cannot
# opt a decoder/parser into a new mnemonic, form, extension or pseudo-op.
ADMITTED = (
    "lui", "auipc", "jal", "beq", "bne", "blt", "bge", "bltu", "bgeu",
    "lb", "lh", "lw", "lbu", "lhu", "lwu", "ld", "sb", "sh", "sw", "sd",
    "add", "sub", "and", "or", "xor", "sll", "srl", "sra", "slt", "sltu",
    "addi", "andi", "ori", "xori", "slti", "sltiu", "jalr",
    "slli", "srli", "srai",
)
# These opcodes already exist in HolyC, not in the standalone RV64 dialect.
GUEST_ONLY = (
    "mul", "mulh", "div", "divu", "rem", "remu",
    "slliw", "srliw", "sraiw",
    "mulw", "divw", "divuw", "remw", "remuw",
    "addiw", "addw", "subw", "sllw", "srlw", "sraw",
)
# HolyC omits an explicit rounding operand for these five instructions.
# Retain its existing static round-towards-zero policy, not GNU defaults.
GUEST_FP_RTZ = ("fadd.s", "fsub.s", "fmul.s", "fdiv.s", "fsqrt.s")
# Preserve the original registration order of this contiguous HolyC block.
GUEST_FP_D2 = ("fcvt.l.d", "fcvt.lu.d", "fcvt.d.l", "fcvt.d.lu",
               "fmv.x.d", "fmv.d.x", "fcvt.w.d", "fcvt.wu.d")
FP_D2_MOVES = frozenset(("fmv.x.d", "fmv.d.x"))
SHAPES = {
    (frozenset(("bimm12hi", "rs1", "rs2", "bimm12lo")), 0x63): ("BRANCH", 0x707F),
    (frozenset(("rd", "jimm20")), 0x6F): ("JAL", 0x7F),
    (frozenset(("rd", "imm20")), 0x17): ("UPPER", 0x7F),
    (frozenset(("rd", "imm20")), 0x37): ("UPPER", 0x7F),
    (frozenset(("rd", "rs1", "imm12")), 0x03): ("LOAD", 0x707F),
    (frozenset(("imm12hi", "rs1", "rs2", "imm12lo")), 0x23): ("STORE", 0x707F),
    (frozenset(("rd", "rs1", "rs2")), 0x33): ("RR", 0xFE00707F),
    (frozenset(("rd", "rs1", "rs2")), 0x3B): ("RR", 0xFE00707F),
    (frozenset(("rd", "rs1", "imm12")), 0x13): ("RI", 0x707F),
    (frozenset(("rd", "rs1", "imm12")), 0x1B): ("RI", 0x707F),
    (frozenset(("rd", "rs1", "imm12")), 0x67): ("JALR", 0x707F),
    (frozenset(("rd", "rs1", "shamtd")), 0x13): ("SHIFT", 0xFC00707F),
    (frozenset(("rd", "rs1", "shamtw")), 0x1B): ("SHIFT_WORD", 0xFE00707F),
    (frozenset(("fd", "fs1", "fs2")), 0x53): ("FP_RR", 0xFE00707F),
    (frozenset(("fd", "fs1")), 0x53): ("FP_SQRT", 0xFFF0707F),
    (frozenset(("rd", "fs1")), 0x53): ("FP_D2", 0xFFF0707F),
    (frozenset(("fd", "rs1")), 0x53): ("FP_D2", 0xFFF0707F),
}
FIXED = re.compile(r"(\d+)(?:\.\.(\d+))?=(0x[0-9a-fA-F]+|[0-9]+)\Z")


def mask(hi, lo):
    if not 0 <= lo <= hi < 32:
        raise ValueError(f"invalid bit range {hi}..{lo}")
    return ((1 << (hi - lo + 1)) - 1) << lo


def encode(name, tokens, fields, bindings):
    operands, fixed_mask, match, variable = set(), 0, 0, 0
    applied = set()
    for token in tokens:
        item = FIXED.fullmatch(token)
        if item:
            hi, lo = int(item[1]), int(item[2] or item[1])
            pattern = mask(hi, lo)
            value = int(item[3], 16 if item[3].startswith("0x") else 10) << lo
        else:
            pattern = fields[token]
            if token not in bindings:
                if (fixed_mask | variable) & pattern:
                    raise ValueError(f"overlapping argument in {name}")
                variable |= pattern
                operands.add(token)
                continue
            expected, value = bindings[token]
            if expected != pattern:
                raise ValueError(f"unexpected bound field in {name}: {token}")
            applied.add(token)
        if value & ~pattern or (fixed_mask | variable) & pattern:
            raise ValueError(f"overlapping/invalid fixed field in {name}")
        fixed_mask |= pattern
        match |= value
    if applied != set(bindings) or (fixed_mask | variable) != 0xFFFFFFFF:
        raise ValueError(f"incomplete fields or missing bindings in {name}")
    return frozenset(operands), fixed_mask, match


def generate():
    if (SPEC / "UPSTREAM_COMMIT").read_text().strip() != PIN:
        raise ValueError("unexpected upstream pin")
    for name, expected in SHA256.items():
        if hashlib.sha256((SPEC / name).read_bytes()).hexdigest() != expected:
            raise ValueError(f"unverified input: {name}")
    fields = {}
    with (SPEC / "arg_lut.csv").open(newline="") as stream:
        for name, hi, lo in csv.reader(stream):
            if name in fields:
                raise ValueError(f"duplicate argument {name}")
            fields[name] = mask(int(hi), int(lo))
    rows = {}
    guest_fp = GUEST_FP_RTZ + GUEST_FP_D2
    guest = GUEST_ONLY + guest_fp
    admitted = ADMITTED + guest
    files = ("rv_i", "rv64_i", "rv_m", "rv64_m", "rv_f", "rv_d", "rv64_d", "rv_a", "rv64_a")
    definitions = {}
    for file in files:
        for line in (SPEC / file).read_text().splitlines():
            bits = line.split("#", 1)[0].split()
            if not bits or bits[0].startswith("$"):
                if bits[:3] != ["$pseudo_op", "rv_i::fence", "pause"]:
                    continue
                bits = bits[2:]
            name, *tokens = bits
            if name in definitions:
                raise ValueError(f"duplicate opcode {name}")
            definitions[name] = tokens
    for name in admitted:
        wants_rtz = name in guest_fp and name not in FP_D2_MOVES
        bindings = rv64_holyc_catalog.RTZ if wants_rtz else {}
        operands, fixed_mask, match = encode(name, definitions[name], fields, bindings)
        shape, required_mask = SHAPES[operands, match & 127]
        if (shape == "FP_D2") != (name in GUEST_FP_D2):
            raise ValueError(f"invalid mixed register operands in {name}")
        if name in FP_D2_MOVES and match & 0x01F07000:
            raise ValueError(f"unsupported fixed rs2 or funct3 in {name}")
        if shape == "FP_SQRT" and match & 0x01F00000:
            raise ValueError(f"unsupported fixed rs2 in {name}")
        if fixed_mask != required_mask:
            raise ValueError(f"incompatible typed encoding for {name}")
        if any(((other_match ^ match) & other_mask & fixed_mask) == 0
               for _, other_mask, other_match in rows.values()):
            raise ValueError(f"colliding encoding for {name}")
        rows[name] = shape, fixed_mask, match
    if set(rows) != set(admitted):
        raise ValueError("missing admitted opcode")
    lines = ["/* Generated by compiler/tools/gen_rv64_opcodes.py; do not edit.",
             f" * riscv-opcodes {PIN}",
             " * BSD-3-Clause; see compiler/specs/riscv-opcodes/LICENSE. */"]
    selected = {}
    for name in admitted:
        shape, fixed_mask, match = rows[name]
        source = "false" if name in guest else "true"
        spelling = name.replace(".", "").upper() if name in guest_fp else name.upper()
        if not re.fullmatch(r"[A-Z][A-Z0-9]{0,6}", spelling) or spelling in selected:
            raise ValueError(f"invalid or colliding guest spelling in {name}")
        selected[spelling] = shape, match
        lines.append(f'{{"{spelling}", AIR_RV64_TABLE_{shape}, '
                     f'UINT32_C(0x{fixed_mask:08x}), UINT32_C(0x{match:08x}), {source}}},')
    guest_catalog = rv64_holyc_catalog.render(
        SPEC, selected, definitions.__getitem__,
        lambda name, tokens, bindings: encode(name, tokens, fields, bindings))
    return "\n".join(lines) + "\n", guest_catalog


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="check the checked-in C snapshot")
    args = parser.parse_args()
    try:
        for output, text in zip((OUT, GUEST_OUT), generate()):
            if args.check:
                if output.read_text() != text:
                    raise ValueError(f"generated RV64 table is stale: {output.name}")
            else:
                output.write_text(text)
    except (OSError, KeyError, ValueError) as err:
        print(f"gen_rv64_opcodes: {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
