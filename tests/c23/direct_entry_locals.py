"""Opt-in direct read-only entry locals: preserve value conversions and barriers."""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

cc = Path(sys.argv[1]).resolve()
reference = sys.argv[2] if len(sys.argv) > 2 else "gcc"
source = r"""
extern int printf(const char *, ...);
static int calls;
__attribute__((noinline)) static unsigned read_once(unsigned x) {
  ++calls;
  return x ^ 0x1234;
}
__attribute__((noinline)) static unsigned positive(unsigned x, int b, unsigned *p) {
  unsigned char narrow = x;
  _Bool truth = x;
  const unsigned a = narrow + truth;
  unsigned r = read_once(a);
  unsigned q = b ? r : a;
  unsigned *const ptr = p;
  return q + *ptr + narrow + truth + a + r;
}
__attribute__((noinline)) static unsigned negative(unsigned x) {
  unsigned mutate = x, address = x + 3;
  volatile unsigned vol = x;
  _Atomic unsigned atom = x ^ 4;
  unsigned *p = &address;
  mutate++;
  *p += 9;
  return mutate + address + vol + atom;
}
__attribute__((noinline)) static unsigned after_goto(unsigned x) {
  unsigned y = x + 5;
  if (x & 1) goto tail;
  { const unsigned y = x + 99; x += y; }
tail:
  return y + x;
}
__attribute__((noinline)) static unsigned initializer_boundary(unsigned x) {
  unsigned y = ({ unsigned t = x; t + 6; });
  unsigned z = y + 1;
  return z + y;
}
__attribute__((noinline)) static unsigned dispatch(unsigned x) {
  unsigned y = x + 13;
  void *label = (x & 1) ? &&odd : &&even;
  goto *label;
odd: return y + 1;
even: return y + 2;
}
__attribute__((noinline)) static double floating(unsigned x) {
  float a = (float)x / 7.0f;
  double b = a + 0.125;
  return b + (double)a;
}
int main(void) {
  unsigned p = 44, checksum = 0;
  for (unsigned x=0; x<300; ++x) {
    checksum += positive(x*31u,x&1,&p) + negative(x) +
      after_goto(x) + initializer_boundary(x) + dispatch(x);
    checksum += (unsigned)(floating(x) * 1024.0);
  }
  printf("%u %d\n",checksum,calls);
  return calls != 300;
}
"""

def env(census=False):
    return dict(os.environ, AIR_MEM_ORIGIN_CENSUS=str(int(census)))

def flags(on):
    return ["--air-direct-locals" if on else "--no-air-direct-locals"]

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    src = root / "probe.c"
    src.write_text(source)
    gcc = root / "gcc"
    subprocess.run([reference, "-std=gnu2x", "-O2", src, "-o", gcc], check=True)
    expected = subprocess.check_output([gcc])
    for tier in ("-O0", "-O1", "-O2", "-O3"):
        objects = []
        for enabled in (False, True):
            obj = root / f"{tier}-{enabled}.o"
            out = root / f"{tier}-{enabled}"
            result = subprocess.run([cc, "-std=gnu2x", tier, *flags(enabled), "-c", src, "-o", obj],
                                    env=env(True), check=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            match = re.search(r"locals_direct=(\d+)", result.stderr)
            assert match is not None, result.stderr
            accepted = int(match[1])
            assert (accepted > 0) == (enabled and tier != "-O0"), (tier, accepted)
            subprocess.run([cc, obj, "-o", out], env=env(), check=True)
            assert subprocess.check_output([out]) == expected, (tier, enabled)
            objects.append(obj.read_bytes())
        if tier == "-O0":
            assert objects[0] == objects[1], "feature is not inert at -O0"
    # Verify the exact representation before backend mem2reg can hide it.
    clean = root / "cir.c"
    clean.write_text("""
unsigned f(unsigned x){ unsigned a=x+7,b=a*3; return a+b; }
unsigned g(unsigned x){ unsigned a=x+1; unsigned *p=&a; *p+=2; return a; }
""")
    def dump(enabled, disable_all=False):
        opts = flags(enabled) + (["--no-air-direct-scalar"] if disable_all else [])
        return subprocess.check_output(
            [cc, "-O2", *opts, "--emit-cir", clean, "-o", "-"], env=env(), text=True)
    def counts(text, name):
        body = re.search(r"function @" + name + r"\([^}]+}", text)[0]
        return tuple(len(re.findall(p, body, re.M)) for p in
                     (r" = local ", r" = load ", r"^  store "))
    before, after = dump(False), dump(True)
    assert counts(before, "f") == (2, 3, 2)
    assert counts(after, "f") == (0, 0, 0)
    # Address-taken object must survive, even when its private pointer local
    # itself is scalarized. A blanket removal of both is incorrect.
    assert counts(before, "g") == (2, 3, 3)
    assert counts(after, "g") == (1, 2, 2)
    assert dump(False, True) == dump(True, True)
    # Explicit aggressive mode is the default enable; a typed veto keeps
    # the original representation. Ordinary O3 remains off by default.
    def cir_mode(*opts):
        return subprocess.check_output([cc,*opts,"--emit-cir",clean,"-o","-"],env=env(),text=True)
    assert counts(cir_mode("-O3-aggressive"),"f") == (0,0,0)
    assert counts(cir_mode("--air-tier3","--no-air-direct-locals"),"f") == (2,3,2)
    assert counts(cir_mode("-O3"),"f") == (2,3,2)
    print("direct entry locals: GCC outputs match O0/O1/O2/O3; explicit aggressive default and typed disable guards pass")
