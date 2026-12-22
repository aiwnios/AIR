#!/usr/bin/env python3
"""Check x86-64 native C unsigned-byte loop fill admission and exact bounds."""
import os
import platform
import re
import subprocess as sp
import sys
import tempfile
from pathlib import Path


SOURCE = r"""#include <stddef.h>
void fill_zero(unsigned char *dst, size_t n) {
  for (size_t i=0; i<n; ++i) dst[i]=0;
}
void fill_byte(unsigned char *dst, size_t n, unsigned char v) {
  for (size_t i=0; i<n; ++i) { dst[i]=v; }
  return;
}
void fill_fixed8(unsigned char *dst) {
  for (size_t i=0; i<8; ++i) dst[i]=0x19;
}
void fill_fixed16(unsigned char *dst) {
  for (size_t i=0; i<16; ++i) dst[i]=0;
}
void fill_fixed31(unsigned char *dst) {
  for (size_t i=0; i<31; ++i) { dst[i]=0xA7; }
  return;
}
void fill_fixed128(unsigned char *dst) {
  for (size_t i=0; i<128; ++i) dst[i]=0x53;
}
void fill_fixed7(unsigned char *dst) {
  for (size_t i=0; i<7; ++i) dst[i]=0;
}
void fill_fixed129(unsigned char *dst) {
  for (size_t i=0; i<129; ++i) dst[i]=0;
}
void fill_fixed0(unsigned char *dst) {
  for (size_t i=0; i<0; ++i) dst[i]=0;
}
void fill_volatile(volatile unsigned char *dst, size_t n) {
  for (size_t i=0; i<n; ++i) dst[i]=0;
}
void fill_atomic(_Atomic unsigned char *dst, size_t n) {
  for (size_t i=0; i<n; ++i) dst[i]=0;
}
void fill_fixed_volatile(volatile unsigned char *dst) {
  for (size_t i=0; i<8; ++i) dst[i]=0x7D;
}
void fill_fixed_atomic(_Atomic unsigned char *dst) {
  for (size_t i=0; i<8; ++i) dst[i]=0x39;
}
size_t fill_aliased_bound(size_t n) {
  unsigned char *dst = (unsigned char *)&n;
  for (size_t i=0; i<n; ++i) dst[i]=0;
  return n;
}
void fill_signed_index(unsigned char *dst, long n) {
  for (long i=0; i<n; ++i) dst[i]=0;
}
void fill_other_stride(unsigned char *dst, size_t n) {
  for (size_t i=0; i<n; ++i) dst[2*i]=0;
}
void fill_vla_argument(size_t n, unsigned char dst[static n]) {
  for (size_t i=0; i<n; ++i) dst[i]=0;
}
void fill_mutating(unsigned char *dst, size_t n, unsigned char v) {
  for (size_t i=0; i<n; ++i) dst[i]=v++;
}
"""
ORACLE = r"""#define _GNU_SOURCE
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

void fill_zero(unsigned char *, size_t);
void fill_byte(unsigned char *, size_t, unsigned char);
void fill_fixed8(unsigned char *);
void fill_fixed16(unsigned char *);
void fill_fixed31(unsigned char *);
void fill_fixed128(unsigned char *);
void fill_fixed0(unsigned char *);
void fill_volatile(volatile unsigned char *, size_t);
void fill_atomic(_Atomic unsigned char *, size_t);
void fill_fixed_volatile(volatile unsigned char *);
void fill_fixed_atomic(_Atomic unsigned char *);
size_t fill_aliased_bound(size_t);

int main(void) {
  size_t page=(size_t)sysconf(_SC_PAGESIZE);
  unsigned char *map=mmap(NULL,3*page,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  if(map==MAP_FAILED || mprotect(map+page,page,PROT_READ|PROT_WRITE)) return 1;
  unsigned char *p=map+page;
  fill_zero(NULL,0);
  fill_byte(NULL,0,255);
  fill_fixed0(NULL);
  size_t probes[]={0,1,7,8,9,15,16,17,31,32,33,63,64,65,257,511,page-1,page};
  unsigned checks=0;
  for(size_t k=0;k<sizeof probes/sizeof *probes;++k){
    size_t n=probes[k];
    for(unsigned edge=0;edge<2;++edge){
      size_t off=edge?page-n:0;
      for(unsigned byte=0;byte<256;byte+=17){
        memset(p,0xCE,page);
        if(byte) fill_byte(p+off,n,(unsigned char)byte);
        else fill_zero(p+off,n);
        for(size_t j=0;j<page;++j){
          unsigned want=(off<=j&&j<off+n)?byte:0xCE;
          if(p[j]!=want) return 2;
        }
        ++checks;
      }
    }
  }
  const size_t widths[]={8,16,31,128};
  const unsigned bytes[]={0x19,0,0xA7,0x53};
  void (*fixed[])(unsigned char *)={fill_fixed8,fill_fixed16,fill_fixed31,fill_fixed128};
  for(size_t k=0;k<4;++k){
    const size_t offsets[]={0,1,7,page-widths[k]-1,page-widths[k]};
    for(size_t edge=0;edge<sizeof offsets/sizeof *offsets;++edge){
      size_t off=offsets[edge];
      memset(p,0xCE,page);
      fixed[k](p+off);
      for(size_t j=0;j<page;++j){
        unsigned want=(off<=j&&j<off+widths[k])?bytes[k]:0xCE;
        if(p[j]!=want) return 7;
      }
      ++checks;
    }
  }
  fill_volatile(p,13);
  for(size_t j=0;j<13;++j) if(p[j]) return 3;
  _Atomic unsigned char cells[13];
  fill_atomic(cells,13);
  for(size_t j=0;j<13;++j) if(cells[j]) return 4;
  fill_fixed_volatile(p+page-8);
  for(size_t j=page-8;j<page;++j) if(p[j]!=0x7D) return 8;
  ++checks;
  fill_fixed_atomic(cells);
  for(size_t j=0;j<8;++j) if(cells[j]!=0x39) return 9;
  ++checks;
  if(fill_aliased_bound(127)!=0) return 5;
  if(munmap(map,3*page)) return 6;
  printf("byte-fill guard-page cases: %u\n",checks);
  return 0;
}
"""


