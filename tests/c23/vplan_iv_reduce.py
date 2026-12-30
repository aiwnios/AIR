#!/usr/bin/env python3
"""A counted induction vector, not a special case for one constant mask."""
import os
import pathlib
import platform
import re
import subprocess as sp
import sys
import tempfile

if platform.machine().lower() not in ("x86_64", "amd64"):
    sys.exit(77)
aircc, host = sys.argv[1:3]
aircc=os.path.abspath(aircc)
kernels = r"""
typedef unsigned long U;
#define F __attribute__((noinline))
F U tail(U n,U a){if(!n)return a;return tail(n-1,a+(n&7));}
F U simple(U n,U a){while(n){a+=n;--n;}return a;}
F U mask(U n,U a,U m){while(n){a+=n&m;--n;}return a;}
F U xorfold(U n,U a,U m){while(n){a^=n+m;--n;}return a;}
F U mixed(U n,U a,U m){while(n){a+=(n^m)&15;--n;}return a;}
F U composed(U n,U a,U m){while(n){a+=((n^m)-13)|(n&15);--n;}return a;}
F U feedback(U n,U a,U m){while(n){a+=(n&a)^m;--n;}return a;}
F U wrongstep(U n,U a,U m){while(n>1){a+=n&m;n-=2;}return a;}
F U pred(U n,U a,U m){while(n>3){a+=n&m;--n;}return a;}
F U volatilev(U n,U a,volatile U *m){while(n){a+=n&*m;--n;}return a;}
F U side(U n,U a,U *out){while(n){a+=n&7;*out=a;--n;}return a;}
F U changed(U n,U a,U m){while(n){--n;a+=n&m;}return a;}
F U signedloop(long n,U a){while(n>0){a+=((U)n)&7;--n;}return a;}
F U conditional(U n,U a,U m){while(n){if(n==m)break;a+=n&7;--n;}return a;}
"""
harness = r"""
#include <stdint.h>
#include <stdio.h>
typedef unsigned long U;
U tail(U,U), simple(U,U), mask(U,U,U), xorfold(U,U,U), mixed(U,U,U), composed(U,U,U);
U feedback(U,U,U), wrongstep(U,U,U), pred(U,U,U), volatilev(U,U,volatile U*);
U side(U,U,U*), changed(U,U,U), signedloop(long,U), conditional(U,U,U);
static U state=UINT64_C(0xbadc0ffee1f77641);
static U next(void){state^=state<<13;state^=state>>7;state^=state<<17;return state;}
int main(void){
  for(unsigned j=0;j<1800;j++){
    U n=j<513?j:next()%2049, a=next(), m=next();
    if(j%8==0)m=0;if(j%8==1)m=~0UL;if(j%8==2)m=1UL<<63;
    if(j%8==3)m=n/2;if(j%11==0)a=~1UL;
    U z=a, s=a, x=a, q=a, r=a, mix=a, f=a, w=a, p=a, c=a, early=a;
    for(U i=n;i;i--){
      z+=i&7;s+=i;x+=i&m;q^=i+m;r+=((i^m)-13)|(i&15);mix+=(i^m)&15;
      f+=(i&f)^m;if(i>3)p+=i&m;c+=(i-1)&m;
    }
    for(U i=n;i>1;i-=2)w+=i&m;
    for(U i=n;i&&i!=m;i--)early+=i&7;
    U dummy=37;volatile U vm=m;
    U residue=n&7, period=a+28*(n>>3)+residue*(residue+1)/2;
    if(z!=period||tail(n,a)!=period||simple(n,a)!=s||mask(n,a,m)!=x||xorfold(n,a,m)!=q||
       mixed(n,a,m)!=mix||composed(n,a,m)!=r||feedback(n,a,m)!=f||wrongstep(n,a,m)!=w||
       pred(n,a,m)!=p||changed(n,a,m)!=c||volatilev(n,a,&vm)!=x||
       side(n,a,&dummy)!=z||dummy!=(n?z:37)||signedloop((long)n,a)!=z||
       signedloop(-3,a)!=a||conditional(n,a,m)!=early){
      fprintf(stderr,"mismatch at %u: n=%lu seed=%lx mask=%lx\n",j,n,a,m);return 1;
    }
  }
  return 0;
}
"""

