#!/usr/bin/env python3
"""Check actual native fallthrough, independent semantic oracle and PGO priority."""
import os
import pathlib
import re
import shutil
import subprocess as sp
import sys
import tempfile

cc, host = map(os.path.abspath, sys.argv[1:3])
def run(*args, **kwargs):
    r=sp.run(args, capture_output=True, text=True, **kwargs)
    if r.returncode:raise AssertionError((args,r.returncode,r.stdout,r.stderr))
    return r

source = r"""
extern int left(int), right(int), step(int), twice(void);
extern int ice(void) __attribute__((cold));
int cold_call(int x){if(x)return ice()+11;return right(x)+13;}
int explicit_wins(int x){if(__builtin_expect(!!x,1))return ice()+11;return right(x)+13;}
#if !__has_attribute(hot) || !__has_attribute(cold)
#error missing heat attribute query
#endif
__attribute__((hot)) int pick(int x) {
  if (PRED) return left(x)+11;
  return right(x)+13;
}
int tail(int) __attribute__((cold));
int tail(int x) { return x^3; }
__attribute__((hot,section(".explicit"),aligned(64))) int explicit_fn(int x){return x+1;}
_Static_assert(__builtin_has_attribute(pick,hot) && __builtin_has_attribute(tail,cold),"attr");
_Static_assert(__builtin_expect(3,3)==3,"constant expression");
int nested(int x){
  return !__builtin_expect(step(x),0) && __builtin_expect(step(x+1),1) ? 144 : 83;
}
int effect(int x) {return __builtin_expect(step(x),twice());}
int narrow(int x){return (unsigned char)__builtin_expect(x,0) ? 73:77;}
"""
host_source = r"""
extern int pick(int),tail(int),explicit_fn(int),nested(int),effect(int),narrow(int);
int counter, steps;
int ice(void){return 9;}
int left(int x){return x+18;}
int right(int x){return x+55;}
int step(int x){++steps;return x;}
int twice(void){++counter;return 0;}
int main(void){
  for(int x=-5;x<300;x++){
    int expect=(TRUTH)?left(x)+11:right(x)+13;
    if(pick(x)!=expect||tail(x)!=(x^3)||explicit_fn(x)!=x+1)return 1;
    steps=0;if(nested(x)!=(!x&&x+1?144:83)||steps!=(1+!x))return 2;
    counter=steps=0;if(effect(x)!=x||counter!=1||steps!=1)return 3;
    if(narrow(x)!=((unsigned char)x?73:77))return 4;
  }return 0;
}
"""

def reloc_order(obj):
    s=run("objdump","-dr","--disassemble=pick",str(obj)).stdout
    return re.findall(r"R_X86_64_\w+\s+(left|right)\b", s)

def section(obj, sym):
    for line in run("objdump","-t",str(obj)).stdout.splitlines():
        p=line.split()
        if len(p)>=6 and p[-1]==sym:return p[-3]
    raise AssertionError((obj,sym))

