#!/usr/bin/env python3
"""Verify public control enumerators, source helpers, direct leaf inclusion and MXCSR."""
from pathlib import Path
from itertools import product
import subprocess as sp
import tempfile
import sys

def run(cc,kind,d,leaf,flags,src):
    f=d/'case.c'
    f.write_text('#include <'+leaf+'>\n'+src)
    sp.run([cc,'-O2','-fstrict-aliasing',*flags,'-c',str(f),'-o',str(d/'case.o')],check=True)
    sp.run(['cc',str(d/'case.o'),'-o',str(d/'run')],check=True)
    needed=next((x[2:] for x in flags if x.startswith('-mavx512')), 'sse4_1' if '-msse4.1' in flags else '')
    if needed and needed not in Path('/proc/cpuinfo').read_text():
        return 'compiled only'
    sp.run([str(d/'run')],check=True)
    return 'passed'

SSE=r"""
int main(void){
  unsigned old=_mm_getcsr(); _MM_SET_EXCEPTION_MASK(_MM_MASK_MASK);
  _MM_SET_EXCEPTION_STATE(_MM_EXCEPT_INVALID|_MM_EXCEPT_OVERFLOW);
  if(_MM_GET_EXCEPTION_STATE()!=9 || _MM_GET_EXCEPTION_MASK()!=0x1f80)return 1;
  _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
  if(_MM_GET_FLUSH_ZERO_MODE()!=0x8000)return 2;
  _mm_setcsr(old);
  __m128 a={0,1,2,3},b={4,5,6,7},c={8,9,10,11},d={12,13,14,15};
  _MM_TRANSPOSE4_PS(a,b,c,d);
  for(unsigned j=0;j<4;j++) if(a[j]!=4*j||b[j]!=4*j+1||c[j]!=4*j+2||d[j]!=4*j+3)return 3;
  for(unsigned j=0;j<13;j++){unsigned align=1u<<j; void*p=_mm_malloc(73,align);
    if(!p||((__UINTPTR_TYPE__)p&(align-1)))return 4; ((char*)p)[72]=42;_mm_free(p);}
  _mm_free((void*)0);return _mm_malloc(73,3)!=0;
}
"""
SSE2=r"""
_Static_assert(_MM_SHUFFLE2(1,0)==2,"shuffle");
int main(void){__m128i a={-1,-1}; __m128i b=_mm_avg_epu16(a,a);return b[0]!=-1||b[1]!=-1;}
"""
SSE3=r"""
int main(void){unsigned old=_mm_getcsr();_MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);
 if(_MM_GET_DENORMALS_ZERO_MODE()!=64)return 1;
 _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_OFF);
 if(_MM_GET_DENORMALS_ZERO_MODE()!=0)return 2;_mm_setcsr(old);return 0;}
"""
SSE4=r"""
_Static_assert(_MM_FROUND_NEARBYINT==12 && _MM_FROUND_NINT==0 && _MM_FROUND_TRUNC==3 && _MM_FROUND_RINT==4,"round");
_Static_assert(_MM_MK_INSERTPS_NDX(2,1,7)==151,"insert");
int main(void){__m128 x={1,-2,3,-4};float v;_MM_EXTRACT_FLOAT(v,x,1);
 __m128 y=_MM_PICK_OUT_PS(x,3);return v!=-2||y[0]!=-4||y[1]!=0||y[2]!=0||y[3]!=0;}
"""
AVX512='\n'.join('_Static_assert(_MM_PERM_%s==%d,"permutation");'%(''.join(k),i)
                 for i,k in enumerate(product('ABCD',repeat=4)))+r"""
_Static_assert(_MM_TERNLOG_A==240 && _MM_TERNLOG_B==204 && _MM_TERNLOG_C==170,"truth");
_Static_assert(_MM_CMPINT_GE==5 && _MM_CMPINT_GT==6 && _MM_CMPINT_UNUSED==3,"cmp");
int main(void){int a[16],b[16];for(unsigned j=0;j<16;j++)a[j]=j*17+2;
 __m512i x=_mm512_loadu_si512(a);
 _mm512_storeu_si512(b,_mm512_shuffle_epi32(x,(_MM_PERM_ENUM)_MM_PERM_CADB));
 for(unsigned j=0;j<16;j++)if(b[j]!=a[(j&~3)+((0x8d>>(2*(j&3)))&3)])return 1;
 _MM_TERNLOG_ENUM e=_MM_TERNLOG_A;_MM_MANTISSA_NORM_ENUM m=_MM_MANT_NORM_p75_1p5;
 _MM_MANTISSA_SIGN_ENUM s=_MM_MANT_SIGN_nan;return e!=240||m!=3||s!=2;}
"""
MASKS = r'''
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>
int main(void){
  unsigned long long seed=1234567;
  long pagesize=sysconf(_SC_PAGESIZE);
  unsigned char *mem=mmap(0,pagesize*2,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  if(mem==MAP_FAILED||mprotect(mem+pagesize,pagesize,PROT_NONE))return 1;
  typedef __mmaskBITS mask; mask *end=(mask*)(mem+pagesize-sizeof(mask));
  mem[pagesize-sizeof(mask)-1]=0x9b;
  for(unsigned i=0;i<REPS;i++){
    seed=seed*6364136223846793005ull+1442695040888963407ull;
    unsigned long long x=BITS<=16?((seed&~65535ull)|i):seed;
    unsigned long long expect=(mask)x;
    if(_cvtmaskBITS_uWIDTH(_cvtuWIDTH_maskBITS(x))!=expect)return 2;
    unsigned pi=0,vi=0;mask *p[]={end,end};mask vals[]={((mask)x),0};
    _store_maskBITS(p[pi++],vals[vi++]);
    if(pi!=1||vi!=1)return 3;
    unsigned long long seen=0;__builtin_memcpy(&seen,end,sizeof(mask));
    if(seen!=expect||mem[pagesize-sizeof(mask)-1]!=0x9b)return 4;
    pi=0; mask q=_load_maskBITS(p[pi++]);
    if(pi!=1||q!=expect)return 5;
  }
  return munmap(mem,pagesize*2)!=0;
}
'''
MMX_ALIASES = r'''
#include <string.h>
static unsigned r=12345;
static unsigned sample(void){r=r*1103515245+12345;return r>>7;}
typedef union { __m64 v; unsigned char b[8]; short s[4]; unsigned short w[4]; unsigned long long q; } v64;
int main(void){
 for(unsigned k=0;k<256;k++){
  v64 a,b,c;unsigned char result[8];for(unsigned j=0;j<8;j++){a.b[j]=sample();b.b[j]=sample();result[j]=9;}
  if(_m_pextrw(a.v,2)!=a.w[2])return 1;
  c.v=_m_pinsrw(a.v,0x8294,1);for(int j=0;j<4;j++)if(c.w[j]!=(j==1?0x8294:a.w[j]))return 2;
  c.v=_m_pmaxsw(a.v,b.v);for(int j=0;j<4;j++)if(c.s[j]!=(a.s[j]>b.s[j]?a.s[j]:b.s[j]))return 3;
  c.v=_m_pminsw(a.v,b.v);for(int j=0;j<4;j++)if(c.s[j]!=(a.s[j]<b.s[j]?a.s[j]:b.s[j]))return 4;
  c.v=_m_pmaxub(a.v,b.v);for(int j=0;j<8;j++)if(c.b[j]!=(a.b[j]>b.b[j]?a.b[j]:b.b[j]))return 5;
  c.v=_m_pminub(a.v,b.v);for(int j=0;j<8;j++)if(c.b[j]!=(a.b[j]<b.b[j]?a.b[j]:b.b[j]))return 6;
  c.v=_m_pmulhuw(a.v,b.v);for(int j=0;j<4;j++)if(c.w[j]!=((unsigned)a.w[j]*b.w[j]>>16))return 7;
  c.v=_m_pshufw(a.v,0x1b);for(int j=0;j<4;j++)if(c.w[j]!=a.w[3-j])return 8;
  c.v=_m_pavgw(a.v,b.v);for(int j=0;j<4;j++)if(c.w[j]!=(a.w[j]+b.w[j]+1)/2)return 9;
  c.v=_m_pavgb(a.v,b.v);for(int j=0;j<8;j++)if(c.b[j]!=(a.b[j]+b.b[j]+1)/2)return 10;
  c.v=_m_psadbw(a.v,b.v);unsigned sum=0,bits=0;for(int j=0;j<8;j++){int d=(int)a.b[j]-(int)b.b[j];sum+=d<0?-d:d;bits|=((unsigned)a.b[j]>>7)<<j;}
  if(c.q!=sum||_m_pmovmskb(a.v)!=bits)return 11;
  _m_maskmovq(a.v,b.v,(char*)result);_mm_sfence();
  for(unsigned j=0;j<8;j++)if(result[j]!=(b.b[j]&128?a.b[j]:9))return 12;
  _mm_empty();
 }
 return 0;
}
'''
if __name__=='__main__':
    with tempfile.TemporaryDirectory() as td:
        for i,cc in enumerate(sys.argv[1:]):
            kind='air' if i==0 else ('clang' if 'clang' in sp.check_output([cc,'--version'],text=True).lower() else 'gcc')
            extra='_Static_assert(_Alignof(__m64_u)==1 && sizeof(__m64_u)==8,"unaligned MMX carrier");\n' if kind!='clang' else ''
            compat='_Static_assert(sizeof(_MM_CMPINT_ENUM)==sizeof(int),"cmp"); _MM_ALIGN16 char x[4];\n' if kind!='gcc' else ''
            for h,flags,src in [('xmmintrin.h',['-msse2'],extra+SSE),('emmintrin.h',['-msse2'],SSE2),
                                  ('pmmintrin.h',['-msse3'],SSE3),('smmintrin.h',['-msse4.1'],SSE4),
                                  ('immintrin.h',['-mavx512f'],compat+AVX512)]:
                print(cc,h,run(cc,kind,Path(td),h,flags,src),flush=True)
            print(cc,'13 original SSE/MMX aliases',run(cc,kind,Path(td),'xmmintrin.h',['-msse2'],MMX_ALIASES),flush=True)
            for bits,isa in [(8,'avx512dq'),(16,'avx512f'),(32,'avx512bw'),(64,'avx512bw')]:
                test=MASKS.replace('BITS',str(bits)).replace('WIDTH',str(64 if bits==64 else 32)).replace('REPS',str(1<<bits if bits<=16 else 4096))
                print(cc,f'mask{bits} interop + page edge',run(cc,kind,Path(td),'immintrin.h',['-m'+isa],test),flush=True)
            if kind=='air':
                for name in ['_cvtmask16_u32', '_load_mask32', '_cvtu32_mask8', '_store_mask64']:
                    arg='0,0' if name.startswith('_store') else '0'
                    file=Path(td)/'bad.c'
                    file.write_text('#include <immintrin.h>\nvoid f(void){(void)'+name+'('+arg+');}\n')
                    x=sp.run([cc,'-O2','-msse2','-c',str(file),'-o',str(Path(td)/'bad.o')],stderr=sp.PIPE,text=True)
                    if x.returncode==0 or 'target' not in x.stderr.lower():raise RuntimeError('missing ISA diagnostic '+name+': '+x.stderr)
