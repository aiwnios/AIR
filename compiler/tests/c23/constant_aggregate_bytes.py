#!/usr/bin/env python3
"""Check semantic native output and the typed CIR before the AIR optimizer."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

aircc = Path(sys.argv[1]).resolve()
source = Path(__file__).with_name("frontend") / "constant_aggregate_bytes.c"


def run(*args):
    return subprocess.check_output(args, text=True)


def body(cir, fn):
    match = re.search(rf"^function @{fn}\([^\n]*\{{\n(.*?)^\}}$", cir, re.M | re.S)
    assert match, fn
    return match[1]


def verify(cir, optimized):
    for name in ("known_bytes", "known_signed", "known_plain", "known_nested",
                 "raw_character_view", "known_active_designator"):
        has_memory = bool(re.search(r"\b(load|store|local)\b", body(cir, name)))
        assert has_memory != optimized, name
    has_call = bool(re.search(r"\bcall\b[^\n]*@target_byte\b", body(cir, "direction")))
    assert has_call != optimized, "target_byte call"
    for name in ("escaped", "changed", "qualified", "volatile_view", "atomic_leaf",
                 "conditional", "dynamic_index", "opaque", "unknown_padding",
                 "unknown_inactive_tail"):
        assert "load " in body(cir, name), name
    assert "volatile" in body(cir, "volatile_view")
    assert "call @escape" in body(cir, "escaped")


with tempfile.TemporaryDirectory(prefix="air-const-bytes-") as directory:
    tmp = Path(directory)
    for opt in ("-O0", "-O2"):
        for char in ("-fsigned-char", "-funsigned-char"):
            exe = tmp / "target"
            run(aircc, "-std=gnu11", opt, char, source, "-o", exe)
            run(exe)
            cir = tmp / "test.cir"
            run(aircc, "-std=gnu11", opt, char, "--emit-cir", source, "-o", cir)
            verify(cir.read_text(), opt == "-O2")

    # An overridable macro is not a target ABI setting. Even when the
    # source requests the opposite macro, this native target stays LE.
    run(aircc, "-std=gnu11", "-O2", "-U__BYTE_ORDER__",
        "-D__BYTE_ORDER__=__ORDER_BIG_ENDIAN__", source, "-o", exe)
    run(exe)
