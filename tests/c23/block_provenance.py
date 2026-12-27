"""Private typed scalar definitions stay in a block; escaped storage stays real."""
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

CC = Path(sys.argv[1]).resolve()
HOST = os.environ.get("AIR_REFERENCE_CC", "cc")
ON = "--air-c-block-provenance"
OFF = "--no-air-c-block-provenance"
src = r"""
extern unsigned ping(unsigned), opaque(unsigned *);
unsigned g;
volatile unsigned ext;
__attribute__((noinline)) unsigned confined(unsigned a) {
    if (a & 1u) {
        unsigned x = a + 1u;
        g = x;
        x = (x ^ ping(a)) + ext;
        return x + x / 7u;
    }
    return a;
}
__attribute__((noinline)) unsigned widths(unsigned a) {
    if (a) {
        signed char x = (signed char)(a ^ 95u);
        int p = x;
        x = (signed char)((unsigned char)x + 117u);
        return (unsigned)(x + p);
    }
    return 17u;
}
unsigned final_pointer(unsigned a) {
    volatile unsigned *p = a & 1u ? &ext : &g;
    unsigned before = *p;
    g = a + 1u;
    return before ^ *p;
}
unsigned escaped(void) {
    unsigned x = 1u;
    opaque(&x);
    return x;
}
unsigned partial(void) {
    unsigned x = 0x13572468u;
    ((unsigned char *)&x)[1] = (unsigned char)ext;
    return x;
}
unsigned qualified(void) {
    volatile unsigned x = ext;
    x += 2u;
    return x;
}
unsigned crossblock(void) {
    unsigned x = ext;
    if (ext & 1u) x += g;
    return x;
}
unsigned table(unsigned a) {
    static const void *const targets[] = {&&even, &&odd};
    goto *targets[a & 1u];
even: { unsigned x = a + ext; g = x; return x + ping(x); }
odd: { unsigned x = a ^ 43u; g = x; return x + ping(x); }
}
"""
# Repeated distinct arms force a large dense switch or an address-taken label
# table. The first store in each destination dominates that arm's private reads.
def dispatch(name, computed, n):
    if computed:
        entry="static void *const t[]={"+",".join("&&L%d"%j for j in range(n))+"}; goto *t[a%"+str(n)+"u];"
    else:
        entry="switch(a%"+str(n)+"u){"
    arms=["%s { unsigned x = a + %du + ext; g=x; x += ping(a ^ %du); return x ^ g; }" %
          (("L%d:" if computed else "case %d:")%j,j,j) for j in range(n)]
    return "unsigned "+name+"(unsigned a){"+entry+" ".join(arms)+("}" if not computed else "")+"return a;}"
src += dispatch("wide",False,21)+dispatch("labels",True,21)+dispatch("narrow",False,9)
host = r"""
#include <stdio.h>
extern unsigned final_pointer(unsigned),confined(unsigned),widths(unsigned),escaped(void),partial(void),
                qualified(void),crossblock(void),table(unsigned),wide(unsigned),labels(unsigned),narrow(unsigned);
extern unsigned g;extern volatile unsigned ext;
unsigned ping(unsigned x) { return x * 799u + 17u; }
unsigned opaque(unsigned *p) { return *p = *p + ext; }
int main(void) {
 unsigned x=42u,c=0u;
 for(unsigned i=0;i<8192;i++) {
   x=x*1664525u+1013904223u;ext=x;g=x>>2;
   unsigned v=confined(x);v+=widths(x);v+=escaped();v+=partial();
   v+=final_pointer(x);v+=qualified();v+=crossblock();v+=table(x);v+=wide(x);v+=labels(x);v+=narrow(x);c=c*7u+v;
 }
 printf("%u\n",c);
}
"""
def run(*a):
    return sp.check_output(a, text=True)
with tempfile.TemporaryDirectory() as t:
    os.chdir(t)
    Path("unit.c").write_text(src)
    Path("oracle.c").write_text(host)
    run(HOST,"-O2","-std=gnu11","unit.c","oracle.c","-o","oracle")
    expected=run("./oracle")
    os.environ["AIR_SHARED_CIR_VERIFY"]="1"
    for opt in ("-O2","-O3"):
        for flags in ((), (OFF,), (ON,), (ON,OFF), (OFF,ON), (ON,"-g")):
            run(CC,opt,*flags,"-std=gnu11","-c","unit.c","-o","unit.o")
            run(HOST,"-O2","oracle.c","unit.o","-o","candidate")
            assert run("./candidate")==expected,(opt,flags)
        asm="out.s"
        run(CC,opt,ON,"-std=gnu11","-fverbose-asm","-S","unit.c","-o",asm)
        report={name:tuple(map(int,nums)) for name,*nums in re.findall(
            r"AIR C block provenance (\w+): homes=(\d+) reads=(\d+) writes=(\d+)",Path(asm).read_text())}
        assert report["confined"][0]>0 and report["widths"][0]>0,(opt,report)
        for name in ("escaped","partial","qualified","crossblock"):
            assert report[name]==(0,0,0),(opt,name,report)
        print(opt,report,expected.strip())

        def counts(*flags):
            run(CC,opt,*flags,"-std=gnu11","-fverbose-asm","-S","unit.c","-o",asm)
            return {k:int(h) for k,h in re.findall(r"AIR C block provenance (\w+): homes=(\d+)",Path(asm).read_text())}
        defaults=counts();full=counts(ON);off=counts(ON,OFF)
        assert not off and counts(OFF,ON)==full
        for key in ("wide","labels","narrow","confined","final_pointer"):
            assert full[key]>0,(key,full)
            if opt=="-O3" and key=="final_pointer":
                # Only p qualifies by default. Explicit enable also takes before.
                assert defaults[key]==1 and full[key]==2,(defaults,full)
            elif opt=="-O3" and key in ("wide","labels"):
                assert defaults[key]==full[key],(key,defaults,full)
            else:
                assert defaults.get(key,0)==0,(key,defaults)
