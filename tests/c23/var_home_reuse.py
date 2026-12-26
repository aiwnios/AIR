#!/usr/bin/env python3
"""Benign execution and nonvacuity oracle for persistent integer AirVar homes."""
import pathlib
import platform
import re
import subprocess as sp
import sys
import tempfile

CODE = r"""
#include <stdint.h>
#include <stdio.h>
extern uint32_t step(uint32_t, uint32_t);
unsigned phases(unsigned,unsigned);
uint32_t branch(unsigned x, unsigned seed){
  unsigned a=seed+1,b=seed+2,c=seed+3,d=seed+4,e=seed+5,f=seed+6;
  for(unsigned i=0;i<31;i++){
    unsigned pre=a^(c+d),j=i;
    switch((x>>2)&7){
    case 0: a=step(pre,d); b+=a; break;
    case 2: d-=step(e,a); c^=d+f; break;
    case 3: c=x+step(f,a); e*=c|1; break;
    case 5: b^=step(e,c); f+=a+1; break;
    default: f+=step(e,b); a^=f;
    }
    x=step(x+j,pre); c+=a+b; d^=f; e+=pre;
  }
  return x^a^b^c^d^e^f;
}
uint32_t dispatch(const unsigned *ops,unsigned n,unsigned seed) {
  static void *const t[]={&&a,&&b,&&c}; unsigned x=seed+5,y=seed*7,z=1;
  double q=seed%31u; unsigned t0,t1,t2,t3,t4;
  while(n){
    unsigned before=x+y+z;
    goto *t[*ops++%3];
    a:  t0=step(before,y); t1=x-z; t2=t1*t0;
        x=t2^before; z+=x+t0; q+=0.25; goto next;
    b:  t1=step(before,z); t2=y*t1; t3=step(t2,z);
        y=t1+t3; z^=y+t2; q+=0.50; goto next;
    c:  t2=step(before,x); t3=x+z; t4=step(t2,t3);
        x+=t3+t4; y^=x*t2; q+=0.75;
    next: --n; y+=(unsigned)q;
  } return x+y+z;
}
int main(void){
  unsigned o[33],h=0;
  for(unsigned i=0;i<2048;i++){
    for(unsigned j=0;j<33;j++)o[j]=(i+j*17)^(j+i/3);
    h=step(h,phases(i,i%7));h=step(h,branch(i,h));h=step(h,dispatch(o,i%34,h));
  }
  printf("%u\n",h);return 0;
}
"""
HELPER=r"""unsigned step(unsigned a,unsigned b){return (a<<7|a>>25)^b*2654435761u;}"""
# Static scopes alone do not prove sharing; the values are live together
# within each phase, across calls and a backedge, but dead before the next.
def phases():
    src = ["unsigned phases(unsigned seed,unsigned n){",
           "static void *const targets[]={&&one,&&two,&&three};",
           "unsigned h=seed;"]
    for phase in range(3):
        v=[f"v{phase}_{j}" for j in range(8)]
        src += ["{unsigned "+",".join(f"{x}=seed+{3*j+1}u" for j,x in enumerate(v))+";",
                "for(unsigned j=0;j<n;j++){"]
        src += [f"{x}=step({x},{v[(j+1)%8]})+j;" for j,x in enumerate(v)]
        src += ["} h^="+"+".join(v)+";}"]
    src += ["goto *targets[seed%3];one:return h*7;two:return step(h,seed);three:return h^seed;}"]
    return "\n".join(src)
def main():
    if platform.system()!="Linux" or platform.machine() not in ("AMD64","x86_64"): return 77
    aircc, gcc=sys.argv[1:3]
    aircc = pathlib.Path(aircc).resolve()
    flag="--air-var-home-reuse"
    # Named-home and graph decisions are independent of the O3 global-regalloc
    # default; pin the classic allocator when the graph path is under test.
    pin="--no-air-global-regalloc"
    with tempfile.TemporaryDirectory() as d:
        wd=pathlib.Path(d)
        (wd/"f.c").write_text(CODE+phases()); (wd/"s.c").write_text(HELPER)
        def run(*cmd):
            return sp.run(cmd,cwd=wd,text=True,capture_output=True,check=True)
        run(gcc,"-O2","-c","s.c","-o","s.o")
        run(gcc,"-O2","f.c","s.o","-o","ref")
        expected=run(wd/"ref").stdout
        for level in ("-O2","-O3"):
            for extra in ([],["--no-air-var-home-reuse"],[flag],[flag,"--no-air-graph-regalloc"]):
                run(aircc,level,*extra,"f.c","s.o","-o","test")
                assert run(wd/"test").stdout==expected,(level,extra)
            # Merely passing the flag must not be required for normal builds.
            run(aircc,level,"-c","f.c","-o","old.o")
            run(aircc,level,"--no-air-var-home-reuse","-c","f.c","-o","off.o")
            assert (wd/"old.o").read_bytes()==(wd/"off.o").read_bytes()
        # Cross the two permissions on real native dispatch. Named-home
        # attestation is not permission to use the graph allocator, and
        # graph eligibility does not itself enable named-home reuse.
        for graph, homes in ((False,False),(False,True),(True,False),(True,True)):
            options=(["--air-graph-labels"] if graph else [])+([flag] if homes else [])
            run(aircc,"-O3",pin,*options,"f.c","s.o","-o","pair")
            assert run(wd/"pair").stdout==expected,(graph,homes)
            asm=run(aircc,"-O3",pin,*options,"-S","-fverbose-asm","f.c","-o","-").stdout
            decision="colored" if graph else "declined"
            assert "AIR graph-regalloc phases: "+decision in asm,(graph,homes)
            if homes:
                assert re.search(r"AIR var-home-reuse phases: additional=[1-9]",asm),(graph,homes)
                assert re.search(r"AIR var-home-reuse dispatch: additional=\d+ indirect-sources=[1-9]\d* candidate-targets=3\b",asm)
            else:
                assert "AIR var-home-reuse" not in asm
        print("twelve native executions matched host checksum",expected.strip())
    return 0
if __name__=="__main__":sys.exit(main())
