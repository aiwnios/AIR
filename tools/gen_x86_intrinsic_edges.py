#!/usr/bin/env python3
"""Explicit masked/unmasked identities, missing EVEX FMA and compare forms.
Data inputs are evaluated once; rounding, predicate and mask domains differ.
"""
from pathlib import Path
import re
import gen_x86_intrinsic_forms as g
root=Path(__file__).resolve().parents[1]
def shapes():
 known=set()
 for h in(root/'c23/frontend/include').glob('*.h'):
  if h.name!='airx86edges.h':known.update(re.findall(r'(?:#\s*define\s+|__AIR_X86_I\s+[\w ]+?\s+)('+g.names+r')\b',h.read_text()))
 # Dedicated shapes also cover macro-only aliases for which GNU provides no prototype.
 shapes=[]
 def add(n,r,ts,fs,kind,controls,rule):
  if n not in known:shapes.append((n,r,ts,fs,kind,controls,rule))
 for w in (128,256,512):
  pre='_mm'+('' if w==128 else str(w))+'_';vi=f'__m{w}i';vl=('avx512vl',) if w<512 else ()
  for s in ('epi32','epi64'):
   t=pre+'mask_ternarylogic_'+s;add(pre+'ternarylogic_'+s,vi,[vi]*3,vl or ('avx512f',),'alias',('imm',255),(t,['A','-1','B','C','I']))
  if w<512:
   for s in ('dpbusd_epi32','dpbusds_epi32','dpwssd_epi32','dpwssds_epi32','madd52lo_epu64','madd52hi_epu64'):
    add(pre+s,vi,[vi]*3,('avx512ifma' if s.startswith('madd') else 'avx512vnni',)+vl,'alias',(),(pre+'mask_'+s,['A','-1','B','C']))
   add(pre+'cvtneps_pbh','__m128bh',[f'__m{w}'],('avx512bf16',)+vl,'alias',(),(pre+'maskz_cvtneps_pbh',['-1','A']))
  for mask in ('','mask_'):
   for sae in ('','round_') if w==512 else ('',):
    s=mask+'cmp_'+sae+'ph_mask';kt='__mmask'+str(max(8,w//16));vec=f'__m{w}h'
    add(pre+s,kt,([kt] if mask else [])+[vec,vec],('avx512fp16',)+vl,'compare',('sae',31) if sae else ('imm',31),('ph',bool(mask)))
 for op in ('add','sub','mul','div','min','max'):
  add('_mm_'+op+'_sh','__m128h',['__m128h']*2,('avx512fp16',),'alias',(),('_mm_maskz_'+op+'_sh',['1','A','B']))
 for s in ('ss','sd'):
  t='__m128d' if s=='sd' else '__m128'
  for op in ('rcp28','rsqrt28'):
   add('_mm_'+op+'_'+s,t,[t,t],('avx512er',),'alias',(),('_mm_maskz_'+op+'_round_'+s,['1','A','B','4']))
 for s in ('sd','ss','sh'):
  t={'ss':'__m128','sd':'__m128d','sh':'__m128h'}[s];fs=('avx512fp16',) if s=='sh' else ('avx512f',)
  for round in (True,False) if s=='sh' else (True,):
   add('_mm_comi_'+('round_' if round else '')+s,'int',[t,t],fs,'compare',('sae',31) if round else ('imm',31),(s,False))
 for typ in ('ss','sd','sh','ps','pd'):
  w=128 if typ.startswith('s') else 512;t='__m'+str(w)+{'sd':'d','sh':'h','pd':'d'}.get(typ,'')
  fs=('avx512fp16',) if typ=='sh' else ('avx512f',);mk='__mmask16' if typ=='ps' else '__mmask8'
  for op in (('fmsub','fnmadd','fnmsub') if w==128 else ('fmsubadd',)):
   for mask in ('','mask','maskz','mask3'):
    ts=[t,mk,t,t] if mask=='mask' else [mk,t,t,t] if mask=='maskz' else [t,t,t,mk] if mask=='mask3' else [t,t,t]
    n=('_mm_' if w==128 else '_mm512_')+(mask+'_' if mask else '')+op+'_round_'+typ
    add(n,t,ts,fs,'fma',('round',(4,8,9,10,11)),(op,typ,mask))
 for mask in ('','mask','maskz'):
  ts=['__m256i','__mmask16','__m512'] if mask=='mask' else ['__mmask16','__m512'] if mask else ['__m512']
  add('_mm512_'+(mask+'_' if mask else '')+'cvtps_ph','__m256i',ts,('avx512f',),'convert',('imm',255),mask)
 return sorted(shapes,key=lambda e:(e[3],e[0]))
def generate():
 ids=['SSE2']+re.findall(r'^FE_X86_FEATURE\((\w+),',(root/'c23/x86_extra_features.def').read_text(),re.M)
 h=['/* Native generated forms; source: tools/gen_x86_intrinsic_edges.py. */','#ifndef __AIR_X86_EDGES_H','#define __AIR_X86_EDGES_H'];last=None
 for n,rt,ts,fs,kind,ct,rule in shapes():
  if fs!=last:
   if last is not None:h+=['#endif']
   h+=['#if '+' && '.join('defined('+v+')' for v in g.gate(fs))];last=fs
  req=sum(1<<ids.index(v[2:-2]) for v in g.gate(fs));sig=list('ABCD'[:len(ts)])+(['I','R'] if ct and ct[0]=='sae' else ['I'] if ct else [])
  prep=f'(void)__builtin_air_x86_require({req}); ';args=[];regs=[]
  if ct:
   if ct[0]=='round':prep+=f'(void)__builtin_air_x86_immset((I),{sum(1<<i for i in ct[1])}); '
   else:prep+=f'(void)__builtin_air_x86_imm((I),{ct[1]}); '
   if ct[0]=='sae':prep+='(void)__builtin_air_x86_immset((R),272); '
  if kind=='alias':
   other,params=rule;body=other+'('+','.join('('+x+')' for x in params)+');'
  else:
   for j,ty in enumerate(ts):
    decl='unsigned short' if ty=='__mmask8' else ty;cast='('+ty+')' if ty.startswith('__mmask') else ''
    prep+=decl+' __air_x'+str(j)+'='+cast+'('+sig[j]+'); ';args+=['"m"(__air_x'+str(j)+')']
   prep+=rt+' __air_r; ';ins=[]
   def emit(v):
    ops=ins+[v];return '__asm__ volatile ("'+'; '.join(ops)+'" : "=m"(__air_r) : '+', '.join(args)+' : '+', '.join('"'+x+'"' for x in regs)+');'
   if kind=='fma':
    op,ty,m=rule;rz='%%xmm' if ty.startswith('s') else '%%zmm';mv='vmovdqu' if rz=='%%xmm' else 'vmovdqu64'
    data=[j for j,t in enumerate(ts,1) if not t.startswith('__mmask')];a,b,c=data
    if m=='mask3':a,c=c,a
    ins=[mv+' %'+str(i)+','+rz+str(j) for j,i in enumerate((a,b,c))];regs=['xmm0','xmm1','xmm2'];mask=''
    if m:
     k=next(j for j,t in enumerate(ts,1) if t.startswith('__mmask'));ins+=['kmovw %'+str(k)+',%%k1'];regs+=['k1'];mask='%{%%k1%}'+('%{z%}' if m=='maskz' else '')
    if not m and ty in ('ss','sd'):
     # A mask of all ones forces EVEX encoding even at current direction:
     # AVX512F authorizes EVEX FMA without advertising separate FMA3.
     ins+=['kxnorw %%k1,%%k1,%%k1'];regs+=['k1'];mask='%{%%k1%}'
    if m=='mask3':operand=rz+'1,'+rz+'2,'+rz+'0'
    else:operand=rz+'2,'+rz+'1,'+rz+'0'
    op='v'+op+('231' if m=='mask3' else '213')+ty
    def f(mode):
     rc='' if mode==4 else '%{'+{8:'rn',9:'rd',10:'ru',11:'rz'}[mode]+'-sae%},'
     return emit(op+' '+rc+operand+mask+'; '+mv+' '+rz+'0,%0')
    body='switch(I){'+' '.join('case '+str(i)+': '+f(i)+' break;' for i in ct[1])+'} __air_r;'
   elif kind=='convert':
    m=rule;k=1 if m=='maskz' else 2;src=len(ts)
    ins=['vmovdqu64 %'+str(src)+',%%zmm1'];mask='';regs=['xmm0','xmm1']
    if m:
     if m=='mask':ins+=['vmovdqu %1,%%ymm0']
     ins+=['kmovw %'+str(k)+',%%k1'];mask='%{%%k1%}'+('%{z%}' if m=='maskz' else '');regs+=['k1']
    args+=['"i"(I)']
    def cv(m):return emit('vcvtps2ph %'+str(len(args))+','+('%{sae%},' if m else '')+'%%zmm1,%%ymm0'+mask+'; vmovdqu %%ymm0,%0')
    body='if((I)&8){'+cv(True)+'}else{'+cv(False)+'} __air_r;'
   elif kind=='compare':
    ty,masked=rule;rtbyte=rt=='__mmask8';rg={128:'%%xmm',256:'%%ymm',512:'%%zmm'}[int(re.search(r'\d+',ts[-1])[0])];mv='vmovdqu64' if rg=='%%zmm' else 'vmovdqu';mask=''
    ins=[mv+' %'+str(len(ts)-1)+','+rg+'0',mv+' %'+str(len(ts))+','+rg+'1'];regs=['xmm0','xmm1','k1']
    if masked:ins+=['kmov'+('d' if rt=='__mmask32' else 'w')+' %1,%%k2'];regs+=['k2'];mask='%{%%k2%}'
    args+=['"i"(I)'];res=('kmovd %%k1,%0' if rt=='__mmask32' else 'kmovw %%k1,%0' if rt=='__mmask16' else ('kmovw %%k1,%%eax; mov'+('b %%al,' if rtbyte else 'l %%eax,')+'%0'))
    if rtbyte or rt=='int':regs+=['eax']
    def cmp(sae):return emit('vcmp'+ty+' %'+str(len(args))+','+('%{sae%},' if sae else '')+rg+'1,'+rg+'0,%%k1'+mask+'; '+res)
    body=('if((R)==8){'+cmp(True)+'}else{'+cmp(False)+'}' if ct[0]=='sae' else cmp(False))+' __air_r;'
  h+=['#define '+n+'('+','.join(sig)+') __extension__ ({ '+prep+body+' })']
 if last is not None:h+=['#endif']
 h+=['#endif',''];(root/'c23/frontend/include/airx86edges.h').write_text('\n'.join(h));print('explicit edges:',len(shapes()))
if __name__=='__main__':generate()
