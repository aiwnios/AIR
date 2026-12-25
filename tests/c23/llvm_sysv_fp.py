"""AIR C -> LLVM FP IR and real SysV native/ThinLTO/FullLTO link oracles."""
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

air = str(pathlib.Path(sys.argv[1]).resolve())
clang = shutil.which("clang")
if not clang:
    sys.exit(77)
src = pathlib.Path(__file__).with_suffix("")

def run(*cmd):
    p = subprocess.run(cmd, text=True, capture_output=True, timeout=60)
    if p.returncode:
        raise AssertionError((cmd, p.returncode, p.stdout, p.stderr))
    return p.stdout

with tempfile.TemporaryDirectory(prefix="air-llvm-fp-") as tmp:
    d = pathlib.Path(tmp)
    producer, oracle = str(src / "producer.c"), str(src / "oracle.c")
    ll, host, obj, exe = (str(d / name) for name in ("fp.ll", "host.o", "fp.o", "fp-test"))
    target = "--target=x86_64-unknown-linux-gnu"
    for level in ("-O0", "-O2"):
        run(air, level, "-S", "-emit-llvm", producer, "-o", ll)
        text = pathlib.Path(ll).read_text()
        assert 'declare double @"host_address"(double)' in text
        assert 'ptr @"host_address"' in text
        for match in (r'call double %cfn\d+\(', r'call float @"?host_f32"?\(', r'fneg (?:float|double)',
                      r'bitcast i(?:32|64) \d+ to (?:float|double)',
                      r'fcmp une', r'fcmp oeq', r'fcmp ole', r'fcmp oge',
                      r'fdiv double', r'fptrunc double', r'fpext float',
                      r'call i64 @llvm\.fptoui\.sat\.i64\.f64\(double', r'call i64 @llvm\.fptosi\.sat\.i64\.f64\(double', r'uitofp i64', r'sitofp i64',
                      r'load volatile float', r'store volatile float'):
            assert re.search(match, text), match
        assert not re.search(r'\b(?:fadd|fsub|fmul|fdiv|fcmp)\s+(?:fast|nnan|ninf|nsz|contract)\b', text)
        run(clang, target, "-O2", "-ffp-contract=off", "-c", oracle, "-o", host)
        run(clang, target, level, "-c", ll, "-o", obj)
        run(clang, target, host, obj, "-o", exe)
        assert "ABI and codegen passed" in run(exe)
        if shutil.which("ld.lld"):
            for mode in ("thin", "full"):
                lto = "-flto=" + mode
                bc = str(d / "fp.bc")
                run(air, level, "-c", "-emit-llvm", lto, "--air-llvm-clang=" + clang,
                    producer, "-o", bc)
                assert pathlib.Path(bc).read_bytes()[:4] == b"BC\xc0\xde"
                run(clang, target, "-O2", "-ffp-contract=off", lto, "-fuse-ld=lld",
                    oracle, bc, "-o", exe)
                assert "ABI and codegen passed" in run(exe)

    # The source-level FMA builtin no longer checks the output mode.
    # A true fused result differs from the rounded multiply followed by add.
    fma=d/"fma.c"; fma_host=d/"fma-host.c"
    fma.write_text("extern double fma(double,double,double); double producer(double x,double y,double z){return __builtin_fma(x,y,z);}")
    fma_host.write_text("#include <math.h>\nextern double producer(double,double,double); int main(void){volatile double x=0x1.0000000000001p0,y=0x1.fffffffffffffp-1,z=-1.;double ref=fma(x,y,z);return ref==0.||producer(x,y,z)!=ref;}")
    for level in ("-O0","-O2","-O3"):
        for errno in ("-fmath-errno","-fno-math-errno"):
            run(air,level,errno,"-S","-emit-llvm",str(fma),"-o",ll)
            assert "call double @fma(" in pathlib.Path(ll).read_text()
            run(clang,target,level,"-c",ll,"-o",obj)
            run(clang,target,"-O2",str(fma_host),obj,"-lm","-o",exe)
            run(exe)

    for code in ("long double x87(long double x) { return x+x; }",
                 "double _Complex f(double _Complex x) { return x; }",
                 "float v(_Atomic float *p) { return *p; }",
                 "#pragma STDC FENV_ACCESS ON\ndouble f(double x){return x+1;}",
                 '#define STRICT _Pragma("STDC FENV_ACCESS ON")\nSTRICT\ndouble f(double x){return x+1;}',
                 "#pragma STDC FENV_ROUND FE_DOWNWARD\ndouble f(double x){return x+1;}"):
        neg, output = d / "neg.c", d / "neg.ll"
        neg.write_text(code)
        p = subprocess.run([air,"-S","-emit-llvm",str(neg),"-o",str(output)],
                           text=True,capture_output=True,timeout=60)
        assert p.returncode and not output.exists() and (
            "unsupported" in p.stderr or "does not support STDC" in p.stderr
        ), (code,p.stderr)

    okay = d / "default-env.c"
    okay.write_text("#if 0\n#pragma STDC FENV_ACCESS ON\n#endif\n"
                    "#pragma STDC FENV_ACCESS OFF\ndouble f(double x){return x+1;}")
    run(air,"-S","-emit-llvm",str(okay),"-o",ll)
    assert "fadd double" in pathlib.Path(ll).read_text()
    for flags in (("-fsignaling-nans",), ("-fno-signaling-nans", "-fsignaling-nans")):
        p = subprocess.run([air,"-S","-emit-llvm",*flags,str(okay),"-o",str(output)],
                           text=True,capture_output=True,timeout=60)
        assert p.returncode and not output.exists() and "default hosted" in p.stderr, p.stderr
    for flags in (("-fno-signaling-nans",), ("-fsignaling-nans", "-fno-signaling-nans")):
        run(air,"-S","-emit-llvm",*flags,str(okay),"-o",ll)
        assert "fadd double" in pathlib.Path(ll).read_text()

print("Verified LLVM float/double arithmetic, bit patterns, comparisons, casts and mixed SysV calls")
