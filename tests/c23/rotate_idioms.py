#!/usr/bin/env python3
"""Typed unsigned constant-count rotates, not signed or mixed-input shifts."""
import os,re,shutil,subprocess as sp,sys,tempfile
from pathlib import Path
cc=Path(sys.argv[1]).resolve(); gcc=shutil.which("gcc") or "cc"
clang=shutil.which("clang")
source=r"""
#include <stdint.h>
__attribute__((noinline)) uint32_t r32(uint32_t x){return (x>>5)|(x<<27);}
__attribute__((noinline)) uint32_t l32(uint32_t x){return (x<<5)|(x>>27);}
__attribute__((noinline)) uint32_t r32_local(uint32_t x,uint32_t y){uint32_t z=x*1664525u+y;return (z>>5)|(z<<27);}
__attribute__((noinline)) uint64_t r64(uint64_t x){return (x<<63)|(x>>1);}
__attribute__((noinline)) uint64_t l64(uint64_t x){return (x>>63)|(x<<1);}
__attribute__((noinline)) uint32_t mismatch(uint32_t x){return (x>>5)|(x<<26);}
__attribute__((noinline)) uint32_t distinct(uint32_t x,uint32_t y){return (x>>5)|(y<<27);}
__attribute__((noinline)) uint32_t signed_shift(int32_t x){return (uint32_t)((x>>5)|(x<<27));}
__attribute__((noinline)) uint32_t mixed_width(uint32_t x){return (x>>5)|((uint64_t)x<<27);}
__attribute__((noinline)) uint32_t narrow_promote(uint16_t x){return (x>>3)|((unsigned)x<<13);}
__attribute__((noinline)) uint32_t vol(volatile uint32_t *p){return (*p>>5)|(*p<<27);}
__attribute__((noinline)) uint32_t variable(uint32_t x,unsigned n){return (x>>n)|(x<<(32-n));}
unsigned effects;
__attribute__((noinline,noipa)) unsigned read_effect(unsigned x){++effects;return x;}
__attribute__((noinline)) uint32_t twice(uint32_t x){return (read_effect(x)>>5)|(read_effect(x)<<27);}
"""
driver=r"""
#include <stdint.h>
#include <stdio.h>
extern uint32_t r32(uint32_t),l32(uint32_t),r32_local(uint32_t,uint32_t),
 mismatch(uint32_t),distinct(uint32_t,uint32_t),signed_shift(int32_t),mixed_width(uint32_t),
 narrow_promote(uint16_t),vol(volatile uint32_t*),variable(uint32_t,unsigned),twice(uint32_t);
extern uint64_t r64(uint64_t),l64(uint64_t);
extern unsigned effects;
int main(void){
 uint64_t state=0x9e3779b97f4a7c15ull;
 for(unsigned i=0;i<8192;i++){
  state^=state<<13;state^=state>>7;state^=state<<17;
  uint32_t x=(uint32_t)state,y=(uint32_t)(state>>32);
  volatile uint32_t z=x;
  printf("%08x %08x %08x %016llx %016llx %08x %08x %08x %08x %08x %08x %08x %08x\n",
    r32(x),l32(x),r32_local(x,y),(unsigned long long)r64(state),(unsigned long long)l64(state),
    mismatch(x),distinct(x,y),signed_shift((int32_t)(x&15)),mixed_width(x),
    narrow_promote((uint16_t)x),vol(&z),variable(x,i%31+1),twice(x));
 }
 return effects!=16384;
}
"""
def run(*a):return sp.check_output([str(x) for x in a],stderr=sp.PIPE)
with tempfile.TemporaryDirectory() as d:
 p=Path(d);src=p/'rot.c';src.write_text(source)
 dr=p/'driver.c';dr.write_text(driver)
 run(gcc,'-O2','-c',dr,'-o',p/'driver.o')
 ref=None
 for tool in filter(None,[gcc,clang]):
  obj=p/'oracle.o';app=p/'oracle'
  run(tool,'-O2','-c',src,'-o',obj);run(gcc,obj,p/'driver.o','-o',app)
  r=run(app)
  if ref is None:ref=r
  else:assert ref==r
 for tier in ('-O2','-O3'):
  for fl in (['--air-rotate-idioms'],[],['--air-rotate-idioms','--no-air-rotate-idioms']):
   obj=p/'test.o';app=p/'test'
   run(cc,tier,'-march=x86-64',*fl,'-c',src,'-o',obj);run(gcc,obj,p/'driver.o','-o',app)
   assert run(app)==ref,(tier,fl)
   for name in ('r32','l32','r32_local','r64','l64','mismatch','distinct','signed_shift','mixed_width','narrow_promote','vol','variable','twice'):
    dis=run('objdump','-d','-M','intel','--disassemble='+name,obj).decode()
    fixed=bool(re.search(r'\b(?:ror|rol)\s+(?:e[a-z]+|r\w+d|r[a-z0-9]+),',dis))
    expect=name in ('r32','l32','r32_local','r64','l64') and fl==['--air-rotate-idioms']
    assert fixed==expect,(tier,fl,name,dis)
 print('8192 defined inputs × 13 functions; O2/O3 native selection and opt-out passed')
