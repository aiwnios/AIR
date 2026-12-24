"""Retain each native C23 volatile access while independent slot SSA works."""
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

CC = Path(sys.argv[1]).resolve()
OBJDUMP = shutil.which("objdump")
if not OBJDUMP:
    sys.exit(77)

SOURCE = r"""
typedef unsigned char u8;
typedef signed short s16;
typedef unsigned int u32;
typedef unsigned long u64;
#define MEM(name,type,num) \
type name(volatile type *p) { *p=(num); (void)*p; return *p; }
MEM(vb,u8,0x93)
MEM(vw,s16,-2304)
MEM(vd,u32,0xdeddbacc)
MEM(vq,u64,0xfedcba9876543210UL)
MEM(vf,float,-1.25f)
MEM(vg,double,2.5)
int pure_across(int x, volatile u32 *p) {
  int k;
  if (x==4) k=63; else k=63;
  (void)*p;
  *p=17;
  if (k==63) return x+1;
  return x-123;
}
int opaque_control(volatile int *p, int x) {
  int q=0;
  if(x) q=*p;
  else *p=21;
  __asm__ volatile("":::"memory");
  return q+*p;
}
int atomic_scope(volatile _Atomic(unsigned) *p, unsigned x) {
  *p=x;
  return *p;
}
int main(void) {
  volatile u8 a=0;
  volatile s16 b=0;
  volatile u32 c=0;
  volatile u64 d=0;
  volatile float e=0;
  volatile double f=0;
  volatile _Atomic(unsigned) atom=0;
  volatile int k=7;
  if(vb(&a)!=0x93||a!=0x93||vw(&b)!=-2304||b!=-2304||
     vd(&c)!=0xdeddbacc||c!=0xdeddbacc||vq(&d)!=0xfedcba9876543210UL||d!=0xfedcba9876543210UL||
     vf(&e)!=-1.25f||e!=-1.25f||vg(&f)!=2.5||f!=2.5||
     pure_across(4,&c)!=5||c!=17||pure_across(7,&c)!=8||c!=17||
     opaque_control(&k,1)!=14||opaque_control(&k,0)!=21||atomic_scope(&atom,908)!=908||atom!=908)
    return 1;
  return 0;
}
"""


def run(*cmd):
    r = sp.run(cmd, check=False, capture_output=True, text=True, timeout=30)
    if r.returncode:
        raise AssertionError((cmd, r.returncode, r.stdout, r.stderr))
    return r.stdout


def check_widths(disasm):
    for name, width in [("vb", "BYTE"), ("vw", "WORD"), ("vd", "DWORD"),
                        ("vq", "QWORD"), ("vf", "DWORD"), ("vg", "QWORD")]:
        block = re.search(rf"<{name}>:\n(.*?)(?:\n\n|\Z)", disasm, re.S)
        if not block:
            raise AssertionError(f"missing {name} in machine code")
        effects = []
        for line in block[1].splitlines():
            ins = line.split("\t")[-1].split(None, 1)
            if len(ins) < 2 or not ins[0].startswith(("mov", "vmov")):
                continue
            args = ins[1].split(",")
            for idx, arg in enumerate(args):
                mem = re.fullmatch(r"\s*(\w+) PTR \[([^\]]+)\]\s*", arg)
                if mem and mem[2].strip() not in ("rip", "rbp", "rsp") and not mem[2].startswith(
                        ("rip+", "rip-", "rbp+", "rbp-", "rsp+", "rsp-")):
                    effects.append(("write" if idx == 0 else "read", mem[1]))
        want = [(kind, width) for kind in ("write", "read", "read")]
        if effects != want:
            raise AssertionError((name, effects, want, block[0]))


with tempfile.TemporaryDirectory(prefix="air-c23-volatile-") as tmp:
    wd=Path(tmp)
    src, obj, exe, asm=(wd/name for name in ("probe.c","probe.o","probe","probe.s"))
    src.write_text(SOURCE)
    opts=("-fno-asynchronous-unwind-tables",)
    for level in ("-O0", "-O2"):
        for assembler in ("-fno-integrated-as", "-fintegrated-as"):
            run(CC, level, assembler, *opts, "-c", src, "-o", obj)
            check_widths(run(OBJDUMP, "-d", "-Mintel", obj))
            run(CC, obj, "-o", exe)
            run(exe)
    for ssa in ("--air-global-ssa", "--no-air-global-ssa"):
        # Isolate SSA from the competing extended CFG pass. The unmodified
        # default pipeline's volatile access widths and results are checked above.
        run(CC, "-O2", *opts, "--no-air-cfg-thread", ssa, "-fverbose-asm", "-S", src, "-o", asm)
        code=asm.read_text()
        match=re.search(r"AIR SSA pure_across: slots=(\d+) folds=(\d+) dead=(\d+)",code)
        if ssa=="--air-global-ssa":
            if not match or int(match[1])<1 or int(match[2])+int(match[3])<1:
                raise AssertionError("independent scalar-slot optimization was not observed")
            if "AIR SSA atomic_scope:" in code or "AIR SSA opaque_control:" in code:
                raise AssertionError("the atomic/raw-asm negative controls were admitted")
        elif match:
            raise AssertionError("explicit SSA-off still reports SSA")
print("volatile C23: six exact memory sequences in both assemblers at O0/O2; live SSA on/off and atomic/asm controls")
