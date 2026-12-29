#!/usr/bin/env python3
"""GCC differential coverage for scalar memory loops, aliasing and zero trips."""
import os
import pathlib
import platform
import subprocess as sp
import sys
import tempfile

CASES = r"""
unsigned long carried(unsigned char *p,unsigned n,unsigned x){
  *p=233;
  while(n--)*p+=x;
  return *p;
}
unsigned long head(const unsigned long *p,unsigned n){
  unsigned long x=0;
  while(*p>x&&n-->0)x+=3;
  return x;
}
unsigned long guarded(const unsigned long *p,unsigned n){
  unsigned long x=0;
  while(n--){if(*p==x)break;x+=3;}
  return x;
}
unsigned long updated(unsigned long *p,unsigned n,unsigned x){
  unsigned long k=0;
  while(*p && n--){*p+=x;k+=*p;}
  return k;
}
void overlap(unsigned long *p,unsigned char *q,unsigned n){
  *p=1;
  while(n--){*p+=21;*q+=3;}
}
void opaque(unsigned long *p,unsigned n,void (*call)(unsigned long *)){
  *p=1;while(n--){*p+=21;call(p);}
}
"""
ORACLE = r"""
#define _GNU_SOURCE
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
unsigned long carried(unsigned char *,unsigned,unsigned);
unsigned long head(const unsigned long *,unsigned);
unsigned long guarded(const unsigned long *,unsigned);
unsigned long updated(unsigned long *,unsigned,unsigned);
void overlap(unsigned long *,unsigned char *,unsigned);
void opaque(unsigned long *,unsigned,void(*)(unsigned long *));
static void perturb(unsigned long *p){*p^=0x5a;}
int main(void){
  unsigned long x=0x9e3779b97f4a7c15ul;
  long pg=sysconf(_SC_PAGESIZE);unsigned char *last=mmap(0,2*pg,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  if(last==MAP_FAILED||mprotect(last+pg,pg,PROT_NONE))return 2;
  if(guarded((void*)(last+pg),0))return 3;
  for(unsigned n=0;n<128;n++){
    unsigned long p=x%71;
    x+=carried(last+pg-1,n,(unsigned)x);x^=last[pg-1];
    x+=head(&p,n);x+=guarded(&p,n);
    x^=updated(&p,n,~n);x^=p;
    overlap(&p,(unsigned char*)&p,n);x+=p;
    opaque(&p,n,perturb);x^=p;
  }
  printf("%016lx\n",x);return 0;
}
"""

def main():
    if (platform.system(), platform.machine()) != ("Linux", "x86_64"):
        return 77
    aircc, host = sys.argv[1:]
    aircc = str(pathlib.Path(aircc).resolve())
    with tempfile.TemporaryDirectory() as tmp:
        d = pathlib.Path(tmp)
        src, oracle, obj, exe = (d / n for n in ("cases.c", "oracle.c", "cases.o", "app"))
        src.write_text(CASES)
        oracle.write_text(ORACLE)
        def run(cc, tier, *flags):
            sp.run([cc, tier, "-fno-asynchronous-unwind-tables", *flags, "-c", src, "-o", obj],
                   env=dict(os.environ, AIR_ALLOC_VERIFY="1"), check=True)
            sp.run([host, "-O2", obj, oracle, "-o", exe], check=True)
            return sp.check_output([exe])

        ref = run(host, "-O3")
        for tier in ("-O2", "-O3", "-O3-aggressive"):
            assert run(aircc, tier) == ref
        assert run(aircc, "-O3-aggressive", "--no-air-loop-forward") == ref
    return 0

if __name__ == "__main__":
    sys.exit(main())
