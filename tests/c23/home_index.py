#!/usr/bin/env python3
"""Exercise large C home stacks, sorted batches, inline rollback and captured misses."""
import argparse
import os
from pathlib import Path
import subprocess as sp
import tempfile

def body(n):
    lines = ["  unsigned sum = x;"]
    lines += [f"  unsigned v{i} = x ^ {i * 73 + 1}u;" for i in range(n)]
    lines += [
        "  { unsigned r=outer_helper(x + 1, &sum); sum ^= r; }",
        "  { unsigned x = sum ^ 0x9e3779b9u; { unsigned r=outer_helper(x, &sum); sum ^= r; } }",
        "  for(unsigned j=0;j<3;j++){unsigned r=outer_helper(x+j, &sum); sum ^= r;}",
        "  { unsigned r=({ unsigned x = sum + 13; x ^ outer_helper(x, &sum); }); sum ^= r; }",
        "  if(x&1) { unsigned vla[(x&7)+1]; vla[0]=sum; sum+=vla[0]>>2; }",
    ]
    lines += [f"  sum = sum * 33u + v{i} * {2*i+1}u;" for i in range(n)]
    lines += ["  return sum ^ x;"]
    return "\n".join(lines)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cc")
    parser.add_argument("gcc")
    parser.add_argument("--reference-fe")
    a=parser.parse_args()
    sizes=(0,24,58,62,64,120,127,128,255,260)
    src = r'''
#include <stdio.h>
static inline __attribute__((always_inline)) unsigned inner_helper(unsigned x, unsigned *p) {
  unsigned *home=&x;
  *home += *p;
  { unsigned x=*home+3; *p=x; }
  return *home ^ *p;
}
static inline __attribute__((always_inline)) unsigned outer_helper(unsigned x, unsigned *p) {
  unsigned y=inner_helper(x,p);
  return y ^ inner_helper(x+7,p);
}
static inline __attribute__((always_inline)) unsigned batch_helper(unsigned x) {
  unsigned b0=x+1u;
  unsigned b1=x+2u;
  unsigned b2=x+3u;
  unsigned b3=x+4u;
  unsigned b4=x+5u;
  unsigned b5=x+6u;
  unsigned b6=x+7u;
  unsigned b7=x+8u;
  unsigned b8=x+9u;
  unsigned b9=x+10u;
  unsigned b10=x+11u;
  unsigned b11=x+12u;
  return b0+b1+b2+b3+b4+b5+b6+b7+b8+b9+b10+b11;
}
static inline __attribute__((always_inline)) unsigned no_reads(unsigned unused) { return 73u; }
'''
    for n in sizes:
        src += f"\nunsigned case_{n}(unsigned x) {{\n{body(n)}\n}}\n"
    # Give a dedicated caller enough inline budget for the 13-binding
    # appended batch, and put the no-lookup helper ahead of it to exercise
    # dropping pending entries on rollback.
    src += "\nunsigned batch_case(unsigned x) {\n  unsigned sum=x;\n"
    src += "\n".join(f"  unsigned v{i}=x+{i};" for i in range(120))+"\n"
    src += "  sum ^= no_reads(x); sum ^= batch_helper(sum); sum += batch_helper(x);\n"
    src += "\n".join(f"  sum ^= v{i}*{2*i+1}u;" for i in range(120))+"\n"
    src += "  return sum;\n}\n"
    # Inner body has its own large CL and must get an actual index miss
    # for the captured parent local, which is not an ordinary local home.
    src += "\nunsigned capture(unsigned x) {\n  unsigned captured=x;\n"
    src += "  unsigned nested(unsigned x) {\n"
    src += "\n".join(f"    unsigned local{i}=x+{i};" for i in range(130))+"\n"
    src += "    captured += local0 ^ local129;\n    return captured+local17;\n  }\n"
    src += "  unsigned a=nested(x ^ 9); unsigned b=nested(x ^ 31); return a+b+captured;\n}\n"
    src += "\nint main(void) { unsigned seed=1;\n  for(unsigned i=0;i<64;i++){seed=seed*1664525u+1013904223u;\n"
    src += "\n".join(f'    printf("%u\\n",case_{n}(seed));' for n in sizes)
    src += '\n    printf("%u\\n",batch_case(seed));\n    printf("%u\\n",capture(seed));\n  }\n  return 0;\n}\n'
    with tempfile.TemporaryDirectory(prefix="air-home-index-") as temp:
        t=Path(temp);s=t/"home.c";s.write_text(src)
        env=dict(os.environ,SOURCE_DATE_EPOCH="0")
        def compile_c(cc,flags,output,env=env):
            result=sp.run([cc,"-std=gnu23",*flags,str(s),"-o",str(output)],env=env,capture_output=True,check=True)
            return result.stderr
        compile_c(a.gcc,["-O0"],t/"gcc")
        reference=sp.check_output([t/"gcc"])
        assert len(reference.splitlines())==64*(len(sizes)+2)
        for tier in ("-O0","-O1","-O2","-O3"):
            for extra in ([],["-fno-inline"]):
                flags=[tier,*extra]
                cir=t/"home.cir"
                for mode,name in ((["--emit-cir"],"home.cir"),(["-c"],"home.o")):
                    product=t/name
                    diag=compile_c(a.cc,[*flags,*mode],product)
                    expected=product.read_bytes()
                    if a.reference_fe:
                        d=compile_c(a.cc,[*flags,*mode],product,dict(env,AIRC23_FE=a.reference_fe))
                        assert expected==product.read_bytes() and diag==d,(tier,extra,mode)
                text=cir.read_text()
                # These are mandatory inline calls, regardless of ordinary
                # inline option. Repeated helper bodies populate/roll back
                # the same Var identities in the large caller context.
                # Check actual named call operands in large caller bodies.
                import re
                for n in sizes:
                    f=re.search(r"^function @case_"+str(n)+r"\([^{}]*\{\n(.*?)^\}",text,re.M|re.S)
                    assert f,(tier,n)
                    assert all("@"+name not in f[1] for name in ("outer_helper","inner_helper")),(tier,n,f[1])
                f=re.search(r"^function @batch_case\([^{}]*\{\n(.*?)^\}",text,re.M|re.S)
                assert f and "@batch_helper" not in f[1] and "@no_reads" not in f[1],(tier,extra)
                compile_c(a.cc,flags,t/"air")
                assert sp.check_output([t/"air"])==reference,(tier,extra)
        print(f"home index: {64*(len(sizes)+2)*8} GCC-matched result rows; 8 tiers/inline modes")
if __name__=="__main__":
    main()
