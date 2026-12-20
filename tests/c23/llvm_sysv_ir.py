"""AIR-generated LLVM ABI/codegen, linked with independent native callers."""
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

air, native, clang = (shutil.which(p) or os.path.abspath(p) for p in sys.argv[1:4])
root = pathlib.Path(__file__).with_suffix("")
if not shutil.which("ld.lld"):
    sys.exit(77)

def run(*cmd):
    result = subprocess.run(cmd, text=True, capture_output=True, timeout=60)
    if result.returncode:
        raise AssertionError((cmd, result.returncode, result.stdout, result.stderr))
    return result.stdout

target = "--target=x86_64-unknown-linux-gnu"
with tempfile.TemporaryDirectory(prefix="air-llvm-abi-") as directory:
    d = pathlib.Path(directory)
    source, oracle = root / "producer.c", root / "oracle.c"
    ll, host, exe = d / "producer.ll", d / "oracle.o", d / "test"
    run(native, "-O2", "-c", str(oracle), "-o", str(host))
    run(air, "-O2", "-S", "-emit-llvm", str(source), "-o", str(ll))
    text = ll.read_text()
    assert "target triple" in text and "load volatile i8" in text and "store volatile i8" in text
    assert "signext i8" in text and "zeroext i16" in text and "zeroext i1" in text
    assert "switch i32" in text and "getelementptr i8" in text and "align 1" in text
    assert re.search(r"call signext i8 %v\d+\(", text), text
    assert 'declare signext i8 @"native_address_only"(i8 signext, i16 zeroext, i1 zeroext)' in text
    assert 'ptr @"native_address_only"' in text and 'global i8' not in text
    assert not re.search(r"\b(?:nsw|nuw)\b", text), text

    obj = d / "producer.o"
    run(clang, target, "-O2", "-c", str(ll), "-o", str(obj))
    run(native, str(host), str(obj), "-o", str(exe))
    assert "ABI and codegen checks passed" in run(str(exe))
    for mode in ("full", "thin"):
        bc = d / ("producer-" + mode + ".bc")
        lto = "-flto=" + mode
        run(air, "-O2", "-c", "-emit-llvm", lto, str(source), "-o", str(bc))
        assert bc.read_bytes()[:4] == b"BC\xc0\xde"
        # Test the compiler's bitcode in Clang's own system-linker LTO path.
        run(clang, target, lto, "-fuse-ld=lld", str(host), str(bc), "-o", str(exe))
        assert "ABI and codegen checks passed" in run(str(exe))

    negatives = [
        ("", "extern int variadic(int,...); int call(void){return variadic(0,42);}", ""),
        ("", "extern int variadic(int,...); __typeof__(&variadic) get(void){return variadic;}",
         "variadic function prototype"),
        ("", "extern int alt(int) __attribute__((ms_abi)); __typeof__(&alt) get(void){return alt;}",
         "unsupported calling convention or target ABI"),
        ("-std=gnu17", "extern int old(); __typeof__(&old) get(void){return old;}",
         "requires a fixed C function prototype"),
        ("", "extern int weak(int) __attribute__((weak)); __typeof__(&weak) get(void){return weak;}", "weak"),
        ("", 'extern signed char exact(signed char) __asm__("same_symbol"); '
             'extern int other(int) __asm__("same_symbol"); '
             '__typeof__(&exact) get(void){return exact;} int invoke(int n){return other(n);}',
         "inconsistent C prototypes"),
        ("", "extern signed char target(signed char); int call(int n){return ((int (*)(int))target)(n);}",
         "inconsistent function signature"),
    ]
    for std,source_text,diagnostic in negatives:
        src,bad = d / "unsupported.c", d / "unsupported.bc"
        src.write_text(source_text)
        cmd = [air,"-O2","-c","-emit-llvm",*([std] if std else []),str(src),"-o",str(bad)]
        p = subprocess.run(cmd,text=True,capture_output=True,timeout=60)
        assert p.returncode and not bad.exists() and diagnostic in p.stderr, (source_text,p.stderr,p.returncode)

print("Verified LLVM scalar SysV ABI, stack arguments, callbacks, external function addresses, CFG, volatile and wrapping operations")
