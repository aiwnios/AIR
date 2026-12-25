#!/usr/bin/env python3
"""Typed AIR computed goto: label ownership, static blockaddress relocations, opaque flow."""
import argparse, os, re, shutil, subprocess as sp, tempfile
from pathlib import Path
p=argparse.ArgumentParser();p.add_argument('aircc');p.add_argument('--clang',default='clang');p.add_argument('--opt',default='opt');p.add_argument('--gcc',default='gcc');a=p.parse_args()
if not all(shutil.which(x) for x in (a.clang,a.opt,a.gcc)):raise SystemExit(77)
cc=str(Path(a.aircc).resolve())
source=r'''
int direct(int x){goto *&&target;target:return x+3;}
int local(int x){void *p=&&target;goto *p;target:return x-7;}
int choose(int x){void *p=x>0?&&yes:&&no;goto *p;yes:return 13;no:return 19;}
unsigned table(unsigned n,unsigned seed){
  static const void *const targets[]={&&one,&&two,&&one,&&done};
  unsigned i=0,v=seed;
  if(n==0)goto done;
again:
  goto *targets[(v+i)%3];
one: v=v*17+3;goto next;
two: v=v*23+11;
next: if(++i<n)goto again; goto *targets[3];
done: return v;
}
unsigned second(unsigned x){static void *const targets[]={&&one,&&two};goto *targets[x&1];one:return 31;two:return 47;}
'''
host=r'''
#include <stdio.h>
#include <stdlib.h>
int direct(int),local(int),choose(int);unsigned table(unsigned,unsigned),second(unsigned);
#define R(x) do{if(!(x))abort();}while(0)
int main(void){unsigned sum=0;for(int x=-64;x<64;x++){R(direct(x)==x+3); R(local(x)==x-7);R(choose(x)==(x>0?13:19));}
for(unsigned n=0;n<64;n++)for(unsigned seed=0;seed<256;seed++){unsigned v=seed;for(unsigned i=0;i<n;i++)v=(v+i)%3==1?v*23+11:v*17+3; R(table(n,seed)==v);R(second(seed)==(seed&1?47:31));sum=sum*17+v;}printf("%08x\n",sum);}
'''
neg={
 'unknown':'int f(void *p){goto *p;}',
 'mutable':'int f(int x){static void *t[]={&&a,&&b};goto *t[x&1];a:return 1;b:return 2;}',
 'integer':'int f(unsigned long x){goto *(void*)x;}',
 'escape_label':'void *f(void){return &&a;a:return 0;}',
 'escape_table':'extern void sink(void *);int f(int x){static void *const t[]={&&a,&&b};sink((void*)t);goto *t[x&1];a:return 1;b:return 2;}',
 'compare':'int f(void){return &&a==&&b;a:return 1;b:return 2;}',
 'raw_offset':'int f(void){static void *const t[]={&&a,&&b};goto *(void**)((char*)t+1);a:return 1;b:return 2;}',
 'uninitialized':'int f(int x){void *p;if(x)p=&&a;goto *p;a:return 1;}',
 'foreign_escape':'static void *g(void){return &&a;a:return 0;}int f(void){goto *g();}',
}
with tempfile.TemporaryDirectory(prefix='air-llvm-computed-goto-') as tmp:
 wd=Path(tmp);(wd/'p.c').write_text(source);(wd/'h.c').write_text(host)
 def run(*cmd,fail=False):
  x=sp.run(cmd,cwd=wd,env=dict(os.environ,AIRCC_CLANG=shutil.which(a.clang)),text=True,capture_output=True,timeout=60)
  if bool(x.returncode)!=fail:raise AssertionError((cmd,x.returncode,x.stdout,x.stderr))
  return x.stdout
 run(a.gcc,'-O2','p.c','h.c','-o','gcc');expected=run('./gcc')
 run(a.clang,'-O2','p.c','h.c','-o','clang');assert run('./clang')==expected
 for tier in ('0','2','3'):
  run(cc,'-O'+tier,'-emit-llvm','-S','p.c','-o','p.ll');ir=(wd/'p.ll').read_text()
  assert 'blockaddress(@table,' in ir and 'blockaddress(@second,' in ir
  assert 'blockaddress(@direct,' in ir and 'indirectbr ptr ' in ir
  run(a.opt,'-passes=verify','-disable-output','p.ll')
  run(cc,'-O'+tier,'-emit-llvm','-c','p.c','-o','p.bc');run(a.opt,'-passes=verify','-disable-output','p.bc')
  run(a.clang,'-O'+tier,'-c','p.bc','-o','p.o');run(a.gcc,'-O2','h.c','p.o','-o','app');assert run('./app')==expected
  print('O'+tier,'label oracle',expected.strip(),flush=True)
 for name,src in neg.items():
  (wd/'bad.c').write_text(src);dest=wd/'bad.ll';dest.unlink(missing_ok=True)
  run(cc,'-O2','-emit-llvm','-S','bad.c','-o','bad.ll',fail=True);assert not dest.exists(),name
  print('rejected',name,flush=True)
print('AIR LLVM computed goto: three tiers, 9 negatives')
