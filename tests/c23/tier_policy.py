"""Public native AIRcc driver: optimization level, explicit policy, and precedence."""
from pathlib import Path
from tempfile import TemporaryDirectory
import platform
import subprocess as sp
import sys

if sys.platform != "linux" or platform.machine() != "x86_64":
    sys.exit(77)
cc = sys.argv[1]
src = Path(__file__).parent / "frontend" / "gnu_unroll_loops.c"
# Arguments, effective bounded-unroll/certified-SLP/heavy, graph selected.
# Ordinary C23 -O3 selects heavy AOT, just like the explicit tier-3 aliases.
cases = [
    ("-O0", (0, 0, 0), False), ("-O1", (0, 0, 0), False),
    ("-O2", (1, 1, 0), False), ("-O3", (1, 1, 1), True),
    ("--air-tier3", (1, 1, 1), True), ("-O3-aggressive", (1, 1, 1), True),
    ("-O3-aggressive --no-air-vector-ssa", (1, 1, 1), True),
    ("-O3 --air-vector-ssa", (1, 1, 1), True),
    ("--air-tier3 -O2", (1, 1, 0), False), ("-O0 --air-tier3", (1, 1, 1), True),
    ("-O3 -O2", (1, 1, 0), False), ("-O2 -O3", (1, 1, 1), True),
    ("--no-air-graph-regalloc --air-tier3 -fno-unroll-loops", (0, 1, 1), False),
    ("--air-graph-regalloc --air-tier3 -O0 -funroll-loops", (1, 0, 0), True),
    ("-O0 -fslp-vectorize", (0, 1, 0), False),
    ("-O1 -funroll-loops -fno-unroll-loops -fno-slp-vectorize", (0, 0, 0), False),
]
with TemporaryDirectory() as tmp:
    for args, (unroll, slp, heavy), graph in cases:
        def run(*extra):
            return sp.check_output([cc, "-std=gnu11", *args.split(), *extra, src],
                                   text=True, cwd=tmp)
        asm = run("-fverbose-asm", "-S", "-o", "-")
        expected = f"AIR AOT policy exact: bounded-unroll={unroll} certified-slp-request={slp} heavy={heavy}"
        # Only the last optimization-level spelling determines the explicit
        # aggressive experiment policy; heavy caps are still on at plain O3.
        last_level = next(a for a in reversed(args.split()) if a.startswith("-O") or a == "--air-tier3")
        aggressive = int(last_level in ("--air-tier3", "-O3-aggressive"))
        vector = int((aggressive and "--no-air-vector-ssa" not in args) or "--air-vector-ssa" in args)
        assert expected + f" aggressive={aggressive} vector-ssa={vector}" in asm and ("# AIR graph-regalloc " in asm) == graph, args
        cir = run("--emit-cir", "-o", "-")
        body = cir.split("function @exact(", 1)[1].split("\n}", 1)[0]
        assert ("branch " not in body) == bool(unroll), args
        run("-o", "fixture")
        sp.run([str(Path(tmp) / "fixture")], cwd=tmp, check=True)
print(f"{len(cases)} policy/CIR/execution cases passed")
