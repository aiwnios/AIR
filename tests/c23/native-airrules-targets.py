#!/usr/bin/env python3
"""Check resolved target (including aliases) for native byte-loop recipes."""
import argparse
import ast
import os
import platform
import re
import subprocess as sp
import tempfile
from pathlib import Path


TARGETS = {
    "x86": ("x86_64", "x86_64-linux-gnu", "x86_64-unknown-linux-gnu"),
    "other": ("aarch64", "riscv64-linux-gnu", "s390x", "s390x-linux-gnu",
              "e2k", "e2k-linux-gnu", "airbc", "airbc-none"),
    "wasm": ("wasm32", "wasm32-wasi", "wasm64", "wasm64-unknown-wasi"),
}
COPY = {"copy8", "copy16"}
FILL = {"fill_fixed8", "fill_fixed16"}
POP = {"s8", "s16", "s32", "s64"}


def parse(body):
    return dict(re.findall(r"^function @(\w+)\(.*?\{\n(.*?)^\}", body, re.M | re.S))


def found(f):
    copies = {n for n, b in f.items() if re.search(r"^  copy aggregate\[", b, re.M)}
    fills = {n for n, b in f.items() if n.startswith("fill_") and
             any(re.search(r"^  store u64 " + reg + r" ", b, re.M)
                 for reg in re.findall(r"^  (%\d+) = (?:param|ptradd) ptr64 ", b, re.M))}
    pops = {n for n, b in f.items() if " popcount\n" in b}
    return copies, fills, pops


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("aircc", type=Path)
    parser.add_argument("--control-aircc", type=Path, help="optional pre-target-guard build")
    args = parser.parse_args()
    if platform.system() != "Linux" or platform.machine() != "x86_64":
        return 77
    here = Path(__file__).resolve().parent
    tree = ast.parse((here / "native_byte_fill_loop.py").read_text())
    fill = next(ast.literal_eval(s.value) for s in tree.body
                if isinstance(s, ast.Assign) and isinstance(s.targets[0], ast.Name)
                and s.targets[0].id == "SOURCE")
    src = "\n".join(((here / "native-byte-copy-loop/copy.c").read_text(),
                     (here / "popcount-loop/loops.c").read_text(), fill))
    env = dict(os.environ, AIRCC_CLANG="/no/external/clang")
    red_copy = red_fill = 0
    with tempfile.TemporaryDirectory(prefix="airrules-targets-") as work:
        source = Path(work, "affinity.c")
        source.write_text(src)
        for group, targets in TARGETS.items():
            for target in targets:
                opts = [f"--target={target}", "-std=c23", "-ffreestanding",
                        "-fno-builtin", "-O2", "--emit-cir", source, "-o", "-"]
                def invoke(aircc):
                    return parse(sp.check_output([aircc.resolve(), *opts], cwd=work,
                                                 env=env, text=True, timeout=30))

                functions = invoke(args.aircc)
                expected = (COPY if group == "x86" else set(),
                            FILL if group == "x86" else set(),
                            POP if group != "wasm" else set())
                actual = found(functions)
                if len(functions) != 52 or actual != expected:
                    raise RuntimeError(f"{target}: {len(functions)} functions, {actual=} != {expected=}")
                print(f"{target}: copy {len(actual[0])}, fill {len(actual[1])}, popcount {len(actual[2])}")
                if args.control_aircc:
                    control = invoke(args.control_aircc)
                    old = found(control)
                    if functions.keys() != control.keys() or any(
                        functions[n] != control[n] for n in functions if not n.startswith(("copy", "fill_"))
                    ):
                        raise RuntimeError(f"{target}: target guard changed unrelated CIR")
                    if group == "x86" and functions != control:
                        raise RuntimeError(f"{target}: target guard changed native x86 CIR")
                    if group != "x86":
                        red_copy += bool(old[0])
                        red_fill += bool(old[1])
    if args.control_aircc:
        if not red_copy or not red_fill:
            raise RuntimeError("expected pre-guard cross-target leakage for both byte rules")
        print(f"pre-guard leaked copy into {red_copy} non-x86 spellings, fill into {red_fill}; "
              "all native and unrelated CIR byte-identical")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
