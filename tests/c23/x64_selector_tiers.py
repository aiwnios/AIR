"""Verify frontend tier and override precedence independently of matcher success."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

cc, *switches = sys.argv[1:]
built = sum(int(value) << i for i, value in enumerate(switches))
names = ("frame-xor", "narrow-eq-mem", "label-dispatch")
source = """extern int yes(void), no(void);
int probe(unsigned char *p) { if (*p == 111) return yes(); return no(); }
__attribute__((ms_abi)) int ms_probe(int i) { return i + 1; }
"""
with tempfile.TemporaryDirectory() as td:
    path = Path(td)
    c, asm = path/"body.c", path/"body.s"
    c.write_text(source)
    def policy(flags, expected, graph=False):
        sp.run([cc, *flags, "--air-opt-stats", "-S", str(c), "-o", str(asm)], check=True)
        masks = dict(re.findall(r"# AIR x64 selectors (\w+): requested=0x([0-9a-f]+)", asm.read_text()))
        assert int(masks["probe"], 16) == ((expected & built) | (8 if graph else 0)), (flags, masks, expected, built)
        assert masks["ms_probe"] == "0", (flags, masks)
    for level in ("-O0", "-O1", "-O2"):
        policy([level], 0)
    policy(["-O3"], 7, True)
    policy(["-O3", "--no-air-remat"], 7)
    policy(["--no-air-x64-graph-leaf-remat", "-O3"], 7)
    policy(["-O3", "--no-air-x64-graph-leaf-remat", "--air-x64-graph-leaf-remat"], 7, True)
    policy(["-O2", "--air-x64-graph-leaf-remat"], 0)
    policy(["-O3", "--no-air-graph-regalloc"], 7)
    policy(["-O3", "-g"], 7)
    # AIR's scheduler is independent of the C optimization tier.
    policy(["-O3", "--air-schedule=fast"], 7, True)
    policy(["-O2", "--air-schedule=egraph"], 0)
    policy(["-O3", "--air-schedule=fast", "--no-air-x64-narrow-eq-mem"], 5, True)
    for i, name in enumerate(names):
        bit = 1 << i
        on, off = "--air-x64-"+name, "--no-air-x64-"+name
        policy([off, "-O3"], 7 ^ bit, True)
        policy(["-O2", on], bit)
        policy(["-O3", off, on], 7, True)
        policy(["-O2", on, off], 0)
