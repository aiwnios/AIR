#!/usr/bin/env python3
"""Synthetic fixed copy provenance, overlap semantics and guard-page bounds."""
import argparse,pathlib,shutil,subprocess as sp,tempfile,re
p=argparse.ArgumentParser();p.add_argument('aircc');p.add_argument('--clang',default='clang');p.add_argument('--opt',default='opt');p.add_argument('--gcc',default='gcc');a=p.parse_args()
if not all(shutil.which(x) for x in (a.clang,a.opt,a.gcc)):raise SystemExit(77)
cc=str(pathlib.Path(a.aircc).resolve())
def run(*cmd):
 c=sp.run(cmd,capture_output=True,timeout=120)
 assert c.returncode==0,(cmd,c.returncode,c.stderr.decode(errors='replace'));return c.stdout
src='''
struct B128 { unsigned char b[128]; };
struct B129 { unsigned char b[129]; };
struct B304 { unsigned char b[304]; };
void copy128(void*d,const void*s){*(struct B128*)d=*(const struct B128*)s;}
void copy129(void*d,const void*s){*(struct B129*)d=*(const struct B129*)s;}
void copy304(void*d,const void*s){*(struct B304*)d=*(const struct B304*)s;}
extern void *memmove(void *,const void *,unsigned long);
void *explicit_move(void*d,const void*s,unsigned long n){return memmove(d,s,n);}
'''
# The partial-overlap assertion is a test of the stronger semantic AIR
# memmove contract, NOT of C struct assignment with partly overlapping
# objects (which does not provide that guarantee). Use the host memmove
# oracle and invoke only the LLVM-emitted copy routines for those cases.
host=r'''
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
extern void copy128(void*,const void*),copy129(void*,const void*),copy304(void*,const void*);
extern void *explicit_move(void*,const void*,unsigned long);
typedef void (*Copy)(void*,const void*);
static unsigned char *guard(size_t p){
 unsigned char *x=mmap(0,p*3,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
 assert(x!=MAP_FAILED&&mprotect(x+p,p,PROT_READ|PROT_WRITE)==0);return x+p;
}
static void check(Copy f,size_t n){
 size_t p=(size_t)sysconf(_SC_PAGESIZE);unsigned char *s=guard(p),*d=guard(p);
 for(size_t j=0;j<p;j++)s[j]=(unsigned char)(j*31+17),d[j]=0xEE;
 f(d,s+p-n);assert(!memcmp(d,s+p-n,n));assert(d[n]==0xEE);
 f(d+p-n,s);assert(!memcmp(d+p-n,s,n));assert(d[p-n-1]==0xEE);
 f(d+p-n,d+p-n);assert(!memcmp(d+p-n,s,n));
 f(d+1,s+3);assert(!memcmp(d+1,s+3,n));
 /* Two directions of partial overlap, and self, directly exercising the
    lowered memmove operation even when C assignment itself isn't defined. */
 unsigned char ref[328];size_t len=n+24;
 unsigned char *a=s+p-len;for(size_t j=0;j<len;j++)ref[j]=a[j]=(unsigned char)(j*7+9);
 memmove(ref+24,ref,n);f(a+24,a);assert(!memcmp(a,ref,len));
 memmove(ref,ref+24,n);f(a,a+24);assert(!memcmp(a,ref,len));
 f(a,a);assert(!memcmp(a,ref,len));
 assert(explicit_move(d,s,n)==d&&!memcmp(d,s,n));
 assert(munmap(s-p,p*3)==0&&munmap(d-p,p*3)==0);
}
int main(void){check(copy128,128);check(copy129,129);check(copy304,304);puts("guard pages and two-direction semantic overlap matched");}
'''
with tempfile.TemporaryDirectory(prefix='air-large-copy-') as tmp:
 d=pathlib.Path(tmp);s=d/'copy.c';h=d/'host.c';s.write_text(src);h.write_text(host);ll=d/'copy.ll';obj=d/'copy.o';exe=d/'app'
 for tier in ('-O0','-O2','-O3'):
  run(cc,tier,'-std=gnu11','-fno-builtin','-S','-emit-llvm',str(s),'-o',str(ll));ir=ll.read_text()
  assert 'i64 129, i1 false)' in ir and 'i64 304, i1 false)' in ir
  # Genuine source memmove call must stay a C ABI call, not the synthetic marker.
  ext=re.search(r'define ptr @explicit_move\([^}]+}',ir,re.S);assert ext and 'call ptr @memmove(' in ext.group(0),ext
  run(a.opt,'-passes=verify','-disable-output',str(ll));run(a.clang,tier,'-c',str(ll),'-o',str(obj))
  for hostcc in (a.gcc,a.clang):
   run(hostcc,'-O2',str(h),str(obj),'-o',str(exe));assert run(str(exe))==b'guard pages and two-direction semantic overlap matched\n'
  print(tier,'128/129/304 exact guard page, misalignment, self, overlap and normal memmove call',flush=True)
