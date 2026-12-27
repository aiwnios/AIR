#!/usr/bin/env python3
"""The remaining GNU SSE/MMX, SSE4.2 string-flag and AVX lane interfaces."""
from pathlib import Path
import itertools
root=Path(__file__).resolve().parents[1]
def shapes():
 out=[]
 def add(name,outty,arguments,isa,kind,control,rule):out.append((name,outty,arguments,isa,kind,control,rule))
 i='__m128i';f='__m128';d='__m128d';m='__m64';Q='long long';U='int';Y='__m256i';sse='sse';s2='sse2';s4='sse4.1';av='avx'
 for n,rt,fs,mx,op in [('alignr_epi8',i,'ssse3',255,'palignr'),('blend_pd',d,s4,3,'blendpd'),('dp_pd',d,s4,255,'dppd'),('dp_ps',f,s4,255,'dpps'),('insert_ps',f,s4,255,'insertps'),('mpsadbw_epu8',i,s4,255,'mpsadbw'),('round_sd',d,s4,15,'roundsd'),('round_ss',f,s4,15,'roundss'),('256_blend_pd','__m256d',av,15,'vblendpd'),('256_blend_ps','__m256',av,255,'vblendps'),('256_blend_epi16',Y,'avx2',255,'vpblendw'),('256_blend_epi32',Y,'avx2',255,'vpblendd')]:
  add(('_mm' if n.startswith('256') else '_mm_')+n,rt,[rt,rt],fs,'imm',mx,op)
 for desc,t,st,rt,fs,count in [('pi16',m,'unsigned short',U,sse,4),('epi16',i,'unsigned short',U,s2,8),('epi32',i,'int',U,s4,4),('epi64',i,Q,Q,s4,2),('ps',f,'int',U,s4,4),('256_epi8',Y,'unsigned char',U,av,32),('256_epi16',Y,'unsigned short',U,av,16)]:
  for k in ['extract','insert']:
   if k=='insert' and desc in ('ps','epi32'):continue
   n=('_mm256_' if desc.startswith('256') else '_mm_')+k+'_'+desc.removeprefix('256_')
   add(n,rt if k=='extract' else t,[t] if k=='extract' else [t,rt],fs,k,count-1,st)
 for explicit,condition in itertools.product((False,True),'acosz'):
  add('_mm_cmp'+('e' if explicit else 'i')+'str'+condition,U,[i,U,i,U] if explicit else [i,i],'sse4.2','pcmp',255,(explicit,condition))
 for op in ('all','upper'):add('_mm256_zero'+op,'void',[],av,'zero',None,'vzero'+op)
 for n,t,ts,fs,other in [('cvt_pi2ps',f,[f,m],sse,'cvtpi32_ps'),('cvt_ps2pi',m,[f],sse,'cvtps_pi32'),('cvtt_ps2pi',m,[f],sse,'cvttps_pi32'),('cvtsi64x_ss',f,[f,Q],sse,'cvtsi64_ss'),('cvtss_si64x',Q,[f],sse,'cvtss_si64'),('cvttss_si64x',Q,[f],sse,'cvttss_si64'),('cvtsi64x_sd',d,[d,Q],s2,'cvtsi64_sd'),('cvtsd_si64x',Q,[d],s2,'cvtsd_si64'),('cvttsd_si64x',Q,[d],s2,'cvttsd_si64')]:
  add('_mm_'+n,t,ts,fs,'alias',None,'_mm_'+other)
 for n,t,ts,fs,asm in [('cvtpi32_ps',f,[f,m],sse,'movq %2,%%xmm1; cvtdq2ps %%xmm1,%%xmm1; movups %1,%%xmm0; shufps $228,%%xmm0,%%xmm1; movups %%xmm1,%0'),('cvtpi32x2_ps',f,[m,m],sse,'movq %1,%%xmm0; movhps %2,%%xmm0; cvtdq2ps %%xmm0,%%xmm0; movups %%xmm0,%0'),('cvtps_pi32',m,[f],sse,'movq %1,%%xmm0; cvtps2dq %%xmm0,%%xmm0; movq %%xmm0,%0'),('cvttps_pi32',m,[f],sse,'movq %1,%%xmm0; cvttps2dq %%xmm0,%%xmm0; movq %%xmm0,%0'),('cvtpd_pi32',m,[d],s2,'movupd %1,%%xmm0; cvtpd2dq %%xmm0,%%xmm0; movq %%xmm0,%0'),('cvttpd_pi32',m,[d],s2,'movupd %1,%%xmm0; cvttpd2dq %%xmm0,%%xmm0; movq %%xmm0,%0'),('cvtps_pi16',m,[f],sse,'movups %1,%%xmm0; cvtps2dq %%xmm0,%%xmm0; packssdw %%xmm0,%%xmm0; movq %%xmm0,%0'),('cvtps_pi8',m,[f],sse,'movups %1,%%xmm0; cvtps2dq %%xmm0,%%xmm0; pxor %%xmm1,%%xmm1; packssdw %%xmm1,%%xmm0; packsswb %%xmm1,%%xmm0; movq %%xmm0,%0')]:
  # SSE1 implementations of MMX interop below use only the selected MMX and
  # basic SSE1 instructions, even in a TU built with -mno-sse2.
  add('_mm_'+n,t,ts,fs,'convert',None,asm)
 for n,lane in [('cvtpi16_ps','short'),('cvtpu16_ps','unsigned short'),('cvtpi8_ps','signed char'),('cvtpu8_ps','unsigned char')]:
  add('_mm_'+n,f,[m],sse,'widen',None,lane)
 add('_mm_stream_pi','void',['__m64*',m],sse,'stream',None,'')
 add('_mm_maskmove_si64','void',[m,m,'char*'],sse,'maskmove',None,'')
 add('_mm_prefetch','void',['const void*'],sse,'prefetch',31,'')
 return out
