#!/usr/bin/env python3
"""Shared direct-entry locals: exact proof boundaries, native and LLVM consumers."""
import argparse,os,re,shutil,subprocess as sp,tempfile
from pathlib import Path
p=argparse.ArgumentParser();p.add_argument('aircc');p.add_argument('--baseline');p.add_argument('--gcc',default='gcc');p.add_argument('--clang',default='clang');p.add_argument('--opt',default='opt');a=p.parse_args()
if not all(shutil.which(x) for x in (a.gcc,a.clang,a.opt)):raise SystemExit(77)
cc=Path(a.aircc).resolve()
source=r'''
#include <setjmp.h>
extern int printf(const char *,...);
static unsigned calls;
__attribute__((noinline)) static unsigned once(unsigned x){++calls;return x^0x1234;}
__attribute__((noinline)) unsigned good(unsigned x,unsigned b,unsigned*p){
 unsigned char narrow=x;
 _Bool truth=x;
 unsigned a=narrow+truth;
 unsigned r=once(a);
 unsigned q=b?r:a;
 unsigned *const ptr=p;
 return q+*ptr+narrow+truth+a+r;
}
__attribute__((noinline)) unsigned mutation(unsigned x){
 unsigned a=x,b=x+5;
 unsigned *p=&b;
 volatile unsigned v=x;
 ++a;*p+=9;
 return a+b+v;
}
__attribute__((noinline)) unsigned after_goto(unsigned x){
 unsigned y=x+5;
 if(x&1)goto tail;
 {const unsigned y=x+99;x+=y;}
tail:return x+y;
}
__attribute__((noinline)) unsigned boundary(unsigned x){
 unsigned a=({unsigned t=x;t+6;});
 unsigned b=a+1;
 return a+b;
}
__attribute__((noinline)) unsigned dispatch(unsigned x){
 static void *const table[]={&&even,&&odd};
 unsigned a=x+13;
 goto *table[x&1];
even:return a+2;
odd:return a+1;
}
static jmp_buf jb;
__attribute__((noinline)) unsigned twice(unsigned x){
 unsigned a=x+17;
 if(!setjmp(jb))longjmp(jb,1);
 return a+2;
}
__attribute__((noinline)) double fp(unsigned x){
 float a=(float)x/7.0f;
 double b=a+0.125;
 return b+(double)a;
}
int main(void){
 unsigned p=44,sum=0;
 for(unsigned x=0;x<300;x++){
  sum+=good(x*31,x&1,&p)+mutation(x)+after_goto(x)+boundary(x)+dispatch(x)+twice(x);
  sum+=(unsigned)(fp(x)*1024.0);
 }
 printf("%u %u\n",sum,calls);return calls!=300;
}
'''
def run(cmd,env=None):
 q=sp.run([str(x) for x in cmd],env=env,capture_output=True,timeout=180)
 assert q.returncode==0,(cmd,q.returncode,q.stderr.decode(errors='replace'));return q
def env(census=False):
 return dict(os.environ,AIR_MEM_ORIGIN_CENSUS=str(int(census)))
def opts(value=None,disable=False):
 return ([] if value is None else ["--air-direct-locals" if value else "--no-air-direct-locals"])+(["--no-air-direct-scalar"] if disable else [])
with tempfile.TemporaryDirectory(prefix='air-shared-locals-') as tmp:
 d=Path(tmp);s=d/'test.c';s.write_text(source);exe=d/'app'
 expected=[]
 for host in (a.gcc,a.clang):
  run([host,'-std=gnu2x','-O2',s,'-o',exe]);expected.append(run([exe]).stdout)
 assert expected[0]==expected[1];oracle=expected[0]
 for tier in ('-O0','-O1','-O2','-O3'):
  for backend,ext,flags in [('native','o',['-c']),('llvm','ll',['-S','-emit-llvm'])]:
   outs={}
   for tag,val,disabled in [('default',None,False),('off',0,False),('on',1,False),('kill0',0,True),('kill1',1,True)]:
    obj=d/f'{backend}-{tag}.{ext}';q=run([cc,'-std=gnu2x',tier,*opts(val,disabled),*flags,s,'-o',obj],env=env(True))
    accepted=int(re.search(r'locals_direct=(\d+)',q.stderr.decode())[1])
    assert (accepted>0)==(tag=='on' and tier!='-O0'),(backend,tier,tag,accepted)
    outs[tag]=obj.read_bytes()
    if tag in ('off','on'):
     if backend=='llvm':
      run([a.opt,'-passes=verify','-disable-output',obj]);obj2=d/'llvm.o';run([a.clang,tier,'-c',obj,'-o',obj2]);obj=obj2
     for host in (a.gcc,a.clang):
      run([host,obj,'-o',exe]);assert run([exe]).stdout==oracle,(backend,tier,tag,host)
   assert outs['default']==outs['off'] and outs['kill0']==outs['kill1']
   if tier=='-O0':assert outs['off']==outs['on']
   elif backend=='llvm':assert outs['off']!=outs['on'],'LLVM output did not exercise the shared local option'
   if a.baseline:
    obj=d/f'baseline.{ext}';run([Path(a.baseline).resolve(),'-std=gnu2x',tier,*flags,s,'-o',obj],env=env())
    assert obj.read_bytes()==outs['off'],('baseline mismatch',backend,tier)
   print(tier,backend,'default/off and kill-switch exact; on/off GCC+Clang matched',flush=True)
 def dump(v):return run([cc,'-std=gnu2x','-O2',*opts(v),'--emit-cir',s,'-o','-'],env=env()).stdout.decode()
 before,after=dump(0),dump(1)
 def counts(t,name):
  body=re.search(r'function @'+name+r'\([^}]+}',t)[0]
  return tuple(len(re.findall(p,body,re.M)) for p in (r' = local ',r' = load ',r'^  store '))
 for name in ('good','fp'):
  assert counts(after,name)<counts(before,name),(name,counts(before,name),counts(after,name))
 for name in ('boundary','dispatch','twice'):
  assert counts(after,name)==counts(before,name),(name,counts(before,name),counts(after,name))
 # Debug builds retain local storage and both backends use the same source
 # opt-out; LLVM's independent debug policy is still explicitly unsupported.
 debug=d/'debug.c';debug.write_text('unsigned f(unsigned x){unsigned y=x+1;return y;}')
 debug_objects=[]
 for val in (0,1):
  o=d/'debug.o';q=run([cc,'-O2',*opts(val),'-g','-c',debug,'-o',o],env=env(True))
  assert int(re.search(r'locals_direct=(\d+)',q.stderr.decode())[1])==0
  debug_objects.append(o.read_bytes())
 assert debug_objects[0]==debug_objects[1]
 # The wrapped direct call must also veto local binding even if the existing
 # direct-parameter scanner sees a cast/address wrapper rather than X_VAR.
 wrapped=d/'wrapped.c'
 wrapped.write_text('extern int twice_fn(void) __attribute__((returns_twice)); unsigned f(unsigned x){unsigned y=x+1;int r=((int(*)(void))&twice_fn)();return y+(unsigned)r;}')
 d0=run([cc,'-O2',*opts(0),'--emit-cir',wrapped,'-o','-'],env=env()).stdout.decode()
 d1=run([cc,'-O2',*opts(1),'--emit-cir',wrapped,'-o','-'],env=env()).stdout.decode()
 assert counts(d0,'f')==counts(d1,'f')
 print('shared proof: direct scalar homes reduced; statement-expression, computed goto, returns_twice and debug barriers unchanged')
