#!/usr/bin/env python3
"""Preserve x86 GNU empty tied-register asm guards in typed AIR LLVM."""
from pathlib import Path
import argparse, shutil, subprocess as sp, tempfile

p=argparse.ArgumentParser();p.add_argument('aircc');p.add_argument('--baseline');a=p.parse_args()
cc=str(Path(a.aircc).resolve()); tools=[shutil.which(x) for x in ('clang','gcc','opt')]
if not all(tools):
    print('SKIP: GCC and LLVM tools required');raise SystemExit(77)
clang,gcc,opt=tools

def run(*cmd):
    proc=sp.run(cmd,capture_output=True,timeout=120)
    assert proc.returncode==0,(cmd,proc.stderr.decode(errors='replace'))
    return proc.stdout

source=r'''
unsigned long guard64(unsigned long x){__asm__("": "+r"(x));return x+1;}
int guard32(int x){__asm__("": "+r"(x));return x-4;}
unsigned guard32u(unsigned x){__asm__("": "+r"(x));return x>>1;}
const char *guardptr(const char *p){__asm__("": "+r"(p));return p+1;}
unsigned long guardvolatile(unsigned long x){__asm__ volatile("": "+r"(x));return x;}
void guarddead(unsigned long x){__asm__ volatile("": "+r"(x));}
unsigned long guardindexed(unsigned long *p, unsigned i){__asm__("": "+r"(p[i++]));return p[i-1]+i;}
'''
driver=r'''
#include <assert.h>
#include <stdio.h>
extern unsigned long guard64(unsigned long),guardvolatile(unsigned long),guardindexed(unsigned long*,unsigned);
extern int guard32(int);extern unsigned guard32u(unsigned);extern const char *guardptr(const char*);extern void guarddead(unsigned long);
int main(void){
  unsigned long a[]={7,21,35};const char *p="AB";
  assert(guard64(~0UL)==0 && guard32(-15)==-19 && guard32u(~0U)==2147483647U);
  assert(guardptr(p)==p+1 && *guardptr(p)=='B' && guardvolatile(89)==89);
  guarddead(42);assert(guardindexed(a,1)==23 && a[0]==7 && a[1]==21 && a[2]==35);
  puts("tied register guards ok");
}
'''
negative={
 'template':'void f(long x){__asm__("nop": "+r"(x));}',
 'memory':'void f(long x){__asm__("": "+r"(x) : : "memory");}',
 'constraint':'void f(long x){__asm__("": "+a"(x));}',
 'untied':'long f(long x){__asm__("": "=r"(x));return x;}',
 'multiple':'void f(long x,long y){__asm__("": "+r"(x), "+r"(y));}',
 'register':'void f(long x){register long y __asm__("rax")=x;__asm__("": "+r"(y));}',
 'float':'void f(float x){__asm__("": "+r"(x));}',
 'small':'void f(short x){__asm__("": "+r"(x));}',
 'volatile_object':'void f(volatile long *p){__asm__("": "+r"(*p));}',
 'atomic_object':'void f(_Atomic long *p){__asm__("": "+r"(*p));}',
 'segment_object':'void f(long __seg_fs *p){__asm__("": "+r"(*p));}',
 'basic_volatile':'void f(void){__asm__ volatile("");}',
 'input':'void f(long x){__asm__ volatile("": : "r"(x));}',
}
with tempfile.TemporaryDirectory() as td:
    d=Path(td);src=d/'src.c';src.write_text(source);host=d/'driver.c';host.write_text(driver)
    for tier in ('-O0','-O2','-O3'):
        ll=d/'out.ll';obj=d/'out.o';exe=d/'test';ref=d/'clang.ll'
        run(cc,'-std=gnu11',tier,'-S','-emit-llvm',str(src),'-o',str(ll));ir=ll.read_text()
        assert 'call i64 asm "", "=r,0,~{dirflag},~{fpsr},~{flags}"' in ir
        assert 'call i32 asm "", "=r,0,~{dirflag},~{fpsr},~{flags}"' in ir
        assert 'call i64 asm sideeffect "", "=r,0,~{dirflag},~{fpsr},~{flags}"' in ir
        run(opt,'-passes=verify','-disable-output',str(ll))
        run(clang,tier,'-c',str(ll),'-o',str(obj))
        run(clang,'-std=gnu11','-O0','-S','-emit-llvm',str(src),'-o',str(ref))
        assert 'asm "", "=r,0,~{dirflag},~{fpsr},~{flags}"' in ref.read_text()
        assert 'asm sideeffect "", "=r,0,~{dirflag},~{fpsr},~{flags}"' in ref.read_text()
        for compiler in (gcc,clang):
            run(compiler,tier,str(host),str(obj),'-o',str(exe));got=run(str(exe))
            run(compiler,tier,str(host),str(src),'-o',str(exe));assert run(str(exe))==got
        if a.baseline:
            old=d/'old.o';new=d/'new.o';run(a.baseline,tier,'-std=gnu11','-c',str(src),'-o',str(old))
            run(cc,tier,'-std=gnu11','-c',str(src),'-o',str(new));assert old.read_bytes()==new.read_bytes()
        print(tier,got.decode().strip())
    for name,text in negative.items():
        bad=d/(name+'.c');bad.write_text(text);out=d/(name+'.ll')
        result=sp.run([cc,'-std=gnu11','-S','-emit-llvm',str(bad),'-o',str(out)],capture_output=True,timeout=30)
        assert result.returncode and (not out.exists() or not out.stat().st_size),(name,result.stderr)
        print(name,'rejected')
