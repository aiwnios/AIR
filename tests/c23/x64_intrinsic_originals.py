#!/usr/bin/env python3
"""Independent hardware smoke of every x86 intrinsic name declared on base 33a4848f.
The manifest is deliberately frozen. Public prototypes come from the reference GCC
installation; comparison uses independently compiled headers, complete returned
objects, modified pointer memory and floating environment. Split compile failures
so the report is per API rather than per translation unit.
"""
from pathlib import Path
import argparse, concurrent.futures as cf, re, subprocess as sp,sys,tempfile
import x64_intrinsic_form_oracle as base
sys.path.insert(0,str(base.root/'tools'));import gen_x86_intrinsic_forms as g
def entries():
 names=set((base.root/'tests/c23/x86_intrinsic_original_names.txt').read_text().split());out={}
 for header,fs,r,n,p in g.source_protos():
  if n not in names:continue
  ts=[re.sub(r'\b_+[A-Za-z0-9_]+$','',a.strip()).strip() for a in p.split(',')] if p!='void' and p.strip() else []
  out[n]=(n,r,ts,fs)
 for n in names-out.keys():
  t='__m128d' if n.endswith('_sd') else '__m128' if n.endswith('_ss') else '__m128i'
  ts=[t] if 'all_ones' in n else [t,t];out[n]=(n,t if t!='__m128i' else 'int',ts,('sse4.1',))
 return [out[n] for n in sorted(out)]
def case(e):
 n,r,ts,fs=e;lb=[];args=[];iv=1
 for j,ty in enumerate(ts):
  if '*' in ty:args.append('('+ty+')(p+'+str(2048+128*j)+')');continue
  # GNU and Intel declare some control operands simply int; select a safe
  # literal for the instruction, and use runtime data everywhere else.
  if n=='_mm_setcsr':args.append('(csr|1u)');continue
  if ('const' in ty and 'int' in ty) or (j==len(ts)-1 and re.search(r'(?:slli|srai|srli|shuffle|extract|insert|alignr|round|blend|cmp_|permute|bslli|bsrli|aeskeygen|clmul)',n) and ty.strip() in ('int','unsigned int')):args.append(str(iv));continue
  nn='x'+str(j);tx=ty.replace('const','').strip();lb.append(tx+' '+nn+'; __builtin_memcpy(&'+nn+',p+'+str(64+(j%48)*32)+',sizeof '+nn+');');args.append(nn)
 call=n+'('+','.join(args)+')'
 size='16' if n in ('_mm256_castpd128_pd256','_mm256_castps128_ps256','_mm256_castsi128_si256') else 'sizeof res'
 code=(call+';' if r=='void' else r+' res='+call+'; __builtin_memcpy(p,&res,'+size+');')
 return ''.join(lb)+code
def source(rows,label):
 lines=['#include <immintrin.h>','#if defined(__clang__)','#define _mm_cvtsi64x_si128 _mm_cvtsi64_si128','#define _mm_cvtsi128_si64x _mm_cvtsi128_si64','#endif']
 for j,e in enumerate(rows):lines+=['static __attribute__((noinline)) void w'+str(j)+'(unsigned char*p,unsigned csr){'+case(e)+'}']
 lines+=['unsigned '+label+'(unsigned idx,unsigned char*p,unsigned csr){unsigned result;__asm__ volatile ("ldmxcsr %0"::"m"(csr):"memory");switch(idx){'+''.join('case '+str(i)+': w'+str(i)+'(p,csr); break;' for i in range(len(rows)))+'}__asm__ volatile ("sfence;stmxcsr %0;emms":"=m"(result)::"memory");return result;}']
 return '\n'.join(lines)
harness=r'''
#include <stdio.h>
#include <stdint.h>
#include <string.h>
extern unsigned ac(unsigned,unsigned char*,unsigned),oracle(unsigned,unsigned char*,unsigned);
static _Alignas(64) unsigned char a[4096],b[4096];
int main(){unsigned save;__asm__ volatile("stmxcsr %0":"=m"(save));unsigned fails=0;
for(unsigned j=0;j<sizeof names/sizeof(*names);j++){unsigned bad=0;uint64_t state=5583;for(const char*s=names[j];*s;s++)state=state*131+(unsigned char)*s;
 for(unsigned sample=0;sample<12;sample++)for(unsigned rc=0;rc<4;rc++){
 for(unsigned i=0;i<sizeof a;i++){state^=state<<13;state^=state>>7;state^=state<<17;
 a[i]=sample==0?0:sample==1?255:sample==2?(i&1?85:170):sample==3?i:state;}
 memcpy(b,a,sizeof a);unsigned csr=0x1f80|(rc<<13),x=ac(j,a,csr),y=oracle(j,b,csr);
 unsigned first=0;while(first<sizeof a&&a[first]==b[first])first++;
 if(first==sizeof a&&x==y)continue;
 if(!bad)printf("mismatch %s sample=%u rc=%u byte=%u %02x/%02x csr=%x/%x\n",names[j],sample,rc,first,first<sizeof a?a[first]:0,first<sizeof a?b[first]:0,x,y);
 bad++;}
 if(bad)fails++;
}
__asm__ volatile("ldmxcsr %0"::"m"(save));return 0;}
'''
def main():
 p=argparse.ArgumentParser();p.add_argument('--air',required=True);p.add_argument('--ref',required=True);p.add_argument('--jobs',type=int,default=3);p.add_argument('--filter',default='.');p.add_argument('--keep',type=Path);a=p.parse_args()
 grp={}
 for e in entries():
  if re.search(a.filter,e[0]):grp.setdefault(e[-1],[]).append(e)
 ok=0;bad=set()
 with tempfile.TemporaryDirectory() as td:
  d=a.keep.resolve() if a.keep else Path(td);d.mkdir(exist_ok=True,parents=True)
  def one(rows):
   root=d/(rows[0][0]+'-'+str(len(rows)));root.mkdir(exist_ok=True)
   try:
    for label,cc in [('ac',str(Path(a.air).resolve())),('oracle',a.ref)]:
     src=root/(label+'.c');src.write_text(source(rows,label));base.run([cc,'-O2',*(['-ffp-model=strict'] if label=='oracle' and 'clang' in cc else []),*['-m'+v for v in rows[0][-1]],'-c',str(src),'-o',str(root/(label+'.o'))])
    hc=root/'h.c';hc.write_text('static const char*names[]={'+','.join('"'+e[0]+'"' for e in rows)+'};\n'+harness);ex=root/'test';base.run(['gcc',str(hc),str(root/'ac.o'),str(root/'oracle.o'),'-o',str(ex)]);rr=base.run([str(ex)]);errs={l.split()[1] for l in rr.splitlines() if l.startswith('mismatch ')};return len(rows)-len(errs),errs,rr
   except Exception as x:
    if len(rows)>1:
     mid=len(rows)//2;l,le,ls=one(rows[:mid]);r,re,rs=one(rows[mid:]);return l+r,le|re,ls+rs
    return 0,{rows[0][0]},'FAIL '+rows[0][0]+' '+str(x)+'\n'
  jobs=[vs[i:i+12] for vs in grp.values() for i in range(0,len(vs),12)]
  with cf.ThreadPoolExecutor(a.jobs) as pool:
   for ct,b,msg in pool.map(one,jobs):ok+=ct;bad|=b;print(msg,end='',flush=True)
  print(f'{ok}/{ok+len(bad)} original forms; {ok*48} hardware observations for successful APIs')
  if bad:raise SystemExit(1)
if __name__=='__main__':main()
