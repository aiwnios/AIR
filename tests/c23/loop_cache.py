#!/usr/bin/env python3
"""Check the real x64 AOT entry, default bytes and guarded zero trips."""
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
        def run(cc, value=(), cross=False, tier="-O3", poison=False):
            env = dict(os.environ, AIR_LOOP_CACHE_TRACE="1")
            for key in ("AIR_CROSS_SSA","AIR_CROSS_SSA_ALLOC","AIR_CROSS_SSA_SIMD","AIR_LOOP_CACHE"):
                env.pop(key, None)
            if poison:
                env["AIR_LOOP_CACHE"] = "1"
            args = [] if cc == host else [
                f"--{'air' if cross else 'no-air'}-{name}"
                for name in ("cross-ssa", "cross-alloc", "cross-simd")]
            cp = sp.run([cc, tier, "-fno-asynchronous-unwind-tables", *args, *value, "-c", src, "-o", obj],
                        env=env, capture_output=True, check=True, text=True)
            sp.run([host, "-O2", obj, oracle, "-o", exe], check=True)
            return obj.read_bytes(), sp.check_output([exe]), cp.stderr
        ref = run(host)[1]
        unset = run(aircc)
        off = run(aircc, ("--no-air-loop-cache",))
        on = run(aircc, ("--air-loop-cache",))
        assert unset[0] == off[0] and on[0] != off[0]
        assert unset[1] == off[1] == on[1] == ref
        assert "loop-cache" not in off[2] + unset[2]
        assert "loop-cache updated " in on[2]
        assert run(aircc, poison=True)[0] == off[0]
        assert run(aircc, ("--air-loop-cache", "--no-air-loop-cache"))[0] == off[0]
        assert run(aircc, ("--no-air-loop-cache", "--air-loop-cache"))[0] == on[0]
        aggressive = run(aircc, tier="-O3-aggressive")
        aggressive_off = run(aircc, ("--no-air-loop-cache",), tier="-O3-aggressive")
        aggressive_on = run(aircc, ("--air-loop-cache",), tier="-O3-aggressive")
        assert aggressive[0] == aggressive_off[0] and "loop-cache" not in aggressive[2]
        assert "loop-cache updated " in aggressive_on[2] and aggressive_on[1] == ref
        assert aggressive[1] == aggressive_off[1] == ref
        cross = run(aircc, ("--air-loop-cache",), True)
        assert cross[1] == ref and "loop-cache updated " in cross[2]
        for name in ("head", "guarded", "overlap", "opaque"):
            assert f"loop-cache {name} " not in on[2]
    return 0

if __name__ == "__main__":
    sys.exit(main())
