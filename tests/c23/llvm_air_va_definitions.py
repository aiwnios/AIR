#!/usr/bin/env python3
"""Typed AIR variadic definitions: real SysV cross-TU differential; no fallback."""
import argparse
import pathlib
import re
import shutil
import subprocess as sp
import tempfile

p=argparse.ArgumentParser()
p.add_argument("aircc")
p.add_argument("--clang", default="clang")
p.add_argument("--opt", default="opt")
p.add_argument("--gcc", default="gcc")
a=p.parse_args()
if not all(shutil.which(x) for x in (a.clang,a.opt,a.gcc)):
    raise SystemExit(77)
cc=str(pathlib.Path(a.aircc).resolve())
callee=r'''
#include <stdarg.h>
typedef unsigned long W;
extern W peer_take(va_list);
W scan(signed char mark, unsigned count, ...) {
    va_list ap, cp; va_start(ap, count);
    int first=va_arg(ap,int);
    W peer=peer_take(ap);
    va_copy(cp,ap);
    W l=19,r=19;
    for(unsigned i=0;i<count;++i){
        l=l*31+va_arg(ap,W); r=r*31+__builtin_va_arg(cp,W);
    }
    va_end(cp); va_end(ap);
    return mark==-77&&first==-297&&peer==47&&l==r?l:0;
}
W stack(int a,int b,int c,int d,int e,int f,int g,int h,...) {
    va_list v;va_start(v,h);
    W x=va_arg(v,W);
    int y=va_arg(v,int);
    unsigned *z=va_arg(v,unsigned *);
    unsigned u=va_arg(v,unsigned);
    long s=va_arg(v,long);
    va_end(v);
    return x+(W)(a+b+c+d+e+f+g+h+y)+*z+u+(W)s;
}
double mixed(int n,double named,...) {
    va_list v,w;va_start(v,named);
    double sum=named;
    for(int i=0;i<n;++i){
        if(i==6){
            va_copy(w,v);
            double f=va_arg(w,double);
            int k=va_arg(w,int);
            sum+=f+k;
            va_end(w);
        }
        double x=va_arg(v,double);int y=va_arg(v,int);
        sum+=x*y;
    }
    va_end(v);return sum;
}
double sseoverflow(double a,double b,double c,double d,double e,double f,
                   double g,double h,double i,int n,...) {
    va_list v; va_start(v,n);
    double x=va_arg(v,double); int y=va_arg(v,int); double z=va_arg(v,double);
    va_end(v);
    return a+b+c+d+e+f+g+h+i+n+x*y+z;
}
W nofixed(...) {
    va_list v;va_start(v);
    W x=va_arg(v,W); W y=(W)va_arg(v,int); unsigned *z=va_arg(v,unsigned*);
    va_end(v); return x+y+*z;
}
W take_from_peer(va_list ap){
    va_list cp;va_copy(cp,ap);
    W x=va_arg(ap,W);W y=va_arg(cp,W);va_end(cp);return x+y;
}
/* Combined-lane witness: retain a noinline variadic definition; invoke it
 * directly with promoted arguments, use semantic va_arg, a bounded object
 * copy and a fixed indirect callback. No by-value aggregate ABI. */
struct Combo { W a,b; };
__attribute__((noinline)) W combo_body(int marker,...) {
    va_list v;va_start(v,marker);
    W (*callback)(W)=va_arg(v,W (*)(W));
    struct Combo *src=va_arg(v,struct Combo *);
    int promoted=va_arg(v,int);
    double fp=va_arg(v,double);
    va_end(v);
    struct Combo dst; dst=*src;
    return callback(dst.a)+dst.b+(W)(marker+promoted+(int)fp);
}
W combo_driver(W (*callback)(W),W a,W b) {
    struct Combo src={a,b};
    return combo_body(3,callback,&src,(short)-2,(float)7.0);
}
'''
provider=r'''
#include <stdarg.h>
#include <stdio.h>
typedef unsigned long W;
W scan(signed char,unsigned,...);
W stack(int,int,int,int,int,int,int,int,...);
double mixed(int,double,...);
double sseoverflow(double,double,double,double,double,double,double,double,double,int,...);
W nofixed(...);
W take_from_peer(va_list);
W combo_driver(W (*)(W),W,W);
static W combo_callback(W x){return x*17UL+5UL;}
static unsigned anchor=107;
W peer_take(va_list ap){unsigned *p=va_arg(ap,unsigned *);return p==&anchor?47:0;}
static W pass(int n,...){
    va_list v;va_start(v,n);W a=take_from_peer(v);W b=va_arg(v,W);va_end(v);return a+b;
}
int main(void){
    W v[12];
    for(unsigned i=0;i<257;++i){
        for(unsigned j=0;j<12;++j)v[j]=0xfedcba9876543210UL+13313UL*i+17UL*j;
        W a=scan(-77,12,(short)-297,&anchor,v[0],v[1],v[2],v[3],v[4],v[5],v[6],v[7],v[8],v[9],v[10],v[11]);
        W b=scan(-77,0,(short)-297,&anchor);
        W c=stack(1,2,3,4,5,6,7,8,v[1],-19,&anchor,0xfedcba98U,-123456789L);
        printf("%lx:%lx:%lx:%lx:%lx\\n",a,b,c,nofixed(v[0],-7,&anchor),pass(1,v[3],v[4]));
    }
    printf("combo:%lx\\n",combo_driver(combo_callback,111UL,222UL));
    volatile float x=1.25f;volatile signed char y=2;
    double m=mixed(12,2.0,x,y,2.25,3,3.25,4,4.25,5,5.25,6,6.25,7,
                         7.25,8,8.25,9,9.25,10,10.25,11,11.25,12,12.25,13);
    printf("%a:%a:%a\\n",m,sseoverflow(1.,2.,3.,4.,5.,6.,7.,8.,9.,10,11.5,12,13.25),
           mixed(0,-0.0));
    return 0;
}
'''
negatives={
 "aggregate": "struct P{int x,y;}; int f(int n,...){va_list v;va_start(v,n);return va_arg(v,struct P).x;}",
 "wide": "long double f(int n,...){va_list v;va_start(v,n);return va_arg(v,long double);}",
 "promoted": "int f(int n,...){va_list v;va_start(v,n);return va_arg(v,short);}",
 "nonvar": "int f(int n){va_list v;va_start(v,n);va_end(v);return n;}",
}
with tempfile.TemporaryDirectory(prefix="air-typed-va-") as tmp:
    d=pathlib.Path(tmp)
    (d/"callee.c").write_text(callee)
    (d/"peer.c").write_text(provider)
    def run(*argv,ok=True):
        proc=sp.run(argv,cwd=d,capture_output=True,timeout=90)
        if ok: assert not proc.returncode,(argv,proc.returncode,proc.stdout,proc.stderr)
        else: assert proc.returncode,(argv,proc.stdout)
        return proc.stdout
    # GCC 14 and Clang 19 provide independent callers and reference implementations.
    oracle={}
    for peer in (a.gcc,a.clang):
        run(peer,"-std=c23","-O2","callee.c","peer.c","-o","reference")
        oracle[peer]=run("./reference")
    assert oracle[a.gcc]==oracle[a.clang]
    for tier in ("-O0","-O2","-O3"):
        run(cc,"-std=c23",tier,"-S","-emit-llvm","callee.c","-o","candidate.ll")
        ir=(d/"candidate.ll").read_text()
        assert "; CIR -> AIR -> typed AIR LLVM scalar module" in ir
        assert re.search(r'define i64 @nofixed\(\.\.\.\)',ir)
        assert re.search(r'define i64 @scan\(i8 signext %p0, i32 %p1, \.\.\.\)',ir)
        assert re.search(r"define i64 @combo_body\(i32 %p0, \.\.\.\).*noinline",ir)
        for intrinsic in ("start","copy","end"):assert "@llvm.va_"+intrinsic+".p0(" in ir
        for ty in ("i32","i64","double","ptr"):assert re.search(r"= va_arg ptr [^,]+, "+ty+r"\n",ir)
        run(a.opt,"-passes=verify","-disable-output","candidate.ll")
        run(a.clang,tier,"-c","candidate.ll","-o","candidate.o")
        for peer,expected in oracle.items():
            run(peer,"-std=c23","-O2","candidate.o","peer.c","-o","candidate")
            assert run("./candidate")==expected,(tier,peer)
        for mode in ((),("-flto=thin",),("-flto=full",)):
            run(cc,"-std=c23",tier,"-c","-emit-llvm",*mode,"callee.c","-o","candidate.bc")
            run(a.opt,"-passes=verify","-disable-output","candidate.bc")
            run(a.clang,tier,"-c","candidate.bc","-o","candidate.o")
            run(a.gcc,"-std=c23","-O2","candidate.o","peer.c","-o","candidate")
            assert run("./candidate")==oracle[a.gcc],(tier,mode)
            if mode and shutil.which("ld.lld"):
                run(a.clang,"-std=c23",tier,*mode,"-fuse-ld=lld","candidate.bc","peer.c","-o","mixed")
                assert run("./mixed")==oracle[a.clang],(tier,mode)
    for name,src in negatives.items():
        (d/"negative.c").write_text("#include <stdarg.h>\n"+src+"\n")
        (d/"untouched.ll").write_bytes(b"untouched")
        run(cc,"-std=c23","-S","-emit-llvm","negative.c","-o","untouched.ll",ok=False)
        assert (d/"untouched.ll").read_bytes()==b"untouched",name
print("Typed AIR va definitions: 3 tiers × 2 C compilers; 9 bitcode modes; mixed LTO when available; 1288 observations each; four negatives preserve output")
