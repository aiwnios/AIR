#!/usr/bin/env python3
"""Generate vendor/air/src/e2k_timings.inc from OpenE2K/relcc2 YAML tables.

Usage:
  python3 vendor/air/tools/gen_e2k_timings.py /path/to/relcc2/spec/isa \
      -o vendor/air/src/e2k_timings.inc

Reads:
  - timing-e2s.yaml   (elbrus-v3, E2S / 4C)
  - timing-e8c2.yaml  (elbrus-v5, Elbrus-8SV E8C2)
  - timing-e2c3.yaml  (elbrus-v6, E2C3)
  - reservations.yaml (per-version ALC5 divider gap conflict bitmasks)
  - vendor/air/src/e2k_opcodes.inc

Emits a compact, zero-dependency C table indexed by AirE2kOpcode with exact
per-ISA (v3, v5, v6) latencies to integer, FP/packed, store-data, and
cross-cluster consumers, plus ALC5 divider conflict bitmasks.
"""

import argparse
from pathlib import Path
import re
import sys


def parse_scheduled_latencies(yaml_path: Path) -> dict[str, int]:
    out: dict[str, int] = {}
    in_sec = False
    cur = None
    for line in yaml_path.read_text(encoding="utf-8").splitlines():
        if line.startswith("scheduled_latency:"):
            in_sec = True
            continue
        if in_sec and re.match(r"^[a-zA-Z0-9_]+:", line):
            break
        if not in_sec:
            continue
        m = re.match(r"^  ([a-zA-Z0-9_]+):$", line)
        if m:
            cur = m.group(1)
            continue
        m2 = re.match(r"^    latency:\s*(\d+)\s*$", line)
        if m2 and cur is not None:
            out[cur] = int(m2.group(1))
            cur = None
    return out


def parse_control_prepare(yaml_path: Path) -> dict[str, int]:
    out: dict[str, int] = {}
    in_sec = False
    cur = None
    for line in yaml_path.read_text(encoding="utf-8").splitlines():
        if line.startswith("control_prepare:"):
            in_sec = True
            continue
        if in_sec and re.match(r"^[a-zA-Z0-9_]+:", line):
            break
        if not in_sec:
            continue
        m = re.match(r"^  ([a-zA-Z0-9_]+):$", line)
        if m:
            cur = m.group(1)
            continue
        m2 = re.match(r"^    latency:\s*(\d+)\s*$", line)
        if m2 and cur is not None:
            out[cur] = int(m2.group(1))
            cur = None
    return out


def parse_divider_conflicts(res_path: Path) -> dict[str, dict[str, int]]:
    text = res_path.read_text(encoding="utf-8")
    m = re.search(r"^divider:\n((?:  .*\n)+)", text, flags=re.M)
    by_ver: dict[str, dict[str, int]] = {"v3": {}, "v5": {}, "v6": {}}
    if not m:
        return by_ver
    cur_ver = None
    block = re.sub(r"\n            ", " ", m.group(1))
    for line in block.splitlines():
        mv = re.match(r"^    (v[356]):\s*$", line)
        if mv:
            cur_ver = mv.group(1)
            continue
        if cur_ver:
            mo = re.match(r"^        ([a-z0-9_]+):.*conflicts:\s*\[([0-9,\s]*)\]", line)
            if mo:
                op = mo.group(1)
                mask = 0
                for tok in mo.group(2).split(","):
                    tok = tok.strip()
                    if tok:
                        g = int(tok)
                        if 1 <= g <= 15:
                            mask |= 1 << (g - 1)
                by_ver[cur_ver][op] = mask
    return by_ver


