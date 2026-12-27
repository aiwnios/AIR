"""Mandatory scalar SysV transfers: real object code, mixed-object ABI, negatives."""
import os
import pathlib
import re
import resource
import subprocess as sp
import sys
import tempfile

CC=os.path.abspath(sys.argv[1])
GCC=os.environ.get("CC_FOR_BUILD","gcc")

def run(*a, reject=False, limit=False):
    def stack():
        resource.setrlimit(resource.RLIMIT_STACK, (256*1024, 256*1024))
    p=sp.run(a, stdout=sp.PIPE, stderr=sp.PIPE, text=True, timeout=30,
             preexec_fn=stack if limit else None)
    if reject:
        assert p.returncode and "musttail" in p.stderr.lower(), (a,p.stderr)
    elif p.returncode:
        raise AssertionError((a,p.returncode,p.stdout,p.stderr))
    return p.stdout

src=r"""
#if !__has_attribute(musttail) || !__has_c_attribute(gnu::musttail) || !__has_c_attribute(clang::musttail) || !__has_c_attribute(__gnu__::__musttail__)
#error musttail missing
#endif
typedef unsigned long U;
typedef struct Row Row;
typedef U (*Step)(Row *,U,U,U,U,U);
struct Row { Step fn; U tag; };
extern U other(Row *,U,U,U,U,U);
U dispatch(Row *table,U n,U a,U b,U c,U d){
 if(!n)return a+b+c+d;
 Row *row=&table[n&1];
 __attribute__((musttail)) return row->fn(table,n-1,b,c,d,a^row->tag);
}
U direct(Row *table,U n,U a,U b,U c,U d){
 [[gnu::musttail]] return other(table,n,b,b,d,a);
}
extern int consume_int(int);
int small(int n){ [[clang::musttail]] return consume_int(n); }
extern void consume_void(int);
void discard(int n){ __attribute__((musttail)) return consume_void(n); }
extern void set_int(int *);
int from_out(int n){set_int(&n);__attribute__((musttail)) return consume_int(n);}
typedef struct {int n;} Local;
int from_private_choice(int n){Local a={3},b={5};Local *p=n?&a:&b;Local copy=*p; __attribute__((musttail)) return consume_int(copy.n);}
extern long zero(void);
long none(void){ [[__gnu__::__musttail__]] return zero(); }
"""
host=r"""
typedef unsigned long U;
typedef struct Row Row;
typedef U (*Step)(Row *,U,U,U,U,U);
struct Row { Step fn; U tag; };
extern U dispatch(Row *,U,U,U,U,U),direct(Row *,U,U,U,U,U);
static int observed;
void consume_void(int x){observed=x;}
extern void discard(int);
void set_int(int *p){*p=17;}
extern int from_out(int),from_private_choice(int);
extern int small(int);
extern long none(void);
int consume_int(int x){return x ^ (int)0xfedcba98u;}
long zero(void){return -765432101L;}
U other(Row *t,U n,U a,U b,U c,U d){return !t+3*n+5*a+7*b+11*c+13*d;}
int main(void){
 Row r[2]={{dispatch,0x423473UL},{dispatch,0xabcdefUL}};
 U n=2000003,a=123,b=456,c=789,d=13;
 for(U i=n;i;--i){U v=a^r[i&1].tag;a=b;b=c;c=d;d=v;}
 if(dispatch(r,n,123,456,789,13)!=a+b+c+d)return 2;
 if(direct(r,15,21,3,44,55)!=other(r,15,3,3,55,21))return 3;
 discard(123);
 return from_private_choice(1)!=consume_int(3)||from_private_choice(0)!=consume_int(5)||from_out(0)!=consume_int(17)||observed!=123||small(-1234567)!=consume_int(-1234567)||none()!=zero();
}
"""
negatives=[
 "extern int point(int) __attribute__((returns_twice));int f(int x){[[gnu::musttail]] return point(x);}",
 "typedef int (*F)(int);extern int point(int) __attribute__((returns_twice));int f(int x){[[gnu::musttail]] return ((F)point)(x);}",
 "typedef int (*F)(int);extern long point(long);int f(int x){[[gnu::musttail]] return ((F)point)(x);}",
 "int f(int x){__attribute__((musttail)) return x+1;}",
 "int g(int);long f(int x){__attribute__((musttail)) return g(x);}",
 "long g(long,long);long f(long x){__attribute__((musttail)) return g(x,x);}",
 "long g(long,...);long f(long x){__attribute__((musttail)) return g(x);}",
 "float g(float);float f(float x){__attribute__((musttail)) return g(x);}",
 "extern long g(long*);long f(long *p){long t=*p;__attribute__((musttail)) return g(&t);}",
 "extern long g(long*);long f(long *p){long t=*p;long *alias=&t;__attribute__((musttail)) return g(alias);}",
 "long *escaped;long g(long);long f(long v){escaped=&v;__attribute__((musttail)) return g(v);}",
 "long g(long,long,long,long,long,long,long);long f(long a,long b,long c,long d,long e,long f,long h){__attribute__((musttail)) return g(a,b,c,d,e,f,h);}",
 "long __attribute__((musttail)) f(long a){return a;}",
 "long f(long a){__attribute__((musttail)) if(a)return a;return 0;}",
 "long g(long);long f(long a){__attribute__((musttail(1))) return g(a);}",
 "long g(long);long f(long a){extern void fin(long*);long t __attribute__((cleanup(fin)))=a;__attribute__((musttail)) return g(t);}",
]
with tempfile.TemporaryDirectory() as td:
    os.chdir(td)
    pathlib.Path("test.c").write_text(src)
    pathlib.Path("host.c").write_text(host)
    run(GCC,"-O2","-c","host.c","-o","host.o")
    for args in (["-O0"],["-O2"],["-O3"],["-O3-aggressive"],["-O3","-fno-optimize-sibling-calls"]):
        run(CC,*args,"-c","test.c","-o","test.o")
        for name in ("dispatch","direct","small","none","discard"):
            dis=run("objdump","-dr","--disassemble="+name,"test.o")
            assert re.search(r"\bjmpq?\s",dis) and not re.search(r"\bcallq?\s",dis),(args,name,dis)
        run(GCC,"host.o","test.o","-o","oracle")
        run("./oracle",limit=True)
    for n,s in enumerate(negatives):
        pathlib.Path("no.c").write_text(s)
        run(CC,"-O3","-c","no.c","-o","no.o",reject=True)
    pathlib.Path("no.c").write_text("long g(long);long f(long a){__attribute__((musttail)) return g(a);}")
    run(CC,"-fasynchronous-unwind-tables","-c","no.c","-o","no.o",reject=True)
    pathlib.Path("advisory.c").write_text(src[src.index("typedef unsigned long U;"):src.index("U direct(")].replace("__attribute__((musttail)) ",""))
    for args,op in ((["-O2","-fno-optimize-sibling-calls"],"call"),(["-O3-aggressive","-fno-optimize-sibling-calls"],"call")):
        run(CC,*args,"-c","advisory.c","-o","advisory.o")
        dis=run("objdump","-dr","--disassemble=dispatch","advisory.o")
        assert re.search(r"\b"+op+r"q?\s+\*",dis),(args,dis)
    pathlib.Path("simple.c").write_text("extern long next(long);long step(long n){return next(n);}")
    for arg,op in (("-foptimize-sibling-calls","jmp"),("-fno-optimize-sibling-calls","call")):
        run(CC,"-O0",arg,"-c","simple.c","-o","simple.o")
        dis=run("objdump","-dr","--disassemble=step","simple.o")
        assert re.search(r"\b"+op+r"q?\s",dis),(arg,dis)
    # Inferred direct tails keep their legacy argument staging; saturated
    # integer indirect transfers and explicit mandatory edges still use
    # the parallel mover. Prologue/epilogue callee saves are unrelated.
    pathlib.Path("policy.c").write_text("""
typedef unsigned long W;
extern W sink(W,W);
W direct_pair(W x,W y){return sink(y,x);}
W required_pair(W x,W y){[[gnu::musttail]] return sink(y,x);}
""" + src[src.index("typedef unsigned long U;"):src.index("U direct(")].replace("__attribute__((musttail)) ",""))
    run(CC,"-O3","-c","policy.c","-o","policy.o")
    for sym,staged in (("direct_pair",True),("required_pair",False),("dispatch",False)):
        dis=run("objdump","-d","--no-show-raw-insn","--disassemble="+sym,"policy.o")
        ops=re.findall(r"^\s*[0-9a-f]+:\s+(\w+)",dis,re.M)
        assert any(op.startswith("jmp") for op in ops) and not any(op.startswith("call") for op in ops),(sym,dis)
        pair=any(ops[i:i+4]==["push","push","pop","pop"] for i in range(len(ops)-3))
        assert pair==staged,(sym,dis)
print("mandatory scalar SysV transfers, ABI oracles, and diagnostics passed")
