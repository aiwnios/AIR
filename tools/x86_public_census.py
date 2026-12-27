#!/usr/bin/env python3
"""Public GCC x86 source interfaces (not proof of semantic equivalence).

A macro name prefix or column-zero function-name heuristic alone loses real APIs.
Capture GNU public intrinsic functions by their definitions and source locations;
capture their macro aliases separately. Do not count private _mm_avx512 helpers.
"""
import argparse, collections, json, re, subprocess as sp
from pathlib import Path

PUBLIC=r'(?:_mm(?:256|512)?_\w+|_k\w+_mask\w*|_m_\w+|_(?:cvtu(?:32|64)_mask\d+|cvtmask\d+_u(?:32|64)|(?:load|store)_mask\d+))'
FILES='xmmintrin.h emmintrin.h pmmintrin.h tmmintrin.h smmintrin.h nmmintrin.h avxintrin.h avx2intrin.h fmaintrin.h wmmintrin.h vaesintrin.h vpclmulqdqintrin.h'.split()
# Keep newlines so a candidate's spelling maps back to its pragma scope. Strip
# comments and allow either indented or column-zero formal parameter lists.
FN=re.compile(r'^[ \t]*('+PUBLIC+r')\s*\([^(){};]*\)\s*\{',re.M)
MACRO=re.compile(r'^[ \t]*#[ \t]*define[ \t]+('+PUBLIC+r')\b',re.M)
def sites(gcc):
 d=Path(sp.check_output([gcc,'-print-file-name=include'],text=True).strip())
 targets=collections.defaultdict(set)
 for file in sorted({*d.glob('avx512*intrin.h'),*(d/x for x in FILES)}):
  if not file.exists():continue
  s=file.read_text()
  s=re.sub(r'/\*.*?\*/|//[^\n]*',lambda m:' '*(len(m[0])-m[0].count('\n'))+'\n'*m[0].count('\n'),s,flags=re.S)
  byoffset=sorted((m.start(1),m[1]) for rx in (FN,MACRO) for m in rx.finditer(s))
  i=0;offset=0;stack=[];active=()
  for line in s.splitlines(keepends=True):
   if 'pragma GCC push_options' in line:stack.append(active)
   elif 'pragma GCC pop_options' in line:active=stack.pop() if stack else ()
   pm=re.match(r'^\s*#\s*pragma GCC target\s*\(\s*"([^"]+)"',line)
   if pm:active=tuple(x for x in pm[1].split(',') if x not in ('evex512','no-evex512'))
   offset+=len(line)
   while i<len(byoffset) and byoffset[i][0]<offset:
    n=byoffset[i][1]
    if '_avx512_' not in n:targets[n].add((file.name,active))
    i+=1
 return targets
def census(root,gcc):
 known=set()
 for h in (root/'c23/frontend/include').glob('*.h'):
  known.update(re.findall(r'(?:#\s*define\s+|__AIR_X86_I\s+[\w ]+?\s+)('+PUBLIC+r')\b',h.read_text()))
 return {n:{'headers':sorted({h for h,_ in v}),'declared':n in known} for n,v in sorted(sites(gcc).items())}
def isa_rows(root,gcc):
 unsupported={'avx512fp16','avx512er','avx512pf','avx5124fmaps','avx5124vnniw','avx512vp2intersect'}
 text=['name\tGCC14 header\tminimum GCC header target switches\tEPYC execution eligibility']
 for n,records in sorted(sites(gcc).items()):
  variants=sorted(records);hdr=[];features=[];hw=[]
  for f,fs in variants:
   hdr.append(f);features.append(' '.join('-m'+x for x in fs) or '(baseline)');hw.append(not (set(fs)&unsupported))
  text.append('\t'.join([n,' | '.join(hdr),' | '.join(features),'host-eligible' if any(hw) else 'compile/disassembly only']))
 return '\n'.join(text)+'\n'
if __name__=='__main__':
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--gcc',default='gcc');p.add_argument('--root',type=Path,default=Path(__file__).resolve().parents[1]);p.add_argument('--json',type=Path);p.add_argument('--tsv',type=Path);a=p.parse_args()
 d=census(a.root,a.gcc)
 print(f'{sum(v["declared"] for v in d.values())}/{len(d)} upstream source spellings declared on at least one path (not a semantic or feature-gate pass count)')
 if a.json:a.json.write_text(json.dumps(d,indent=1)+'\n')
 if a.tsv:a.tsv.write_text(isa_rows(a.root,a.gcc))
