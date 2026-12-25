#!/usr/bin/env python3
"""Differential checks for optional AIRcc C-local promotion."""
import os
import re
from pathlib import Path
import subprocess as sp
import sys
import tempfile

POSITIVE = r"""
unsigned long changed_join(unsigned long a, unsigned long b) {
    unsigned long x;
    if (a&1) x=3+a; else x=7-b;
    return x^b;
}
unsigned int small_loop(unsigned int n, int b) {
    unsigned char x=255;
    signed short y=-199;
    unsigned sum=n;
    for (unsigned i=0;i<n;++i) {
        x=(unsigned char)(x+i);
        y=(signed short)(y+(b&63));
        sum += x + (int)y;
    }
    return sum;
}
unsigned long pointer_join(unsigned long a,const unsigned long *p) {
    const unsigned long *v;
    if(a&1) v=p; else v=p+1;
    return *v;
}
unsigned long nested(unsigned long n, unsigned long a) {
    unsigned long x=35, i=0;
    while (i<n) {
        if((i+a)&2) { x+=i; if(x&1) { ++i; continue; } }
        else { x^=a+i; if(x>500) break; }
        ++i;
    }
    return x;
}
"""
PRIVATE = r"""
static unsigned seen;
static unsigned coeff[20*113+8]={2,17,5,7,9,23,11,19};
/* Access through a reachable pointer must not disappear. Calls without this
   pointer can still operate on an unrelated global as usual. */
/* This fixture exercises call-live private scale LICM, not auto-inlining. */
static __attribute__((noinline)) unsigned mutate(unsigned *p, unsigned a) {
    *p += a; seen ^= *p; return (seen << 1) + a;
}
/* A first inner-loop stride hoist moves the outer r definition. Stale
   liveness would then freeze r*11 at its initial zero for the store. */
static unsigned pair_cell[32];
static __attribute__((noinline)) unsigned tick(unsigned *p, unsigned r) {
    return *p += r;
}
unsigned repeat_scale(unsigned n, unsigned s) {
    unsigned v=s,t=0;
    for(unsigned r=0;r<n;r++){
        pair_cell[r*11]=s+r;
        for(unsigned j=0;j<(n&7);j++)
            t+=pair_cell[s*7+j]+pair_cell[r*11+j]+s;
        t^=tick(&v,r);
    }
    return t;
}
unsigned private_loops(unsigned n, unsigned seed) {
    unsigned local=seed, escaped=seed+3, total=0;
    for (unsigned r=0;r<n;r++) {
        unsigned stripe = (r+seed)%20;
        coeff[r*113] = r+seed;
        for(unsigned j=0;j<(n&7);j++)
            total += coeff[stripe*79u+j] + coeff[r*113u+j] + local;
        local+=mutate(&escaped,r);
        total ^= escaped + local;
    }
    return total + seen;
}
/* Non-speculatable pointee loads must remain inside their conditional,
   including a null pointer on every zero-trip case. */
unsigned guarded_loop(unsigned n,const unsigned *p) {
    unsigned x=0, t=7;
    for(unsigned i=0;i<n;i++) {
        for(unsigned j=0;j<(i&7);j++)x+=(p[j]*i)*71u;
        t ^= mutate(&x,i);
    }
    return x^t;
}
"""
DRIVER = r"""
#include <stdio.h>
extern unsigned long changed_join(unsigned long,unsigned long);
extern unsigned int small_loop(unsigned int,int);
extern unsigned long pointer_join(unsigned long,const unsigned long*);
extern unsigned long nested(unsigned long,unsigned long);
extern unsigned private_loops(unsigned,unsigned);
extern unsigned repeat_scale(unsigned,unsigned);
extern unsigned guarded_loop(unsigned,const unsigned*);
int main(void) {
    /* r=1 must write cell 11, not 0. t becomes 1 before the final XOR. */
    if(repeat_scale(2,0)!=0) return 2;
    for(unsigned long i=0;i<128;++i)
      for(unsigned long j=0;j<20;++j) {
        const unsigned long data[]={i+j, 3*i+j};
        const unsigned udata[8]={4,7,9,13,35,420,1,77};
        unsigned a=private_loops(i%19,(unsigned)j*0xfffffff1u);
        unsigned g=guarded_loop(i%17,(i%17)<=1 ? 0 : udata);
        printf("%u:%u:%lu:%u:%lu:%lu\n",a,g, changed_join(i,j),
          small_loop((unsigned)i,(int)j-31), pointer_join(i,data),nested(i,j));
      }
}
"""
CONTROLS = [
    "int x; int *saved; int f(int n) { int y=n; saved=&y; y++; return *saved; }",
    "int f(int n) { volatile int y; if(n)y=1;else y=2;return y; }",
    "int f(int n) { _Atomic int y; if(n)y=1;else y=2;return y; }",
    "int f(int n) { int y; if(n)y=1;return y; }",  # assembly-only: uninitialized path
    "int f(int n) { int y; if(n)goto skip; y=3; skip: return y; }",
    'int f(int n) { int y=3; asm volatile ("# test" : "+m"(y)); return n+y; }',
    "extern int g(void); int f(int n) { int y=n; if(n) y+=g(); return y; }",
    "static int g(int n) { return n+1; } int f(int n, int (*p)(int)) { int y=n; if(n)y+=p(n);return y+g(n); }",
    "extern int g(void) __attribute__((returns_twice)); int f(int n) { int y=n; if(n)y+=g(); return y; }",
    "extern void *sink; int f(int n) { int y=n; sink=__builtin_frame_address(0); return ++y; }",
    "int f(int n) { int y; if(n)y=11;else y=22;return y+3; }",  # compile with -g
]

