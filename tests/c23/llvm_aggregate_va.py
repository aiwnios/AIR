"""Native aggregate varargs ABI oracle; typed AIR LLVM explicit limitations.

The retired direct CIR exporter supported aggregate variadic ABI shapes that
the typed AIR scalar module has not yet migrated. Keep the original 32 native
shape/direction cases and verify typed emission fails atomically.
"""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

aircc=str(Path(sys.argv[1]).resolve())
src=Path(__file__).with_suffix("").resolve()
clang,gcc=shutil.which("clang"),shutil.which("gcc")
if not (clang and gcc):sys.exit(77)

def run(*cmd):
    p=subprocess.run(cmd,text=True,capture_output=True,timeout=60)
    if p.returncode:raise AssertionError((cmd,p.returncode,p.stdout,p.stderr))
    return p.stdout

with tempfile.TemporaryDirectory(prefix="air-aggregate-va-") as work:
    d=Path(work)
    producer,peer,host=(str(src/x) for x in ("air.c","peer.c","host.c"))
    obj,exe=(str(d/x) for x in ("air.o","test"))
    for opt in ("-O0","-O2","-O3"):
        run(aircc,opt,"-c",producer,"-o",obj)
        for cc in (clang,gcc):
            run(cc,"-O2",obj,peer,host,"-o",exe)
            run(exe)
    named=d/"named.c"
    named.write_text("struct S{int a,b;}; int named(struct S x,...){return x.a;}")
    named_peer=d/"named-peer.c"
    named_peer.write_text("struct S{int a,b;};int named(struct S,...);int main(void){return named((struct S){73,4},99)!=73;}")
    run(aircc,"-O2","-c",str(named),"-o",obj)
    for cc in (clang,gcc):
        run(cc,obj,str(named_peer),"-o",exe)
        run(exe)
    rejected=(
        "union S{void*p;long i;}; union S by_value(union S x){return x;}",
        "extern void target(int,...); void f(void){struct S{_Alignas(32) int a;} x={1}; target(0,x);}",
        "extern void target(int,...); void f(void){typedef float V __attribute__((vector_size(16)));"
        " struct S{V x;} s={{1,2,3,4}}; target(0,s);}",
        "#include <stdarg.h>\nstruct S{_Alignas(32) int a;}; int f(int n,...){"
        "va_list ap;va_start(ap,n);struct S s=va_arg(ap,struct S);va_end(ap);return s.a;}",
        "#include <stdarg.h>\nstruct S{int a,b;}; int f(int n,...){"
        "va_list ap;va_start(ap,n);struct S s=va_arg(ap,struct S);va_end(ap);return s.a;}",
    )
    paths=[Path(producer),named]
    for j,source in enumerate(rejected):
        path=d/f"unsupported-{j}.c";path.write_text(source);paths.append(path)
    for path in paths:
        out=d/"untouched.ll";out.write_bytes(b"untouched")
        p=subprocess.run([aircc,"-S","-emit-llvm",str(path),"-o",str(out)],
                         text=True,capture_output=True,timeout=60)
        assert p.returncode and out.read_bytes()==b"untouched" and "unsupported" in p.stderr,(path,p.stderr)

print("Native 32 aggregate variadic shape/direction combinations at 3 tiers × 2 C compilers, named aggregate prefix, and seven explicit typed AIR rejections")
