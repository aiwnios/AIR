#!/usr/bin/env python3
"""Last SSE2/SSE4/AVX register/control forms: compare every accepted constant."""
from pathlib import Path
import argparse,concurrent.futures as cf,re,sys,tempfile
import x64_intrinsic_controls as ctr
import x64_intrinsic_form_oracle as base
sys.path.insert(0,str(base.root/'tools'));import gen_x86_intrinsic_legacylast as gen
def main():
 p=argparse.ArgumentParser();p.add_argument('--air',required=True);p.add_argument('--ref',required=True);p.add_argument('--filter',default='.');p.add_argument('--jobs',type=int,default=3);p.add_argument('--compile-only',action='store_true');p.add_argument('--keep',type=Path);a=p.parse_args()
 a.clang='clang' in base.run([a.ref,'--version']).lower();a.all_controls=True;a.rounding=False;a.instruction_oracle=False
 with tempfile.TemporaryDirectory() as td,cf.ThreadPoolExecutor(a.jobs) as pool:
  d=a.keep.resolve() if a.keep else Path(td);d.mkdir(exist_ok=True,parents=True);futs={}
  for n,rt,ts,fs,kind,mx,opt in gen.shapes():
   if not re.search(a.filter,n) or kind in ('zero','stream','prefetch','maskmove'): continue
   if a.clang and n in ('_mm_cvtsi64x_ss','_mm_cvtss_si64x','_mm_cvttss_si64x','_mm_cvtsi64x_sd','_mm_cvtsd_si64x','_mm_cvttsd_si64x'):continue # Checked against GCC original spellings; Clang lacks GNU x suffixes.
   if mx is not None:e=(n,rt,ts,(fs,),list(range(mx+1)),'')
   else:e=(n,rt,ts,(fs,),[0],'noimm')
   futs[pool.submit(ctr.test,e,[str(Path(a.air).resolve()),a.ref],d,a)]=n
  ok=tot=0;bad=[]
  for f in cf.as_completed(futs):
   try:tot+=f.result();ok+=1
   except Exception as x:bad.append(futs[f]);print('FAIL',futs[f],x,flush=True)
  print(f'{ok}/{ok+len(bad)} forms; {tot} instantiations; {tot*48} hardware observations' if not a.compile_only else f'{ok}/{ok+len(bad)} forms; {tot} compile-only',flush=True)
  if bad:raise SystemExit(1)
if __name__=='__main__':main()
