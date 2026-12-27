#!/usr/bin/env python3
"""Compare packed loads/stores to scalar memory semantics and two native TUs.

Two anonymous mappings have a protected page after them. An all-off mask
must not touch it. A partly masked access ending at the page boundary must
touch only the active lanes (or a popcount-sized packed prefix).
"""
from pathlib import Path
import argparse, re, subprocess as sp, tempfile
import x64_intrinsic_form_oracle as base
from collections import defaultdict
def specs():
 h=base.root/'c23/frontend/include/airx86memory.h'
 for l in h.read_text().splitlines():
  if l.startswith('#if defined('):fs=tuple(f.lower() for f in re.findall(r'defined\(__(\w+)__\)',l))
  if ' __extension__ ({' not in l:continue
  n=l.split('(',1)[0].split()[1];m=re.fullmatch(r'_mm(256|512)?_(?:(mask|maskz)_)?(loadu?|storeu?|expandloadu|compressstoreu)_(epi(?:8|16|32|64)|ps|pd|si(?:128|256|512))',n)
  w=int(m[1] or 128)//8;t=m[4];e={'ps':4,'pd':8}.get(t,0) or (int(t[3:])//8 if t.startswith('epi') else 8)
  yield(n,w,e,m[2],m[3],'__m'+str(w*8)+('' if t=='ps' else 'd' if t=='pd' else 'i'),fs)
def source(entries,sym):
 h=['#include <immintrin.h>','void '+sym+'(int c,unsigned char*out,unsigned char*p,const unsigned char*input,unsigned long long k){switch(c){']
 for i,(n,_,_,mask,op,typ,_) in enumerate(entries):
  store='store' in op;args=('p,k,a' if mask else 'p,a') if store else ('a,k,p' if mask=='mask' else 'k,p' if mask else 'p')
  s=f'case {i}:{{{typ} a;__builtin_memcpy(&a,input,sizeof a);'
  h.append(s+(n+'('+args+');' if store else typ+' r='+n+'('+args+');__builtin_memcpy(out,&r,sizeof r);')+'return;}')
 return '\n'.join(h+['}}'])
main=r"""
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
extern void ac(int, unsigned char*, unsigned char*, const unsigned char*,unsigned long long);
extern void oracle(int,unsigned char*,unsigned char*,const unsigned char*,unsigned long long);
static unsigned char *guard(long ps){
 unsigned char *p=mmap(0,ps*2,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
 if(p==MAP_FAILED||mprotect(p+ps,ps,PROT_NONE))return 0;return p;
}
int main(void){
 long ps=sysconf(_SC_PAGESIZE);if(ps<256)return 77;
 unsigned char *a=guard(ps),*b=guard(ps);if(!a||!b)return 77;
 unsigned char x[160],y[160],gx[160],input[64],gm[192];unsigned long count=0;
 for(unsigned c=0;c<sizeof(shapes)/sizeof(*shapes);c++){
  unsigned w=shapes[c][0],e=shapes[c][1],m=shapes[c][2],s=shapes[c][3],packed=shapes[c][4],aligned=shapes[c][5],n=w/e;
  for(unsigned k=0;k<64;k++)input[k]=k*37+9;
  for(unsigned mode=0;mode<9;mode++)for(unsigned of=0;of<(aligned?1u:16u);of++){
    uint64_t all=n==64?UINT64_MAX:((UINT64_C(1)<<n)-1);
    uint64_t mask=!m?all:mode==0?0:mode==1?all:mode==2?all&0xaaaaaaaaaaaaaaaaull:
       mode==3?all&0x5555555555555555ull:mode==4?1:mode==5?UINT64_C(1)<<(n-1):
       mode==6?all&0x4992244992244992ull:mode==7?all>>1:0;
    unsigned off=32+of; /* normal accesses end well within the mapped page */
    if(aligned)off=64;
    if(m&&mode>=7){
      if(mode==7&&aligned)continue;
      unsigned active=0;for(unsigned i=0;i<n;i++)active+=(mask>>i)&1;
      off=192-(mode==8?0:active*e);
    }
    unsigned char *ab=a+ps-192,*bb=b+ps-192;
    for(unsigned i=0;i<192;i++)gm[i]=ab[i]=bb[i]=(unsigned char)(111*i+c);
    memset(x,0xe9,sizeof x);memcpy(y,x,sizeof y);memcpy(gx,x,sizeof gx);
    unsigned compact=0;
    for(unsigned i=0;i<n;i++){
      unsigned des=11+of+i*e;int active=(!m)||((mask>>i)&1);
      unsigned ix=off+(packed?compact:i)*e;
      if(active){if(s)memcpy(gm+ix,input+i*e,e);else memcpy(gx+des,gm+ix,e);compact++;}
      else if(!s){if(m==1)memcpy(gx+des,input+i*e,e);else memset(gx+des,0,e);}
    }
    ac(c,x+11+of,ab+off,input,mask);
    oracle(c,y+11+of,bb+off,input,mask);
    if(memcmp(x,gx,sizeof x)||memcmp(y,gx,sizeof y)||memcmp(ab,gm,192)||memcmp(bb,gm,192)){
      printf("wrong %s mode %u offset %u\n",names[c],mode,of);return 1;
    }count++;
  }
 }
 munmap(a,ps*2);munmap(b,ps*2);printf("%lu\n",count);return 0;
}
"""
def run():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--air',required=True);p.add_argument('--ref',required=True);p.add_argument('--filter',default='.');args=p.parse_args()
 groups=defaultdict(list);cpu=set(Path('/proc/cpuinfo').read_text().split());skip=0
 for e in specs():
  if not re.search(args.filter,e[0]):continue
  if any(f.replace('avx512vbmi2','avx512_vbmi2') not in cpu for f in e[-1]):skip+=1;continue
  groups[e[-1]].append(e)
 if not groups:raise SystemExit(77)
 n=cases=0
 with tempfile.TemporaryDirectory() as td:
  d=Path(td)
  for fs,es in groups.items():
   for sym,cc in [('ac',args.air),('oracle',args.ref)]:
    (d/(sym+'.c')).write_text(source(es,sym));base.run([cc,'-O2',*['-m'+f for f in fs],'-c',str(d/(sym+'.c')),'-o',str(d/(sym+'.o'))])
   fmt=lambda e:'{%d,%d,%d,%d,%d,%d}'%(e[1],e[2],{None:0,'mask':1,'maskz':2}[e[3]],'store' in e[4],e[4].startswith(('expand','compress')),'u' not in e[4])
   head='static const unsigned shapes[][6]={'+','.join(map(fmt,es))+'};\nstatic const char* names[]={'+','.join('"'+e[0]+'"' for e in es)+'};\n'
   (d/'run.c').write_text(head+main);base.run([args.ref,str(d/'run.c'),str(d/'ac.o'),str(d/'oracle.o'),'-o',str(d/'run')]);cases+=int(base.run([str(d/'run')]));n+=len(es)
 print(f'{n} APIs, {cases} protected-page/canary memory comparisons; {skip} hardware-ineligible')
if __name__=='__main__':run()
