"""Check source-level loop conversion and conservative ELF binding."""
import pathlib
import re
import resource
import subprocess as sp
import sys
import tempfile

cc, host = sys.argv[1:3]
source = r"""
typedef unsigned long U;
#define N __attribute__((noinline))
N U sumtail(U n,U a){if(!n)return a;return sumtail(n-1,a+(n&7));}
N __attribute__((visibility("hidden"))) U swap(U n,U a,U b){
  if(!n)return a+3*b;
  if(n&1)return swap(n-1,b,a+n);
  return swap(n-1,b+7,a^n);
}
N __attribute__((weak)) U weak_tail(U n,U a){
  if(!n)return a;return weak_tail(n-1,a+n);
}
N U non_tail(U n,U a){if(!n)return a;return non_tail(n-1,a)+n;}
"""
main = r"""
int main(void){
  for(U n=0;n<256;n++){
    U a=~0UL-n,b=n*17,x=a,y=b;
    for(U j=n;j;j--){
      U t=x; x=(j&1)?y:y+7; y=(j&1)?t+j:t^j;
    }
    if(swap(n,a,b)!=x+3*y)return 1;
    U expect=a+(n/8)*28+((n&7)*((n&7)+1))/2;
    if(sumtail(n,a)!=expect)return 2;
  }
  if(sumtail(2000000UL,7)!=7000007UL)return 3;
  return 0;
}
"""

def run(*args, **kw):
    return sp.check_output(args, text=True, **kw)

def body(path, name):
    return run("objdump", "-dr", "--disassemble="+name, path)

def own_edge(path, name):
    # Relocation or branch to exact symbol, not an internal symbol+offset.
    return bool(re.search(r"(?:R_X86_64_\w+\s+"+name+r"(?:-0x4)?\b|\b(?:jmp|call)\s+\w+ <"+name+r">)", body(path,name)))

def cir_has_call(path,name):
    text=path.read_text().split("function @"+name+"(",1)[1].split("}",1)[0]
    return "call u64 @"+name+" " in text

def frameless(path,name):
    asm=body(path,name)
    return not re.search(r"\b(?:push|pop|call)[q]?\s",asm) and "%rsp" not in asm and "%rbp" not in asm

def small_stack():
    resource.setrlimit(resource.RLIMIT_STACK, (256*1024,256*1024))

with tempfile.TemporaryDirectory() as d:
    p=pathlib.Path(d)
    f=p/"tail.c"; f.write_text(source)
    obj=p/"tail.o"; ir=p/"tail.cir"
    for opt in ("-O2","-O3","-O3-aggressive"):
        run(cc,opt,"-c",f,"-o",obj)
        assert own_edge(obj,"sumtail"), (opt,body(obj,"sumtail"))
        run(cc,opt,"--emit-cir",f,"-o",ir)
        assert cir_has_call(ir,"sumtail") and not cir_has_call(ir,"swap"), (opt,ir.read_text())
        assert own_edge(obj,"weak_tail"), opt
        assert own_edge(obj,"non_tail"), opt
        run(cc,opt,"--no-air-loop-vectorize","-fPIE","-c",f,"-o",obj)
        assert frameless(obj,"sumtail"), (opt,body(obj,"sumtail"))
        run(cc,opt,"-fPIE","--emit-cir",f,"-o",ir)
        assert not cir_has_call(ir,"sumtail"), (opt,ir.read_text())
        exe=p/"run"
        fr=p/"run.c";fr.write_text(source+main)
        run(cc,opt,"--no-air-loop-vectorize",fr,"-o",exe)
        assert frameless(exe,"sumtail"), (opt,body(exe,"sumtail"))
        run(exe,preexec_fn=small_stack)
        run(cc,opt,"-fno-optimize-sibling-calls","-fPIE","-c",f,"-o",obj)
        assert own_edge(obj,"sumtail") and own_edge(obj,"swap"), opt
    # A default-visible self edge can be preempted in a shared object.
    so=p/"libtail.so"
    run(cc,"-O3","-fPIC","-shared",f,"-o",so)
    assert own_edge(so,"sumtail") or "sumtail@plt" in body(so,"sumtail")
    probe=p/"probe.c"
    probe.write_text(r"""
#include <dlfcn.h>
typedef unsigned long U;
U sumtail(U n,U a){return 1234+n+a;}
int main(int argc,char **argv){
  void *h=dlopen(argv[1],RTLD_NOW);
  if(!h)return 1;
  U (*real)(U,U)=(U(*)(U,U))dlsym(h,"sumtail");
  return !real||real(7,11)!=1258;
}
""")
    # 1234+(7-1)+(11+7) = 1258; the recursive edge must remain interposable.
    exe=p/"probe"
    run(host,"-rdynamic",probe,"-ldl","-o",exe)
    run(exe,so)
print("self-tail loop conversion: runtime, parallel argument updates and ELF binding passed")
