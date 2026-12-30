"""Source-permitted packed FMA and scalar fallback, with exact fused oracle."""
import re
import shutil
import subprocess as sp
import tempfile
from pathlib import Path

from test_risc_fma import AIRCC, run


def functions(ty, n):
    return f'''
void map{n}({ty} *restrict z,const {ty} *restrict a,const {ty} *restrict b,const {ty} *restrict c,int n) {{
    for(int i=0;i<n;i++)z[i]=a[i]*b[i]+c[i];
}}
void maprev{n}({ty} *restrict z,const {ty} *restrict a,const {ty} *restrict b,const {ty} *restrict c,int n) {{
    for(int i=0;i<n;i++)z[i]=c[i]+a[i]*b[i];
}}
void saxpy{n}({ty} *restrict z,const {ty} *restrict a,{ty} scalar,int n) {{
    for(int i=0;i<n;i++)z[i]+=scalar*a[i];
}}
void accum{n}({ty} *restrict z,const {ty} *restrict a,const {ty} *restrict b,int n) {{
    for(int i=0;i<n;i++)z[i]+=a[i]*b[i];
}}
void alias{n}({ty} *z,const {ty} *a,const {ty} *b,const {ty} *c,int n) {{
    for(int i=0;i<n;i++)z[i]=a[i]*b[i]+c[i];
}}
void separate{n}({ty} *restrict z,const {ty} *restrict a,const {ty} *restrict b,const {ty} *restrict c,int n) {{
    for(int i=0;i<n;i++){{ {ty} x=a[i]*b[i]; z[i]=x+c[i]; }}
}}
void vol{n}({ty} *restrict z,const volatile {ty} *a,const {ty} *b,const {ty} *c,int n) {{
    for(int i=0;i<n;i++)z[i]=a[i]*b[i]+c[i];
}}
void conditional{n}({ty} *restrict z,const {ty} *restrict a,const {ty} *restrict b,const {ty} *restrict c,const int *m,int n) {{
    for(int i=0;i<n;i++)if(m[i])z[i]=a[i]*b[i]+c[i];
}}
'''


def oracle(ty, bits, fma):
    eps = 13 if bits == 32 else 27
    maxval = 'FLT_MAX' if bits == 32 else 'DBL_MAX'
    minval = 'FLT_TRUE_MIN' if bits == 32 else 'DBL_TRUE_MIN'
    return f'''
extern void map{bits}({ty}*,const {ty}*,const {ty}*,const {ty}*,int);
extern void maprev{bits}({ty}*,const {ty}*,const {ty}*,const {ty}*,int);
extern void saxpy{bits}({ty}*,const {ty}*,{ty},int);
extern void accum{bits}({ty}*,const {ty}*,const {ty}*,int);
extern void alias{bits}({ty}*,const {ty}*,const {ty}*,const {ty}*,int);
static int same{bits}({ty} a,{ty} b) {{return !memcmp(&a,&b,sizeof a)||(isnan(a)&&isnan(b));}}
static int check{bits}(int n) {{
  {ty} a[521],b[521],c[521],z[521],want[521],alias[522],ref[522];
  const {ty} vals[][3]={{
    {{1+({ty})0x1p-{eps},1-({ty})0x1p-{eps},-1}},
    {{{maxval},2,-{maxval}}}, {{{minval},0.5,0}},
    {{-0.0,1,-0.0}}, {{0.0,INFINITY,1}}, {{INFINITY,1,-INFINITY}},
    {{NAN,1,2}}, {{0.5,0.25,0.125}}, {{0x1.34561p+4,-0x1.2345p-9,0x1.6f4a1p+2}} }};
  for(int j=0;j<521;j++){{a[j]=vals[j%9][0];b[j]=vals[j%9][1];c[j]=vals[j%9][2];}}
  for(int k=0;k<5;k++){{
    for(int j=0;j<521;j++)z[j]=want[j]=(k==1||k==4)?c[j]:-123;
    if(k==2)for(int j=0;j<522;j++)alias[j]=ref[j]=j%3;
    feclearexcept(FE_ALL_EXCEPT);
    for(int j=0;j<n;j++)if(k==2)ref[j+1]={fma}(ref[j],b[j],c[j]);else want[j]={fma}(k==4?({ty})0.75:a[j],k==4?a[j]:b[j],c[j]);
    int flags=fetestexcept(FE_ALL_EXCEPT);
    feclearexcept(FE_ALL_EXCEPT);
    if(k==0)map{bits}(z,a,b,c,n);
    else if(k==1)accum{bits}(z,a,b,n);
    else if(k==2)alias{bits}(alias+1,alias,b,c,n);
    else if(k==3)maprev{bits}(z,a,b,c,n);
    else saxpy{bits}(z,a,({ty})0.75,n);
    if(fetestexcept(FE_ALL_EXCEPT)!=flags)return 1+k;
    for(int j=0;j<(k==2?522:521);j++)if(!same{bits}(k==2?alias[j]:z[j],k==2?ref[j]:want[j]))return 10+k;
  }}
  return 0;
}}
'''


