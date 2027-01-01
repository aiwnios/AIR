"""Check the native dword combine, its width boundaries and its tier controls."""
import ctypes
from pathlib import Path
import random
import re
import subprocess as sp
import sys
import tempfile

air, gcc = (str(Path(arg).resolve()) for arg in sys.argv[1:])
on, off = "--air-x64-zext32", "--no-air-x64-zext32"
# The XOR keeps an input live and observes the entire zero-extended value.
expressions = {
    "plus": "x+y", "minus": "x-y", "bit_and": "x&y", "bit_or": "x|y", "bit_xor": "x^y",
    "inc": "x+127", "dec": "x-129", "high": "x+0x80000000ULL",
    "shift": "x<<13", "last": "x<<31", "too_far": "x<<32", "right": "x>>13",
    # The folded rotate still needs all 64 input bits. Its result must
    # be truncated before the caller observes the upper half.
    "rot_or": "(x<<40)|(x>>24)", "rot_xor": "(x<<40)^(x>>24)",
    "rot_add": "(x<<40)+(x>>24)",
    "variable": "x<<(y&63)", "negative": "x-0x80000000ULL",
}
source = "typedef unsigned long long U;\n" + "".join(
    f"U {name}(U x,U y) {{ return (U)(unsigned)({expr}) ^ y; }}\n"
    for name, expr in expressions.items())
source += """
U live(U x,U y) { U s=x+y; return (s>>32)+(unsigned)s; }
U extend(U x,U y) { return (U)(int)(x+y)^y; }
U select_word(U x,U y) { return (unsigned)(x+y)==0 ? y : x; }
U select_full(U x,U y) { U s=x+y; return s==0 ? y : (unsigned)s; }
U live_base(U x,U y) { return (unsigned)(x+1)^x; }
U mem(volatile U *p,U y) { U s=*p+y; *p=s; return (unsigned)s; }
"""

with tempfile.TemporaryDirectory() as td:
    d = Path(td)
    (d/"test.c").write_text(source)

    def build(cc, name, *flags):
        obj = d/(name+".o")
        sp.run([cc, *flags, "-fPIC", "-c", d/"test.c", "-o", obj], check=True)
        return obj

    def library(obj):
        so = obj.with_suffix(".so")
        sp.run([gcc, "-shared", obj, "-o", so], check=True)
        return ctypes.CDLL(str(so))

    def asm(obj, name):
        return sp.check_output(["objdump", "-d", "-Mintel", "--no-show-raw-insn",
                                "--disassemble="+name, obj], text=True)

    default = build(air, "default", "-O3")
    disabled = build(air, "disabled", "-O3", off)
    assert default.read_bytes() == build(air, "enabled", off, "-O3", on).read_bytes()
    assert disabled.read_bytes() == build(air, "last", on, off, "-O3").read_bytes()
    for flags in (["-O2"], ["-O3", "--air-schedule=fast"], ["-O3", "-mabi=ms"]):
        assert build(air, "veto", *flags, on).read_bytes() == build(air, "control", *flags, off).read_bytes()
    for name, op in (("plus", "add"), ("minus", "sub"), ("shift", "shl"), ("live_base", "lea")):
        body = asm(default, name)
        assert re.search(r"\b"+op+r"\s+(e\w+|r\d+d),", body), body
        assert not re.search(r"\bmov\s+(e\w+|r\d+d),\1\b", body), body
    for name in ("live", "extend", "right", "too_far", "variable"):
        def ops(obj):
            return asm(obj, name).split("<"+name+">:")[1].split("ret")[0].splitlines()[1:]
        assert [x.split(":")[-1] for x in ops(default)] == [x.split(":")[-1] for x in ops(disabled)], name

    libs = [library(obj) for obj in (build(gcc, "oracle", "-O2"), default, disabled)]
    rng = random.Random(9843)
    edges = [0, 1, 13, 31, 32, 63, 2**31-1, 2**31, 2**32-1, 2**32, 2**63, 2**64-1]
    inputs = [(x,y) for x in edges for y in edges]
    inputs += [(rng.getrandbits(64), rng.getrandbits(64)) for _ in range(512)]
    word = ctypes.c_ulonglong
    for name in [*expressions, "live", "extend", "select_word", "select_full", "live_base", "mem"]:
        functions = [getattr(lib, name) for lib in libs]
        for fn in functions:
            fn.restype = word
            fn.argtypes = [ctypes.POINTER(word) if name=="mem" else word, word]
        for x,y in inputs:
            values = []
            for fn in functions:
                cell = word(x)
                result = fn(ctypes.byref(cell) if name=="mem" else x, y)
                values.append((result, cell.value))
            assert values[0] == values[1] == values[2], (name, x, y, values)
