"""Typed native RISC frame offsets: admission, tier policy and cross ABI oracle."""
import argparse
from pathlib import Path
import re
import shutil
import subprocess as sp
import tempfile

p=argparse.ArgumentParser(); p.add_argument("aircc"); a=p.parse_args()
cc=Path(a.aircc).resolve()
on="--air-c-direct-risc-frame-offsets"; off="--no-air-c-direct-risc-frame-offsets"
source=r'''
typedef unsigned long U;
extern void poke(U *,U);
extern void byte_poke(unsigned char *,U);
extern void redirect(U **,U *);
struct S { U arr[4]; volatile unsigned tag; unsigned short small[3]; };
U direct(U x,unsigned n,unsigned escaped) {
  struct S s;
  s.arr[0]=x+1;s.arr[1]=x*3;s.arr[2]=x^19;s.arr[3]=x-7;
  s.tag=(unsigned)x;s.small[0]=7;s.small[1]=23;s.small[2]=91;
  if(escaped)poke(&s.arr[2],x);
  (&s.arr[3])[-2]+=n; /* signed negative interior displacement */
  U z=s.tag;s.tag=(unsigned)(z+17);z+=s.tag;
  return s.arr[0]+s.arr[1]*3+s.arr[2]*5+s.arr[n&3]*7+z+s.small[n%3];
}
struct Big {
  unsigned char first,p0[2046],lo,hi,p1[2046],late,p2[15],last;
};
U large(U x,unsigned n,unsigned escaped) {
  struct Big b; b.first=(unsigned char)x;b.lo=17;b.hi=39;
  b.late=(unsigned char)(x>>13);b.last=7;
  if(escaped)byte_poke(&b.late,x);
  ((unsigned char*)&b+4095)[-2047]+=(unsigned char)n;
  return (U)b.first+b.lo*3u+b.hi*5u+b.late*7u+b.last*11u;
}
U aligned(U x,unsigned n,unsigned escaped) {
  _Alignas(32) U a[4];a[0]=x;a[1]=x*3;a[2]=x+19;a[3]=x-77;
  if(escaped)poke(&a[1],x);
  return a[n&3]+a[2]*7;
}
U external(U *p,unsigned n,unsigned escaped) {
  U local[2]={17,19}; /* no immutable derived frame address used below */
  U *q=p+1;
  if(escaped)redirect(&q,p+2); /* mutable pointer home must be reloaded */
  return q[-1]+q[n&1]*3+local[0];
}
'''
harness=r'''
#include <assert.h>
#include <stdio.h>
typedef unsigned long U;
void poke(U*p,U x){*p=*p*7+x;}
void byte_poke(unsigned char*p,U x){*p=(unsigned char)(*p*3+x);}
void redirect(U**p,U*q){*p=q;}
#define D(f) extern U f(U,unsigned,unsigned); extern U ref_##f(U,unsigned,unsigned)
D(direct);D(large);D(aligned);
extern U external(U*,unsigned,unsigned),ref_external(U*,unsigned,unsigned);
int main(void){
  U x=0x9e3779b97f4a7c15UL,sum=0;
  for(unsigned k=0;k<4096;k++) {
    x=x*6364136223846793005UL+1;unsigned n=(unsigned)(x>>15),e=k&1;
    U a[]={x,x*3,x-19,x+7};
    U d=direct(x,n,e),l=large(x,n,e),g=aligned(x,n,e),r=external(a,n,e);
    assert(d==ref_direct(x,n,e)&&l==ref_large(x,n,e)&&g==ref_aligned(x,n,e)&&r==ref_external(a,n,e));
    sum=sum*257+d+l+g+r;
  }
  printf("RISC frame identity: 4096 x 4 %016lx\n",sum);
}
'''

def run(*args):
    res=sp.run([str(x) for x in args],capture_output=True,text=True,timeout=120)
    if res.returncode:raise AssertionError((args,res.returncode,res.stdout,res.stderr))
    return res.stdout

with tempfile.TemporaryDirectory() as td:
    w=Path(td);src=w/'unit.c';host=w/'host.c';src.write_text(source);host.write_text(harness)
    for flags in (["-O2"],["--target=aarch64-linux-gnu","-O0"],
                  ["--target=riscv64-linux-gnu","-O2","-g"]):
        rejected=w/'rejected.s'
        res=sp.run([str(cc),*flags,'-ffreestanding',on,'-S',str(src),'-o',str(rejected)],
                   capture_output=True,text=True,timeout=120)
        expected='DWARF debug emission (-g) is not yet supported' if '-g' in flags else 'requires optimized native AArch64/RV64 C'
        assert res.returncode and expected in res.stderr,res
        assert not rejected.exists(),flags
    for arch,qemu in (("aarch64","qemu-aarch64"),("riscv64","qemu-riscv64")):
        gcc=arch+'-linux-gnu-gcc';target='--target='+arch+'-linux-gnu'
        have_cross=shutil.which(gcc) and shutil.which(qemu)
        asm={}
        for tier,mode,extra in (("-O2","default",[]),("-O2","off",[on,off]),("-O2","on",[on]),("-O3","ordinary",[]),("-O3","ordinary-off",[off]),("-O3-aggressive","heavy",[]),("-O3-aggressive","heavy-on",[on]),("-O3-aggressive","heavy-off",[off])):
            path=w/f'{arch}-{mode}.s';run(cc,target,'-ffreestanding','-std=gnu11',tier,*extra,'-fverbose-asm','-S',src,'-o',path)
            asm[mode]=path.read_text();trace=dict(re.findall(r'AIR direct frame offsets (\w+): (\d+)',asm[mode]))
            if mode in ("on","heavy","heavy-on"):
                assert int(trace.get('direct','0'))>0 and int(trace.get('large','0'))>0,(arch,mode,trace)
                assert 'aligned' not in trace,(arch,mode,trace)
            else:assert not trace,(arch,mode,trace)
            if mode in ('default','on','ordinary','heavy','heavy-off') and have_cross:
                ref=w/'ref.o';obj=w/'air.o';exe=w/'app'
                run(gcc,'-O2','-Ddirect=ref_direct','-Dlarge=ref_large','-Daligned=ref_aligned','-Dexternal=ref_external','-c',src,'-o',ref)
                run(cc,target,'-ffreestanding','-std=gnu11',tier,*extra,'-c',src,'-o',obj)
                run(gcc,'-static','-O2',host,ref,obj,'-o',exe)
                print(arch,tier,mode,run(qemu,exe).strip(),flush=True)
        assert asm['default']==asm['off'],arch
        assert asm['ordinary']==asm['ordinary-off'],arch
        assert asm['heavy']==asm['heavy-on'],arch
        if not have_cross: print(arch,'cross GCC/QEMU unavailable, emission/trace checks still passed',flush=True)
        print(arch,'exact last-wins opt-out and aggressive policy',flush=True)
