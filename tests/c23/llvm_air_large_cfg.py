#!/usr/bin/env python3
"""Dynamic AIR/LLVM CFG admission, with real large source and bounded rejection."""
import argparse,pathlib,re,shutil,subprocess as sp,tempfile
p=argparse.ArgumentParser();p.add_argument('aircc');p.add_argument('--clang',default='clang');p.add_argument('--opt',default='opt');p.add_argument('--gcc',default='gcc');a=p.parse_args()
if not all(shutil.which(x) for x in (a.clang,a.opt,a.gcc)):raise SystemExit(77)
cc=str(pathlib.Path(a.aircc).resolve())
def run(*cmd):
 c=sp.run(cmd,check=False,capture_output=True,timeout=120)
 assert c.returncode==0,(cmd,c.returncode,c.stderr.decode(errors='replace'));return c.stdout

def fn(count):
 # Irregular branch diamonds, a loop-carried local, forward/backward gotos
 # and a switch with distinct targets. All arithmetic is unsigned.
 q=['unsigned big(unsigned x,unsigned n){ unsigned acc=17u; unsigned t=0;\n',
    'start: if(t==n) goto done;\n']
 for i in range(count):
  # Alternate two different definitions of acc merging into the next branch.
  q.append(f'if((x^{(i*7919)&0xffffffff}u)&{1<<(i%31)}u){{acc=acc*33u+{i+1}u;}}else{{acc=acc^(x+{i*7+1}u);}}\n')
 q.append('switch(x&15u){case 0:acc+=3;break;case 2:acc^=7;break;case 5:acc*=11;break;case 11:acc-=13;break;default:acc+=x;}\n')
 q.append('x=x*1664525u+1013904223u; ++t; goto start;\ndone:return acc;}\n')
 return ''.join(q)
harness='''#include <stdio.h>\nextern unsigned big(unsigned,unsigned);\nint main(void){for(unsigned x=0;x<257;++x)printf("%08x:%08x:%08x\\n",big(x,0),big(x,1),big(x,3));return 0;}\n'''
with tempfile.TemporaryDirectory(prefix='air-large-cfg-') as tmp:
 d=pathlib.Path(tmp);s=d/'large.c';s.write_text(fn(360));h=d/'host.c';h.write_text(harness);ll=d/'large.ll';obj=d/'large.o';exe=d/'app'
 run(a.gcc,'-O2',str(s),str(h),'-o',str(exe));oracle=run(str(exe))
 run(a.clang,'-O2',str(s),str(h),'-o',str(exe));assert run(str(exe))==oracle
 for level in ('-O0','-O2','-O3'):
  run(cc,level,'-std=gnu11','-S','-emit-llvm',str(s),'-o',str(ll));text=ll.read_text();blocks=len(re.findall(r'^b\d+:',text,re.M));assert blocks>256,(level,blocks)
  run(a.opt,'-passes=verify','-disable-output',str(ll));run(a.clang,level,'-c',str(ll),'-o',str(obj))
  for host in (a.gcc,a.clang):
   run(host,'-O2',str(h),str(obj),'-o',str(exe));assert run(str(exe))==oracle,(level,host)
  print(level,blocks,'AIR blocks; GCC+Clang host exact',flush=True)
 # Deliberately exceed the source CFG budget rather than silently accepting
 # an unbounded allocation. Preserve an existing destination on rejection.
 too=d/'too-large.c';too.write_text(fn(1500));ll.write_bytes(b'untouched')
 r=sp.run([cc,'-O0','-std=gnu11','-S','-emit-llvm',str(too),'-o',str(ll)],capture_output=True,timeout=120)
 assert r.returncode!=0 and ll.read_bytes()==b'untouched',(r.returncode,r.stderr)
 assert b'definition exceeds AIR scalar module bounds' in r.stderr,r.stderr
 print('oversized CFG rejected before output:',r.stderr.decode().strip().splitlines()[-1])