def generate():
 hs={'sse':[],'sse2':[],'upper':[]};guards={'sse':'SSE','sse2':'SSE2','ssse3':'SSSE3','sse4.1':'SSE4_1','sse4.2':'SSE4_2','avx':'AVX','avx2':'AVX2'}
 hs['sse']+=['enum _mm_hint { _MM_HINT_IT0=19,_MM_HINT_IT1=18,_MM_HINT_ET0=7,_MM_HINT_ET1=6,_MM_HINT_T0=3,_MM_HINT_T1=2,_MM_HINT_T2=1,_MM_HINT_NTA=0 };']
 for n,rt,ts,isa,kind,mx,opt in shapes():
  h=hs[isa if isa in hs else 'upper'];args=list('ABCD'[:len(ts)]);head='#define '+n+'('+','.join(args+(['I'] if mx is not None else []))+') '
  if kind=='alias':h.extend(['#if defined(__'+guards[isa]+'__)',head+opt+'('+','.join('('+j+')' for j in args)+')','#endif']);continue
  if kind=='pcmp':
   explicit,cc=opt;ex='movl %2,%%eax; movl %4,%%edx; ' if explicit else ''
   op='pcmp'+('e' if explicit else 'i')+'stri';i=5 if explicit else 3;b=3 if explicit else 2
   asm='movdqu %1,%%xmm0; movdqu %'+str(b)+',%%xmm1; '+ex+op+' %'+str(i)+',%%xmm1,%%xmm0; set'+cc+' %%al; movzbl %%al,%%eax; movl %%eax,%0'
  elif kind=='imm':
   av=rt.startswith('__m256');rg='%%ymm' if av else '%%xmm';mov=('v' if av else '')+'movdqu'
   asm=mov+' %1,'+rg+'0; '+mov+' %2,'+rg+'1; '+opt+' %3,'+rg+'1,'+rg+'0'+(','+rg+'0' if av else '')+'; '+mov+' '+rg+'0,%0'
  elif kind=='convert':asm=opt
  guard={'ssse3':4,'sse4.1':8,'sse4.2':16,'avx':32,'avx2':64}.get(isa)
  pre=(('(void)__builtin_air_x86_require('+str(guard)+'); ') if guard else '')+('(void)__builtin_air_x86_imm((I),'+str(mx)+'); ' if mx is not None else '')+''.join(ty+' __air_x'+str(j)+'=('+a+'); ' for j,(ty,a) in enumerate(zip(ts,args)))
  if kind in ('imm','pcmp','convert'):
   clob=['xmm0','xmm1']+(['eax','edx','ecx','cc'] if kind=='pcmp' else [])
   ins=['"m"(__air_x'+str(j)+')' for j in range(len(ts))]+(['"i"(I)'] if mx is not None else [])
   body=rt+' __air_r; __asm__ volatile ("'+asm+'" : "=m"(__air_r) : '+','.join(ins)+' : '+','.join('"'+x+'"' for x in clob)+'); __air_r;'
   if kind=='convert' and isa=='sse':
    # On SSE1-only use MMX directly.  These are the architectural MMX bridge
    # forms, so users of x87 before subsequent FP work must call _mm_empty().
    mm={'_mm_cvtpi32_ps':'movups %1,%%xmm0; cvtpi2ps %2,%%xmm0; movups %%xmm0,%0','_mm_cvtpi32x2_ps':'xorps %%xmm0,%%xmm0; cvtpi2ps %1,%%xmm0; xorps %%xmm1,%%xmm1; cvtpi2ps %2,%%xmm1; movlhps %%xmm1,%%xmm0; movups %%xmm0,%0','_mm_cvtps_pi32':'movups %1,%%xmm0; cvtps2pi %%xmm0,%%mm0; movq %%mm0,%0','_mm_cvttps_pi32':'movups %1,%%xmm0; cvttps2pi %%xmm0,%%mm0; movq %%mm0,%0','_mm_cvtps_pi16':'movups %1,%%xmm0; cvtps2pi %%xmm0,%%mm0; movhlps %%xmm0,%%xmm0; cvtps2pi %%xmm0,%%mm1; packssdw %%mm1,%%mm0; movq %%mm0,%0','_mm_cvtps_pi8':'movups %1,%%xmm0; cvtps2pi %%xmm0,%%mm0; movhlps %%xmm0,%%xmm0; cvtps2pi %%xmm0,%%mm1; packssdw %%mm1,%%mm0; pxor %%mm1,%%mm1; packsswb %%mm1,%%mm0; movq %%mm0,%0'}
    other=body.replace(asm,mm[n]).replace('"xmm0","xmm1"','"xmm0","xmm1","mm0","mm1"')
    h+=['#if defined(__SSE__) && !defined(__SSE2__)',head+'__extension__ ({ '+pre+other+' })','#endif']
  elif kind in ('extract','insert'):
   off='((unsigned char*)&__air_x0+(I)*sizeof('+opt+'))'
   body=opt+' __air_lane; __builtin_memcpy(&__air_lane,'+off+',sizeof __air_lane); ('+rt+')__air_lane;' if kind=='extract' else opt+' __air_lane=('+opt+')__air_x1; __builtin_memcpy('+off+',&__air_lane,sizeof __air_lane); __air_x0;'
  elif kind=='widen':body=opt+' __air_l[sizeof(__air_x0)/sizeof('+opt+')]; __builtin_memcpy(__air_l,&__air_x0,8); (__m128){(float)__air_l[0],(float)__air_l[1],(float)__air_l[2],(float)__air_l[3]};'
  elif kind=='zero':body='__asm__ volatile ("'+opt+'" ::: '+','.join('"xmm'+str(i)+'"' for i in range(16))+');'
  elif kind=='stream':body='__asm__ volatile ("movq %1,%%mm0; movntq %%mm0,(%0)" :: "r"(__air_x0),"m"(__air_x1) : "mm0","memory");'
  elif kind=='maskmove':body='__asm__ volatile ("movq %0,%%mm0; movq %1,%%mm1; maskmovq %%mm1,%%mm0" :: "m"(__air_x0),"m"(__air_x1),"D"(__air_x2):"mm0","mm1","memory");'
  elif kind=='prefetch':body='if (!((I)&16)) __builtin_prefetch(__air_x0,((I)>>2)&1,(I)&3); (void)0;'
  gate='#if defined(__'+guards[isa]+'__)'
  if kind=='convert' and isa=='sse':gate+=' && defined(__SSE2__)'
  # Default x86-64 leaves the x87 tag word untouched (GCC MMX-with-SSE).
  # Align the 16-byte implicit maskmovdqu range around the actual 8-byte
  # object. Near a guard page the disabled half must not select another page.
  if kind in ('stream','maskmove'):
   alt=('unsigned long long __air_v; __builtin_memcpy(&__air_v,&__air_x1,8); __asm__ volatile ("movnti %1,(%0)" :: "r"(__air_x0),"r"(__air_v) : "memory");' if kind=='stream' else
    '__SIZE_TYPE__ __air_p=(__SIZE_TYPE__)__air_x2,__air_off=__air_p&15u; if(__air_off>8)__air_off=8; unsigned char __air_d[16]={0},__air_m[16]={0}; __builtin_memcpy(__air_d+__air_off,&__air_x0,8); __builtin_memcpy(__air_m+__air_off,&__air_x1,8); __asm__ volatile ("movdqu %0,%%xmm0; movdqu %1,%%xmm1; maskmovdqu %%xmm1,%%xmm0" :: "m"(__air_d),"m"(__air_m),"D"(__air_p-__air_off) : "xmm0","xmm1","memory");')
   h+=['#if defined(__SSE2__)',head+'__extension__ ({ '+pre+alt+' })','#endif']
   gate+=' && !defined(__SSE2__)'
  h+=[gate,head+'__extension__ ({ '+pre+body+' })','#endif']
 for k,lines in hs.items():
  g='__AIR_X86_LAST_'+k.upper()+'_H';p=root/'c23/frontend/include'/('airx86last'+k+'.h')
  p.write_text('\n'.join(['/* Generated by tools/gen_x86_intrinsic_legacylast.py. */','#ifndef '+g,'#define '+g]+lines+['#endif','']))
if __name__=='__main__':generate()
