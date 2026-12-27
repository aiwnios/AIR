#!/usr/bin/env python3
"""Compare dependency and precedence of target feature predefines, on live compilers."""
import argparse,subprocess as sp
def main():
 p=argparse.ArgumentParser();p.add_argument('--air',required=True);p.add_argument('--ref',required=True);args=p.parse_args()
 fmt=('SSE','SSE2','SSE3','SSSE3','SSE4_1','SSE4_2','AVX','AVX2','FMA','AVX512F','AVX512VL','AVX512BW')
 combos=['','-mno-sse','-mno-sse2 -msse','-mno-sse -msse2','-msse4.1','-msse4.2 -mno-sse4.1',
         '-mavx2 -mno-avx','-mno-avx -mavx2','-mfma -mno-avx','-mno-avx -mfma',
         '-mavx512f -mno-avx2','-mno-avx2 -mavx512f','-mavx512bw -mavx512vl -mno-avx512f',
         '-march=x86-64 -mavx2','-mavx2 -march=x86-64','-mno-fma -march=haswell','-march=haswell -mno-fma',
         '-mno-fma -march=haswell -mfma','-march=haswell -mno-avx2','-msse4.2 -mno-sse2']
 def flags(cc,opt):
  out=sp.check_output([cc,*opt.split(),'-E','-dM','-x','c','/dev/null'],text=True);return {k for k in fmt if '#define __'+k+'__ 1\n' in out}
 for c in combos:
  a,r=flags(args.air,c),flags(args.ref,c)
  # Clang intentionally makes AVX512F imply the separate FMA3 feature;
  # GCC14 does not. AIR's flag contract for that case is GCC's.
  if 'clang' in args.ref and c in ('-mavx512f -mno-avx2','-mno-avx2 -mavx512f','-mavx512bw -mavx512vl -mno-avx512f'):
   assert 'FMA' in r and 'FMA' not in a,(c,a,r)
   r.remove('FMA')
  assert a==r,(c,a-r,r-a)
 print(len(combos),'target flag configurations matched')
if __name__=='__main__':main()
