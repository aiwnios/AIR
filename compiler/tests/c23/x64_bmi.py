#!/usr/bin/env python3
"""Verify native BMI1/BMI2, their independent target scopes and zero edges."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile


SOURCE = r'''
#if defined(__BMI__) || defined(__BMI2__)
#error optional target leaked into baseline
#endif
#if __has_builtin(__builtin_ia32_tzcnt_u16) || __has_builtin(__builtin_ia32_pdep_di)
#error optional builtin advertised in baseline
#endif
#pragma GCC push_options
#pragma GCC target("bmi")
#if !defined(__BMI__) || defined(__BMI2__) || !__has_builtin(__builtin_ia32_tzcnt_u16)
#error wrong BMI1 target scope
#endif
#define T16 __builtin_ia32_tzcnt_u16
#define T32 __builtin_ia32_tzcnt_u32
#define T64 __builtin_ia32_tzcnt_u64
#define B32 __builtin_ia32_bextr_u32
#define B64 __builtin_ia32_bextr_u64
_Static_assert(_Generic(T16(1),unsigned short:1,default:0), "TZCNT16 type");
_Static_assert(_Generic(T32(1),unsigned:1,default:0), "TZCNT32 type");
_Static_assert(_Generic(T64(1),unsigned long long:1,default:0), "TZCNT64 type");
extern __inline __attribute__((gnu_inline,always_inline)) unsigned short wrap16(unsigned short x) {
    return T16(x);
}
unsigned short tz16(unsigned short x) { return wrap16(x); }
unsigned tz32(unsigned x) { return T32(x); }
unsigned long long tz64(unsigned long long x) { return T64(x); }
unsigned bx32(unsigned x,unsigned ctl) { return B32(x,ctl); }
unsigned long long bx64(unsigned long long x,unsigned long long ctl) { return B64(x,ctl); }
#pragma GCC pop_options
#pragma GCC push_options
_Pragma("GCC target(\"bmi2\")")
#if defined(__BMI__) || !defined(__BMI2__)
#error wrong BMI2 target scope
#endif
#if !__has_builtin(__builtin_ia32_pdep_di)
#error missing PDEP probe in BMI2 scope
#endif
#define Z32 __builtin_ia32_bzhi_si
#define Z64 __builtin_ia32_bzhi_di
#define D32 __builtin_ia32_pdep_si
#define D64 __builtin_ia32_pdep_di
#define E32 __builtin_ia32_pext_si
#define E64 __builtin_ia32_pext_di
unsigned bz32(unsigned x,unsigned ctl) { return Z32(x,ctl); }
unsigned long long bz64(unsigned long long x,unsigned long long ctl) { return Z64(x,ctl); }
unsigned pd32(unsigned x,unsigned mask) { return D32(x,mask); }
unsigned long long pd64(unsigned long long x,unsigned long long mask) { return D64(x,mask); }
unsigned pe32(unsigned x,unsigned mask) { return E32(x,mask); }
unsigned long long pe64(unsigned long long x,unsigned long long mask) { return E64(x,mask); }
unsigned long long pressure(unsigned long long a,unsigned long long b,unsigned long long c,
                            unsigned long long d,unsigned long long e,unsigned long long f) {
    return D64(e,f)^E64(a,b)^Z64(c,d);
}
#pragma GCC push_options
#pragma GCC target("bmi,bmi2")
#if !defined(__BMI__) || !defined(__BMI2__)
#error combined target should enable both features
#endif
unsigned both(unsigned x,unsigned y) { return T32(x)+D32(x,y); }
#pragma GCC pop_options
#if defined(__BMI__) || !defined(__BMI2__)
#error nested scope did not restore prior BMI2-only target
#endif
#pragma GCC pop_options
#if defined(__BMI__) || defined(__BMI2__)
#error optional target leaked after pop_options
#endif
int baseline(int x) { return x * 7 - 1; }
'''

HARNESS = r'''
#include <cpuid.h>
#include <stdint.h>
typedef unsigned long long ull;
extern unsigned short tz16(unsigned short);
extern unsigned tz32(unsigned),bx32(unsigned,unsigned),bz32(unsigned,unsigned),pd32(unsigned,unsigned),
                pe32(unsigned,unsigned),both(unsigned,unsigned);
extern ull tz64(ull),bx64(ull,ull),bz64(ull,ull),pd64(ull,ull),pe64(ull,ull),pressure(ull,ull,ull,ull,ull,ull);
extern int baseline(int);
static unsigned count(ull x,unsigned w) { unsigned i=0; for(;i<w&&!(x&1);i++)x>>=1; return i; }
static ull extraction(ull x,ull ctl,unsigned w) {
    unsigned start=ctl&255u, len=(ctl>>8)&255u;
    if(start>=w||!len)return 0;
    if(len>=w-start)return x>>start;
    return (x>>start)&((1ull<<len)-1);
}
static ull low(ull x,ull ctl,unsigned w) { unsigned n=ctl&255u;return n>=w?x:x&((1ull<<n)-1); }
static ull deposit(ull x,ull mask,unsigned w) {
    ull y=0;
    for(unsigned j=0,k=0;j<w;j++)if((mask>>j)&1)y|=((x>>k++)&1)<<j;
    return y;
}
static ull extract(ull x,ull mask,unsigned w) {
    ull y=0;
    for(unsigned j=0,k=0;j<w;j++)if((mask>>j)&1)y|=((x>>j)&1)<<k++;
    return y;
}
int main(void) {
    unsigned a=0,b=0,c=0,d=0;
    if(baseline(6)!=41)return 1;
    if(__get_cpuid_max(0,0)<7)return 0;
    __cpuid_count(7,0,a,b,c,d);
    int bmi1=(b&(1u<<3))!=0,bmi2=(b&(1u<<8))!=0;
    ull x=0,y=0;
    for(unsigned i=0;i<12000;i++) {
        if(i==1){x=~0ull;y=~0ull;}
        else if(i<260&&i>1){x=~0ull;y=i-2;}
        else if(i==260){x=1ull<<63;y=~0ull;}
        else if(i>260){x=x*6364136223846793005ull+1;y=(x<<17)^(y>>21)^i;}
        unsigned xx=(unsigned)x,yy=(unsigned)y;
        if(bmi1){
            if(tz16((unsigned short)x)!=count((unsigned short)x,16)||tz32(xx)!=count(xx,32)||tz64(x)!=count(x,64)) return 2;
            if(bx32(xx,yy)!=extraction(xx,yy,32)||bx64(x,y)!=extraction(x,y,64)) return 3;
        }
        if(bmi2){
            if(bz32(xx,yy)!=low(xx,yy,32)||bz64(x,y)!=low(x,y,64)) return 4;
            if(pd32(xx,yy)!=deposit(xx,yy,32)||pd64(x,y)!=deposit(x,y,64)) return 5;
            if(pe32(xx,yy)!=extract(xx,yy,32)||pe64(x,y)!=extract(x,y,64)) return 6;
            if(pressure(x,y,y,x,x^y,y*5)!=(deposit(x^y,y*5,64)^extract(x,y,64)^low(y,x,64)))return 7;
        }
        if(bmi1&&bmi2&&both(xx,yy)!=(unsigned)(count(xx,32)+deposit(xx,yy,32)))return 8;
    }
    return 0;
}
'''

CLI_SOURCE = r'''
#if defined(__BMI__) != WANT_BMI || defined(__BMI2__) != WANT_BMI2
#error wrong initial CLI target
#endif
unsigned from_cli_bmi(unsigned x) {
#if WANT_BMI
    return __builtin_ia32_tzcnt_u32(x);
#else
    return x;
#endif
}
unsigned from_cli_bmi2(unsigned x,unsigned mask) {
#if WANT_BMI2
    return __builtin_ia32_pdep_si(x,mask);
#else
    return x&mask;
#endif
}
#pragma GCC push_options
#pragma GCC target("bmi,bmi2")
#if !defined(__BMI__) || !defined(__BMI2__)
#error did not broaden the selected pragma scope
#endif
#pragma GCC pop_options
#if defined(__BMI__) != WANT_BMI || defined(__BMI2__) != WANT_BMI2
#error pop_options did not restore the CLI target
#endif
#pragma GCC target("bmi,bmi2")
#pragma GCC reset_options
#if defined(__BMI__) != WANT_BMI || defined(__BMI2__) != WANT_BMI2
#error reset_options did not restore the CLI target
#endif
'''

BAD = {
    'forged.c': 'unsigned f(unsigned x) { return __builtin_ia32_tzcnt_u32(x); }',
    'wrong-isa.c': '#pragma GCC target("bmi2")\nunsigned f(unsigned x) { return __builtin_ia32_bextr_u32(x,1); }',
    'wrong-isa2.c': '#pragma GCC target("bmi")\nunsigned f(unsigned x) { return __builtin_ia32_pdep_si(x,1); }',
    'inline-mismatch.c': '''#pragma GCC push_options
#pragma GCC target("bmi")
extern __inline __attribute__((always_inline,gnu_inline)) unsigned w(unsigned a) {
    return __builtin_ia32_tzcnt_u32(a);
}
#pragma GCC pop_options
#pragma GCC target("bmi2")
unsigned f(unsigned a) { return w(a); }
''',
}


def run(cc, *args, cwd, ok=True):
    cmd = [cc, *args]
    result = sp.run(cmd, cwd=cwd, text=True, capture_output=True)
    assert (result.returncode == 0) == ok, (cmd, result.returncode, result.stderr)
    return result


def cli(air,gcc,work):
    (work/'cli.c').write_text(CLI_SOURCE)
    (work/'cli-hide.c').write_text(r'''
#ifdef __BMI__
#error the macro was intentionally undefined
#endif
#if !__has_builtin(__builtin_ia32_tzcnt_u16)
#error undefined macro did not remove the actual feature
#endif
unsigned short f(unsigned short x) { return __builtin_ia32_tzcnt_u16(x); }
''')
    frontend=Path(air).resolve().with_name('airc23-fe')
    cases=( (('-mbmi','-mno-bmi','-mbmi2'),0,1), (('-mbmi2','-mno-bmi2','-mbmi'),1,0),
            (('-mno-bmi','-mbmi','-mno-bmi2','-mbmi2'),1,1), (('-mbmi2','-mbmi','-mno-bmi2','-mno-bmi'),0,0) )
    for cc in (air,gcc):
        target=('-march=x86-64',) if cc==gcc else ()
        for flags,bmi1,bmi2 in cases:
            args=(*flags,f'-DWANT_BMI={bmi1}',f'-DWANT_BMI2={bmi2}')
            run(cc,'-O2',*target,*args,'-c','cli.c','-o','cli.o',cwd=work)
            if cc==air:
                run(frontend,*args,'-fsyntax-only','cli.c',cwd=work)
            dis=sp.check_output(['objdump','-dr','cli.o'],cwd=work,text=True)
            for name,op,want in [('from_cli_bmi','tzcnt',bmi1),('from_cli_bmi2','pdep',bmi2)]:
                body=dis.split(f'<{name}>:',1)[1].split('\n\n',1)[0]
                assert bool(re.search(r'\b'+op+r'\w*\s+',body))==bool(want),(cc,flags,body)
        run(cc,*target,'-mbmi','-U__BMI__','-c','cli-hide.c','-o','hidden.o',cwd=work)
    run(air,'-mbmi','-mno-bmi','-c','forged.c',cwd=work,ok=False)


def main(air, gcc):
    with tempfile.TemporaryDirectory(prefix='air-c23-bmi-') as name:
        work = Path(name)
        (work/'bmi.c').write_text(SOURCE)
        (work/'harness.c').write_text(HARNESS)
        for f, source in BAD.items():
            (work/f).write_text(source)
        # Start from baseline x86-64 even if GCC defaults to x86-64-v3.
        # Also keep the CPUID-guarded harness free of optional instructions.
        run(gcc, '-march=x86-64','-O2','-c','harness.c','-o','harness.o',cwd=work)
        for cc in (air,gcc):
            target=('-march=x86-64',) if cc==gcc else ()
            for opt in ('-O0','-O2'):
                args=(cc,'-std=gnu11',opt,'-fno-builtin',*target)
                run(*args,'-c','bmi.c','-o','bmi.o',cwd=work)
                dis=sp.check_output(['objdump','-dr','bmi.o'],cwd=work,text=True)
                for name,op in [('tz16','tzcnt'),('tz32','tzcnt'),('tz64','tzcnt'),('bx32','bextr'),('bx64','bextr'),
                                ('bz32','bzhi'),('bz64','bzhi'),('pd32','pdep'),('pd64','pdep'),('pe32','pext'),('pe64','pext')]:
                    body=dis.split(f'<{name}>:',1)[1].split('\n\n',1)[0]
                    assert re.search(r'\b'+op+r'\w*\s+',body), (cc,opt,name,body)
                body=dis.split('<baseline>:',1)[1].split('\n\n',1)[0]
                assert not re.search(r'\b(tzcnt|bextr|bzhi|pdep|pext)\w*\s+',body),body
                run(gcc,'harness.o','bmi.o','-o','bmi',cwd=work)
                sp.run([work/'bmi'],cwd=work,check=True)
                for f in BAD:
                    run(*args,'-Werror','-D__BMI__=1','-c',f,cwd=work,ok=False)
        cli(air,gcc,work)
        run(air,'-E','bmi.c','-o','bmi.i',cwd=work)
        run(air,'-O2','-c','bmi.i','-o','bmi.o',cwd=work)
        run(gcc,'harness.o','bmi.o','-o','bmi',cwd=work)
        sp.run([work/'bmi'],cwd=work,check=True)


if __name__ == '__main__':
    main(*sys.argv[1:])
