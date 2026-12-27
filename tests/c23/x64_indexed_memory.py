#!/usr/bin/env python3
"""Compare indexed accesses to byte-addressed scalar memory and system headers."""
import argparse,re,sys,tempfile,subprocess
from pathlib import Path
from collections import defaultdict
import x64_intrinsic_form_oracle as base
sys.path.insert(0,str(base.root/'tools'))
import gen_x86_indexed_memory as gen
main=r"""
#include <sys/mman.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
extern void ac(int,int,void*,const void*,const void*,const void*,unsigned char*,uint64_t);
extern void oracle(int,int,void*,const void*,const void*,const void*,unsigned char*,uint64_t);
static unsigned char *guard(long ps){
 unsigned char *p=mmap(0,ps*3,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
 if(p==MAP_FAILED||mprotect(p,ps,PROT_NONE)||mprotect(p+ps*2,ps,PROT_NONE))return 0;
 return p+ps;
}
int main(void){
 int ps=getpagesize();unsigned char*a=guard(ps),*b=guard(ps);if(!a||!b||ps<4096)return 77;
 unsigned char expected[4096],ix[64],x[64],km[64],expectedout[96],out[96],ref[96];unsigned count=0;
 for(unsigned c=0;c<sizeof(sh)/sizeof(*sh);c++){
 unsigned n=sh[c][0],ib=sh[c][1],eb=sh[c][2],dw=sh[c][3],masked=sh[c][4],store=sh[c][5];
 for(unsigned sc=1;sc<=8;sc*=2)for(unsigned mode=0;mode<7;mode++)for(unsigned of=0;of<8;of++){
  uint64_t bits=(!masked||mode==1)?UINT64_MAX:mode==0?0:mode==2?0x5555:mode==3?0xaaaa:mode==4?1:mode==5?1ull<<(n-1):0x19;
  unsigned off=2048+of;
  for(unsigned j=0;j<4096;j++)expected[j]=a[j]=b[j]=(unsigned char)(13*j+c+(j>>8));
  memset(km,0xc3,sizeof km);memset(ix,0xaa,sizeof ix);for(unsigned j=0;j<64;j++)x[j]=j*19+5;
  memset(expectedout,0xf5,sizeof expectedout);memcpy(out,expectedout,sizeof out);memcpy(ref,out,sizeof out);
  if(!store)memset(expectedout+9,0,dw);
  for(unsigned j=0;j<n;j++){
   int active=(bits>>j)&1;
   /* Negative and positive signed indices, nonunit scale, intentionally
      unaligned base/endpoints, duplicate gather sources (not scatters). */
   int64_t index=((int)j-(int)n/2)*13;
   if(!store&&mode==1&&j%3==0)index=0;
   if(!active)index=j%2?-(int64_t)(off+32)/sc:(ps-off+31)/sc;
   memcpy(ix+j*ib,&index,ib);
   uint64_t lane=active?UINT64_MAX:0x0101010101010101ull;
   memcpy(km+j*eb,&lane,eb);
   if(active){
    int64_t adr=off+index*sc;if(adr<0||adr+eb>4096)return 2;
    if(store)memcpy(expected+adr,x+j*eb,eb);
    else memcpy(expectedout+9+j*eb,a+adr,eb);
   }else if(!store)memcpy(expectedout+9+j*eb,x+j*eb,eb);
  }
  ac(c,sc,a+off,ix,x,km,out+9,bits);
  oracle(c,sc,b+off,ix,x,km,ref+9,bits);
  if(memcmp(a,expected,4096)||memcmp(b,expected,4096)||memcmp(out,expectedout,96)||memcmp(ref,expectedout,96)){
    fprintf(stderr,"%s sc=%u mode=%u off=%u AIR data=%d out=%d ref data=%d out=%d\n",names[c],sc,mode,of,
      memcmp(a,expected,4096),memcmp(out,expectedout,96),memcmp(b,expected,4096),memcmp(ref,expectedout,96));return 1;
  }count++;
 }}
 printf("%u\n",count);return 0;
}"""
def tu(es,sym):
 h=['#include <immintrin.h>',f'void {sym}(int c,int sc,void*p,const void*ix,const void*input,const void*kbuf,unsigned char*out,unsigned long long mask){{switch(c){{']
 for i,(name,fs,op,avx2,m,vs,ty,dst,ib,eb,t) in enumerate(es):
  s=f'case {i}:{{ '+ty['X']+' x;__builtin_memcpy(&x,ix,sizeof x);'
  if op=='scatter' or m:s+=dst+' v;__builtin_memcpy(&v,input,sizeof v);'
  if m:s+=ty['K']+' k;'+('__builtin_memcpy(&k,kbuf,sizeof k);' if avx2 else 'k=mask;')
  if op!='scatter':s+=dst+' r;'
  s+='switch(sc){'
  vals={'A':'v','X':'x','P':'p','K':'k'}
  for k in (1,2,4,8):
   vals['I']=str(k);s+=f'case {k}:'+('' if op=='scatter' else 'r=')+name+'('+','.join(vals[v] for v in vs)+');break;'
  h+=[s+'}'+('' if op=='scatter' else '__builtin_memcpy(out,&r,sizeof r);')+'return;}']
 return '\n'.join(h+['}}'])
