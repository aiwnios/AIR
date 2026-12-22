#!/usr/bin/env python3
"""Generate E2K source dispatch for AIR scalar and typed system forms."""
import argparse
import hashlib
from pathlib import Path
import re
from typing import NamedTuple

HERE = Path(__file__).parent
NATIVE = HERE.parent.parent / "src" / "e2k_opcodes.inc"
OUTPUT = HERE / "e2k_source_rows.inc"
MCST_SHA256 = "e641151610a90786852779d8f02f373273c139f2eca9e25319da213f9d07877e"
MCST_CONTROL_SHA256 = "5c3678c1723733d403ee43f26dedd04b36f670acbc8c1ecd05cd6a7255e5fada"

# These are source parser forms, not ALS opcodes: the existing typed AIR
# setters/control helpers own HS/SS/CS0/CS1/LTS packing and packet conflicts.
# The pinned registration form and arguments are maintenance-only checks.
SYSTEM = {
    "ct": ("CT", "E2K_OPCODE", ("parse_ct_args",)),
    "disp": ("DISP", "COPF2", ("0x0", "ALL_CTPRS", "EXPECT_LABEL")),
    "ibranch": ("IBRANCH", "E2K_OPCODE", ("parse_ibranch_args",)),
    "nop": ("NOP", "E2K_OPCODE", ("parse_nop_args",)),
    "return": ("RETURN", "COPF2", ("0x3", "CTPR3", "NO_LABEL")),
    "setbn": ("SETBN", "SETCMD", ("0",)),
    "setwd": ("SETWD", "SETCMD", ("3",)),
}

# Source-dialect policy only: an AIR descriptor does not automatically make
# an instruction safe to parse here. E.g. state registers and QP are excluded.
SUPPORTED = {
    **{m + w: "binary" for m in "add sub and or xor shl shr sar mul scl scr".split()
       for w in "sd"},
    **{m + w: "unary" for m in ("popcnt", "lzcnt", "bitrev") for w in "sd"},
    **{m + w: "compare" for m in "cmpe cmpb cmpbe cmpl cmple cmpande".split()
       for w in ("sb", "db")},
    **{"ld" + w: "load" for w in "bhwd"},
    **{"st" + w: "store" for w in "bhwd"},
}


class Row(NamedTuple):
    opcode_id: str
    alopc: int
    channels: int
    layout: str
    operand_width: str
    ext: bool
    extra: int


def native_rows():
    # AIR's file is a local X-macro grammar, not arbitrary preprocessed C.
    # Only the existing scalar forms below can enter the source parser.
    text = re.sub(r"/\*.*?\*/", "", NATIVE.read_text(encoding="ascii"), flags=re.S)
    rows = {}
    for kind, body in re.findall(r"\b(PAIR|TEST|ONE|OP)\(([^()\n]+)\)", text):
        cols = [value.strip() for value in body.split(",")]
        ident, mnemonic = cols[:2]
        family = {"PAIR": "binary", "TEST": "compare", "ONE": "unary"}.get(kind)
        spellings = ((mnemonic + "s", mnemonic + "d") if kind == "PAIR" else
                     (mnemonic + "sb", mnemonic + "db") if kind == "TEST" else (mnemonic,))
        for i, name in enumerate(spellings):
            if name not in SUPPORTED:
                continue
            layout = SUPPORTED[name]
            want_layout = family or cols[4].lower()
            if layout != want_layout or name in rows or not re.fullmatch(r"[A-Z][A-Z0-9_]*", ident):
                raise ValueError(f"{name}: invalid or duplicate AIR operand form")
            alopc = int(cols[2], 0) + i
            mask = 0x1b if kind == "TEST" else int(cols[3], 0)
            ext = kind == "PAIR" and cols[4] == "EXT"
            extra = int(cols[-1], 0) if kind != "PAIR" else 0
            narrow = not i if kind in {"PAIR", "TEST"} else cols[4] == "NARROW"
            width = "S" if narrow else "D"
            if kind in {"PAIR", "TEST"}:
                ident_suffix = ("SB", "DB")[i] if kind == "TEST" else ("S", "D")[i]
            else:
                ident_suffix = ""
            if (not 0 <= alopc < 128 or not 0 < mask < 64 or
                    (kind == "PAIR" and cols[4] not in {"0", "EXT"}) or
                    (kind == "TEST" and not 0 <= extra <= 7) or
                    (kind == "ONE" and (cols[4] not in {"0", "NARROW"} or not 0 <= extra < 256)) or
                    (kind == "OP" and extra != 0)):
                raise ValueError(f"{name}: AIR encoding outside accepted scalar form")
            rows[name] = Row(ident + ident_suffix, alopc, mask, layout, width, ext, extra)
    if missing := SUPPORTED.keys() - rows.keys():
        raise ValueError(f"missing AIR descriptors: {', '.join(sorted(missing))}")
    if len({r.opcode_id for r in rows.values()}) != len(rows):
        raise ValueError("duplicate AIR enumerator")
    return rows


