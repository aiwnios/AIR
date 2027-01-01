#!/usr/bin/env python3
"""Exercise private two-eightbyte SysV transfers with a separate GCC caller/oracle."""
import argparse, subprocess as sp, tempfile
from pathlib import Path
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('aircc');p.add_argument('host');args=p.parse_args()
cc=Path(args.aircc).resolve()
fixture=Path(__file__).resolve().with_name('abi-transfer')
with tempfile.TemporaryDirectory(prefix='air-abi-transfer-') as td:
 d=Path(td); host=d/'host.o'
 sp.run([args.host,'-O2','-fno-inline','-c',fixture/'host.c','-o',host],check=True)
 def run(tag,flags):
  obj=d/(tag+'.o'); exe=d/tag
  sp.run([cc,*flags,'-fintegrated-as','-c',fixture/'wrapped.c','-o',obj],check=True)
  sp.run([args.host,obj,host,'-o',exe],check=True);sp.run([exe],check=True)
  return obj.read_bytes()
 eligible=run('default',['-O3']);disabled=run('veto',['-O3','--no-air-abi-transfer'])
 assert eligible!=disabled,'entire mixed-ABI corpus missed the optimization'
 # A scalar/call transfer can change other wrappers even if the private
 # two-lane forwarding proof is completely disabled. Isolate that proof
 # with the existing wide sum witness, whose default body must shrink.
 def size(name, obj):
  for line in sp.check_output(['nm','-S','--defined-only',obj],text=True).splitlines():
   fields=line.split()
   if len(fields)==4 and fields[3]==name:return int(fields[1],16)
  raise AssertionError(('missing symbol',name,obj))
 assert size('sumw',d/'default.o')<size('sumw',d/'veto.o'),'private ABI home forwarding missed sumw'

 for label,flags in [('o2',['-O2']),('fast',['-O3','--air-schedule=fast']),('debug',['-O3','-g','-fasynchronous-unwind-tables'])]:
  a=run(label,flags);b=run(label+'-off',[*flags,'--no-air-abi-transfer'])
  assert a==b,(label,'changed an unsupported policy')

# Compare the actual native object with a separately compiled SysV caller.
# The same scalar call must remain observable with or without forwarding.
with tempfile.TemporaryDirectory(prefix="air-abi-scalar-") as td:
    d = Path(td)
    (d / "scalar.c").write_text("""
        extern int word(int);
        extern unsigned long full(unsigned long);
        int branch(int x) { if (word(x)) return 3; return x; }
        int compare(int x) { if (word(x) == 23) return 3; return x; }
        int reload(int x) { if (word(x) < 0) return full(x); return x; }
        unsigned long twice(unsigned long x) {
            unsigned long y = full(x);
            if (y) return y + x;
            return x + 1;
        }
        unsigned load(int c, const unsigned *p) { if (c) return *p; return 3; }
        int equal(int c, long x) { if (c) return x == 13; return 3; }
    """)
    (d / "caller.c").write_text("""
        extern int branch(int), compare(int), reload(int), equal(int, long);
        extern unsigned long twice(unsigned long);
        extern unsigned load(int, const unsigned *);
        static unsigned calls;
        int word(int x) { ++calls; return x; }
        unsigned long full(unsigned long x) { ++calls; return x ^ 0x100000000ul; }
        int main(void) {
            unsigned long xs[] = {0, 1, 13, 23, 0x80000000, 0xffffffff,
                                  0x100000000ul, 0x8000000000000000ul, ~0ul};
            for (unsigned i = 0; i < sizeof xs / sizeof *xs; ++i) {
                unsigned long x = xs[i], y = x ^ 0x100000000ul;
                unsigned u = x;
                int n = (int)x;
                calls = 0;
                if (branch(n) != (n ? 3 : n) || compare(n) != (n == 23 ? 3 : n) ||
                    reload(n) != n || twice(x) != (y ? y + x : x + 1) ||
                    calls != 4u + (n < 0)) return 1;
                if (load(1, &u) != u || load(0, 0) != 3 ||
                    equal(1, x) != (x == 13) || equal(0, x) != 3) return 2;
            }
        }
    """)
    for mode in ("--air-abi-transfer", "--no-air-abi-transfer"):
        obj = d / "scalar.o"
        sp.run([cc, "-O3", mode, "-c", d / "scalar.c", "-o", obj], check=True)
        sp.run([args.host, "-O2", d / "caller.c", obj, "-o", d / "run"], check=True)
        sp.run([d / "run"], check=True)
        for name, pattern in (("branch", "test eax,eax"), ("compare", "cmp eax,0x17"),
                              ("load", "mov eax,DWORD PTR"), ("equal", "movzx eax,al")):
            asm = sp.check_output(["objdump", "-d", "-Mintel", "--no-show-raw-insn",
                                   "--disassemble=" + name, obj], text=True)
            assert (pattern in " ".join(asm.split())) == (mode == "--air-abi-transfer"), asm