cases=[
    ("__builtin_expect(!!x,1)", "x", "left",900),
    ("__builtin_expect(!!x,0)", "x", "right",100),
    ("!__builtin_expect(!!x,1)", "!x", "right",900),
    ("__builtin_expect_with_probability(!!x,0,0.0)", "x", "left",1000),
    ("__builtin_expect_with_probability(!!x,1,0.0)", "x", "right",0),
    ("__builtin_expect_with_probability(!!x,0,1.0)", "x", "right",0),
    ("__builtin_expect_with_probability(x,0,0.875)", "x", "right",125),
    ("__builtin_expect_with_probability(x,7,0.1)", "x", None,None),
    ("((unsigned char)__builtin_expect(x,0))","(unsigned char)x",None,None),
]
if not all(shutil.which(x) for x in ("objdump","readelf")):sys.exit(77)
with tempfile.TemporaryDirectory() as tmp:
    os.chdir(tmp)
    pathlib.Path("probe.c").write_text(source)
    pathlib.Path("host.c").write_text(host_source)
    for pred, truth, first, weight in cases:
        for tier in ("-O1","-O2","-O3","-O3-aggressive"):
            flags=[tier,f"-DPRED={pred}"]
            run(cc,*flags,"-c","probe.c","-o","probe.o")
            order=reloc_order("probe.o")
            assert set(order)=={"left","right"} and (not first or order[0]==first),(pred,tier,order)
            assert [section("probe.o",s) for s in ("pick","tail","explicit_fn")]==[".text.hot",".text.unlikely",".explicit"]
            run(host,f"-DTRUTH={truth}","host.c","probe.o","-o","test")
            run("./test")
        ir=run(cc,"-O2",f"-DPRED={pred}","--emit-cir","probe.c","-o","-").stdout
        # The hint is local to pick; nested/effect/narrow must not mask this test.
        pick=ir.split("@pick(",1)[-1].split("}",1)[0]
        if weight is not None:assert f"source-p={weight}/1000" in pick,(pred,pick)
        else:assert "source-p=" not in pick,(pred,pick)
    for fn, first in (("cold_call","right"),("explicit_wins","ice")):
        d=run("objdump","-dr","--disassemble="+fn,"probe.o").stdout
        order=re.findall(r"R_X86_64_\w+\s+(ice|right)\b",d)
        assert order[0]==first and len(order)==2,(fn,order)
    pred="-DPRED=__builtin_expect(!!x,0)"
    for tier in ("-O0","-O2"):
        flags=[tier] + (["--no-air-source-heat-hints"] if tier=="-O2" else [])
        run(cc,*flags,pred,"-c","probe.c","-o","off.o")
        assert section("off.o","pick")==section("off.o","tail")==".text"
    run(cc,"-O2",pred,"-ffunction-sections","-c","probe.c","-o","fn.o")
    assert section("fn.o","pick")==".text.pick" and section("fn.o","explicit_fn")==".explicit"
    readelf=run("readelf","-SW","fn.o").stdout
    assert re.search(r"\.explicit\s+PROGBITS[^\n]*\s64\s*$",readelf,re.M),readelf
    for target in ("riscv64","aarch64"):
        for disabled in (False,True):
            cmd=[cc,"-O2","-ffreestanding",f"--target={target}",pred]
            if disabled:cmd+=["--no-air-source-heat-hints"]
            run(*cmd,"-S","probe.c","-o",f"{disabled}.s")
        assert pathlib.Path("True.s").read_bytes()==pathlib.Path("False.s").read_bytes(),target
    for p in ("-0.1","1.01","x*0.1"):
        bad=sp.run([cc,"-O2",f"-DPRED=__builtin_expect_with_probability(x,1,{p})","-c","probe.c","-o","bad.o"],capture_output=True,text=True)
        assert bad.returncode and "probability" in bad.stderr,p
    # A forward-declared multi-block helper with a zero-argument cold call
    # must survive the CIR inliner (not just the AST inliner). The old clone
    # mistook cir_call_alloc(0)'s canonical NULL for failure after splitting
    # the caller's CFG, leaving partially built, empty instruction blocks.
    pathlib.Path("cold-inline.c").write_text("""
extern int ice(void) __attribute__((cold));
static int helper(int x);
int cold_inline(int x){return helper(x)+1;}
static int helper(int x){if(x)goto alt;return x+13;alt:return ice()+11;}
""")
    pathlib.Path("cold-host.c").write_text("""
extern int cold_inline(int);
int calls;
int ice(void){++calls;return 9;}
int main(void){return cold_inline(0)!=14||calls||
 cold_inline(7)!=21||calls!=1;}
""")
    for tier in ("-O2","-O3"):
        for disabled in (False,True):
            flags=[tier]+(["--no-air-source-heat-hints"] if disabled else [])
            run(cc,*flags,"-c","cold-inline.c","-o","cold-inline.o")
            asm=run("objdump","-dr","--disassemble=cold_inline","cold-inline.o").stdout
            assert re.search(r"R_X86_64_\w+\s+ice\b",asm),asm
            run(host,"cold-host.c","cold-inline.o","-o","cold-test")
            run("./cold-test")

    # Train exclusively on the path contradicting the source hint; compare the
    # actual selected native order rather than asserting only a match counter.
    pathlib.Path("train.c").write_text("""
extern int pick(int);
int left(int x){return x+18;}int right(int x){return x+55;}
int step(int x){return x;}int twice(void){return 0;}int ice(void){return 9;}
int main(void){for(int i=1;i<=2000;i++)if(pick(i)!=i+29)return 1;return 0;}
""")
    profile=os.path.abspath("case.prof")
    run(cc,"-O2",pred,f"-fprofile-generate={profile}","-c","probe.c","-o","gen.o")
    run(host,"-c","train.c","-o","train.o")
    run(cc,f"-fprofile-generate={profile}","gen.o","train.o","-o","train")
    run("./train")
    matched=run(cc,"-O2",pred,f"-fprofile-use={profile}","-c","probe.c","-o","use.o",
                env={**os.environ,"AIR_PGO_TRACE":"1"})
    assert "matched=" in matched.stderr,matched.stderr
    assert reloc_order("use.o")==["left","right"],reloc_order("use.o")
    assert section("use.o","pick")!=".text.hot" and section("use.o","tail")==".text.unlikely"
print("source heat: 36 native execution/order checks, O0/veto, ELF sections/alignment, 2 cross targets, invalid probabilities, conflicting real PGO: OK")
