"""Conservative source-only scalar TBAA: correctness and proof of actual use."""
import os
import re
import subprocess as sp
import sys
import tempfile
from pathlib import Path
import shutil

cc=Path(sys.argv[1]).resolve()
gcc=sys.argv[2] if len(sys.argv)>2 else "gcc"
stock=Path(sys.argv[3]).resolve() if len(sys.argv)>3 else None
enable="--air-tbaa"
disable="--no-air-tbaa"
basic=r"""
static int g;
struct S { int count; double sum; float *ptr; };
__attribute__((noinline)) double f(const double *p) {
    double before=*p;
    g=4;
    return before+*p+g;
}
__attribute__((noinline)) int reverse(float *p) {
    int before=g;
    *p=2.f;
    return before+g;
}
static unsigned short h;
__attribute__((noinline)) unsigned long width(const unsigned long *p) {
    unsigned long before=*p;
    h=4;
    return before+*p+h;
}
__attribute__((noinline)) double struct_tbaa(struct S *s, int *out) {
    double before=s->sum;
    *out=s->count+1;
    return before+s->sum+(double)*out;
}
int main(void){
    double x=1.5; float y=0.f; unsigned long z=3;
    struct S s={5, 2.5, &y}; int out=0;
    return f(&x)!=7. || reverse(&y)!=8 || y!=2.f || width(&z)!=10 ||
           struct_tbaa(&s,&out)!=11. || out!=6;
}
"""
# No undefined incompatible pointer access in this test. Signed/unsigned
# counterparts, qualifiers, char bytes, union paths, common initial seq,
# allocated storage's changing effective type, and memcpy representations.
adversarial=r"""
#include <stdlib.h>
#include <string.h>
struct A { int x; };
struct B { int x; float y; };
union U { struct A a; struct B b; int i; float f; };
static int g;
static float gf;
static volatile float vf;
static _Atomic unsigned aw;
static unsigned q;
static union U u;
static enum E { E0, E1 } e;
static unsigned a[8];
__attribute__((noinline)) int check(const unsigned *p, const unsigned char *ch) {
    unsigned before=*p;
    g=12;
    unsigned after=*p;
    unsigned char tmp=99;
    memcpy((unsigned char*)&g,&tmp,1);
    return before==7 && after==12 && *ch==99;
}
__attribute__((noinline)) int update(volatile float *p) {
    float x=*p;
    gf=2;
    vf=5;
    return x==1 && *p==5 && gf==2;
}
__attribute__((noinline)) int change(void *p) {
    *(int*)p=17;
    *(float*)p=3.0f;
    float x=*(float*)p;
    *(int*)p=41;
    return x==3 && *(int*)p==41;
}
int main(void) {
    g=7;
    vf=1;
    q=10;
    aw=5;
    u.a.x=8;
    e=E1;
    int x=u.b.x;
    u.i=0;
    u.f=2;
    unsigned bits=0; memcpy(&bits,&u.f,4);
    void *p=malloc(16); if(!p)return 1;
    int changed=change(p); free(p);
    for(int i=0;i<8;i++)a[i]=i;
    return !(check((const unsigned*)&g,(const unsigned char*)&g) &&
        update(&vf)&&changed&&x==8&&bits==0x40000000u&&e==E1&&a[7]==7&&aw==5);
}
"""
may_alias=r"""
typedef unsigned int alias_word __attribute__((__may_alias__));
static float g;
__attribute__((noinline)) int f(alias_word *p) {
    g=2.0f; unsigned x=*p;
    g=3.0f; return x==0x40000000u&&*p==0x40400000u;
}
int main(void){return !f((alias_word*)&g);}
"""
# This test deliberately uses incompatible-pointer access. Only the
# -fno-strict-aliasing builds are compared; don't use it as an ISO C oracle.
nonstrict=r"""
static int g;
__attribute__((noinline)) int f(float *p) {
    g=0; *p=2.; return (unsigned)g==0x40000000u;
}
int main(void){return !f((float*)&g);}
"""
def run(args,**kw):
    return sp.run([str(x) for x in args],check=True,capture_output=True,**kw)

with tempfile.TemporaryDirectory() as tmp:
    d=Path(tmp);src=d/"case.c";obj=d/"case.o";exe=d/"case"
    trace={**os.environ,"AIR_TBAA_TRACE":"1"}
    def build(compiler,tier,flags=(),link=False,env=None):
        target=exe if link else obj
        result=run([compiler,tier,*flags,src,*([] if link else ["-c"]),"-o",target],env=env)
        return target.read_bytes(),result.stderr.decode()
    def execute(compiler,tier,flags=()):
        build(compiler,tier,flags,link=True);run([exe])
    for name,source in (("positive",basic),("safe",adversarial),("may-alias",may_alias),("nonstrict",nonstrict)):
        src.write_text(source)
        for tier in ("-O0","-O1","-O2","-O3","-Os","-Oz"):
            lang=["-fno-strict-aliasing"] if name=="nonstrict" else []
            execute(gcc,tier,lang)
            if shutil.which("clang"):execute("clang",tier,lang)
            default,_=build(cc,tier,lang)
            off,_=build(cc,tier,[enable,disable,*lang])
            active=[enable,*lang]
            on,log=build(cc,tier,active,env=trace)
            # At -O2/-O3, TBAA defaults ON unless -fno-strict-aliasing is passed.
            if tier in ("-O2","-O3") and not lang:
                assert default==on,(name,tier,"default and on differ at -O2/-O3")
            else:
                assert default==off,(name,tier,"default and off differ")
            if stock:
                old,_=build(stock,tier,[disable,*lang])
                assert off==old,(name,tier,"stock and off differ")
            # Last option must disable type tags without disabling restrict AA.
            no_proof,proof_log=build(cc,tier,[enable,"-fno-strict-aliasing"],env=trace)
            assert no_proof==off,(name,tier,"-fno-strict-aliasing differs from off")
            assert not re.search(r"TBAA .*?(?:loads|stores)=[1-9]",proof_log)
            if name in ("may-alias","nonstrict"):
                assert on==off,(name,tier,"unknown alias class changed code")
                assert not re.search(r"TBAA .*?(?:loads|stores)=[1-9]",log)
            if name=="positive" and tier in ("-O2","-O3"):
                assert re.search(r"TBAA f loads=[1-9]\d* stores=[1-9]",log),log
                assert re.search(r"TBAA struct_tbaa loads=[1-9]\d* stores=[1-9]",log),log
                assert on!=off,(tier,"no actual codegen impact")
                assert on==build(cc,tier,["-fstrict-aliasing"])[0]
            execute(cc,tier,active)
            execute(cc,tier,[disable,*lang])
            print(name,tier,"PASS",flush=True)
