#!/usr/bin/env python3
"""Exercise private direct effects and preemptible/unknown call boundaries."""
import os
import pathlib
import platform
import re
import shutil
import subprocess as sp
import sys
import tempfile

def main():
    if platform.system() != "Linux" or platform.machine() != "x86_64" or not shutil.which("gcc"):
        return 77
    aircc = sys.argv[1]
    fixture = pathlib.Path(__file__).with_name("callee_effects_fixture.c")
    with tempfile.TemporaryDirectory() as td:
        d=pathlib.Path(td)
        ref=d/"ref"
        sp.run(["gcc","-O2",str(fixture),"-o",str(ref)],check=True)
        expect=sp.check_output([ref])
        # External default-visible call is deliberately interposable.
        lib=d/"lib.c"
        lib.write_text("""
int global;
__attribute__((noinline)) int writer(int x) { global=x; return x+1; }
__attribute__((noinline)) static int wrap(int x) { return writer(x); }
int invoke(int x) {
  global=3; int a=global; int b=wrap(x); return a*1000+b*10+global;
}
""")
        pre=d/"pre.c"
        pre.write_text("extern int global; int writer(int x) {global=x+7; return x+19;}\n")
        mainc=d/"main.c"
        mainc.write_text('#include <stdio.h>\nextern int invoke(int); int main(void) {printf("%d\\n",invoke(5));}\n')
        so=d/"libeffect.so"
        preload=d/"pre.so"
        sp.run(["gcc","-shared","-fPIC",str(pre),"-o",str(preload)],check=True)
        for opt in ("-O2","-O3"):
            out=d/"air"
            env=dict(os.environ,AIR_EFFECT_TRACE="1")
            res=sp.run([aircc,opt,str(fixture),"-o",str(out)],env=env,check=True,capture_output=True)
            effects=re.search(rb"readonly_callees=(\d+)/\d+ frame_readonly=(\d+)",res.stderr)
            assert effects and int(effects[2])>int(effects[1]),res.stderr
            assert sp.check_output([out])==expect
            sp.run([aircc,opt,"-shared","-fPIC",str(lib),"-o",str(so)],check=True)
            exe=d/"invoke"
            sp.run(["gcc",str(mainc),"-L"+str(d),"-leffect","-Wl,-rpath,"+str(d),"-o",str(exe)],check=True)
            assert sp.check_output([exe]).strip()==b"3065"
            assert sp.check_output([exe],env=dict(os.environ,LD_PRELOAD=str(preload))).strip()==b"3252"
    print("callee_effects: PASS")
    return 0
if __name__=="__main__":
    sys.exit(main())
