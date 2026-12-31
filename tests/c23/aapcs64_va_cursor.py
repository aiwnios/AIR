"""Cross-C ABI: the GCC caller chooses register/stack placement independently."""
import os
from pathlib import Path
import shutil
import subprocess as sp
import sys
import tempfile

gcc, qemu = shutil.which("aarch64-linux-gnu-gcc"), shutil.which("qemu-aarch64")
if not gcc or not qemu:
    sys.exit(77)
aircc = str(Path(sys.argv[1]).resolve())
base = Path(__file__).resolve().parents[2]
head = """typedef unsigned long U; typedef unsigned __int128 W;
typedef struct {U a, b;} Pair;
typedef struct {U a;} One;
"""
impl, decl, checks = [], [], []
# Vary the register start of each class, cover both the exhausted case and
# the transition where there is only one word left for a two-word argument.
for n in range(1, 10):
    named = ",".join("U n%d" % i for i in range(n))
    fixed = ",".join("0x%xul" % (341 * (i+1)) for i in range(n))
    for label, ty, val, calc in [
        ("wide", "W", "((W)(x+73)<<64)|(U)(x*3+9)", "(U)(a>>64)+5*(U)a"),
        ("pair", "Pair", "(Pair){x*11+19,x+83}", "a.a*11+a.b"),
        ("one", "One", "(One){x*3+37}", "a.a*11"),
    ]:
        name = f"take_{label}_{n}"
        decl.append(f"extern U {name}({named},...);")
        impl.append(f"""U {name}({named},...) {{
  va_list ap; va_start(ap,n{n-1}); {ty} a=va_arg(ap,{ty}); U b=va_arg(ap,U);
  va_end(ap); return ({calc}) ^ b;
}}""")
        checks.append(f"""{{ {ty} a={val}; U b=x*13+1, want=({calc})^b;
 if({name}({fixed},a,b)!=want) return {len(checks)+1}; }}""")
caller = head+"\n".join(decl)+"\nint main(void){for(U x=1;x<1601;x+=41){\n"+"\n".join(checks)+"\n}return 0;}"
with tempfile.TemporaryDirectory() as tmp:
    d = Path(tmp)
    (d / "caller.c").write_text(caller)
    (d / "callee.c").write_text("#include <stdarg.h>\n"+head+"\n".join(impl))
    env = dict(os.environ, AIRC23_INCLUDE=str(base/"c23/frontend/include"))
    def run(*cmd):
        sp.run(cmd, check=True, cwd=d, env=env, timeout=60)
    # May have a freestanding-only cross compiler, which cannot link libc.
    (d / "cap.c").write_text("int main(void){return 0;}\n")
    if sp.run([gcc,"-static","cap.c","-o","cap"], cwd=d).returncode:
        sys.exit(77)
    run(gcc,"-O2","-static","caller.c","callee.c","-o","control")
    run(qemu,"./control")
    run(gcc,"-O2","-c","caller.c","-o","caller.o")
    for tier in ("-O0","-O2","-O3","-O3-aggressive"):
        run(aircc,"--target=aarch64-linux-gnu",tier,"-c","callee.c","-o","callee.o")
        run(gcc,"-static","caller.o","callee.o","-o","mixed")
        run(qemu,"./mixed")
print("AAPCS64 va_arg: wide integer and 1/2-word integer aggregates, x1 through stack.")
