#!/usr/bin/env python3
"""Bounded aggregate memory copies through CIR -> AIR -> LLVM."""
import argparse
import pathlib
import shutil
import subprocess as sp
import tempfile

p=argparse.ArgumentParser()
p.add_argument("aircc")
p.add_argument("--clang",default="clang")
p.add_argument("--opt",default="opt")
p.add_argument("--gcc",default="gcc")
a=p.parse_args()
if not all(shutil.which(x) for x in (a.clang,a.opt,a.gcc)):
    raise SystemExit(77)
cc=str(pathlib.Path(a.aircc).resolve())
def run(*cmd):
    return sp.run(cmd,check=True,capture_output=True).stdout

# Each source-level copy is a byte-object assignment, no parameter/return
# aggregate crosses the ABI. Actual typed source and destination objects
# avoid introducing a strict-aliasing assumption into the oracle.
sizes=(1,3,7,16,24,128,129,304)
defs="\n".join(f"struct B{n} {{ unsigned char b[{n}]; }};" for n in sizes)
defs+="""
struct Mixed { double d; int x; unsigned short y; };
struct __attribute__((packed)) Packed { unsigned char tag; unsigned long word; };
union Choice { double d; unsigned char bytes[8]; };
"""
source=defs+"\n"
driver="#include <assert.h>\n#include <stdio.h>\n"+defs+"\n"
body=""
for n in sizes:
    source+=f"""
void copy{n}(void *d,const void *s) {{
    *(struct B{n} *)d=*(const struct B{n} *)s;
}}
unsigned local{n}(unsigned k) {{
    struct B{n} a,b;
    for(unsigned i=0;i<{n};i++) a.b[i]=(unsigned char)(i+k);
    b=a;
    return b.b[{n-1}];
}}
"""
    driver+=f"extern void copy{n}(void *,const void *); extern unsigned local{n}(unsigned);\n"
    body+=f"""
    struct B{n} a{n},b{n};
    for(unsigned j=0;j<{n};j++) a{n}.b[j]=(unsigned char)(j+i);
    copy{n}(&b{n},&a{n});
    copy{n}(&b{n},&b{n}); /* complete overlap is defined by C */
    for(unsigned j=0;j<{n};j++) assert(a{n}.b[j]==b{n}.b[j]);
    assert(local{n}(i)==(unsigned char)(i+{n-1}));
"""
source+="""
void copy_mixed(struct Mixed *d,const struct Mixed *s) {*d=*s;}
void copy_packed(struct Packed *d,const struct Packed *s) {*d=*s;}
void copy_union(union Choice *d,const union Choice *s) {*d=*s;}
unsigned move_overlap(unsigned char *p) {
    __builtin_memmove(p+1,p,31);
    __builtin_memmove(p,p+1,31);
    return p[30];
}
int volatile_member(volatile struct Mixed *p) {
    int x=p->x; p->x=x+1; return x;
}
"""
driver+="""
extern void copy_mixed(struct Mixed *,const struct Mixed *);
extern void copy_packed(struct Packed *,const struct Packed *);
extern void copy_union(union Choice *,const union Choice *);
extern unsigned move_overlap(unsigned char *);
extern int volatile_member(volatile struct Mixed *);
int main(void) {
 for(unsigned i=0;i<257;i++) {
"""+body+"""
    struct Mixed x={1.25,17,99},y;
    copy_mixed(&y,&x); assert(y.d==x.d&&y.x==x.x&&y.y==x.y);
    assert(volatile_member(&y)==17&&y.x==18);
    struct Packed pa={31,0xdeadbeefUL},pb;
    copy_packed(&pb,&pa); assert(pb.tag==pa.tag&&pb.word==pa.word);
    union Choice u,v; u.d=3.25; copy_union(&v,&u); assert(v.d==u.d);
    unsigned char b[32];for(unsigned j=0;j<32;j++)b[j]=(unsigned char)(j+i);
    assert(move_overlap(b)==(unsigned char)(30+i));
    for(unsigned j=0;j<31;j++) assert(b[j]==(unsigned char)(j+i));
 }
 puts("copy oracle matched");
}
"""
negatives={
 "oversize":"struct S{char x[1048577];}; void f(struct S*d,struct S*s){*d=*s;}",
 "volatile_dest":"struct S{int x;}; void f(volatile struct S*d,struct S*s){*d=*s;}",
 "volatile_src":"struct S{int x;}; void f(struct S*d,volatile struct S*s){*d=*s;}",
 "volatile_big":"struct S{char x[304];}; void f(volatile struct S*d,struct S*s){*d=*s;}",
 "atomic":"struct S{int x;}; void f(_Atomic(struct S)*d,struct S*s){*d=*s;}",
 "by_value":"union S{void*p;long i;}; long f(union S s){return s.i;}",
 "sret":"struct S{char x[129];}; struct S f(struct S*p){return *p;}",
 "extended":"long double f(long double x){return x+1;}",
}
with tempfile.TemporaryDirectory() as td:
    d=pathlib.Path(td)
    s=d/"copy.c";h=d/"driver.c";s.write_text(source);h.write_text(driver)
    for tier in ("-O0","-O2","-O3"):
        ll=d/"copy.ll";o=d/"copy.o";app=d/"app"
        run(cc,tier,"-std=gnu11","-S","-emit-llvm",str(s),"-o",str(ll))
        ir=ll.read_text()
        assert "call void @llvm.memmove.p0.p0.i64" in ir
        assert "i64 129, i1 false)" in ir and "i64 304, i1 false)" in ir
        assert "load volatile" in ir and "store volatile" in ir
        run(a.opt,"-passes=verify","-disable-output",str(ll))
        run(a.clang,tier,"-c",str(ll),"-o",str(o))
        run(a.gcc,tier,str(h),str(o),"-o",str(app)); result=run(str(app))
        for oracle in (a.gcc,a.clang):
            run(oracle,tier,str(h),str(s),"-o",str(app))
            assert run(str(app))==result
        print(tier,"copy oracle matched")
    for name,s in negatives.items():
        bad=d/(name+".c");bad.write_text(s);out=d/(name+".ll")
        r=sp.run([cc,"-std=gnu11","-S","-emit-llvm",str(bad),"-o",str(out)],capture_output=True)
        assert r.returncode and (not out.exists() or not out.stat().st_size),(name,r.stderr)
        print(name,"rejected",r.stderr.decode(errors="replace").strip().splitlines()[-1])
