#!/usr/bin/env python3
"""Check typed numeric function-layout settings, precedence and behavior."""
import os
from pathlib import Path
import platform
import subprocess as sp
import sys
from tempfile import TemporaryDirectory

if (platform.system(), platform.machine()) != ("Linux", "x86_64"):
    sys.exit(77)
cc, host = sys.argv[1:]
cc = str(Path(cc).resolve())
source = r"""
__attribute__((noinline)) static unsigned cold(unsigned x) { return x ^ 37u; }
__attribute__((noinline)) static unsigned hot(unsigned x) { return x * 17u + 1u; }
unsigned fixture(unsigned n) {
  unsigned x = 1;
  for (unsigned i = 0; i < n; ++i) x = hot(x);
  return cold(x);
}
"""
oracle = r"""
#include <stdio.h>
unsigned fixture(unsigned);
int main(void) {
  unsigned h = 0;
  for (unsigned n = 0; n < 128; ++n) h = h * 33u + fixture(n);
  printf("%08x\n", h);
}
"""
env = dict(os.environ)
for name in ("AIR_FN_LAYOUT_ALIGN", "AIR_FN_LAYOUT_COLD"):
    env.pop(name, None)
poison = dict(env, AIR_FN_LAYOUT_ALIGN="256", AIR_FN_LAYOUT_COLD="100")
with TemporaryDirectory() as tmp:
    d = Path(tmp)
    src, ref, out, exe = (d / n for n in ("fixture.c", "main.c", "fixture.o", "fixture"))
    src.write_text(source)
    ref.write_text(oracle)
    sp.run([host, "-O2", src, ref, "-o", exe], check=True)
    expected = sp.check_output([exe])
    def asm(*args, environment=env):
        return sp.check_output([cc, "-O2", "-fno-inline", *args, "-S", src, "-o", "-"], env=environment, text=True)
    def native(*args):
        sp.run([cc, "-O2", "-fno-inline", *args, "-c", src, "-o", out], env=env, check=True)
        sp.run([host, out, ref, "-o", exe], check=True)
        assert sp.check_output([exe]) == expected
        return out.read_bytes()
    default = asm("--air-fn-layout")
    assert default == asm("--air-fn-layout", environment=poison)
    assert default == asm("--air-fn-layout", "--air-fn-layout-align=64", "--air-fn-layout-cold=1")
    assert default != asm("--air-fn-layout", "--air-fn-layout-align=128")
    wide = asm("--air-fn-layout", "--air-fn-layout-align=128", "--air-fn-layout-cold=0")
    assert ".p2align 7" in wide and ".text.unlikely" not in wide
    assert wide == asm("--air-fn-layout", "--air-fn-layout-align=16", "--air-fn-layout-cold=100", "--air-fn-layout-align=128", "--air-fn-layout-cold=0")
    split = asm("--air-fn-layout", "--air-fn-layout-cold=100")
    assert ".text.unlikely" in split
    assert asm() == asm("--air-fn-layout", "--air-fn-layout-align=128", "--air-fn-layout-cold=100", "--no-air-fn-layout")
    assert asm("-g") == asm("-g", "--air-fn-layout", "--air-fn-layout-align=128", "--air-fn-layout-cold=100")
    assert asm("-ffunction-sections") == asm("-ffunction-sections", "--air-fn-layout", "--air-fn-layout-align=128", "--air-fn-layout-cold=100")
    for flag in ("--air-fn-layout-align=0", "--air-fn-layout-align=3", "--air-fn-layout-align=8192", "--air-fn-layout-align=", "--air-fn-layout-align=64junk", "--air-fn-layout-cold=-1", "--air-fn-layout-cold=101", "--air-fn-layout-cold=nan", "--air-fn-layout-cold=inf", "--air-fn-layout-cold="):
        failed = sp.run([cc, "-O2", "--air-fn-layout", flag, "-S", src, "-o", "-"], env=env, capture_output=True)
        assert failed.returncode and b"function layout" in failed.stderr, flag
    normal = native()
    assert normal == native("--air-fn-layout-align=128", "--air-fn-layout-cold=100")
    native("--air-fn-layout")
    native("--air-fn-layout", "--air-fn-layout-align=128", "--air-fn-layout-cold=0")
    native("--air-fn-layout", "--air-fn-layout-cold=100")
print("function layout typed policy: defaults, last-wins, invalid inputs, barriers and native oracle passed")
