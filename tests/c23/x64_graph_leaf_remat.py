"""O3 graph-only address rematerialization: a cross-compiler ABI witness."""
from pathlib import Path
import platform
import re
import subprocess as sp
import sys
import tempfile

if platform.system() != "Linux" or platform.machine() not in ("x86_64", "amd64"):
    sys.exit(77)
cc, host = sys.argv[1:]
n = 18
names = [f"word{i}" for i in range(n)]
params = ", ".join(f"const unsigned long *p{i}" for i in range(n))
defs = "".join(f"unsigned long {name}={i + 11}UL;\n" for i, name in enumerate(names))
call = ", ".join("&" + name for name in names)
args_ok = " && ".join(f"(*p{i} == {i + 11})" for i,name in enumerate(names))
witness = f"""
extern unsigned long check({params});
extern unsigned long advance(void);
unsigned long witness(void) {{ {defs} unsigned long a=advance(); return a + check({call}); }}
"""
harness = f"""
extern unsigned long witness(void);
static unsigned count;
unsigned long advance(void) {{ ++count; return 37; }}
unsigned long check({params}) {{ ++count; return ({args_ok}) ? 5 : 1000; }}
int main(void) {{ return !(witness() == 42 && count == 2); }}
"""
with tempfile.TemporaryDirectory() as td:
    path = Path(td)
    c, h, obj, exe, asm = [path/x for x in ("witness.c","harness.c","w.o","main","w.s")]
    c.write_text(witness); h.write_text(harness)
    common = ["-O3","--no-air-global-regalloc"]
    def compile_and_run(flags):
        sp.run([cc,*common,*flags,"-fverbose-asm","--air-opt-stats","-S",c,"-o",asm],check=True)
        s=asm.read_text()
        assert re.search(r"AIR graph-regalloc witness: colored",s), s
        m=re.search(r"AIR x64 witness: spill_slots=(\d+) remat_values=(\d+)", s)
        assert m,s
        sp.run([cc,*common,*flags,"-c",c,"-o",obj],check=True)
        sp.run([host,"-no-pie",h,obj,"-o",exe],check=True)
        sp.run([exe],check=True)
        return tuple(map(int,m.groups())),obj.read_bytes()
    (slots,rem),on = compile_and_run([])
    (old,offrem),off = compile_and_run(["--no-air-x64-graph-leaf-remat"])
    assert rem > 0 and offrem == 0 and slots < old and on != off,(slots,rem,old,offrem)
    assert compile_and_run(["--no-air-remat"])[1] == off
