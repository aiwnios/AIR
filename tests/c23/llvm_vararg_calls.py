#!/usr/bin/env python3
"""Native and typed AIR LLVM direct/indirect promoted scalar varargs."""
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

caller = r'''
typedef unsigned long Word;
typedef Word (*Peer)(signed char, unsigned, ...);
typedef Word (*Zero)(...);
extern Word peer_scan(signed char, unsigned, ...);
extern Word peer_zero(...);
Word air_send(Peer fn, Zero zfn, unsigned *tag, unsigned x) {
  Word a = peer_scan(-97, 1, (signed char)-42, (unsigned char)251,
                    (short)-19000, (_Bool)(x != 0), tag,
                    (long)-140737488355317L, (unsigned long)0xF123456789ABCD12UL,
                    x + 17u, (unsigned short)65000, (int)-978);
  Word b = fn(21, 2, tag, (unsigned long)0x9123456789ABCDEFUL,
              (unsigned)x, 54L, (int)-77, (_Bool)1);
  Word c = peer_scan(107, 3);
  Word d = peer_zero((short)-12345, (unsigned char)251, tag);
  Word e = zfn((short)-12345, (unsigned char)251, tag);
  return a + 3*b + 7*c + 11*d + 13*e;
}
'''
provider = r'''
#include <stdarg.h>
typedef unsigned long Word;
typedef Word (*Peer)(signed char, unsigned, ...);
typedef Word (*Zero)(...);
Word air_send(Peer, Zero, unsigned *, unsigned);
static unsigned anchor;
static unsigned seed;
Word peer_scan(signed char tag, unsigned kind, ...) {
  va_list ap; va_start(ap);
  Word result = 0;
  if (kind == 1) {
    int a = va_arg(ap,int), b = va_arg(ap,int), c = va_arg(ap,int), d = va_arg(ap,int);
    unsigned *p = va_arg(ap,unsigned *);
    long f = va_arg(ap,long);
    Word g = va_arg(ap,Word);
    unsigned h = va_arg(ap,unsigned);
    int i = va_arg(ap,int), j = va_arg(ap,int);
    if (tag == -97 && a == -42 && b == 251 && c == -19000 && d == (seed != 0) &&
        p == &anchor && f == -140737488355317L && g == 0xF123456789ABCD12UL &&
        h == seed + 17u && i == 65000 && j == -978) result = 19;
  } else if (kind == 2) {
    unsigned *p = va_arg(ap,unsigned *);
    Word q = va_arg(ap,Word);
    unsigned r = va_arg(ap,unsigned);
    long s = va_arg(ap,long);
    int t = va_arg(ap,int), u = va_arg(ap,int);
    if (tag == 21 && p == &anchor && q == 0x9123456789ABCDEFUL && r == seed &&
        s == 54L && t == -77 && u == 1) result = 23;
  } else if (kind == 3 && tag == 107) result = 31;
  va_end(ap);
  return result;
}
Word peer_zero(...) {
  va_list ap; va_start(ap);
  int a = va_arg(ap,int), b = va_arg(ap,int);
  unsigned *p = va_arg(ap,unsigned *);
  va_end(ap);
  return (a == -12345 && b == 251 && p == &anchor) ? 37 : 0;
}
int main(void) {
  for (unsigned j = 0; j < 257; ++j) {
    seed = j*1181783497u;
    if (air_send(peer_scan, peer_zero, &anchor, seed) != 19u+3u*23u+7u*31u+11u*37u+13u*37u) return 1;
  }
  return 0;
}
'''
with tempfile.TemporaryDirectory(prefix="air-llvm-va-call-") as directory:
    work = Path(directory)
    # Run the identical source through both native and typed LLVM paths.
    (work / "caller-native.c").write_text(caller)
    (work / "caller.c").write_text(caller)
    (work / "peer.c").write_text(provider)
    def run(*args, error=None):
        p = sp.run(args, cwd=work, text=True, capture_output=True, timeout=70)
        if error is not None:
            assert p.returncode and error in p.stderr, (args,p.returncode,p.stderr)
        else:
            assert not p.returncode, (args,p.returncode,p.stdout,p.stderr)
        return p.stdout

    for opt in ("-O0","-O2","-O3"):
        run(aircc,"-std=c23",opt,"-c","caller-native.c","-o","caller-native.o")
        for peer_cc in [p for p in (clang,gcc) if p]:
            run(peer_cc,"-std=c23","-O2","caller-native.o","peer.c","-o","native-full")
            run("./native-full")
    run(aircc,  "-std=c23", "-O2", "-S", "-emit-llvm", "caller.c", "-o", "caller.ll")
    ir = (work / "caller.ll").read_text()
    assert re.search(r'declare i64 @"?peer_scan"?\(i8 signext, i32, \.\.\.\)', ir), ir
    assert re.search(r'call i64 \(i8, i32, \.\.\.\) @"?peer_scan"?\(', ir), ir
    assert re.search(r'call i64 \(i8, i32, \.\.\.\) %cfn\d+\(', ir), ir
    assert re.search(r'call i64 \(\.\.\.\) @"?peer_zero"?\(', ir), ir
    assert re.search(r'call i64 \(\.\.\.\) %cfn\d+\(', ir), ir
    run(aircc,  "-std=c23", "-O2", "-c", "-emit-llvm", "-flto=thin", "caller.c", "-o", "caller.bc")
    run(clang, "-O2", "-fno-lto", "-c", "caller.bc", "-o", "caller.o")
    for cc in [p for p in (clang,gcc) if p]:
        run(cc, "-std=c23", "-O2", "-fno-lto", "caller.o", "peer.c", "-o", "native")
        run("./native")
    if shutil.which("ld.lld"):
        run(clang, "-std=c23", "-O2", "-flto=thin", "-c", "peer.c", "-o", "peer.o")
        run(clang, "-flto=thin", "-fuse-ld=lld", "peer.o", "-Xlinker", "caller.bc", "-o", "mixed")
        run("./mixed")
    (work / "unsupported.c").write_text(
        "unsigned long peer_unprototyped(); unsigned long f(void){return peer_unprototyped(17);}")
    (work / "untouched.ll").write_bytes(b"untouched")
    run(aircc,  "-std=c17", "-O2", "-S", "-emit-llvm", "unsupported.c", "-o", "untouched.ll",
        error="prototype")
    assert (work / "untouched.ll").read_bytes() == b"untouched"
    (work / "unsupported.c").write_text(
        "extern void f(int,...); void wrap(void){struct X{_Alignas(32) int a,b;}x={1,2}; f(0,x);}")
    run(aircc,  "-std=c23", "-O2", "-S", "-emit-llvm", "unsupported.c", "-o", "untouched.ll",
        error="unsupported")
    assert (work / "untouched.ll").read_bytes() == b"untouched"
    # Old-style expressions do not provide a fixed prototype.
    (work / "unsupported.c").write_text("unsigned long f(unsigned long (*p)()){return p(17);}")
    run(aircc,"-std=c17","-O2","-S","-emit-llvm",
        "unsupported.c","-o","untouched.ll",error="prototype")
    assert (work / "untouched.ll").read_bytes() == b"untouched"
