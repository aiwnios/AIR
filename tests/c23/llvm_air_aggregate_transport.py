#!/usr/bin/env python3
"""Actual typed AIR LLVM reciprocal SysV two-INTEGER record transport."""
from pathlib import Path
import argparse, shutil, subprocess as sp, tempfile

p=argparse.ArgumentParser()
p.add_argument("aircc")
p.add_argument("--baseline")
a=p.parse_args()
cc=str(Path(a.aircc).resolve())
clang=shutil.which("clang");gcc=shutil.which("gcc");opt=shutil.which("opt")
if not all((clang,gcc,opt)):
    print("SKIP: GCC and LLVM19 tools required");raise SystemExit(77)
def run(*cmd):
    proc=sp.run(cmd,capture_output=True,timeout=120)
    assert proc.returncode==0,(cmd,proc.stderr.decode(errors="replace"))
    return proc.stdout
types=r'''
typedef struct { unsigned long lo,hi; } Pair;
typedef struct { const char *z; int n; } Token;
typedef struct { long w; unsigned n; } Tail;
typedef struct __attribute__((packed)) { char prefix; Pair p; } Packed;
typedef struct { unsigned char data[304]; } Big;
'''
producer=types+r'''
extern Pair host_pair(Pair);
extern int host_token(Token);
extern Token host_token_ret(Token);
extern unsigned long host_exhaust(long,long,long,long,long,Pair,unsigned long);
Pair air_pair(Pair p){return (Pair){p.lo+1,p.hi+2};}
int air_token(Token t){return (unsigned char)*t.z+t.n;}
Token air_token_ret(Token t){t.n+=2;return t;}
Tail air_tail(Tail t){t.w++;t.n+=2;return t;}
Pair air_zero(void){return (Pair){17,19};}
Pair air_copy_pair(Big *dst,const Big *src,Pair p){*dst=*src;return host_pair(p);}
Pair air_ext_guard(Pair p){
 long double r=(long double)p.lo+1.L;
 unsigned long x=(unsigned long)r;
 __asm__("" : "+r"(x));
 return (Pair){x,p.hi};
}
Pair air_label_pair(unsigned n,Pair p){
 static void *const targets[]={&&a,&&b};
 goto *targets[n&1u];
a: return (Pair){p.lo+3,p.hi+7};
b: return (Pair){p.lo+13,p.hi+17};
}
unsigned long air_exhaust(long a,long b,long c,long d,long e,Pair p,unsigned long after){return p.lo+p.hi+after;}
unsigned long air_mixed(double a,double b,double c,double d,double e,double f,double g,double h,
                         long x,long y,long z,long w,long v,Pair p,unsigned long after){
 return (unsigned long)(a+b+c+d+e+f+g+h)+x+y+z+w+v+p.lo+p.hi+after;
}
unsigned long air_packed(const Packed *p){return host_exhaust(1,2,3,4,5,p->p,700);}
unsigned long air_calls(const char *text,int n){
 Pair p=host_pair((Pair){100,200});
 int t=host_token((Token){text,n});
 Token z=host_token_ret((Token){text,5});
 return host_exhaust(1,2,3,4,5,p,700)+t+(unsigned)z.n+air_zero().hi;
}
'''
driver='#include <stdio.h>\n#include <assert.h>\n'+types+r'''
extern Pair air_pair(Pair);
extern int air_token(Token);
extern Token air_token_ret(Token);
extern Tail air_tail(Tail);
extern Pair air_zero(void);
extern Pair air_copy_pair(Big*,const Big*,Pair);
extern Pair air_ext_guard(Pair);
extern Pair air_label_pair(unsigned,Pair);
extern unsigned long air_exhaust(long,long,long,long,long,Pair,unsigned long);
extern unsigned long air_mixed(double,double,double,double,double,double,double,double,long,long,long,long,long,Pair,unsigned long);
extern unsigned long air_packed(const Packed *);
extern unsigned long air_calls(const char*,int);
Pair host_pair(Pair p){return (Pair){p.lo+1,p.hi+2};}
int host_token(Token t){return (unsigned char)*t.z+t.n;}
Token host_token_ret(Token t){t.n+=3;return t;}
unsigned long host_exhaust(long a,long b,long c,long d,long e,Pair p,unsigned long after){return p.lo+p.hi+after;}
int main(void){
 Pair p=air_pair((Pair){100,200}),z=air_zero();
 assert(p.lo==101&&p.hi==202 && z.lo==17&&z.hi==19);
 int t=air_token((Token){"A",3}); assert(t==68);
 Token r=air_token_ret((Token){"B",5});assert(*r.z=='B'&&r.n==7);
 Tail q=air_tail((Tail){100,23});assert(q.w==101&&q.n==25);
 unsigned long a=air_exhaust(1,2,3,4,5,p,700); assert(a==1003);
 unsigned long m=air_mixed(1,2,3,4,5,6,7,8,1,2,3,4,5,p,700);assert(m==1054);
 Big src={{0}},dst={{0}};
 for(unsigned i=0;i<304;i++)src.data[i]=(unsigned char)(i*11u+3);
 Pair cp=air_copy_pair(&dst,&src,p);
 assert(cp.lo==102&&cp.hi==204);
 for(unsigned i=0;i<304;i++)assert(dst.data[i]==src.data[i]);
 Pair ex=air_ext_guard((Pair){9007199254740993UL,7});
 assert(ex.lo==9007199254740994UL&&ex.hi==7);
 Pair la=air_label_pair(0,p),lb=air_label_pair(3,p);
 assert(la.lo==104&&la.hi==209&&lb.lo==114&&lb.hi==219);
 Packed pk={7,p}; assert(air_packed(&pk)==1003);
 unsigned long c=air_calls("A",3); assert(c==1098);
 printf("%lu %lu %d %lu %lu %lu\n",p.lo,p.hi,t,a,c,m);
}
'''
negatives={
 "sse":"union S{struct{float x;double y;} a;struct{double x;float y;} b;};union S f(union S x){return x;}",
 "sret":"struct S{long x[17];};struct S f(struct S x){return x;}",
 "bitfield":"struct S{long x;unsigned y:31;};struct S f(struct S x){return x;}",
 "packed":"struct __attribute__((packed)) S{long x;int y;};struct S f(struct S x){return x;}",
 "union":"union S{void*p;long i;};union S f(union S x){return x;}",
 "variadic":"struct S{long x,y;}; long f(int n,struct S x,...){return x.x;}",
 "volatile_source":"struct S{long x;volatile long y;};struct S f(struct S x){return x;}",
}
with tempfile.TemporaryDirectory() as td:
    d=Path(td);src=d/"a.c";host=d/"host.c";src.write_text(producer);host.write_text(driver)
    for tier in ("-O0","-O2","-O3"):
        ll=d/"a.ll";obj=d/"a.o";exe=d/"a.out"
        run(cc,"-std=gnu11",tier,"-S","-emit-llvm",str(src),"-o",str(ll))
        ir=ll.read_text()
        assert "define { i64, i64 } @air_pair(i64 %p0, i64 %p1)" in ir
        assert "define i32 @air_token(ptr %p0, i32 %p1)" in ir
        assert "define { ptr, i32 } @air_token_ret(ptr %p0, i32 %p1)" in ir
        assert "ptr byval([16 x i8]) align 8" in ir
        assert "extractvalue { i64, i64 }" in ir and "insertvalue { i64, i64 }" in ir
        assert "call void @llvm.memmove" in ir and "indirectbr" in ir and "blockaddress" in ir
        assert "x86_fp80" in ir and 'asm "", "=r,0' in ir
        run(opt,"-passes=verify","-disable-output",str(ll))
        run(clang,tier,"-c",str(ll),"-o",str(obj))
        for compiler in (gcc,clang):
            run(compiler,tier,str(host),str(obj),"-o",str(exe))
            got=run(str(exe))
            run(compiler,tier,str(host),str(src),"-o",str(exe))
            assert run(str(exe))==got
        if a.baseline:
            old=d/"old.o";new=d/"new.o"
            run(a.baseline,tier,"-std=gnu11","-c",str(src),"-o",str(old))
            run(cc,tier,"-std=gnu11","-c",str(src),"-o",str(new))
            assert old.read_bytes()==new.read_bytes()
        print(tier,"reciprocal C/LLVM ABI match",got.decode().strip())
    for name,text in negatives.items():
        bad=d/(name+".c");bad.write_text(text);out=d/(name+".ll")
        result=sp.run([cc,"-std=gnu11","-S","-emit-llvm",str(bad),"-o",str(out)],capture_output=True)
        assert result.returncode and (not out.exists() or not out.stat().st_size),(name,result.stderr)
        print(name,"rejected")
