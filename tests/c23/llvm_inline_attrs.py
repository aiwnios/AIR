#!/usr/bin/env python3
"""Source attribute retention in the AIR LLVM scalar pilot only."""
import os,platform,re,shutil,subprocess as sp,sys,tempfile
from pathlib import Path
air=str(Path(sys.argv[1]).resolve()); stock=str(Path(sys.argv[2]).resolve()) if len(sys.argv)>2 else None
clang=shutil.which("clang");gcc=shutil.which("gcc");opt=shutil.which("opt")
objdump=shutil.which("objdump")
if platform.system()!="Linux" or platform.machine()!="x86_64" or not all((clang,gcc,opt,objdump)):
    sys.exit(77)
src=r"""
unsigned always_leaf(unsigned) __attribute__((always_inline));
unsigned always_leaf(unsigned x){return x*17u+37u;}
unsigned always_caller(unsigned x){return always_leaf(x)+11u;}
unsigned never_leaf(unsigned) __attribute__((noinline));
unsigned never_leaf(unsigned x){return x*19u+71u;}
unsigned never_caller(unsigned x){return never_leaf(x)+7u;}
static __attribute__((noinline)) unsigned local_never(unsigned x){return x*23u+43u;}
unsigned local_caller(unsigned x){return local_never(x)+13u;}
static inline __attribute__((always_inline)) unsigned local_always(unsigned x){return x*29u+47u;}
unsigned local_always_caller(unsigned x){return local_always(x)+17u;}
unsigned plain(unsigned x){return x+1;}
"""
host=r"""
#include <stdio.h>
unsigned always_leaf(unsigned),always_caller(unsigned),never_leaf(unsigned),never_caller(unsigned);
unsigned local_caller(unsigned),local_always_caller(unsigned),plain(unsigned);
int main(void){
    unsigned x=0x9e3779b9u,d=0;
    for(unsigned i=0;i<4096;i++){
      x=x*1664525u+1013904223u;
      unsigned a=always_caller(x),b=never_caller(x),c=local_caller(x),e=local_always_caller(x);
      if(a!=x*17u+48u||b!=x*19u+78u||c!=x*23u+56u||e!=x*29u+64u||plain(x)!=x+1u||
         always_leaf(x)!=x*17u+37u||never_leaf(x)!=x*19u+71u)return 1;
      d=d*31u+a+b+c+e;
    }
    printf("%08x\n",d);return 0;
}
"""
negative={
    "declaration-always":"extern int ext(int) __attribute__((always_inline)); int f(int x){return ext(x);}",
    "declaration-never":"extern int ext(int) __attribute__((noinline)); int f(int x){return ext(x);}",
    "contradictory":"__attribute__((always_inline,noinline)) int f(int x){return x+1;}",
    "redeclaration_conflict":"int f(int) __attribute__((always_inline)); __attribute__((noinline)) int f(int x){return x+1;}",
    "derived_pointer_attr":"typedef int (*F)(int) __attribute__((noinline)); int f(void){return 1;}",
    "noipa":"__attribute__((noipa)) int f(int x){return x+1;}",
    "retain":"__attribute__((retain)) int f(int x){return x+1;}",
    "returns_twice":"__attribute__((returns_twice)) int f(void){return 1;}",
    "alias_policy":'''extern unsigned p(unsigned) __asm__("same") __attribute__((noinline));
      extern unsigned q(unsigned) __asm__("same");
      unsigned q(unsigned x){return x+1;} unsigned f(unsigned x){return p(x);}''',
}
with tempfile.TemporaryDirectory(prefix="air-llvm-inline-attrs-") as tmp:
    d=Path(tmp);(d/"src.c").write_text(src);(d/"host.c").write_text(host)
    def run(*cmd,fail=False):
        r=sp.run(cmd,cwd=d,capture_output=True,text=True,timeout=60)
        if bool(r.returncode)!=fail:raise AssertionError((cmd,r.returncode,r.stdout,r.stderr))
        return r.stdout
    def header(ir,name):
        return next(line for line in ir.splitlines() if line.startswith("define ") and re.search(r'@(?:"'+name+r'"|'+name+r')\(',line))
    def has_call(asm,symbol):
        return bool(re.search(r'\b(?:callq?|jmpq?)\b[^\n]*<'+symbol+r'(?:@plt|\+0x[0-9a-f]+)?>',asm))
    run(gcc,"-O2","src.c","host.c","-o","ref-gcc");expect=run("./ref-gcc")
    run(clang,"-O2","src.c","host.c","-o","ref-clang"); assert run("./ref-clang")==expect
    run(gcc,"-O2","-c","host.c","-o","host.o")
    checks=0
    for level in ("0","2","3"):
        optflag="-O"+level
        run(air,optflag,"-emit-llvm","-S","src.c","-o","out.ll")
        ir=(d/"out.ll").read_text()
        assert " alwaysinline " in header(ir,"always_leaf")
        assert " noinline " in header(ir,"never_leaf")
        assert " noinline " in header(ir,"local_never")
        assert "alwaysinline" not in header(ir,"plain") and "noinline" not in header(ir,"plain")
        # A source inline helper can already be inlined by CIR; if retained,
        # its definition must carry alwaysinline. No inference from name.
        if re.search(r'(?m)^define [^\n]*@local_always\(',ir):
            assert " alwaysinline " in header(ir,"local_always")
        run(opt,"-passes=verify","-disable-output","out.ll")
        # Force LLVM's always-inliner explicitly at all tiers, then inspect
        # actual calls in optimized IR. noinline must survive the pass.
        run(opt,"-passes=always-inline","-S","out.ll","-o","inlined.ll")
        text=(d/"inlined.ll").read_text()
        always_body=re.search(r'(?ms)^define [^\n]*@always_caller\([^\n]*\{(.*?)^\}',text).group(1)
        never_body=re.search(r'(?ms)^define [^\n]*@never_caller\([^\n]*\{(.*?)^\}',text).group(1)
        assert not re.search(r'\bcall\b[^\n]*@always_leaf\(',always_body),always_body
        assert re.search(r'\bcall\b[^\n]*@never_leaf\(',never_body),never_body
        run(clang,optflag,"-c","out.ll","-o","out.o")
        run(gcc,"host.o","out.o","-o","linked")
        assert run("./linked")==expect
        if level!="0":
            # Strictly inspect final native body; noinline call (or tail
            # branch) remains while alwaysinline was actually applied.
            asm=run(objdump,"-d","--disassemble=always_caller","linked")
            assert not has_call(asm,"always_leaf"),asm
            asm=run(objdump,"-d","--disassemble=never_caller","linked")
            assert has_call(asm,"never_leaf"),asm
        run(air,optflag,"-emit-llvm","-c","src.c","-o","out.bc")
        run(clang,optflag,"-c","out.bc","-o","bc.o")
        run(gcc,"host.o","bc.o","-o","linked")
        assert run("./linked")==expect
        checks+=2
        if stock:
            # Native attr parsing remains unchanged.
            (d/"plain.c").write_text("unsigned plain(unsigned x){return x+1;}\n")
            for name in ("src.c","plain.c"):
                run(stock,optflag,"-c",name,"-o","stock.o")
                run(air,optflag,"-c",name,"-o","candidate.o")
                assert (d/"stock.o").read_bytes()==(d/"candidate.o").read_bytes()
        print("O"+level,"attr text, optimizer, linked IR and bitcode matched")
    for name,source in negative.items():
        p=d/(name+".c");p.write_text(source)
        (d/"reject.ll").unlink(missing_ok=True)
        run(air,"-O2","-emit-llvm","-S",str(p),"-o","reject.ll",fail=True)
        assert not (d/"reject.ll").exists(),name
        print("rejected",name)
    if shutil.which("ld.lld"):
        for lto in ("thin","full"):
            run(air,"-O2","-emit-llvm","-c","-flto="+lto,"src.c","-o","lto.bc")
            run(clang,"-fuse-ld=lld","-flto="+lto,"-O2","host.o","lto.bc","-o","linked")
            assert run("./linked")==expect
            assert not has_call(run(objdump,"-d","--disassemble=always_caller","linked"),"always_leaf")
            assert has_call(run(objdump,"-d","--disassemble=never_caller","linked"),"never_leaf")
            checks+=1
    print(checks,"matched linked controls")
