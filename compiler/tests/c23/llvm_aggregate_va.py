"""Clang/GCC <-> AIR LLVM aggregate varargs, never Clang on the AIR source."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

aircc = str(Path(sys.argv[1]).resolve())
src = Path(__file__).with_suffix("").resolve()
clang, gcc = shutil.which("clang"), shutil.which("gcc")
if not clang:
    sys.exit(77)
target = "--target=x86_64-unknown-linux-gnu"


def run(*cmd):
    p = subprocess.run(cmd, text=True, capture_output=True, timeout=60)
    if p.returncode:
        raise AssertionError((cmd, p.returncode, p.stdout, p.stderr))
    return p.stdout


with tempfile.TemporaryDirectory(prefix="air-llvm-aggregate-va-") as work:
    d = Path(work)
    producer, peer, host = (str(src / x) for x in ("air.c", "peer.c", "host.c"))
    ll, bc, obj, peer_bc, exe = (str(d / x) for x in
                                ("air.ll", "air.bc", "air.o", "peer.bc", "test"))
    for opt in ("-O0", "-O2"):
        run(aircc, opt, "-S", "-emit-llvm", producer, "-o", ll)
        ir = Path(ll).read_text()
        assert "load i24" in ir and "byval([3 x i8]) align 8" in ir
        assert "byval([9 x i8]) align 8" in ir and "byval([32 x i8]) align 16" in ir
        assert "phi ptr" in ir and "label %va.reg." in ir and "call void @llvm.va_copy" in ir
        run(aircc, opt, "-c", "-emit-llvm", producer, "-o", bc)
        assert Path(bc).read_bytes()[:4] == b"BC\xc0\xde"
        run(clang, target, opt, "-x", "ir", "-c", bc, "-o", obj)
        for cc in (clang, gcc):
            if cc:
                run(cc, "-O2", obj, peer, host, "-o", exe)
                run(exe)
        if shutil.which("ld.lld"):
            for mode in ("-flto=thin", "-flto=full"):
                run(aircc, opt, "-c", "-emit-llvm", mode, producer, "-o", bc)
                run(clang, target, "-O2", mode, "-c", peer, "-o", peer_bc)
                run(clang, target, "-O2", mode, "-fuse-ld=lld", bc, peer_bc, host, "-o", exe)
                run(exe)

    # A fixed aggregate before '...' is supported: it is classified like any
    # other aggregate argument (here one INTEGER eightbyte).
    named = d / "named.c"
    named.write_text("struct S{int a,b;}; int named(struct S x,...){return x.a;}")
    named_ll = d / "named.ll"
    run(aircc, "-S", "-emit-llvm", str(named), "-o", str(named_ll))
    assert 'define i32 @"named"(i64 %p0.0, ...)' in Path(named_ll).read_text()

    rejected = (
        "struct S{int a,b;}; struct S by_value(struct S x){return x;}",
        "extern void target(int,...); void f(void){struct S{_Alignas(32) int a;} x={1}; target(0,x);}",
        "extern void target(int,...); void f(void){typedef float V __attribute__((vector_size(16)));"
        " struct S{V x;} s={{1,2,3,4}}; target(0,s);}",
        "#include <stdarg.h>\nstruct S{_Alignas(32) int a;}; int f(int n,...){"
        "va_list ap;va_start(ap,n);struct S s=va_arg(ap,struct S);va_end(ap);return s.a;}",
    )
    for source in rejected:
        path, out = d / "unsupported.c", d / "missing.ll"
        path.write_text(source)
        p = subprocess.run([aircc, "-S", "-emit-llvm", str(path), "-o", str(out)],
                           text=True, capture_output=True, timeout=60)
        assert p.returncode and not out.exists() and "unsupported" in p.stderr, (source,p.stderr)

print("Verified 32 aggregate variadic shape/direction combinations, va_copy, "
      "independent bank rollback, and aligned/packed overflow arguments")
