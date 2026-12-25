#!/usr/bin/env python3
"""Frontend flag routing, source shape proof, and original scalar fallback."""
import os,pathlib,resource,subprocess as sp,sys,tempfile
cc=pathlib.Path(sys.argv[1]).resolve()
gcc=sys.argv[2] if len(sys.argv)>2 else 'cc'
resource.setrlimit(resource.RLIMIT_CORE,(0,0))
env={**os.environ,'AIR_CV_TRACE':'1'}
def run(cmd,**kw): return sp.run([str(x) for x in cmd],check=True,capture_output=True,**kw)
with tempfile.TemporaryDirectory(prefix='air-vplan-pair-') as name:
 d=pathlib.Path(name);plain=d/'plain.c';neg=d/'negative.c';h=d/'harness.c'
 plain.write_text('''typedef unsigned long long U;
void pair(U *d,const U *x,const U *y){for(unsigned long i=0;i<64;i++){d[i^1]+=x[i];d[i]+=y[i];}}
''')
 neg.write_text('''typedef unsigned long long U;
void odd(U *d,const U *x,const U *y){for(unsigned long i=0;i<63;i++){d[i^1]+=x[i];d[i]+=y[i];}}
void start(U *d,const U *x,const U *y){for(unsigned long i=1;i<64;i++){d[i^1]+=x[i];d[i]+=y[i];}}
void runtime(U *d,const U *x,const U *y,unsigned long n){for(unsigned long i=0;i<n;i++){d[i^1]+=x[i];d[i]+=y[i];}}
void zero(U *d,const U *x,const U *y){for(unsigned long i=0;i<0;i++){d[i^1]+=x[i];d[i]+=y[i];}}
void vol(volatile U *d,const U *x,const U *y){for(unsigned long i=0;i<64;i++){d[i^1]+=x[i];d[i]+=y[i];}}
void trap(U *d,const U *x,const U *y){for(unsigned long i=0;i<64;i++){if(x[i]==42)__builtin_trap();d[i^1]+=x[i];d[i]+=y[i];}}
''')
 h.write_text('''#include <string.h>
#include <assert.h>
typedef unsigned long long U;extern void pair(U*,const U*,const U*),trap(U*,const U*,const U*),zero(U*,const U*,const U*);
static void ref(U*d,const U*x,const U*y){for(unsigned long i=0;i<64;i++){d[i^1]+=x[i];d[i]+=y[i];}}
int main(int argc,char **argv){U a[384],b[384],state=0x9b5726837514ee28ULL;
  if(argc>1){memset(a,0,sizeof a);a[128]=42;trap(a,a+128,a+256);return 1;}
  zero(0,0,0);
  for(unsigned k=0;k<256;k++){for(unsigned i=0;i<384;i++){state^=state<<13;state^=state>>7;state^=state<<17;a[i]=state;}memcpy(b,a,sizeof a);
    unsigned x=128,y=256;if(k%4==1)x=0;else if(k%4==2)y=1;else if(k%4==3)y=x;
    ref(a,a+x,a+y);pair(b,b+x,b+y);assert(!memcmp(a,b,sizeof a));}
  return 0;}
''')
 for opt in ('-O2','-O3'):
  # Current upstream legacy branch fold conflates traps with assumptions. Test the
  # paired selector with genuine trap semantics via the separate explicit marker.
  common=[cc,opt,'--air-vplan-early-canonicalize','--air-distinct-unreachable']
  off=d/'off.o';explicit=d/'explicit.o';on=d/'on.o';n=d/'negative.o';default=d/'default.o'
  run([*common,'--no-air-vplan-paired-reduce','-c',plain,'-o',off],env=env)
  run([*common,'--air-vplan-paired-reduce','--no-air-vplan-paired-reduce','-c',plain,'-o',explicit],env=env)
  assert off.read_bytes()==explicit.read_bytes()
  r=run([*common,'--air-vplan-paired-reduce','-c',plain,'-o',on],env=env)
  assert b'PAIR_PROOF' in r.stderr and b'shape=paired-reduce' in r.stderr,r.stderr
  rdef=run([cc,opt,'-c',plain,'-o',default],env=env)
  assert b'PAIR_PROOF' in rdef.stderr and b'shape=paired-reduce' in rdef.stderr,rdef.stderr
  assert default.read_bytes()==on.read_bytes()
  r=run([*common,'--air-vplan-paired-reduce','-c',neg,'-o',n],env=env)
  assert b'PAIR_PROOF' not in r.stderr and b'shape=paired-reduce' not in r.stderr,r.stderr
  for obj in (off,on):
   exe=d/'test';run([gcc,'-O2',h,obj,n,'-o',exe]);run([exe]);assert sp.run([str(exe),'trap'],capture_output=True).returncode<0
  for target in ('aarch64-linux-gnu','riscv64-linux-gnu','wasm64-wasi'):
   r=run([*common,'--target='+target,'-ffreestanding','--air-vplan-paired-reduce','-S',plain,'-o',d/'cross.out'],env=env)
   assert b'PAIR_PROOF' not in r.stderr and b'shape=paired-reduce' not in r.stderr
 print('PAIR_FRONTEND_PASS: 1024 scalar-oracle cases, actual selection, zero-trip, trap, off bytes, cross emit')