def parse_air_opcodes(inc_path: Path) -> list[tuple[str, str, str]]:
    """Return [(enum_suffix, mnemonic, guard)] in exact AirE2kOpcode order."""
    rows: list[tuple[str, str, str]] = []
    guard = ""
    for raw in inc_path.read_text(encoding="utf-8").splitlines():
        s = raw.strip()
        if s.startswith("#define ") or s.startswith("#undef ") or s.startswith("/*") or s.startswith("*"):
            continue
        if s.startswith("#if "):
            guard = s
            continue
        if s.startswith("#endif"):
            guard = ""
            continue
        for m in re.finditer(r"(PAIR|TEST|ONE|OP)\s*\(\s*([A-Z0-9_]+)\s*,\s*([a-z0-9_]+)", s):
            kind, name, mn = m.group(1), m.group(2), m.group(3)
            if kind == "PAIR":
                rows.append((name + "S", mn + "s", guard))
                rows.append((name + "D", mn + "d", guard))
            elif kind == "TEST":
                rows.append((name + "SB", mn + "sb", guard))
                rows.append((name + "DB", mn + "db", guard))
            else:
                rows.append((name, mn, guard))
    return rows


def lookup_first(sl: dict[str, int], keys: list[str], default: int) -> int:
    for k in keys:
        if k in sl:
            return sl[k]
    return default


