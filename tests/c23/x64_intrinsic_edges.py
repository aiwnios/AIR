#!/usr/bin/env python3
"""Check all legal immediates as separate functions in both native compilers."""
from pathlib import Path
import argparse,concurrent.futures as cf,re,sys,tempfile
import x64_intrinsic_controls as controls
import x64_intrinsic_form_oracle as base
sys.path.insert(0,str(base.root/'tools'));import gen_x86_intrinsic_edges as gen
def main():
 p=argparse.ArgumentParser();p.add_argument('--air',required=True);p.add_argument('--ref',required=True);p.add_argument('--compile-only',action='store_true');p.add_argument('--feature');p.add_argument('--filter',default='.');p.add_argument('--jobs',type=int,default=3);p.add_argument('--instruction-oracle',action='store_true');a=p.parse_args()
 a.clang='clang' in base.run([a.ref,'--version']).lower();a.all_controls=True;a.rounding=True
 cpu=set(Path('/proc/cpuinfo').read_text().split());bad=[];ok=total=skip=0;ccs=[str(Path(a.air).resolve()),a.ref]
 def one(e,d):
  n,rt,ts,fs,kind,c,rule=e
  if c:
   style='immsae' if c[0]=='sae' else '';values=[(r<<8)|j for r in (4,8) for j in range(c[1]+1)] if style else list(c[1]) if c[0]=='round' else list(range(c[1]+1))
   return controls.test((n,rt,ts,fs,values,style),ccs,d,a)
  path=d/n;path.mkdir();ff=['-m'+f for f in fs];chunk=[(n,rt,ts,fs)]
  for label,cc in zip(('ac','oracle'),ccs):
   f=path/(label+'.c');f.write_text(base.wrappers(chunk,label));base.run([cc,'-O2',*ff,'-c',str(f),'-o',str(path/(label+'.o'))])
  if not a.compile_only:
   tags=['1' if re.fullmatch(r'__m(?:128|256|512)',t) else '2' if t.endswith('d') else '0' for t in ts]
   h='static const char*const which[]={"'+n+'"};static const int strict_payload=1;static const unsigned arity[]={'+str(len(ts))+'},width[]={'+str(base.width(rt))+'},check[]={'+str(base.width(rt))+'},fptype[][8]={{'+','.join(tags)+'}};\n'
   (path/'h.c').write_text(h+base.harness);base.run([a.ref,str(path/'h.c'),str(path/'ac.o'),str(path/'oracle.o'),'-o',str(path/'run')]);base.run([str(path/'run')])
  return 1
 with tempfile.TemporaryDirectory() as td,cf.ThreadPoolExecutor(a.jobs) as pool:
  futures={}
  for e in gen.shapes():
   if a.feature and a.feature not in e[3] or not re.search(a.filter,e[0]):continue
   if not a.compile_only and any({'avx512fp16':'avx512_fp16','avx512bf16':'avx512_bf16','avx512vnni':'avx512_vnni'}.get(f,f) not in cpu for f in e[3]):skip+=1;continue
   futures[pool.submit(one,e,Path(td))]=e[0]
  for f in cf.as_completed(futures):
   try:total+=f.result();ok+=1
   except Exception as x:bad.append(futures[f]);print('FAIL',futures[f],x,flush=True)
 print(f'{ok}/{ok+len(bad)} forms; {skip} hardware-ineligible; {total} instantiations; '+('compile/assemble only' if a.compile_only else f'{total*48} hardware observations'),flush=True)
 if bad:raise SystemExit(1)
if __name__=='__main__':main()
