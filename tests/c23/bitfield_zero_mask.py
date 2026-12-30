"""Opt-in C bitfield zero-mask store omission: semantic + emitted-byte checks."""
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

cc, gcc = (str(Path(sys.argv[1]).resolve()), sys.argv[2])
src = Path(__file__).with_suffix(".c")
flag = "AIR_C23_EXPERIMENT_BITFIELD_ZERO_MASK"
env = dict(os.environ)
env.pop("AIR_C23_TRACE_BITFIELD_ZERO_MASK", None)

with tempfile.TemporaryDirectory() as td:
    work = Path(td)
    def run(args, mode=None, **kw):
        e = dict(env)
        if mode is not None:
            e[flag] = str(mode)
        return sp.run(args, cwd=work, env=e, check=True, **kw)

    for level in ("-O0", "-O2", "-O3"):
        for mode in (0, 1):
            exe = work / "test"
            run([cc, level, str(src), "-o", str(exe)], mode)
            assert run([str(exe)], capture_output=True).stdout == b"ok\n"
    exe = work / "gcc-test"
    run([gcc, "-O2", str(src), "-o", str(exe)])
    assert run([str(exe)], capture_output=True).stdout == b"ok\n"

    def asm(source, mode):
        out = work / "test.s"
        run([cc, "-O2", "-S", str(source), "-o", str(out)], mode)
        return out.read_text()

    def body(a, name):
        m = re.search(r'^"' + name + r'":\n(.*?)^\s*\.size "' + name +
                      r'",', a, re.M | re.S)
        assert m, name
        return m.group(1)

    off, on = asm(src, 0), asm(src, 1)
    for name in ("vol", "vol_index", "vol_nested", "vol_member",
                 "vol_arith", "vol_cond", "vol_comma"):
        assert body(off, name) == body(on, name)
    assert body(off, "packed") == body(on, "packed")
    for name in ("ordinary", "unaligned", "wide", "nested", "signed_byte"):
        assert body(off, name) != body(on, name)
        assert body(on, name).count("0x") < body(off, name).count("0x")

    # AIR permits the atomic bitfield extension; preserve its existing
    # lowering exactly. Do not execute it or claim atomic support here.
    atom = work / "atomic.c"
    atom.write_text("struct S { unsigned a:9; _Atomic(unsigned) b:10; "
                    "unsigned c:9; };\n"
                    "unsigned atomic_field(struct S *p,unsigned v)"
                    "{return p->b=v;}\n")
    assert asm(atom, 0) == asm(atom, 1)

    # Aggregate named-segment objects are currently rejected by the parser.
    # Preserve that rejection rather than changing address-space support.
    seg = work / "segment.c"
    seg.write_text("struct S { unsigned a:9,b:10,c:10; };\n"
                   "typedef struct S __seg_gs GS;\n"
                   "unsigned gs(GS *p,unsigned v){return p->b=v;}\n")
    segment_results = []
    for mode in (0, 1):
        p = sp.run([cc, "-O2", "-S", str(seg), "-o", str(work / "seg.s")],
                   cwd=work, env=dict(env, **{flag: str(mode)}),
                   capture_output=True)
        segment_results.append((p.returncode, p.stderr,
                                (work / "seg.s").read_bytes()
                                if p.returncode == 0 else None))
    assert segment_results[0] == segment_results[1]
print("bitfield zero-mask: semantic and emitted-byte checks passed")
