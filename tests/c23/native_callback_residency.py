#!/usr/bin/env python3
"""Proven callback scope, independent opt-outs, private closed epochs."""
import os, re, shutil, subprocess as sp, sys, tempfile
from pathlib import Path
cc=Path(sys.argv[1]).resolve(); gcc=shutil.which('gcc') or 'cc'
source=r'''
#include <stdint.h>
#include <stdio.h>
typedef uint64_t U;
typedef U (*cb)(U *,const U *,unsigned,U);
#define FORCE static inline __attribute__((always_inline))
#define PIN static __attribute__((noinline))
PIN U barrier(U x){ return x*0x9e3779b185ebca87ULL; }
PIN void poke(U *p,U x){*p^=x;}
FORCE U closed(U *d,const U *s,unsigned n,U seed){
  U sum=seed;
  for(unsigned i=0;i<n;++i){
    U tmp;
    if(i&1){tmp=d[i]+s[i]+seed; d[i]=tmp^i; sum+=tmp;}
    else{tmp=d[i]^s[i]^seed;d[i]=tmp+3;sum^=tmp;}
  }
  return sum;
}
FORCE U sibling(U *d,const U *s,unsigned n,U seed){
  U x=seed;
  for(unsigned i=0;i<n;++i){
    U tmp;
    if(i&1)tmp=d[i]+seed;
    else tmp=s[i]^seed;
    x+=tmp;d[i]=tmp^x;
  }
  return x;
}
FORCE U call_live(U *d,const U *s,unsigned n,U seed){
  U tmp=d[0]+seed;
  U z=barrier(s[0]);
  tmp^=z;d[0]=tmp;
  return tmp+z+n;
}
FORCE U partial(U *d,const U *s,unsigned n,U seed){
  U tmp=d[0]+seed;
  ((unsigned char*)&tmp)[3]^=(unsigned char)s[0];
  d[0]=tmp; return tmp+n;
}
FORCE U escaped(U *d,const U *s,unsigned n,U seed){
  U tmp=d[0]+seed;
  poke(&tmp,s[0]);d[0]=tmp;return tmp+n;
}
FORCE U volatile_slot(U *d,const U *s,unsigned n,U seed){
  volatile U tmp=d[0]+seed;
  d[0]=tmp^s[0];return tmp+n;
}
PIN U closed_owner(cb f,U *d,const U *s,unsigned n,U seed){
  U z=0;
  for(unsigned i=0;i<n&&i<2;++i)z^=f(d,s,n,seed+i);
  return z;
}
PIN U sibling_owner(cb f,U *d,const U *s,unsigned n,U seed){return f(d,s,n,seed);}
PIN U call_owner(cb f,U *d,const U *s,unsigned n,U seed){return f(d,s,n,seed);}
PIN U partial_owner(cb f,U *d,const U *s,unsigned n,U seed){return f(d,s,n,seed);}
PIN U escaped_owner(cb f,U *d,const U *s,unsigned n,U seed){return f(d,s,n,seed);}
PIN U volatile_owner(cb f,U *d,const U *s,unsigned n,U seed){return f(d,s,n,seed);}
PIN U ambiguous_owner(cb f,U *d,const U *s,unsigned n,U seed){return f(d,s,n,seed);}
int main(void){
  U sum=0;
  for(unsigned n=1;n<40;++n)for(unsigned j=0;j<4;++j)for(unsigned k=0;k<4;++k){
    U a[48];for(unsigned i=0;i<48;++i)a[i]=(UINT64_MAX-i*23u)^(n*71u+k+j);
    U seed=UINT64_MAX-n*UINT64_C(0x491aa6780abc);
    sum+=closed_owner(closed,a+j,a+k,n,seed);
    sum^=sibling_owner(sibling,a+j,a+k,n,seed);
    sum+=call_owner(call_live,a+j,a+k,n,seed);
    sum^=partial_owner(partial,a+j,a+k,n,seed);
    sum+=escaped_owner(escaped,a+j,a+k,n,seed);
    sum^=volatile_owner(volatile_slot,a+j,a+k,n,seed);
    sum+=ambiguous_owner(closed,a+j,a+k,n,seed);
    sum^=ambiguous_owner(sibling,a+j,a+k,n,seed);
    for(unsigned i=0;i<48;++i)sum=sum*17+a[i];
  }
  printf("%llx\n",(unsigned long long)sum);return 0;
}
'''
def run(*args,**kw): return sp.check_output([str(x) for x in args],**kw)
def body(ir,name): return re.search(r'^function @'+name+r'\([^{}]*\{\n(.*?)^\}',ir,re.M|re.S)[1]
with tempfile.TemporaryDirectory() as work:
 p=Path(work); c=p/'fixture.c';c.write_text(source)
 for tier in ('-O2','-O3'):
  oracle=p/'gcc';run(gcc,tier,c,'-o',oracle);expected=run(oracle)
  for mode,flags in (('base',['--air-inline-proven-callbacks','--no-air-c-inline-residency']),
          ('res',['--air-inline-proven-callbacks','--air-c-inline-residency']),
          ('default',[]),
          ('explicit-off',['--air-inline-proven-callbacks','--air-c-inline-residency','--no-air-c-inline-residency']),
          ('no-proven',['--air-c-inline-residency','--no-air-inline-proven-callbacks'])):
   exe=p/'app';run(cc,tier,*flags,c,'-o',exe);assert run(exe)==expected,(tier,mode)
   ir=p/'fixture.cir';run(cc,tier,*flags,'--emit-cir',c,'-o',ir);text=ir.read_text()
   asm=p/'fixture.s';run(cc,tier,*flags,'-S','-fverbose-asm','--air-opt-stats',c,'-o',asm)
   metrics={m[0]:tuple(map(int,m[1:])) for m in re.findall(r'# AIR C inline residency (\w+): inner=(\d+) epochs=(\d+)',asm.read_text())}
   for name in ('closed_owner','sibling_owner','call_owner','partial_owner','escaped_owner'):
    if mode!='no-proven':
     assert not re.search(r'call (?:\w+ )?@(?:closed|sibling|call_live|partial|escaped) ',body(text,name)),(mode,name,body(text,name))
   assert re.search(r'call (?:\w+ )?%',body(text,'ambiguous_owner'))
   if mode in ('res','default'):
    # New upstream direct/forced inlining can already consume the inner home.
    # The closed private epoch still must be materially promoted by this pass.
    assert metrics['closed_owner'][1]>0,(tier,mode,metrics)
    for name in ('sibling_owner','call_owner','partial_owner','escaped_owner'):
     assert metrics.get(name,(0,0))[1]==0,(tier,mode,name,metrics)
   if mode in ('base','explicit-off','no-proven'): assert not metrics,(tier,mode,metrics)
   obj=p/'fixture.o';run(cc,tier,*flags,'-c',c,'-o',obj)
   lowered=int(re.search(r'# AIR lowered closed_owner: values=(\d+)',asm.read_text())[1])
   if mode in ('base','res'):
    # Direct import already eliminates the slot reads/writes. Check the
    # number of imported homes and keep the original slot IR size check.
    slots=int(re.search(r'# AIR SSA closed_owner: slots=(\d+)',asm.read_text())[1])
    legacy=p/'legacy.s'
    run(cc,tier,*flags,'-S','-fverbose-asm','--air-opt-stats',c,'-o',legacy,
        env=dict(os.environ,AIR_DIRECT_SSA='0'))
    old=int(re.search(r'# AIR lowered closed_owner: values=(\d+)',legacy.read_text())[1])
   if mode=='base':
    baseline=obj.read_bytes();base_values=lowered;base_slots=slots;base_old=old
   if mode=='res':
    res_bytes=obj.read_bytes()
    # The backend may coalesce both versions to identical bytes. Require
    # direct evidence that residency removed IR in the intended function.
    assert old<base_old,(tier,mode,old,base_old)
    assert lowered<=base_values and (lowered<base_values or slots<base_slots),(
        tier,mode,lowered,base_values,slots,base_slots,metrics)
   if mode=='default':assert obj.read_bytes()==res_bytes
   if mode=='explicit-off':assert obj.read_bytes()==baseline
   print(tier,mode,metrics,expected.decode().strip(),flush=True)
print('callback-origin scoped residency: all GCC outputs and opt-outs match')