def main():
    cc, objdump = shutil.which('gcc'), shutil.which('objdump')
    if not cc or not objdump:
        return 77
    with tempfile.TemporaryDirectory(prefix='air-fma-vplan-') as tmp:
        work = Path(tmp)
        f,obj,o,exe = (work/x for x in ('loop.c','loop.o','oracle.c','test'))
        f.write_text(functions('float',32)+functions('double',64))
        o.write_text('''#include <math.h>
#include <fenv.h>
#include <float.h>
#include <stdio.h>
#include <string.h>
'''+oracle('float',32,'fmaf')+oracle('double',64,'fma')+'''
int main(void) {
  if(!__builtin_cpu_supports("avx2")||!__builtin_cpu_supports("fma"))return 77;
  int rounds[]={FE_TONEAREST,FE_DOWNWARD,FE_UPWARD,FE_TOWARDZERO};
  int sizes[]={0,1,3,7,8,15,16,31,32,63,127,255,256,257,511};
  for(unsigned r=0;r<4;r++){
    if(fesetround(rounds[r]))return 70;
    for(unsigned i=0;i<sizeof sizes/sizeof *sizes;i++){
      int e=check32(sizes[i]);if(!e)e=check64(sizes[i]);
      if(e){fprintf(stderr,"r=%u n=%d e=%d\\n",r,sizes[i],e);return e;}
    }
  }
  return 0;
}
''')
        flags=['-O3','-mavx2','-mfma','-ffp-contract=on','-fno-trapping-math']
        for extra in ([],['-mno-avx2'],['-ffp-contract=off'],['-ftrapping-math'],['-mno-fma'],['--no-air-loop-vectorize']):
            run(AIRCC,*flags,*extra,'-c',f,'-o',obj)
            dump=run(objdump,'-dr','--section=.text',obj)
            labels=list(re.finditer(r'(?m)^[0-9a-f]+ <([a-z0-9_]+)>:$',dump))
            bodies={x[1]:dump[x.end():labels[i+1].start() if i+1<len(labels) else len(dump)] for i,x in enumerate(labels)}
            for n,lane in ((32,'ps'),(64,'pd')):
                for name in ('map','maprev','saxpy','accum','alias','separate','vol','conditional'):
                    body=bodies[f'{name}{n}']
                    fused=bool(re.search(rf'\bvfmadd\d+{lane}\s',body))
                    expected = extra in ([],['-mno-avx2']) and name in ('map','maprev','saxpy','accum','alias')
                    # A 2-double XMM SAXPY is currently below VPlan's cost threshold.
                    if extra == ['-mno-avx2'] and n == 64 and name == 'saxpy':
                        assert re.search(r'\bvfmadd\d+sd\s',body),body
                    else:
                        assert fused == expected,(extra,name,body)
            if extra not in ([],['-mno-avx2'],['--no-air-loop-vectorize']):continue
            run(cc,'-O2','-frounding-math','-ffp-contract=off','-fno-builtin',o,obj,'-lm','-o',exe)
            rc=sp.run([exe],timeout=30).returncode
            if rc==77:return 77
            assert rc==0,rc
        print('packed FMA: float/double map and accumulate, all rounding modes, tails, alias fallback and feature negatives')
    return 0


if __name__=='__main__':raise SystemExit(main())