def main():
    cc = Path(sys.argv[1]).resolve()
    gcc = os.environ.get("AIR_C23_GCC_REFERENCE", "gcc")
    with tempfile.TemporaryDirectory() as tmp:
        d=Path(tmp)
        case=d/"kernels.c"; case.write_text(POSITIVE+PRIVATE)
        driver=d/"driver.c"; driver.write_text(DRIVER)
        outs=[]
        # Isolate the legacy opt-in pass from the newer scoped default.
        scoped_off="--no-air-c-scoped-mem2reg"
        modes=[("off",cc,[scoped_off,"--no-air-c-mem2reg"]),
               ("on",cc,[scoped_off,"--air-c-mem2reg"]),("gcc",gcc,[])]
        for name,compiler,flag in modes:
            obj=d/(name+".o"); exe=d/(name+".bin")
            sp.run([compiler,"-std=gnu23","-O2",*flag,"-c",case,"-o",obj],check=True)
            sp.run([gcc,"-O2",driver,obj,"-o",exe],check=True)
            outs.append(sp.check_output([exe],text=True))
        assert outs[0]==outs[1]==outs[2] and len(outs[0].splitlines())==2560
        assert (d/"on.o").read_bytes()!=(d/"off.o").read_bytes()
        # Check that the ordinary private-call case does not merely fall
        # through and accidentally pass the semantic oracle unchanged.
        asm=d/"private.s"
        sp.run([cc,"-std=gnu23","-O2","--air-c-mem2reg","-fverbose-asm",
                "-S",case,"-o",asm],check=True)
        assert re.search(r"AIR LICM private_loops: hoists=[1-9]",asm.read_text())
        for name, flag in [("o0-default",[]),("o0-experimental",["--air-c-mem2reg"])]:
            sp.run([cc,"-std=gnu23","-O0",*flag,"-c",case,"-o",d/(name+".o")],check=True)
        assert (d/"o0-default.o").read_bytes()==(d/"o0-experimental.o").read_bytes()
        for source in CONTROLS+["int f(int n) {int y; if(n)y=1;else y=2;return y;}"]:
            case.write_text(source)
            flags=["-g"] if source==CONTROLS[-1] else []
            results=[]
            for opt in ("--no-air-c-mem2reg","--air-c-mem2reg"):
                asm=d/"kernel.s"
                sp.run([cc,"-std=gnu23","-O2",scoped_off,*flags,opt,"-S",case,"-o",asm],check=True)
                results.append(asm.read_text())
            if source in CONTROLS:
                assert results[0]==results[1],source
            else:
                assert results[0]!=results[1],source
        print("C mem2reg: 2,560 GCC differential rows (private calls, escaping addresses, guarded loads) and 11 unchanged controls")

if __name__=="__main__":
    main()
