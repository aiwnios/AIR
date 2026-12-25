"""Finite computed-goto optimization controls: GCC differential checks."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile

cc = Path(sys.argv[1]).resolve()
source = r"""
unsigned walk(unsigned n, unsigned seed, void ***table) {
    static void *tab[] = {&&a, &&b, &&c, &&d};
    if (table) { *table=tab; return 0; }
    unsigned x=seed, state=0, step=0;
    unsigned dead=seed ^ 0x1234u;
    if (!n) return x;
#ifdef OPAQUE
    __asm__ volatile("" ::: "memory", "cc");
#endif
dispatch:
    dead=step;
    if (step & 1u) state=x+9u; else state=x^37u;
    goto *tab[(x^step)&3u];
a: x = (state+7u)*3u; goto join;
b: x = (state^13u)+step; goto join;
c: x = (state*17u)^seed; goto join;
d: x = (state+seed)^0x12345678u;
join:
    if (++step<n) goto dispatch;
    return x^step;
}
unsigned long reuse(unsigned long x, unsigned long y, unsigned i) {
    static void *t[]={&&a,&&b};
    unsigned long z=x*y;
    goto *t[i&1];
a: return z+x*y;
b: return z+1;
}
unsigned long mask(unsigned long x, unsigned i) {
    static void *t[]={&&a,&&b};
    goto *t[i&1];
a: return (x&32)==32;
b: return (x&128)==128;
}
unsigned relative(unsigned x) {
    static const long offsets[]={&&a-&&base,&&b-&&base,&&c-&&base};
    unsigned k=x%3u, y=x+1u;
    goto *(&&base+offsets[k]);
base: return 0;
a: return y*9u;
b: return (y^12u)+x;
c: return y*7u+x;
}
"""
driver = r"""
#include <stdio.h>
extern unsigned walk(unsigned,unsigned,void***);
extern unsigned relative(unsigned);
extern unsigned long reuse(unsigned long,unsigned long,unsigned),mask(unsigned long,unsigned);
int main(void) {
    void **tab;
    if(walk(0,0,&tab)) return 1;
    void *saved[4]={tab[0],tab[1],tab[2],tab[3]};
    unsigned h=0;
    for(unsigned a=0;a<4;a++)for(unsigned b=0;b<4;b++)if(a!=b)
    for(unsigned c=0;c<4;c++)if(c!=a&&c!=b){
      unsigned d=6-a-b-c;
      tab[0]=saved[a];tab[1]=saved[b];tab[2]=saved[c];tab[3]=saved[d];
      for(unsigned i=0;i<1024;i++){
        h=h*33u+walk(i%37u,i*1664525u+1013904223u,0);
        h=h*33u+relative(i);
        h=h*33u+(unsigned)reuse(i*1664525ul+1, 0x1234567887654321ul+i,i);
        h=h*33u+(unsigned)mask(i,i>>3);
      }
    }
    printf("%u\n",h);
}
"""
ssa = "--air-indirect-ssa"
sched = "--air-label-sched"
combine = "--air-label-combine"
sccp = "--air-indirect-sccp"
gvn = "--air-indirect-gvn"
all_flags=(ssa,sched,combine,sccp,gvn)
off=tuple("--no-"+x[2:] for x in all_flags)
with tempfile.TemporaryDirectory() as td:
    p=Path(td)
    (p/"unit.c").write_text(source)
    (p/"driver.c").write_text(driver)
    def run(*cmd): return sp.check_output(cmd,cwd=p,text=True)
    run("gcc","-O2","driver.c","unit.c","-o","oracle")
    expected=run("./oracle")
    def obj(*flags):
        run(cc,"-std=gnu11",*flags,"-c","unit.c","-o","unit.o")
        return (p/"unit.o").read_bytes()
    for tier in ("-O2","-O3"):
        default=obj(tier)
        assert default==obj(tier,*all_flags,*off)
        for flags in ((ssa,), (sched,), (combine,), (sccp,), (gvn,), (ssa,sched), all_flags):
            obj(tier,*flags)
            run("gcc","-O2","driver.c","unit.o","-o","app")
            assert run("./app")==expected,(tier,flags)
        run(cc,"-std=gnu11",tier,gvn,"-fverbose-asm","-S","unit.c","-o","unit.s")
        assert "AIR indirect GVN reuse: reused=1" in (p/"unit.s").read_text()
        for veto in ("-g","-fasynchronous-unwind-tables"):
            assert obj(tier,veto)==obj(tier,veto,*all_flags),(tier,veto)
        # A genuine raw-asm op vetoes these passes for the dispatch function.
        # The independent relative-label function may still be optimized.
        obj(tier,"-DOPAQUE")
        base=run("objdump","-dr","--disassemble=walk","unit.o")
        obj(tier,"-DOPAQUE",*all_flags)
        assert base==run("objdump","-dr","--disassemble=walk","unit.o"),tier
        run("gcc","-O2","driver.c","unit.o","-o","app")
        assert run("./app")==expected
    for tier in ("-O0","-O1"):
        assert obj(tier)==obj(tier,*all_flags)
    print("24 permutations × 1,024 mutable dispatches and relative labels:",expected.strip())
