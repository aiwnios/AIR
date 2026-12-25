#!/usr/bin/env python3
"""CIR to LLVM: actual va_list interoperability, copies, and overflow slots."""
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

aircc = str(Path(sys.argv[1]).resolve())
clang = shutil.which("clang")
gcc = shutil.which("gcc")
if not clang:
    print("SKIP: requires Clang")
    sys.exit(77)

producer = r'''
#include <stdarg.h>
typedef unsigned long Word;
extern Word peer_take(va_list);
extern int vsnprintf(char *, unsigned long, const char *, va_list);
Word air_scan(signed char mark, unsigned count, ...) {
  va_list ap, duplicate;
  va_start(ap);
  int first = va_arg(ap, int);
  Word next = peer_take(ap);
  va_copy(duplicate, ap);
  Word left = 19, right = 19;
  for (unsigned j = 0; j < count; ++j) {
    left = 31*left + va_arg(ap, Word);
    right = 31*right + __builtin_va_arg(duplicate, Word);
  }
  va_end(duplicate);
  va_end(ap);
  if (first != -297 || next != 47 || mark != -77 || left != right) return 0;
  return left;
}
Word air_zero(...) {
  va_list ap;
  va_start(ap);
  Word a = va_arg(ap, Word);
  int b = va_arg(ap, int);
  unsigned *p = va_arg(ap, unsigned *);
  va_end(ap);
  return a + (unsigned long)(b+20) + *p;
}
Word air_stack(int a, int b, int c, int d, int e, int f, int g, int h, ...) {
  va_list ap;
  va_start(ap);
  Word first = va_arg(ap, Word);
  int second = va_arg(ap, int);
  unsigned *third = va_arg(ap, unsigned *);
  va_end(ap);
  return first + (unsigned long)(a+b+c+d+e+f+g+h+second) + *third;
}
int air_format(char *dst, unsigned long size, const char *fmt, ...) {
  va_list ap;
  va_start(ap);
  int n = vsnprintf(dst, size, fmt, ap);
  va_end(ap);
  return n;
}
'''
provider = r'''
#include <stdarg.h>
#include <string.h>
typedef unsigned long Word;
Word air_scan(signed char, unsigned, ...);
Word air_zero(...);
Word air_stack(int,int,int,int,int,int,int,int,...);
int air_format(char *, unsigned long, const char *, ...);
static unsigned anchor=107;
Word peer_take(va_list ap){
  unsigned *p = va_arg(ap, unsigned *);
  return p==&anchor ? 47:0;
}
static Word oracle(const Word *values, unsigned n){
  Word sum=19;
  for(unsigned j=0;j<n;++j)sum=31*sum+values[j];
  return sum;
}
int main(void) {
  Word v[12];
  for (unsigned i=0;i<257;++i) {
    for (unsigned j=0;j<12;++j) v[j]=0xFEDCBA9876543210UL+13313UL*i+17UL*j;
    Word want = oracle(v,12);
    if(air_scan(-77,12,(short)-297,&anchor,
        v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8],v[9],v[10],v[11]) != want) return 1;
    if(air_scan(-77,1,(short)-297,&anchor,v[0]) != oracle(v,1)) return 2;
    if(air_scan(-77,0,(short)-297,&anchor) != 19) return 3;
    if(air_zero(v[0],(signed char)-7,&anchor) != v[0]+120) return 4;
    if(air_stack(1,2,3,4,5,6,7,8,v[1],(short)-19,&anchor) != v[1]+124) return 5;
  }
  char out[64];
  if(air_format(out,sizeof out,"%d:%s:%llx",(short)-23,"air",0xFEDCBA9876543210ULL)!=24 ||
      strcmp(out,"-23:air:fedcba9876543210")) return 6;
  return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="air-llvm-va-def-") as directory:
    work = Path(directory)
    (work / "producer.c").write_text(producer)
    (work / "peer.c").write_text(provider)
    def run(*args, error=None):
        p = sp.run(args, cwd=work, text=True, capture_output=True, timeout=70)
        if error is not None:
            assert p.returncode and error in p.stderr, (args,p.returncode,p.stderr)
        else:
            assert not p.returncode, (args,p.returncode,p.stdout,p.stderr)
        return p.stdout

    run(aircc,  "-std=c23", "-O2", "-S", "-emit-llvm", "producer.c", "-o", "producer.ll")
    ir = (work / "producer.ll").read_text()
    assert re.search(r'define i64 @"?air_scan"?\(i8 signext %p0, i32 %p1, \.\.\.\)', ir), ir
    assert re.search(r'define i64 @"?air_zero"?\(\.\.\.\)', ir), ir
    for op in ("va_start", "va_copy", "va_end"):
        assert "@llvm."+op+".p0(" in ir, ir
    run(aircc,  "-std=c23", "-O2", "-c", "-emit-llvm", "-flto=thin", "producer.c", "-o", "producer.bc")
    run(clang, "-O2", "-fno-lto", "-c", "producer.bc", "-o", "producer.o")
    for cc in [p for p in (clang,gcc) if p]:
        run(cc, "-std=c23", "-O2", "-fno-lto", "producer.o", "peer.c", "-o", "native")
        run("./native")
    if shutil.which("ld.lld"):
        run(clang, "-std=c23", "-O2", "-flto=thin", "-c", "peer.c", "-o", "peer.o")
        run(clang, "-flto=thin", "-fuse-ld=lld", "peer.o", "-Xlinker", "producer.bc", "-o", "mixed")
        run("./mixed")
    # Check default float/integer promotions and both register-save banks,
    # including va_copy after the GP bank has started using overflow slots.
    (work / "fp-callee.c").write_text(r'''
