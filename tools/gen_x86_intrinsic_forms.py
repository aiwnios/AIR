#!/usr/bin/env python3
"""Extract checkable, straight-line native instruction recipes for public vector APIs.

This is a maintainer tool; AIRcc never invokes GCC. Accept only blocks with
no symbol references, control flow, stack, implicit ABI dependencies, or
unmapped addresses. Every use of the test oracle's scratch object becomes
a typed extended-asm operand. Review and test generated headers normally.
"""
from collections import defaultdict
from pathlib import Path
import argparse, json, re, subprocess as sp, tempfile

CC = 'gcc'
W = 128 # Nonoverlapping input/output slots; not the emitted stack layout.
names = r'(?:_mm(?:256|512)?_\w+|_k\w+_mask\w*)'
proto = re.compile(r'extern\s+__inline\s+([\w ]+?)\s+__attribute__\s*\(\((?:[^()]|\([^()]*\))*\)\)\s*('+names+r')\s*\(([^(){;}]*)\)\s*\{',re.S)
vtype = re.compile(r'__m(?:64|128|256|512)(?:i|d|h|bh)?$|__mmask(?:8|16|32|64)$')
target = re.compile(r'#pragma GCC target\s*\("([^"]+)"\)')
marker = re.compile(r'^# \d+ "([^"]+)"')
scope = re.compile(r'(?:avx512\w*|[exptsnw]mm|avx2?|fma|vaes|vpclmulqdq)intrin\.h$')
fp = lambda args, **kw: sp.run(args,check=True, text=True, stdout=sp.PIPE, **kw).stdout
def source_protos():
 sections=defaultdict(list); file=''; stack=[]; features=()
 for line in fp([CC,'-O2','-E','-x','c','-include','immintrin.h','/dev/null']).splitlines():
  m=marker.match(line)
  if m: file=Path(m[1]).name; continue
  if line=='#pragma GCC push_options': stack.append(features);continue
  if line=='#pragma GCC pop_options': features=stack.pop() if stack else ();continue
  m=target.match(line)
  if m: features=tuple(m[1].split(','));continue
  if scope.fullmatch(file): sections[(file,features)].append(line)
 for (file,features),lines in sorted(sections.items()):
  if not features:features=('sse2',)
  features=tuple(f for f in features if f not in ('no-evex512','evex512'))
  for ret,name,params in proto.findall('\n'.join(lines)):
   if '_avx512_' not in name and '_undefined_' not in name:
    yield file,features,' '.join(ret.split()),name,params
def read_protos():
 ans={}
 for file,features,ret,name,params in source_protos():
   args=[]
   if not vtype.fullmatch(ret):continue
   if params.strip()!='void':
    for par in params.split(','):
     m=re.fullmatch(r'\s*(\w+)\s+\w+\s*',par)
     if not m or not vtype.fullmatch(m[1]):break
     args.append(m[1])
    else:
     if args:ans[name]=(ret,args,file,features)
    continue
   ans[name]=(ret,[],file,features)
 return ans
def includeflags(features):
 return ['-m'+f for f in features]
def gate(features):
 return tuple('__'+f.upper().replace('.','_')+'__' for f in features if f not in ('no-evex512','evex512'))
def existing(d):
 # Count generated macro aliases as definitions, not references from bodies.
 s='\n'.join(p.read_text() for p in (d/'c23/frontend/include').glob('*intrin.h') if p.name!='airx86formsintrin.h')
 return set(re.findall(r'(?:#\s*define\s+|__AIR_X86_I\s+[\w ]+?\s+)('+names+r')\b',s))
def wrapper(name, proto):
 ret,args,_,_=proto
 # No typed dereference of potentially misaligned storage.
 read=''.join(f'{a} a{i};__builtin_memcpy(&a{i},p+{(i+1)*W},sizeof(a{i}));' for i,a in enumerate(args))
 return f'void a{name}(unsigned char*p){{'+read+ret+' out='+name+'('+','.join('a'+str(i) for i in range(len(args)))+');__builtin_memcpy(p,&out,sizeof out);}'