def run(*a, **kw):
    return sp.run(a, text=True, check=True, capture_output=True, **kw)

def disas(path, fn):
    return run("objdump", "-d", "--no-show-raw-insn", "--disassemble="+fn, path).stdout

def packed_loop(body, reg):
    # Inspect the actual taken backedge, not vector setup or horizontal fold.
    lines=[]
    for line in body.splitlines():
        m=re.match(r"\s*([0-9a-f]+):\s+(\S.*)",line)
        if m: lines.append((int(m[1],16),m[2]))
    for addr,op in lines:
        br=re.match(r"j(?:ae|nb|mp)\s+([0-9a-f]+)\s+<",op)
        if not br: continue
        target=int(br[1],16)
        if target>=addr: continue
        loop=[ins for a,ins in lines if target<=a<=addr]
        if any("psubq" in ins and reg in ins for ins in loop):
            assert all(("(" not in ins or ins.startswith("lea")) and not ins.startswith(("push","pop","call"))
                       for ins in loop),loop
            return "\n".join(loop)
    raise AssertionError(body)

with tempfile.TemporaryDirectory() as td:
    d=pathlib.Path(td)
    k=d/"kernels.c";h=d/"check.c";obj=d/"kernels.o";exe=d/"run"
    k.write_text(kernels);h.write_text(harness)
    env=dict(os.environ,AIR_CV_TRACE="1")
    common=("tail","simple","mask","xorfold","mixed")
    negative=("feedback","wrongstep","pred","volatilev","side","signedloop","conditional")
    hw=pathlib.Path("/proc/cpuinfo").read_text() if pathlib.Path("/proc/cpuinfo").exists() else ""
    for arch,reg in (("x86-64","%xmm"),("x86-64-v3","%ymm")):
        positive=(*common,"composed") if arch=="x86-64-v3" else common
        trace=run(aircc,"-O3-aggressive","-march="+arch,"-fPIE","-c",k,"-o",obj,env=env).stderr
        assert trace.count("shape=induction-reduce")>=len(positive),trace
        for fn in positive:
            loop=packed_loop(disas(obj,fn),reg)
            assert ("pxor" if fn=="xorfold" else "paddq") in loop,(fn,loop)
        assert "pand" in packed_loop(disas(obj,"tail"),reg)
        for fn in negative:
            assert "psubq" not in disas(obj,fn),(fn,disas(obj,fn))
        if arch=="x86-64" or " avx2 " in hw:
            run(host,"-O0",h,obj,"-o",exe)
            run(exe)
    for flags in (["-O2"],["-O3"],["-O3-aggressive","--no-air-loop-vectorize"],
                  ["-O3-aggressive","--no-air-cross-simd"],["-O3-aggressive","-mno-sse"]):
        trace=run(aircc,*flags,"-fPIE","-c",k,"-o",obj,env=env).stderr
        assert "shape=induction-reduce" not in trace,trace
        assert "psubq" not in disas(obj,"tail")
    run(aircc,"-O3-aggressive","-fno-optimize-sibling-calls","-fPIE","-c",k,"-o",obj)
    assert "psubq" not in disas(obj,"tail")
    packed_loop(disas(obj,"mask"),"%xmm")  # explicit loops need no TCO
    trace=run(aircc,"-O3-aggressive","-fPIC","-c",k,"-o",obj,env=env).stderr
    assert "psubq" not in disas(obj,"tail")  # public PIC self-edge stays preemptible
    print("Induction reductions: SSE2/AVX2 packed loops, boundary/runtime and veto checks passed.")