def derive_row(enum_name: str, mn: str, sl: dict[str, int], div_map: dict[str, int], iset: int):
    """Compute (own_int, other_int, own_fp, other_fp, store_own, store_other, div_mask).

    For predicate-writing compares:
      own_int  = latency to predicated ALU / merge
      own_fp   = latency to PLS0 landp
      store_own = latency to control transfer (ct / ibranch)
    """
    div_mask = div_map.get(mn, 0)

    # Special state / address / control ops
    if enum_name == "RRD_IP":
        return (2, 4, 2, 4, 2, 4, 0)
    if enum_name == "GETSP":
        return (2, 3, 2, 3, 2, 3, 0)
    if enum_name == "MOVTD":
        v = lookup_first(sl, ["movtd", "v3op_movtd"], 2)
        return (v, v + 2, v, v + 2, v, v + 2, 0)
    if enum_name == "RWD":
        return (4, 4, 4, 4, 4, 4, 0)

    # Stores (no register result; keep 1s)
    if enum_name in ("STB", "STH", "STW", "STD", "STQP"):
        return (1, 1, 1, 1, 1, 1, 0)

    # Scalar loads
    if enum_name in ("LDB", "LDH", "LDW", "LDD"):
        own = lookup_first(sl, [f"{mn}_to_addd", mn, "ldd_to_addd", "ldd"], 5 if iset >= 6 else 3)
        x = lookup_first(sl, [f"{mn}_to_addd_x", "ldd_to_addd_x"], own if iset >= 6 else own + 1)
        return (own, x, own, x, own, own, 0)

    # 128-bit quad load (v5: served by L2 = 11c; v6: served by L1 = 5c)
    if enum_name == "LDQP":
        own = lookup_first(sl, ["ldqp_to_addd", "v5_ldqp", "ldqp"], 5 if iset >= 6 else 11)
        return (own, own, own, own, own, own, 0)

    # Integer comparisons -> predicate
    if enum_name.startswith("CMP"):
        to_alu = 1 if iset >= 6 else 2
        to_pls = 1
        to_ct = 3
        return (to_alu, to_alu, to_pls, to_pls, to_ct, to_ct, 0)

    # FP comparisons -> predicate
    if enum_name.startswith("FCMP"):
        to_alu = 4
        to_pls = 3
        to_ct = 5
        return (to_alu, to_alu, to_pls, to_pls, to_ct, to_ct, 0)

    # 128-bit packed integer / pack / permute / bitwise / byte-cmp (v5+)
    if enum_name in (
        "QPPACKDL", "QPSWITCHD",
        "QPAND", "QPANDN", "QPOR", "QPXOR", "QPCMPEQB", "QPSGN2MSKB",
        "QPADDB", "QPADDH", "QPADDW", "QPADDD",
        "QPSUBB", "QPSUBH", "QPSUBW", "QPSUBD",
    ):
        own_fp = lookup_first(sl, [f"v5_{mn}", mn], 1)
        own_int = lookup_first(sl, [f"v5_{mn}_to_addd", f"{mn}_to_addd"], 4)
        # timing-e8c2.yaml:1082 qpaddd_to_qpaddd_x = 4 on E8C2 (v5), 2 on E2C3 (v6).
        other_fp = lookup_first(sl, [f"{mn}_to_{mn}_x", "qpaddd_to_qpaddd_x"], 4 if iset <= 5 else 2)
        other_int = own_int
        st_own = 1
        st_other = 4 if iset <= 5 else 2
        if enum_name == "QPSGN2MSKB":
            # timing.md:1611: qpsgn2mskb takes 4c to an integer register and back.
            return (4, 4, 4, 4, 4, 4, 0)
        return (own_int, other_int, own_fp, other_fp, st_own, st_other, 0)

    # Integer & FP divides / square roots (ALC5 divider)
    if enum_name in ("UDIVS", "UDIVD", "SDIVS", "SDIVD", "FDIVS", "FDIVD", "FSQRTS", "FSQRTID", "FSQRTTD"):
        if enum_name in ("UDIVS", "SDIVS", "UDIVD", "SDIVD"):
            # timing.md:139-148: E8C2 integer divide scales 11..18c by quotient
            # magnitude; schedule at 13c FP / 15c int to avoid 4c stall steps.
            base = 13
            to_int = 15
        else:
            base = lookup_first(sl, [mn, f"v3op_{mn}"], 14 if "D" in enum_name and enum_name != "FSQRTID" else 11)
            to_int = lookup_first(sl, [f"{mn}_to_addd", f"v3op_{mn}_to_int"], base + 2)
        if enum_name == "FSQRTS" and iset == 5:
            # timing.md:768-785: E8C2 fsqrts stalls subsequent divider ops at
            # gaps +1,+2,+3,+4,+5 and +9..+12.
            div_mask |= 0x0f1f
        if div_mask == 0:
            div_mask = 1
        return (to_int, to_int, base, base + 2, base, base + 2, div_mask)

    # FP-pipe arithmetic, multiplies, min/max, and conversions
    is_fminmax = enum_name.startswith(("FMIN", "FMAX"))
    is_fconv = enum_name in ("FSTOFD", "FDTOFS") or enum_name.startswith(("ISTOF", "IDTOF", "FSTOI", "FDTOI"))
    is_fp_class = (
        is_fminmax
        or is_fconv
        or enum_name in ("MULS", "MULD", "UMULX", "SMULX", "UMULHD", "SMULHD")
        or enum_name.startswith(("FADD", "FSUB", "FMUL"))
    )
    if is_fp_class:
        if is_fminmax:
            # timing.md ("Every v3 operation"): FP min/max is 2c to FP, 4c to int/other cluster.
            base = lookup_first(sl, [mn, f"v3op_{mn}"], 2)
            return (base + 2, base + 2, base, base + 2, base, base + 2, 0)
        if is_fconv:
            # timing.md ("Formats"): conversions take 4c to a consumer in the
            # produced format (fstofd->faddd/fdtofs=4, fdtofs->fadds=4) and 6c
            # to integer or cross-cluster consumers.
            base = 4
            to_int = lookup_first(sl, [f"{mn}_to_addd", f"{mn}_to_adds", f"v3op_{mn}_to_int"], 6)
            return (to_int, to_int, base, base + 2, base, base + 2, 0)
        base = lookup_first(sl, [mn, f"v3op_{mn}"], 4)
        to_int = lookup_first(
            sl,
            [f"{mn}_to_addd", f"{mn}_to_adds", f"v3op_{mn}_to_int", "faddd_to_addd"],
            base + 2,
        )
        other_fp = lookup_first(sl, [f"{mn}_to_{mn}_x", "faddd_to_faddd_x"], base + 2)
        other_int = lookup_first(sl, [f"{mn}_to_addd_x", "faddd_to_addd_x"], to_int)
        return (to_int, other_int, base, other_fp, base, base + 2, 0)

    # Pure scalar integer ALU / logic / shift / bitops / merge
    own = lookup_first(sl, [mn, f"v3op_{mn}", "addd"], 1)
    other_int = lookup_first(sl, [f"{mn}_to_addd_x", "addd_to_addd_x"], own + 1)
    own_fp = lookup_first(sl, [f"{mn}_to_faddd", "addd_to_faddd"], own)
    other_fp = lookup_first(sl, [f"{mn}_to_faddd_x", "addd_to_faddd_x"], own + 1)
    return (own, other_int, own_fp, other_fp, own, own, 0)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("isa_dir", type=Path, help="Path to relcc2/spec/isa directory")
    ap.add_argument(
        "--opcodes",
        type=Path,
        default=Path(__file__).resolve().parents[1] / "src" / "e2k_opcodes.inc",
    )
    ap.add_argument(
        "-o",
        "--output",
        type=Path,
        default=Path(__file__).resolve().parents[1] / "src" / "e2k_timings.inc",
    )
    args = ap.parse_args()

    sl_v3 = parse_scheduled_latencies(args.isa_dir / "timing-e2s.yaml")
    sl_v5 = parse_scheduled_latencies(args.isa_dir / "timing-e8c2.yaml")
    sl_v6 = parse_scheduled_latencies(args.isa_dir / "timing-e2c3.yaml")
    cp_v5 = parse_control_prepare(args.isa_dir / "timing-e8c2.yaml")
    divs = parse_divider_conflicts(args.isa_dir / "reservations.yaml")
    opcodes = parse_air_opcodes(args.opcodes)

    lines = [
        "/* Auto-generated by tools/gen_e2k_timings.py from OpenE2K/relcc2",
        " * spec/isa/{timing-e2s,timing-e8c2,timing-e2c3,reservations}.yaml.",
        " * Do not hand-edit; re-run tools/gen_e2k_timings.py to update.",
        " *",
        " * Columns per ISA generation {v3 (E2S), v5 (Elbrus-8SV E8C2), v6 (E2C3)}:",
        " *   {own_int, other_int, own_fp, other_fp, store_own, store_other, div_conflict_mask}",
        " * For compare opcodes, {own_int=to_pred_alu, own_fp=to_pls0, store_own=to_ct}. */",
        f"enum {{",
        f"  AIR_E2K_TIMING_PREP_DISP   = {cp_v5.get('disp', 5)},",
        f"  AIR_E2K_TIMING_PREP_RETURN = {cp_v5.get('return', 6)},",
        f"  AIR_E2K_TIMING_PREP_MOVTD  = {cp_v5.get('movtd', 9)},",
        f"  AIR_E2K_TIMING_MOVA_LAT    = 5",
        f"}};",
        "",
        "typedef struct {",
        "  uint8_t own_int, other_int, own_fp, other_fp, store_own, store_other;",
        "  uint16_t div_mask;",
        "} AirE2kOpTiming;",
        "",
        "static const AirE2kOpTiming air_e2k_timings[AIR_E2K_OPCODE_COUNT][3] = {",
    ]

    cur_guard = ""
    for enum_name, mn, guard in opcodes:
        if guard != cur_guard:
            if cur_guard:
                lines.append("#endif")
            if guard:
                lines.append(guard)
            cur_guard = guard
        r3 = derive_row(enum_name, mn, sl_v3, divs["v3"], 3)
        r5 = derive_row(enum_name, mn, sl_v5, divs["v5"], 5)
        r6 = derive_row(enum_name, mn, sl_v6, divs["v6"], 6)
        fmt = lambda r: f"{{{r[0]:2d},{r[1]:2d},{r[2]:2d},{r[3]:2d},{r[4]:2d},{r[5]:2d},0x{r[6]:04x}}}"
        lines.append(f"  [AIR_E2K_{enum_name}] = {{ {fmt(r3)}, {fmt(r5)}, {fmt(r6)} }},")
    if cur_guard:
        lines.append("#endif")
    lines.append("};")
    lines.append("")

    args.output.write_text("\n".join(lines), encoding="utf-8")
    print(f"Generated {args.output} ({len(opcodes)} opcodes; YAML entries v3={len(sl_v3)}, v5={len(sl_v5)}, v6={len(sl_v6)})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
