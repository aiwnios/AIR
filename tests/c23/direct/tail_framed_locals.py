"""A forced RBP chain must not invalidate proven-private scalar homes."""
from pathlib import Path
import tempfile,subprocess as sp,sys,os,re,shutil
cc=os.path.abspath(sys.argv[1]);host=shutil.which("gcc")
if not host or sp.run([host,"-E","-P","-xc","-"],input="__has_attribute(preserve_none)\n",text=True,capture_output=True).stdout.strip()!="1":sys.exit(77)
header="""
#define PN __attribute__((preserve_none))
#define T __attribute__((musttail))
typedef unsigned long U; extern U PN finish(U,U),loop(U,U),outp(U,U),vol(U,U);
U opaque(U);void alter(U*);
"""
unit=header+"""
U PN loop(U n,U a){
 U x=a,i=0,limit=(n&15)+1;
 for(;i<limit;++i){if(opaque(i)&1)x+=n^i;else x=x*3+7;}
 T return finish(n,x);
}
U PN outp(U n,U a){U x=a;alter(&x);if(opaque(n)&1)x+=7;T return finish(n,x);}
U PN vol(U n,U a){volatile U x=a;T return finish(n,x);}
"""
hostsrc=header+"""
#include <stdio.h>
U opaque(U n){return n*7+1;}void alter(U*p){*p=17+*p*5;}
U PN finish(U n,U x){return 11*n+7*x;}
int main(void){
 U h=123;for(U i=0;i<257;++i)h=loop(i,h)^outp(i,h)^vol(i,h);printf("%lu\\n",h);
}
"""
def run(*a):return sp.check_output(a,text=True,stderr=sp.PIPE,timeout=40)
with tempfile.TemporaryDirectory() as td:
 os.chdir(td);Path("edge.c").write_text(unit);Path("host.c").write_text(hostsrc)
 run(host,"-O2","edge.c","host.c","-o","ref");want=run("./ref")
 framed=["-g","-fno-omit-frame-pointer"]
 cases=[(["-O1",*framed],False)]
 for tier in ("-O2","-O3"):
  cases.extend([([tier,*framed],True),
                ([tier,*framed,"--no-air-tail-framed-locals"],False),
                ([tier,*framed,"--no-air-tail-handler-homes"],False)])
 for flags,on in cases:
  run(cc,*flags,"-fverbose-asm","-S","edge.c","-o","edge.s");asm=Path("edge.s").read_text()
  marks={k:int(v)for k,v in re.findall(r'AIR tail framed locals (\w+): promoted=(\d+)',asm)}
  if on:assert marks.get('loop',0)>0 and 'vol' not in marks,(flags,marks)
  else:assert not marks,(flags,marks)
  run(cc,*flags,"-c","edge.c","-o","edge.o");run(host,"host.c","edge.o","-o","app");assert run("./app")==want
  for fn in ('loop','outp'):
   dis=run("objdump","-d","--disassemble="+fn,"edge.o")
   assert re.search(r'pushq?\s+%rbp',dis) and re.search(r'movq?\s+%rsp,%rbp',dis),(flags,fn)
print('private framed PN locals, escaped out-parameter, qualifiers, veto, RBP chain and GCC oracle passed')