def verify_mcst(rows, path):
    # Maintenance-only numeric check: compare v3 ALOPF syntax, ALC masks,
    # opcode, operand widths and fixed extension/condition fields. No
    # upstream source text is incorporated or needed at runtime.
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != MCST_SHA256:
        raise ValueError("not pinned MCST opcodes/e2k-opc.h (b4bebd940a30)")
    candidates = {}
    pattern = (r'\{"([a-z0-9_]+)",\s*(0x[0-9a-f]+),\s*parse_alf_args,\s*NULL,\s*'
               r'ALOPF([0-9]+),\s*([^,]+),\s*(0x[0-9a-f]+),\s*\{([01, ]+)\},\s*'
               r'ARGS_([SD]+)([^;]*?)\};')
    for name, iset, kind, access, alopc, channels, width, rest in re.findall(
            pattern, data.decode("utf-8")):
        if name not in rows or not int(iset, 16) & (1 << (3-1)):
            continue
        ch = [int(x) for x in channels.split(",")]
        if len(ch) != 6:
            raise ValueError(f"{name}: expected six ALC flags")
        mask = sum(bit << i for i, bit in enumerate(ch))
        extra = re.match(r"\s*,\s*(0x[0-9a-f]+)", rest)
        candidates.setdefault(name, []).append(
            (int(kind), access, int(alopc, 16), mask, width,
             int(extra[1], 16) if extra else 0, rest))
    for name, (_, alopc, mask, layout, width, ext, extra) in rows.items():
        kind = {"compare": 7, "unary": 2, "load": 1, "store": 3,
                "binary": 11 if ext else 1}[layout]
        access = {"load": "MAS | LOAD", "store": "MAS | STORE"}.get(layout, "NO_MAS")
        args = {"binary": width * 3, "compare": width * 2, "unary": width * 2,
                "load": "DDD", "store": "DDD" if name == "std" else "DDS"}[layout]
        expected = (kind, access, alopc, mask, args, extra)
        # ALOPF11 mul's fixed ALES extension is present on every legal
        # channel and absent from the disabled ones.
        ales = "{" + ",".join("EXT" if mask >> i & 1 else "0" for i in range(6)) + "}"
        if not any(row[:6] == expected and
                   (not ext or row[6].replace(" ", "") == ",NONE," + ales + ",0")
                   for row in candidates.get(name, [])):
            raise ValueError(f"{name}: v3 opcode/layout/ALC differs from pinned MCST metadata")


def verify_mcst_control(path):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != MCST_CONTROL_SHA256:
        raise ValueError("not pinned MCST opcodes/e2k-opc.c (b4bebd940a30)")
    candidates = {}
    pattern = (r"\b(COPF2|SETCMD|E2K_OPCODE)_VEC_ENTRY\s*\(\s*([a-z0-9_]+)\s*,"
               r"\s*ISET_ALL_COMPAT_MASK\s*,\s*([^;)]+)\);")
    for macro, name, args in re.findall(pattern, data.decode("utf-8")):
        fields = tuple(arg.strip() for arg in args.split(","))
        candidates.setdefault(name, []).append((macro, fields))
    for name, (_, macro, fields) in SYSTEM.items():
        if candidates.get(name) != [(macro, fields)]:
            raise ValueError(f"{name}: control registration differs from pinned MCST metadata")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="reject stale output without writing")
    parser.add_argument("--verify-mcst", type=Path, help="verify against the pinned e2k-opc.h")
    parser.add_argument("--verify-mcst-control", type=Path, help="verify against the pinned e2k-opc.c")
    args = parser.parse_args()
    rows = native_rows()
    if args.verify_mcst:
        verify_mcst(rows, args.verify_mcst)
    if args.verify_mcst_control:
        verify_mcst_control(args.verify_mcst_control)
    if rows.keys() & SYSTEM.keys():
        raise ValueError("duplicate scalar/system source mnemonic")
    content = "/* Generated by gen_e2k_source_table.py. */\n"
    for name in sorted(rows.keys() | SYSTEM.keys()):
        if name in rows:
            row = rows[name]
            form = {"unary": "UNARY", "compare": "COMPARE"}.get(row.layout, "BINARY")
            content += f'    {{"{name}", {form}, AIR_E2K_{row.opcode_id}}},\n'
        else:
            content += f'    {{"{name}", {SYSTEM[name][0]}, AIR_E2K_OPCODE_COUNT}},\n'
    expected = content.encode("ascii")
    if args.check:
        if not OUTPUT.exists() or OUTPUT.read_bytes() != expected:
            parser.error(f"{OUTPUT.name} is stale; rerun {Path(__file__).name}")
    else:
        OUTPUT.write_bytes(expected)


if __name__ == "__main__":
    main()
