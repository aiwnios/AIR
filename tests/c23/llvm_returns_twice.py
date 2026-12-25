#!/usr/bin/env python3
"""Actual libc nonlocal returns through source-proven scalar AIR->LLVM calls."""
import argparse,pathlib,re,shutil,subprocess as sp,tempfile
p=argparse.ArgumentParser()
p.add_argument("aircc")
p.add_argument("--clang",default="clang")
p.add_argument("--opt",default="opt")
p.add_argument("--gcc",default="gcc")
a=p.parse_args()
if not all(shutil.which(x) for x in (a.clang,a.opt,a.gcc)):raise SystemExit(77)
cc=str(pathlib.Path(a.aircc).resolve())
callee=r'''
#define _GNU_SOURCE 1
#include <setjmp.h>
extern void peer_throw(jmp_buf, volatile int*, int);
extern int attributed(int) __attribute__((returns_twice));
int protected_probe(int x,int mode) {
    jmp_buf env;
    volatile int seen=x;
    const int stable=x*3+17;
    int tag;
    switch(setjmp(env)) {
      case 0:
        seen+=3;
        peer_throw(env,&seen,mode);
        tag=11;break;
      case 1: tag=101;break;
      case 7: tag=107;break;
      default: tag=-10000;break;
    }
    return stable+seen*5+tag;
}
int signal_probe(int x) {
    sigjmp_buf env; volatile int changed=x; int tag;
    switch(sigsetjmp(env,1)) {
      case 0: changed+=17; siglongjmp(env,5);
      case 5: tag=13; break;
      default: tag=-10000;break;
    }
    return changed+tag+x;
}
int direct_probe(int x) {
    jmp_buf env; volatile int v=x; int tag;
    switch(_setjmp(env)){
      case 0: v+=23; _longjmp(env,0);
      case 1: tag=31;break;
      default:tag=-10000;break;
    }
    return v+tag+x;
}
int explicit_probe(int x){return attributed(x+13)+x;}
'''
peer=r'''
#define _GNU_SOURCE 1
#include <setjmp.h>
#include <stdio.h>
extern int protected_probe(int,int);
extern int signal_probe(int);
extern int direct_probe(int);
extern int explicit_probe(int);
int attributed(int) __attribute__((returns_twice));
int attributed(int x){return x*2-3;}
void peer_throw(jmp_buf outer,volatile int *seen,int mode) {
    if(mode==0){*seen+=2;return;}
    jmp_buf inner;volatile int v=9;
    switch(setjmp(inner)){
      case 0:v+=2;longjmp(inner,0);
      case 1:*seen+=v;longjmp(outer,mode==1?0:7);
      default:*seen=-10000;return;
    }
}
int main(void){
    for(int i=-128;i<=128;++i)
      printf("%d:%d:%d:%d:%d:%d\n",protected_probe(i,0),
          protected_probe(i,1),protected_probe(i,2),signal_probe(i),
          direct_probe(i),explicit_probe(i));
    return 0;
}
'''
negatives={
 "wrong-known":"extern long _setjmp(void *); long f(void *p){return _setjmp(p);}",
 "wrong-known-prefix":"extern int __sigsetjmp(void *); int f(void *p){return __sigsetjmp(p);}",
 "aggregate-return":"struct S{long x,y;};extern struct S g(void) __attribute__((returns_twice));struct S f(void){return g();}",
 "aggregate-argument":"struct S{long x,y;};extern int g(struct S) __attribute__((returns_twice));int f(struct S s){return g(s);}",
 "variadic-attr":"extern int g(int,...) __attribute__((returns_twice)); int f(void){return g(2,3);}",
 "definition-attr":"__attribute__((returns_twice)) int g(void){return 1;}",
 "address":"extern int g(int) __attribute__((returns_twice)); int (*ptr)(int)=g;",
 "builtin":"int f(int *p){return __builtin_setjmp(p);}",
 "freestanding":"extern int _setjmp(void*); int f(void*p){return _setjmp(p);}",
}
with tempfile.TemporaryDirectory(prefix="air-llvm-rt-") as tmp:
    d=pathlib.Path(tmp)
    (d/"callee.c").write_text(callee)
    (d/"peer.c").write_text(peer)
    def run(*argv,ok=True):
        proc=sp.run(argv,cwd=d,capture_output=True,timeout=90)
        if ok:assert not proc.returncode,(argv,proc.returncode,proc.stdout,proc.stderr)
        else:assert proc.returncode,(argv,proc.stdout)
        return proc.stdout
    oracle={}
    for compiler in (a.gcc,a.clang):
        run(compiler,"-O2","callee.c","peer.c","-o","reference")
        oracle[compiler]=run("./reference")
    assert oracle[a.gcc]==oracle[a.clang]
    for tier in ("-O0","-O2","-O3"):
        run(cc,tier,"-S","-emit-llvm","callee.c","-o","typed.ll")
        ir=(d/"typed.ll").read_text()
        assert "CIR -> AIR -> typed AIR LLVM" in ir
        for sym in ("_setjmp","__sigsetjmp","attributed"):
            assert re.search(r'declare i32 @"?'+sym+r'"?\([^\n]*\) returns_twice',ir),(sym,ir)
            assert re.search(r'call i32 @"?'+sym+r'"?\([^\n]*\) returns_twice',ir),(sym,ir)
        assert "load volatile i32" in ir and "store volatile i32" in ir
        assert not re.search(r'declare void @"?(?:_longjmp|longjmp|siglongjmp)"?[^\n]*returns_twice',ir)
        run(a.opt,"-passes=verify","-disable-output","typed.ll")
        run(a.clang,tier,"-c","typed.ll","-o","typed.o")
        run(cc,tier,"-c","callee.c","-o","native.o")
        for compiler,expected in oracle.items():
            for kind in ("typed","native"):
                run(compiler,"-O2",kind+".o","peer.c","-o","program")
                assert run("./program")==expected,(tier,kind,compiler)
        for lto in ("-flto=thin","-flto=full"):
            run(cc,tier,lto,"-c","-emit-llvm","callee.c","-o","typed.bc")
            run(a.opt,"-passes=verify","-disable-output","typed.bc")
            run(a.clang,tier,"-c","typed.bc","-o","typed.o")
            run(a.gcc,"-O2","typed.o","peer.c","-o","program")
            assert run("./program")==oracle[a.gcc],(tier,lto)
            if shutil.which("ld.lld"):
                run(a.clang,tier,lto,"-fuse-ld=lld","typed.bc","peer.c","-o","mixed")
                assert run("./mixed")==oracle[a.clang],(tier,lto)
    for name,src in negatives.items():
        (d/"negative.c").write_text(src)
        (d/"untouched.ll").write_bytes(b"untouched")
        flags=["-ffreestanding"] if name=="freestanding" else []
        run(cc,*flags,"-S","-emit-llvm","negative.c","-o","untouched.ll",ok=False)
        assert (d/"untouched.ll").read_bytes()==b"untouched",name
print("Hosted direct returns-twice: nested cross-TU setjmp/longjmp, sigsetjmp, _setjmp, volatile and immutable locals, explicit attribute; 1542 observations per arm; nine unsupported cases atomic")
