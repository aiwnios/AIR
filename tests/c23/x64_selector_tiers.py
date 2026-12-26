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
    def selected(flags):
        sp.run([cc, *flags, "--air-opt-stats", "-S", str(c), "-o", str(asm)], check=True)
        masks = dict(re.findall(r"# AIR x64 selectors (\w+): requested=0x([0-9a-f]+)", asm.read_text()))
        return masks
    def policy(flags, expected, graph=False, label_mask=False):
        masks = selected(flags)
        wanted = (expected & built) | (8 if graph else 0) | (16 if label_mask else 0)
        assert int(masks["probe"], 16) == wanted, (flags, masks, wanted)
        assert masks["ms_probe"] == "0", (flags, masks)
    for level in ("-O0", "-O1", "-O2"):
        policy([level], 0)
    policy(["-O3"], 7, graph=True, label_mask=True)
    policy(["-O3", "--no-air-remat"], 7, label_mask=True)
    policy(["--no-air-x64-graph-leaf-remat", "-O3"], 7, label_mask=True)
    policy(["-O3", "--no-air-x64-graph-leaf-remat", "--air-x64-graph-leaf-remat"], 7, graph=True, label_mask=True)
    policy(["-O2", "--air-x64-graph-leaf-remat"], 0)
    policy(["-O3", "--no-air-graph-regalloc"], 7, label_mask=True)
    policy(["-O3", "-g"], 7)
    # AIR's scheduler is independent of the C optimization tier.
    policy(["-O3", "--air-schedule=fast"], 7, graph=True, label_mask=True)
    policy(["-O2", "--air-schedule=egraph"], 0)
    policy(["-O3", "--air-schedule=fast", "--no-air-x64-narrow-eq-mem"], 5, graph=True, label_mask=True)
    for i, name in enumerate(names):
        bit = 1 << i
        on, off = "--air-x64-"+name, "--no-air-x64-"+name
        policy([off, "-O3"], 7 ^ bit, graph=True, label_mask=True)
        policy(["-O2", on], bit)
        policy(["-O3", off, on], 7, graph=True, label_mask=True)
        policy(["-O2", on, off], 0)
    policy(["-O2", "--air-x64-label-mask"], 0)
    policy(["--no-air-x64-label-mask", "-O3"], 7, graph=True)
    policy(["--no-air-x64-label-mask", "-O3", "--air-x64-label-mask"], 7, graph=True, label_mask=True)
    policy(["-O3", "--no-air-x64-label-mask", "--no-air-x64-graph-leaf-remat"], 7)
    policy(["-O3", "-fasynchronous-unwind-tables"], 7)


    # Typed pair controls retain existing selector spelling, tier and last-one-wins.
    for name, bit in (("pair-tile",64),("pair-keep-x",32)):
        on, off = "--air-x64-"+name, "--no-air-x64-"+name
        for flags, expected in (
            (["-O3-aggressive"], True), (["--air-tier3"], True),
            (["-O3-aggressive", off], False),
            (["-O3-aggressive", off, on], True),
            (["-O3-aggressive", on, off], False),
            (["--air-tier3", "-O3", on], False),
            (["-O2", on], False),
        ):
            masks = selected(flags)
            assert bool(int(masks["probe"], 16) & bit) == expected, (flags, masks)
            assert masks["ms_probe"] == "0", (flags, masks)