def asm_recipe(lines, narg):
 used=set();mapped=[]
 for l in lines:
  l=l.strip()
  if not l or l.startswith('.') or l in ('ret','vzeroupper','endbr64'):continue
  op=l.split()[0]; params=l[len(op):].strip()
  # No calls, indirect control flow, scalar floating state changes, or
  # reliance on implicit GPR/stack/flags/cr/x87 state. Explicit scratch only.
  if not re.fullmatch(r'v[a-z][a-z0-9]+|(?:add|sub|mul|div|max|min|and|andn|or|xor|sqrt|rcp|rsqrt|mov|unpckh|unpckl|cvt[a-z0-9]+)(?:ps|pd|ss|sd)|(?:p(?:ack|unpck|add|sub|mul|sll|srl|sra|max|min|abs|sign|hadd|hsub|avg|sad|madd|shuf|blend|cmp|and|or|xor|mov|extr|insr)[a-z0-9]*|mov(?:dqu|dqa|ups|aps|upd|apd|d|q)|blendv?(?:ps|pd)|phminposuw)|k(?:mov|andn?|or|xor|not|shift[lr]|unpck|xnor|add)[bwdq]+|mov(?:[bwlq]|z[a-z]+|s[a-z]+)|xor[lq]|and[lq]|or[lq]|add[lq]|sub[lq]|sar[lq]|shr[lq]|shl[lq]|(?:popcnt|lzcnt|tzcnt)[lq]',op):return
  # Map each complete aligned source/reference, rejecting pooled constants,
  # nonzero byte offsets into an operand, indexed addresses and alias surprises.
  def addr(m):
   off=int(m[1] or '0'); slot,r=divmod(off,W)
   if r or slot>narg:raise ValueError
   return '@'+str(slot)
  try:params=re.sub(r'(-?\d+)?\(%rdi\)',addr,params)
  except ValueError:return
  if '(' in params or ')' in params or not re.fullmatch(r'[%,@\w$\s{}.-]*',params):return
  if not re.fullmatch(r'(?:\$[-]?(?:0x[0-9a-f]+|[0-9]+)|@\d+|%[a-z][a-z0-9]*|\{%k\d\}|\{z\}|\{(?:(?:rn|rd|ru|rz)-)?sae\}|[,\s])*',params):return
  regs=re.findall(r'%([a-z][a-z0-9]*)',params)
  aliases={'al':'rax','ah':'rax','ax':'rax','eax':'rax','rax':'rax','edx':'rdx','dx':'rdx','dl':'rdx','rdx':'rdx','ecx':'rcx','cl':'rcx','cx':'rcx','rcx':'rcx','esi':'rsi','si':'rsi','sil':'rsi','rsi':'rsi'}
  for r in regs:
   m=re.fullmatch(r'[xyz]mm([0-9]+)',r)
   if m:
    if int(m[1])>=32:return
    used.add('xmm'+m[1]);continue
   if re.fullmatch(r'k[0-7]',r):used.add(r);continue
   if r not in aliases:return
   used.add(aliases[r])
  if op.startswith(('xor','and','or','add','sub','sar','shr','shl','popcnt','lzcnt','tzcnt')):used.add('cc')
  mapped.append(op+' '+params.replace('%','%%').replace('{','%{').replace('}','%}').replace('@','%'))
 if not mapped or len(mapped)>18 or not any(re.search(r'%0(?:\s|,|$)',line) for line in mapped):return
 return '; '.join(mapped), tuple(sorted(used))
