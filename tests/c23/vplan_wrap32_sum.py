#!/usr/bin/env python3
"""Check exact modulo-32 sum reduction, including high-bit-visible epilogues."""
import os
import pathlib
import platform
import re
import subprocess as sp
import sys
import tempfile

if platform.machine().lower() not in ('x86_64', 'amd64'):
    sys.exit(77)
aircc, cc = map(os.path.abspath, sys.argv[1:3])

KERNELS = r'''
unsigned reduce_sum(const unsigned *a, unsigned long n) {
    unsigned s=0; for(unsigned long i=0;i<n;++i) s+=a[i]; return s;
}
unsigned long reduce_seed(const unsigned *a, unsigned long n, unsigned seed) {
    unsigned s=seed; for(unsigned long i=0;i<n;++i) s=a[i]+s; return s;
}
unsigned long wide_sum(const unsigned *a, unsigned long n, unsigned seed) {
    unsigned long s=seed; for(unsigned long i=0;i<n;++i) s+=a[i]; return s;
}
unsigned long narrow_operand(const unsigned *a, unsigned long n, unsigned seed) {
    unsigned s=seed; for(unsigned long i=0;i<n;++i) s+=(unsigned short)a[i]; return s;
}
unsigned long narrow_acc(const unsigned *a, unsigned long n, unsigned seed) {
    unsigned s=seed; for(unsigned long i=0;i<n;++i) s=(unsigned short)(s+a[i]); return s;
}
unsigned long signed_load(const int *a, unsigned long n, unsigned seed) {
    unsigned s=seed; for(unsigned long i=0;i<n;++i) s+=a[i]; return s;
}
unsigned long volatile_load(const volatile unsigned *a, unsigned long n, unsigned seed) {
    unsigned s=seed; for(unsigned long i=0;i<n;++i) s+=a[i]; return s;
}
'''
HARNESS = r'''
extern unsigned reduce_sum(const unsigned *, unsigned long);
extern unsigned long reduce_seed(const unsigned *, unsigned long, unsigned);
extern unsigned long wide_sum(const unsigned *, unsigned long, unsigned);
extern unsigned long narrow_operand(const unsigned *, unsigned long, unsigned);
extern unsigned long narrow_acc(const unsigned *, unsigned long, unsigned);
extern unsigned long signed_load(const int *, unsigned long, unsigned);
extern unsigned long volatile_load(const volatile unsigned *, unsigned long, unsigned);
static unsigned a[4120]; static int b[4120];
int main(void) {
    unsigned lengths[]={0,1,3,4,5,7,8,15,16,17,31,32,33,63,64,65,127,128,129,257,1027,4096};
    unsigned seeds[]={0,1,0x7fffffffu,0x80000000u,0xfffffffeu,0xffffffffu};
    if (reduce_sum(0,0) || reduce_seed(0,0,0xffffffffu)!=0xfffffffful) return 1;
    unsigned r=1;
    for (unsigned j=0;j<4120;++j) {
        r=r*1664525u+1013904223u;
        a[j]=j%3 ? r : 0xffffffffu;
        b[j]=(int)(r&0x7fffffffu); if(j&1)b[j]=-b[j];
    }
    for(unsigned off=0;off<8;off++)for(unsigned j=0;j<sizeof(lengths)/sizeof(*lengths);j++)
    for(unsigned k=0;k<sizeof(seeds)/sizeof(*seeds);k++) {
        unsigned n=lengths[j], seed=seeds[k], plain=0, sum=seed, op=seed, acc=seed, sg=seed;
        unsigned long wide=seed;
        for(unsigned i=0;i<n;i++) {
            plain+=a[off+i]; sum+=a[off+i]; wide+=a[off+i];
            op+=(unsigned short)a[off+i]; acc=(unsigned short)(acc+a[off+i]);
            sg+=b[off+i];
        }
        if(reduce_sum(a+off,n)!=plain || reduce_seed(a+off,n,seed)!=(unsigned long)sum ||
           wide_sum(a+off,n,seed)!=wide || narrow_operand(a+off,n,seed)!=op ||
           narrow_acc(a+off,n,seed)!=acc || signed_load(b+off,n,seed)!=sg ||
           volatile_load(a+off,n,seed)!=sum) return 2;
    }
    return 0;
}
'''

with tempfile.TemporaryDirectory() as td:
    d=pathlib.Path(td)
    (d/'kernels.c').write_text(KERNELS)
    (d/'harness.c').write_text(HARNESS)
    for tier in ('-O2','-O3'):
        for disabled in (True,False):
            opts=['--no-air-loop-vectorize'] if disabled else []
            proc=sp.run([aircc,tier,*opts,'-fno-slp-vectorize','--no-air-loop-idioms',
                         '-c','kernels.c','-o','kernels.o'],cwd=d,
                        env=dict(os.environ,AIR_CV_TRACE='1'),check=True,stderr=sp.PIPE,text=True)
            count=len(re.findall(r'AIR_CV_VEC shape=reduce\b',proc.stderr))
            if count != (0 if disabled else 2):
                raise SystemExit(f'{tier} disabled={disabled}: expected two modulo-32 reductions only; got {count}\n{proc.stderr}')
            sp.run([cc,'-O0','harness.c','kernels.o','-o','check'],cwd=d,check=True)
            sp.run([d/'check'],cwd=d,check=True)