#include <stdarg.h>
double mixed_sum(unsigned int n, ...) {
    va_list a, b;
    va_start(a, n);
    double sum = 0.0;
    for (unsigned int i = 0; i < n; ++i) {
        if (i == 6) {
            va_copy(b, a);
            double f = va_arg(b, double);
            int k = va_arg(b, int);
            va_end(b);
            sum += f + k;
        }
        double x = va_arg(a, double);
        int y = va_arg(a, int);
        sum += x * (double)y;
    }
    va_end(a);
    return sum;
}
''')
    (work / "fp-caller.c").write_text(r'''
extern double mixed_sum(unsigned int, ...);
int main(void) {
    volatile float x = 1.25f;
    volatile signed char y = 2;
    double z = mixed_sum(12, x,y, 2.25,3, 3.25,4, 4.25,5, 5.25,6, 6.25,7,
                         7.25,8, 8.25,9, 9.25,10, 10.25,11, 11.25,12, 12.25,13);
    return z != 765.75;
}
''')
    target = "--target=x86_64-unknown-linux-gnu"
    for opt in ("-O0", "-O2"):
        for air_side, clang_side in (("fp-caller.c", "fp-callee.c"), ("fp-callee.c", "fp-caller.c")):
            run(aircc,  opt, "-S", "-emit-llvm", air_side, "-o", "fp.ll")
            run(clang, target, opt, "fp.ll", clang_side, "-o", "fp-native")
            run("./fp-native")
            if shutil.which("ld.lld"):
                for mode in ("-flto=thin", "-flto=full"):
                    run(aircc,  opt, "-c", "-emit-llvm", mode, air_side, "-o", "fp.bc")
                    run(clang, target, opt, mode, "-fuse-ld=lld", "fp.bc", clang_side, "-o", "fp-mixed")
                    run("./fp-mixed")
    (work / "unsupported.c").write_text(
        "#include <stdarg.h>\nstruct Pair { _Alignas(32) int a,b; };\n"
        "int test(int x, ...) { va_list v; va_start(v,x); return va_arg(v,struct Pair).a; }\n")
    (work / "untouched.ll").write_bytes(b"untouched")
    run(aircc,  "-std=c23", "-O2", "-S", "-emit-llvm", "unsupported.c", "-o", "untouched.ll",
        error="unsupported")
    assert (work / "untouched.ll").read_bytes() == b"untouched"
    # The native preprocessor must emit the same typed operation that the
    # LLVM route consumes. No backend-only capability token or helper body.
    run(aircc, "-std=c23", "-E", "producer.c", "-o", "preexpanded.i")
    expanded=(work / "preexpanded.i").read_text()
    assert "__builtin_va_arg" in expanded and "__air_va_take" not in expanded
    assert "__builtin_air_llvm_va_arg" not in expanded
    run(aircc,  "-std=c23", "-O2", "-S", "-emit-llvm",
        "preexpanded.i", "-o", "preexpanded.ll")
    run(clang, "-O2", "-c", "preexpanded.ll", "-o", "preexpanded.o")
    run(clang, "-std=c23", "-O2", "preexpanded.o", "peer.c", "-o", "preexpanded-native")
    run("./preexpanded-native")
    # Old private builtin spelling remains a source-compatibility alias,
    # not a feature keyed from LLVM output mode or a user macro.
    (work / "compat.c").write_text(
        "#include <stdarg.h>\n"
        "#if !__has_builtin(__builtin_va_arg) || !__has_builtin(__builtin_air_llvm_va_arg)\n"
        "#error missing semantic x64 builtin capability\n#endif\n"
        "int f(int dummy, ...) { __builtin_va_list v; __builtin_va_start(v,dummy); "
        "int x=__builtin_air_llvm_va_arg(v,int); __builtin_va_end(v); return x; }\n")
    (work / "compat-peer.c").write_text("int f(int,...); int main(void){return f(0,77)!=77;}\n")
    run(aircc, "-O2", "-D__AIR_LLVM_CIR__=1", "-c", "compat.c", "-o", "compat.o")
    run(clang,"compat.o","compat-peer.c","-o","compat-native")
    run("./compat-native")
    run(aircc,"-O2","-S","-emit-llvm","compat.c","-o","compat.ll")
    run(clang,"compat.ll","compat-peer.c","-o","compat-llvm")
    run("./compat-llvm")
    run(aircc, "-std=c23", "-O2", "-S", "producer.c", "-o", "native-default.s")
    run(aircc, "-std=c23", "-O2", "-D__AIR_LLVM_CIR__=1", "-S", "producer.c", "-o", "native-forged.s")
    assert (work / "native-default.s").read_bytes() == (work / "native-forged.s").read_bytes()
