#!/usr/bin/env python3
"""Differential packed low-dword constant multiplication on baseline x86-64."""
import os
import pathlib
import platform
import re
import shutil
import subprocess as sp
import sys
import tempfile

if platform.machine().lower() not in ('x86_64', 'amd64') or not shutil.which('objdump'):
    sys.exit(77)
aircc, cc = map(os.path.abspath, sys.argv[1:3])

constants = [3,5,7,31,257,0x80000000,0x7fffffff,0x80000001,1664525,0x9e3779b1,0x80000003,0xffffffff]
kernels=[]
checks=[]
for j,k in enumerate(constants):
    name=f'map_{j}'
    kernels.append(f'''void {name}(unsigned *restrict out, const unsigned *restrict a,
             const unsigned *restrict b, unsigned long n) {{
        for(unsigned long i=0;i<n;++i) {{ unsigned x=a[i]*{k}u+b[i]; out[i]=(x>>5)|(x<<27); }}
    }}''')
    checks.append(f'''{{extern void {name}(unsigned*,const unsigned*,const unsigned*,unsigned long);
        init(); {name}(got+off,a+off,b+off,n);
        for(unsigned i=off;i<off+n;i++) {{unsigned x=a[i]*{k}u+b[i]; want[i]=(x>>5)|(x<<27);}}
        if(!same(got,want))return {j+1};}}''')
kernels.append('''void map_alias(unsigned *out,const unsigned *a,const unsigned *b,unsigned long n) {
    for(unsigned long i=0;i<n;++i) {unsigned x=a[i]*1664525u+b[i];out[i]=(x>>5)|(x<<27);}
}
void map_var(unsigned *out,const unsigned *a,const unsigned *b,unsigned long n,unsigned k) {
    for(unsigned long i=0;i<n;++i) {unsigned x=a[i]*k+b[i];out[i]=(x>>5)|(x<<27);}
}
void map_signed(unsigned *out,const int *a,const unsigned *b,unsigned long n) {
    for(unsigned long i=0;i<n;++i) {unsigned x=a[i]*0x9e3779b1u+b[i];out[i]=(x>>5)|(x<<27);}
}
void map_narrow(unsigned short *out,const unsigned *a,unsigned long n) {
    for(unsigned long i=0;i<n;++i) out[i]=(unsigned short)(a[i]*1664525u);
}
''')
header=r'''
#define N 1100
static unsigned a[N], b[N], want[N], got[N];static int sg[N];
static unsigned short narrow[N];
static void init(void) {for(unsigned i=0;i<N;i++)want[i]=got[i]=0x1234abcdu;}
static int same(unsigned *x,unsigned *y) {for(unsigned i=0;i<N;i++)if(x[i]!=y[i])return 0;return 1;}
extern void map_alias(unsigned *,const unsigned *,const unsigned *,unsigned long);
extern void map_var(unsigned *,const unsigned *,const unsigned *,unsigned long,unsigned);
extern void map_signed(unsigned *,const int *,const unsigned *,unsigned long);
extern void map_narrow(unsigned short *,const unsigned *,unsigned long);
int main(void) {
    unsigned lengths[]={0,1,2,3,4,5,7,8,15,16,17,31,32,33,63,64,65,127,128,129,257,1027};
    unsigned r=12345;
    for(unsigned i=0;i<N;i++) {
        r=r*1664525u+1013904223u; a[i]=i%3?r:0xffffffffu;
        r=r*1664525u+1013904223u; b[i]=r;
        sg[i]=(int)(r&0x7fffffffu);if(i&1)sg[i]=-sg[i];
    }
    map_alias(0,0,0,0);
    for(unsigned off=0;off<8;off++)for(unsigned j=0;j<sizeof(lengths)/sizeof(*lengths);j++) {
        unsigned n=lengths[j];
'''
footer=r'''
        init(); map_alias(got+off,a+off,b+off,n);
        for(unsigned i=off;i<off+n;i++){unsigned x=a[i]*1664525u+b[i];want[i]=(x>>5)|(x<<27);}
        if(!same(got,want))return 98;
        for(unsigned k=0;k<3;k++) {
            for(unsigned i=0;i<N;i++)want[i]=got[i]=a[i];
            unsigned dst=off+(k==0),src=off+(k==2);
            map_alias(got+dst,got+src,b+off,n);
            for(unsigned i=0;i<n;i++){unsigned x=want[src+i]*1664525u+b[off+i];want[dst+i]=(x>>5)|(x<<27);}
            if(!same(got,want))return 99;
        }
        init(); map_var(got+off,a+off,b+off,n,0xa5a5a5a5u);
        for(unsigned i=off;i<off+n;i++){unsigned x=a[i]*0xa5a5a5a5u+b[i];want[i]=(x>>5)|(x<<27);}
        if(!same(got,want))return 100;
        init(); map_signed(got+off,sg+off,b+off,n);
        for(unsigned i=off;i<off+n;i++){unsigned x=sg[i]*0x9e3779b1u+b[i];want[i]=(x>>5)|(x<<27);}
        if(!same(got,want))return 101;
        for(unsigned i=0;i<N;i++)narrow[i]=0xaaaau;
        map_narrow(narrow+off,a+off,n);
        for(unsigned i=0;i<N;i++) if(narrow[i]!=(i>=off&&i<off+n?(unsigned short)(a[i]*1664525u):0xaaaau))return 102;
    }
    return 0;
}
'''

with tempfile.TemporaryDirectory() as td:
    d=pathlib.Path(td)
    (d/'kernels.c').write_text('\n'.join(kernels))
    (d/'harness.c').write_text(header+'\n'.join(checks)+footer)
    for tier in ('-O2','-O3'):
        for disabled in (True,False):
            opts=['--no-air-loop-vectorize'] if disabled else []
            sp.run([aircc,tier,*opts,'-fno-slp-vectorize','--no-air-loop-idioms',
                    '-c','kernels.c','-o','kernels.o'],cwd=d,check=True)
            asm=sp.check_output(['objdump','-drw','-M','intel','kernels.o'],cwd=d,text=True)
            bodies=dict(re.findall(r'^[0-9a-f]+ <(\w+)>:\n([\s\S]*?)(?=\n[0-9a-f]+ <|\Z)',asm,re.M))
            if disabled:
                assert not any('pmuludq' in body for body in bodies.values())
            else:
                assert 'pmuludq' in bodies['map_8'], f'{tier}: dense map_mix did not vectorize'
                for name,opcode in [('map_1','paddd'),('map_2','psubd')]:
                    assert 'pslld' in bodies[name] and opcode in bodies[name], f'{tier}: {name} has no shift/add/sub vector lowering'
                assert 'pmuludq' not in bodies['map_var'], 'variable multiply incorrectly selected constant-only plan'
                assert not re.search(r'\b(?:vpmulld|pmulld|ymm\d+|zmm\d+)\b',asm), 'baseline emitted unavailable SIMD ISA'
            sp.run([cc,'-O0','harness.c','kernels.o','-o','check'],cwd=d,check=True)
            sp.run([d/'check'],cwd=d,check=True)
