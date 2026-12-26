#!/usr/bin/env python3
"""Check shuffle/cmp immediates and masked fault suppression against GCC."""
from pathlib import Path
import subprocess as sp
import tempfile,sys
air=Path(sys.argv[1]).resolve()
gcc=sys.argv[2] if len(sys.argv)>2 else 'gcc'
tmp=tempfile.TemporaryDirectory()
src=['#include <immintrin.h>','#include <string.h>','void EXTRA(int i,void *dst,const void *la,const void *lb){__m256 a=_mm256_loadu_ps(la), b=_mm256_loadu_ps(lb),r; __m128 h; switch(i){']
n=0
for op,vals in [('shuffle_ps',[0,1,2,3,4,0x17,0x31,0x39,0x8e,0xff]),('permute2f128_ps',range(256)),('cmp_ps',range(32))]:
 for k in vals:
  src.append(f'case {n}: r=_mm256_{op}(a,b,{k});break;')
  n+=1
src+=['default:r=_mm256_blendv_ps(a,b,b);break;} _mm256_storeu_ps(dst,r);}',
'''int MEM(float *p, const int *mask, float *out){
__m256i m=_mm256_loadu_si256((const __m256i*)mask);__m256 x=_mm256_maskload_ps(p,m); _mm256_storeu_ps(out,x);_mm256_maskstore_ps(p,m,_mm256_set1_ps(-2.0f));
return (_mm256_movemask_ps(x)<<1)|_mm256_testz_si256(m,m);}
''']
r=Path(tmp.name);(r/'extra.c').write_text('\n'.join(src))
(r/'extra-main.c').write_text('''#include <sys/mman.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
void Xgcc(int,void*,const void*,const void*);void Xair(int,void*,const void*,const void*);
int Mgcc(float*,const int*,float*);int Mair(float*,const int*,float*);
static uint32_t st=987654321;static uint32_t next(void){return st=st*1664525u+1013904223u;}
int main(void){uint32_t a[8],b[8],x[8],y[8];int bad=0;for(int k=0;k<64;k++){for(int j=0;j<8;j++){a[j]=next();b[j]=next();}for(int i=0;i<'''+str(n+1)+''';i++){Xgcc(i,x,a,b);Xair(i,y,a,b);if(memcmp(x,y,32)){printf("immediate %d fails\\n",i);return 1;}}}
int page=getpagesize();float*q=mmap(0,2*page,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);if(q==MAP_FAILED||mprotect((char*)q+page,page,PROT_NONE))return 2;
for(int n=0;n<=8;n++){float*p=q+page/4-n;int mask[8];for(int j=0;j<8;j++)mask[j]=j<n?-1:0;for(int j=0;j<n;j++)p[j]=(float)(j-3);
int g=Mgcc(p,mask,(float*)x);for(int j=0;j<n;j++)p[j]=(float)(j-3);int h=Mair(p,mask,(float*)y);if(g!=h||memcmp(x,y,32))bad=1;for(int j=0;j<n;j++)if(p[j]!=-2.0f)bad=1;}
printf("immediates x64 randomized and guard-page masks: %s\\n",bad?"FAIL":"PASS");return bad;}
''')

for cc,tag in [(gcc,'gcc'),(air,'air')]:
 sp.run([cc,'-O2','-mavx2','-DEXTRA=X'+tag,'-DMEM=M'+tag,'-c','extra.c','-o',tag+'.o'],check=True,cwd=r)
sp.run([gcc,'extra-main.c','gcc.o','air.o','-o','extra'],check=True,cwd=r)
sp.run([r/'extra'],cwd=r,check=True)
