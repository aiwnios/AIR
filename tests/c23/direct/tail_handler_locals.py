"""Scoped native tail-handler optimizations must preserve ABI, source rows and control exits."""
from pathlib import Path
import os,re,shutil,subprocess as sp,sys,tempfile
cc=os.path.abspath(sys.argv[1]);host=shutil.which("gcc")
if not host or sp.run([host,"-E","-P","-xc","-"],input="__has_attribute(preserve_none)\n",text=True,capture_output=True).stdout.strip()!="1":sys.exit(77)
header="""
#define PN __attribute__((preserve_none))
#define T __attribute__((musttail))
typedef unsigned long U;
extern U PN sink(U,U),once(U,U),stop(U,U),side(U,U),expr(U,U),vol(U,U);
U plain(U,U);
"""
unit=header+"""
U PN once(U n,U a){
 do { a=a*5+3;do{n^=a>>3;}while(0); }while(0);
 T return sink(n,a);
}
U PN stop(U n,U a){
 do{ if(n&1)break; a=a*3+5; if(n&2)continue; a+=7; }while(0);
 T return sink(n,a);
}
U PN side(U n,U a){ do{a+=7;}while((n++,0)); T return sink(n,a); }
U PN expr(U n,U a){ do{a+=({U k=n*5;k+1;});}while(0); T return sink(n,a); }
U PN vol(U n,U a){volatile U v=a; T return sink(n,v); }
U plain(U n,U a){do{a=a*5+3;do{n^=a>>3;}while(0);}while(0);return n+a;}
"""
driver=header+"""
#include <stdio.h>
U PN sink(U x,U y){return x*17+y*3;}
int main(void){
 U a=123;for(U n=0;n<200;++n)a=once(n,a)^stop(n,a)^side(n,a)^expr(n,a)^vol(n,a)^plain(n,a);
 printf("%lu\\n",a);
}
"""
def run(*a):return sp.check_output(a,text=True,stderr=sp.PIPE,timeout=40)
def blocks(text,name):return len(re.findall(r"^bb\d+:$",text.split("function @"+name+"(",1)[1].split("\n}",1)[0],re.M))
with tempfile.TemporaryDirectory() as td:
 os.chdir(td);Path("edge.c").write_text(unit);Path("host.c").write_text(driver)
 run(host,"-O2","edge.c","host.c","-o","oracle");want=run("./oracle")
 result={}
 for label,flags in (("on",["-O3","-g"]),("off",["-O3","-g","--no-air-tail-handler-homes","--no-air-tail-once-blocks"]),("lower",["-O2","-g"]),("nodbg",["-O3","-g0"])):
  run(cc,*flags,"--emit-cir","edge.c","-o","edge.cir")
  result[label]=Path("edge.cir").read_text()
  run(cc,*flags,"-fverbose-asm","-S","edge.c","-o","edge.s");asm=Path("edge.s").read_text()
  seen=set(re.findall(r"# AIR tail-local proof (\w+)",asm))
  if label=="on":assert "once" in seen and "vol" not in seen and "plain" not in seen,seen
  else:assert not seen,(label,seen)
  run(cc,*flags,"-c","edge.c","-o","edge.o");run(host,"host.c","edge.o","-o","test");assert run("./test")==want
  if label=="on":assert "edge.c" in run("readelf","--debug-dump=decodedline","edge.o")
 assert blocks(result["on"],"once")<blocks(result["off"],"once")
 # A control exit, side-effecting test, statement expression and ordinary
 # (unannotated) function all retain their original CFG in this scope.
 for name in ("stop","side","expr","plain"):
  assert blocks(result["on"],name)==blocks(result["off"],name),name
print("tail handler local proofs, control exclusions, source rows, GCC oracle and opt-outs passed")
