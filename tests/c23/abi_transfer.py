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
 for label,flags in [('o2',['-O2']),('fast',['-O3','--air-schedule=fast']),('debug',['-O3','-g','-fasynchronous-unwind-tables'])]:
  a=run(label,flags);b=run(label+'-off',[*flags,'--no-air-abi-transfer'])
  assert a==b,(label,'changed an unsupported policy')