def main():
 ap=argparse.ArgumentParser(description=__doc__);ap.add_argument('--root',type=Path,default=Path(__file__).resolve().parents[1]);ap.add_argument('--gcc',default='gcc');ap.add_argument('--manifest',type=Path);args=ap.parse_args()
 global CC;CC=args.gcc
 ps=read_protos();known=existing(args.root);by=defaultdict(list)
 for name,pi in ps.items():
  if name not in known:by[pi[3]].append(name)
 good={}; census={}
 with tempfile.TemporaryDirectory() as td:
  p=Path(td)
  for feats,group in sorted(by.items()):
   # Batch all wrappers sharing the exact same GCC feature contract. If a
   # header depends on an immediate or helper beyond that contract, do not
   # manufacture a result. Bisect failed compiles so other names survive.
   def compile(names):
    src='#include <immintrin.h>\n'+'\n'.join(wrapper(n,ps[n]) for n in names)
    proc=sp.run([CC,'-O2','-fno-asynchronous-unwind-tables','-fno-stack-protector','-fno-ipa-icf','-fno-lto',*includeflags(feats),'-x','c','-S','-o',str(p/'out.s'),'-'],input=src,text=True,stdout=sp.PIPE,stderr=sp.PIPE)
    if proc.returncode:
     if len(names)>1:
      m=len(names)//2;compile(names[:m]);compile(names[m:])
     return
    asm=(p/'out.s').read_text();chunks=re.findall(r'^(a_\w+):\n(.*?)^\s*\.size\s+\1,',asm,re.M|re.S)
    for symbol,block in chunks:
     n=symbol[1:];recipe=asm_recipe(block.splitlines(),len(ps[n][1]))
     if recipe is not None: good[n]=recipe
   compile(sorted(group));census[','.join(feats)]=len(group)
 # Packed double absolute value otherwise references a pooled bit mask. Build
 # the same sign-bit-clearing constant in a ZMM register with AVX512F only;
 # inactive mask lanes come from the merge operand and signaling NaNs stay
 # quiet at the *instruction* level (this is a bit op, not FP arithmetic).
 mask='vpternlogd $255, %%zmm0, %%zmm0, %%zmm0; vpsrlq $1, %%zmm0, %%zmm0; '
 good['_mm512_abs_pd']=(mask+'vpandq %1, %%zmm0, %%zmm0; vmovdqu64 %%zmm0, %0',('xmm0',))
 good['_mm512_mask_abs_pd']=(mask+'movzbl %2, %%eax; kmovw %%eax, %%k1; vmovdqu64 %1, %%zmm1; vpandq %3, %%zmm0, %%zmm1%{%%k1%}; vmovdqu64 %%zmm1, %0',('k1','rax','xmm0','xmm1'))
 feature_ids=['SSE2']+re.findall(r'^FE_X86_FEATURE\((\w+),',(args.root/'c23/x86_extra_features.def').read_text(),re.M)
 h=['/* Generated feature-gated x86 instruction forms. See tools/gen_x86_intrinsic_forms.py. */','#ifndef __AIR_X86_FORMSINTRIN_H','#define __AIR_X86_FORMSINTRIN_H']
 guards=None; common={}
 for n in sorted(good,key=lambda n:(gate(ps[n][3]), n)):
  ret,types,_,features=ps[n];g=gate(features)
  if not g:continue
  if g!=guards:
   if guards is not None:h+=['#endif']
   h+=['#if '+' && '.join('defined('+f+')' for f in g)];guards=g
  a=', '.join('A'+str(i) for i in range(len(types)))
  mask_bits=sum(1<<feature_ids.index(f[2:-2]) for f in g)
  vals='(void)__builtin_air_x86_require('+str(mask_bits)+'); '+' '.join(t+' __air_x'+str(i)+'=(A'+str(i)+');' for i,t in enumerate(types))
  asm,clob=good[n]
  # Clobbers name every register used by the block. The assembler may not
  # silently allocate a pointer operand in a register that recipe destroys.
  ops=', '.join('"m"(__air_x'+str(i)+')' for i in range(len(types)))
  text=('#define '+n+'('+a+') __extension__ ({ '+vals+' '+ret+' __air_xr; __asm__ volatile ("'+asm+'" : "=m"(__air_xr) : '+ops+' : '+', '.join('"'+r+'"' for r in clob)+'); __air_xr; })')
  h.append(text);common[n]=[ret,types,list(g),asm]
 if guards is not None:h+=['#endif']
 h+=['#endif',''];(args.root/'c23/frontend/include/airx86formsintrin.h').write_text('\n'.join(h))
 if args.manifest:args.manifest.write_text(json.dumps(common,indent=1))
 print('non-immediate vector/mask-only APIs:',len(ps),'new x86 register-form candidates:',sum(census.values()),'native recipes:',len(common),flush=True)
if __name__=='__main__':main()
