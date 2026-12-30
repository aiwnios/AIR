"""Canonical SSA signed interval guards and observable-path vetoes."""
from pathlib import Path
import os
import re
import subprocess as sp
import sys
import tempfile

cc = Path(sys.argv[1]).resolve()
gcc = sys.argv[2] if len(sys.argv)>2 else "gcc"

unit = r"""#include <stdint.h>
extern void slow(long *);
extern long effect(long);
__attribute__((noinline)) void both(long *n,long v){
    long x=*n;
    if(x<100 && x>=0) *n=x+v; else slow(n);
}
__attribute__((noinline)) void reverse(long *n,long v){
    long x=*n;
    if(x>=0 && x<100) *n=x+v; else slow(n);
}
__attribute__((noinline)) long upper_eq(long x){
    if(x<=0 && x>=0)return 13;
    return 17;
}
__attribute__((noinline)) long upper_max(long x){
    if(x<=INT64_MAX && x>-1)return 13;
    return 17;
}
__attribute__((noinline)) long neg_limit(long x){
    if(x<-10 && x>=0)return 13;
    return 17;
}
__attribute__((noinline)) long different(long x,long y){
    if(x<100 && y>=0)return 13;
    return 17;
}
__attribute__((noinline)) long effect_path(long x){
    if(x<100 && (effect(x),x>=0))return 13;
    return 17;
}
__attribute__((noinline)) long volatile_path(volatile long *p){
    if(*p<100 && *p>=0)return 13;
    return 17;
}
__attribute__((noinline)) long phi_path(long x){
    long z=31;
    if(x<100){
        z=71;
        if(x>=0)return 13;
    }
    return z;
}
"""
driver = r"""#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
extern void both(long *,long),reverse(long *,long);
extern long upper_eq(long),upper_max(long),neg_limit(long);
extern long different(long,long),effect_path(long),volatile_path(volatile long *),phi_path(long);
static uint64_t state=17;
void slow(long *p){*p = -13;state=state*37+7;}
long effect(long x){state=state*31+(uint64_t)x;return x;}
int main(void){
    static const long in[]={INT64_MIN,-1000,-100,-10,-1,0,1,7,99,100,101,INT64_MAX};
    for(size_t i=0;i<sizeof in/sizeof*in;i++){
        long a=in[i],b=a;
        both(&a,13);reverse(&b,13);
        long e=effect_path(in[i]),vol=volatile_path(&a),phi=phi_path(in[i]);
        printf("%ld %ld %ld %ld %ld %ld %ld %ld %ld %016" PRIx64 "\n",
               a,b,upper_eq(in[i]),upper_max(in[i]),neg_limit(in[i]),
               different(in[i],in[sizeof in/sizeof*in-1-i]),e,vol,phi,state);
    }
}
"""
with tempfile.TemporaryDirectory() as td:
    d = Path(td)
    (d / "unit.c").write_text(unit)
    (d / "main.c").write_text(driver)

    def run(*cmd, env=None):
        return sp.check_output(cmd, cwd=d, env=env, stderr=sp.PIPE, text=True)

    def symbols(path):
        result = {}
        for line in run("nm", "-S", "--defined-only", path).splitlines():
            fields = line.split()
            if len(fields) == 4 and fields[2] == "T":
                result[fields[3]] = (int(fields[0],16), int(fields[1],16))
        run("objcopy", "-O", "binary", "--only-section=.text", path, "text.bin")
        text = (d / "text.bin").read_bytes()
        return {name: text[off:off+size] for name, (off,size) in result.items()}

    run(gcc, "-O2", "unit.c", "main.c", "-o", "reference")
    want = run("./reference")
    for opt in ("-O2", "-O3"):
        for dbg in ("-g", "-g0"):
            out = {}
            env = dict(os.environ)
            env.pop("AIR_SSA_INTERVAL_GUARD_TRIAL", None)
            env.pop("AIR_SSA_INTERVAL_GUARD_TRACE", None)
            for on in (False,True):
                if on:
                    env.update(AIR_SSA_INTERVAL_GUARD_TRIAL="1", AIR_SSA_INTERVAL_GUARD_TRACE="1")
                p = sp.run([str(cc),opt,dbg,"-fno-omit-frame-pointer","-c","unit.c",
                            "-o","unit.o"],cwd=d,env=env,capture_output=True,text=True,check=True)
                if on:
                    assert "SSA_INTERVAL_GUARDS hits=" in p.stderr, (opt,dbg)
                out[on] = symbols("unit.o")
                run(gcc, "main.c", "unit.o", "-o", "test")
                assert run("./test") == want, (opt,dbg,on)
            for name in ("both","reverse","upper_eq"):
                # Canonical range-check combining is enabled by default too, so
                # both modes collapse the double-ended guard to <=1 branch.
                assert len(out[True][name]) <= 64 and len(out[False][name]) <= 64, (name,opt,dbg,len(out[True][name]),len(out[False][name]))
            for name in ("neg_limit","different","effect_path","volatile_path","phi_path"):
                assert out[True][name] == out[False][name], (name,opt,dbg)
    print("Signed interval guard collapse and GCC oracle passed.")