def pointer_word_store(body):
    return any(re.search(r"^  store u64 " + reg + r" ", body, re.M)
               for reg in re.findall(r"^  (%\d+) = (?:param|ptradd) ptr64 ", body, re.M))


def main():
    if platform.system() != "Linux" or platform.machine() != "x86_64":
        return 77
    aircc, hostcc = (str(Path(x).resolve()) for x in sys.argv[1:])
    env = dict(os.environ, AIRCC_CLANG="/no/external/clang")
    with tempfile.TemporaryDirectory(prefix="air-byte-fill-loop-") as temp:
        d = Path(temp)
        (d / "fill.c").write_text(SOURCE, encoding="utf-8")
        (d / "oracle.c").write_text(ORACLE, encoding="utf-8")
        common = [aircc, "-std=c23", "-ffreestanding", "-fno-builtin"]
        for optimize in ("-O0", "-Os", "-O2", "-O3"):
            sp.run([*common, optimize, "--emit-cir", "fill.c", "-o", "fill.cir"],
                   cwd=d, env=env, check=True, timeout=30)
            cir = (d / "fill.cir").read_text(encoding="utf-8")
            bodies = dict(re.findall(r"^function @(\w+)\(.*?\{\n(.*?)^\}", cir, re.M | re.S))
            assert len(bodies) == 18, bodies.keys()
            actual = {name for name, body in bodies.items() if pointer_word_store(body)}
            expected = {"fill_fixed8", "fill_fixed16"}
            assert actual == (expected if optimize in ("-O2", "-O3") else set()), actual
            for name in actual:
                assert re.findall(r"^bb[0-9]+:$", bodies[name], re.M) == ["bb1:"]
                assert len(re.findall(r"^  store u64 ", bodies[name], re.M)) == int(name[10:])//8
        sp.run([*common, "-O2", "-c", "fill.c", "-o", "fill.o"],
               cwd=d, env=env, check=True, timeout=30)
        sp.run([hostcc, "-O2", "oracle.c", "fill.o", "-o", "oracle"],
               cwd=d, check=True, timeout=30)
        result = sp.run([d / "oracle"], cwd=d, check=True, capture_output=True,
                        text=True, timeout=30)
        assert result.stdout == "byte-fill guard-page cases: 598\n", result.stdout
        print(result.stdout.strip())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