def run():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--air',required=True);p.add_argument('--ref',required=True);p.add_argument('--filter',default='.');args=p.parse_args()
 groups=defaultdict(list);cpu=set(Path('/proc/cpuinfo').read_text().split());skipped=0
 for e in gen.shapes():
  if not re.search(args.filter,e[0]):continue
  if any(f not in cpu for f in e[1]):skipped+=1;continue
  groups[e[1]].append(e)
 if not groups:raise SystemExit(77)
 n=cases=0
 with tempfile.TemporaryDirectory() as td:
  d=Path(td)
  for expr,msg in [('x','integer constant immediate'),('0','unsupported immediate'),('3','unsupported immediate'),('16','unsupported immediate')]:
   src=d/'invalid.c';src.write_text('#include <immintrin.h>\n__m128i f(__m128i a,int *p,int x){return _mm_i32gather_epi32(p,a,'+expr+');}')
   t=subprocess.run([args.air,'-mavx2','-c',str(src),'-o',str(d/'bad.o')],capture_output=True,text=True)
   if t.returncode==0 or msg not in t.stderr:raise RuntimeError('invalid scale not diagnosed: '+expr+' '+t.stderr)
  for fs,es in groups.items():
   for tag,cc in [('ac',args.air),('oracle',args.ref)]:
    src=d/(tag+'.c');src.write_text(tu(es,tag));base.run([cc,'-O2',*['-m'+f for f in fs],'-c',str(src),'-o',str(d/(tag+'.o'))])
   def shape(e):
    _,_,op,_,m,_,ty,dst,ib,eb,_=e; iw=int(re.search(r'\d+',ty['X'])[0]);dw=int(re.search(r'\d+',dst)[0]);
    return '{%d,%d,%d,%d,%d,%d}'%(min(iw//ib,dw//eb),ib//8,eb//8,dw//8,int(m),op=='scatter')
   h='static const unsigned sh[][6]={'+','.join(map(shape,es))+'};\nstatic const char*names[]={'+','.join('"'+e[0]+'"' for e in es)+'};\n'
   (d/'run.c').write_text(h+main);base.run([args.ref,str(d/'run.c'),str(d/'ac.o'),str(d/'oracle.o'),'-o',str(d/'run')]);cases+=int(base.run([str(d/'run')]));n+=len(es)
 print(f'{n} APIs, {cases} protected-page/canary/signed-index/scale cases; {skipped} hardware-ineligible')
if __name__=='__main__':run()
