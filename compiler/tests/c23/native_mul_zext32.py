"""A low-word multiply may zero-fill its result, but not a shared product."""
from pathlib import Path
import platform
import re
import shutil
import subprocess as sp
import sys
import tempfile

if platform.system() != "Linux" or platform.machine() not in ("x86_64", "amd64"):
    sys.exit(77)
dump = shutil.which("objdump")
if not dump:
    sys.exit(77)
aircc, hostcc = sys.argv[1:]

units = r"""
typedef unsigned long long ull;
ull low_mul(ull a, ull b) { return (unsigned)(a*b); }
ull low_imm(ull a) { return (unsigned)(a*0x1234567ULL); }
ull low_short_imm(ull a) { return (unsigned)(a*13ULL); }
ull low_big_imm(ull a) { return (unsigned)(a*0x2468ace080000001ULL); }
long long signed_low(ull a, ull b) { return (int)(a*b); }
ull full_mul(ull a, ull b) { return a*b; }
ull kept_store(ull a, ull b, volatile ull *p) {
  ull x=a*b;
  *p=x;
  return (unsigned)x;
}
ull kept_earlier(ull a, ull b, volatile ull *p) {
  ull x=a*b;
  *p=x>>33;
  return (unsigned)x;
}
"""

oracle = r"""
#include <stdint.h>
typedef unsigned long long ull;
ull low_mul(ull,ull), low_imm(ull), low_short_imm(ull), low_big_imm(ull), full_mul(ull,ull);
ull kept_store(ull,ull,volatile ull *), kept_earlier(ull,ull,volatile ull *);
long long signed_low(ull,ull);
static int one(ull a,ull b) {
  ull p=a*b;
  uint32_t lo=(uint32_t)p;
  long long sx=lo<=INT32_MAX ? (long long)lo : (long long)lo-4294967296LL;
  volatile ull saved;
  if (low_mul(a,b)!=lo || low_imm(a)!=(uint32_t)(a*0x1234567ULL) ||
      low_short_imm(a)!=(uint32_t)(a*13ULL) || low_big_imm(a)!=(uint32_t)(a*0x2468ace080000001ULL)) return 1;
  if (signed_low(a,b)!=sx || full_mul(a,b)!=p) return 2;
  if (kept_store(a,b,&saved)!=lo || saved!=p) return 3;
  if (kept_earlier(a,b,&saved)!=lo || saved!=(p>>33)) return 4;
  return 0;
}
int main(void) {
  static const ull edge[]={0,1,2,127,128,255,256,0x7fffffff,0x80000000,0xffffffff,
                           0x100000000,0x8000000000000000ULL,0xffffffffffffffffULL};
  ull s=0x9a8b7c6d5e4f3210ULL, t=0x37a0d26c5f8eb194ULL;
  for (unsigned i=0;i<sizeof(edge)/sizeof(edge[0]);i++)
    for (unsigned j=0;j<sizeof(edge)/sizeof(edge[0]);j++)
      if (one(edge[i],edge[j])) return 1;
  for (unsigned i=0;i<65536;i++) {
    s=s*6364136223846793005ULL+1;
    t^=t>>12; t^=t<<25; t^=t>>27;
    if (one(s,t)) return 2;
  }
  return 0;
}
"""


def run(*args):
    return sp.check_output(args, stderr=sp.PIPE, timeout=30, text=True)


with tempfile.TemporaryDirectory(prefix="air-mul-zext32-") as tmp:
    w = Path(tmp)
    code, host, obj, exe = (w / n for n in ("units.c", "oracle.c", "units.o", "run"))
    code.write_text(units)
    host.write_text(oracle)
    for opt in ("-O0", "-O2", "-O3"):
        run(aircc, opt, "-c", code, "-o", obj)
        run(hostcc, "-O2", host, obj, "-o", exe)
        run(exe)
        if opt == "-O0":
            continue
        for fn in ("low_mul", "low_imm", "low_short_imm", "low_big_imm",
                   "signed_low", "full_mul", "kept_store", "kept_earlier"):
            asm = run(dump, "-d", "-Mintel", f"--disassemble={fn}", obj)
            ops = re.findall(r"\bimul\s+(\w+),", asm)
            is32 = r"(?:e[a-z]{2}|r(?:[89]|1[0-5])d)"
            is64 = r"(?:r[a-z]{2}|r(?:[89]|1[0-5]))"
            expected = is32 if fn.startswith("low_") else is64
            assert ops and all(re.fullmatch(expected, op) for op in ops), (opt, fn, asm)
            if fn == "signed_low":
                assert re.search(r"\bmovsxd\b", asm), (opt, fn, asm)

print("65,705 edge/random operand pairs at -O0/-O2/-O3; x64 IMUL width and full-product guards")
