#!/usr/bin/env python3
"""Check unsigned carry/borrow and exact stores independently of ADX support."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile


SOURCE = r'''
#define A32 __builtin_ia32_addcarryx_u32
#define A64 __builtin_ia32_addcarryx_u64
#define S32 __builtin_ia32_sbb_u32
#define S64 __builtin_ia32_sbb_u64
#if !__has_builtin(__builtin_ia32_addcarryx_u32) || !__has_builtin(__builtin_ia32_sbb_u64)
#error missing carry or borrow probe
#endif
typedef unsigned long long ull;
_Static_assert(_Generic(A32(0,0,0,(unsigned *)0),unsigned char:1,default:0), "carry type");
_Static_assert(_Generic(S64(0,0,0,(ull *)0),unsigned char:1,default:0), "borrow type");
extern __inline __attribute__((gnu_inline,always_inline)) unsigned char carry_wrap(unsigned char c,ull a,ull b,ull *out) {
    return A64(c,a,b,out);
}
unsigned char a32(unsigned char c,unsigned a,unsigned b,unsigned *out) {return A32(c,a,b,out);}
unsigned char s32(unsigned char c,unsigned a,unsigned b,unsigned *out) {return S32(c,a,b,out);}
unsigned char a64(unsigned char c,ull a,ull b,ull *out) {return carry_wrap(c,a,b,out);}
unsigned char s64(unsigned char c,ull a,ull b,ull *out) {return S64(c,a,b,out);}
int once(void) {
    unsigned c=257,a=3,b=5,buf[]={77,88,99};
    unsigned *out=buf+1;
    if(A32(c++,a++,b++,out++)!=0 || c!=258 || a!=4 || b!=6 || out!=buf+2) return 1;
    if(buf[0]!=77 || buf[1]!=9 || buf[2]!=99) return 2;
    a=1; (void)S32(255,a,2,&a);
    if(a!=~0u-1) return 3;
    return 0;
}
'''

HARNESS = r'''
typedef unsigned long long ull;
typedef unsigned __int128 u128;
extern unsigned char a32(unsigned char,unsigned,unsigned,unsigned *),s32(unsigned char,unsigned,unsigned,unsigned *);
extern unsigned char a64(unsigned char,ull,ull,ull *),s64(unsigned char,ull,ull,ull *);
extern int once(void);
static unsigned formula(ull a,ull b,unsigned c,unsigned bits,int sub,ull *r) {
    u128 term=(u128)b+!!c;
    u128 full=sub?(u128)a-term:(u128)a+term;
    *r=bits==32?(unsigned)full:(ull)full;
    return (unsigned)((full>>bits)&1);
}
int main(void) {
    if(once()) return 1;
    ull a=0, b=~0ull;
    for(unsigned n=0;n<20000;n++) {
        unsigned char c=(unsigned char)n;
        unsigned a4[]={11,22,33};
        ull a8[]={11,22,33}, ref;
        if(a32(c,(unsigned)a,(unsigned)b,a4+1)!=formula((unsigned)a,(unsigned)b,c,32,0,&ref) || a4[1]!=ref) return 2;
        if(s32(c,(unsigned)a,(unsigned)b,a4+1)!=formula((unsigned)a,(unsigned)b,c,32,1,&ref) || a4[1]!=ref) return 3;
        if(a64(c,a,b,a8+1)!=formula(a,b,c,64,0,&ref) || a8[1]!=ref) return 4;
        if(s64(c,a,b,a8+1)!=formula(a,b,c,64,1,&ref) || a8[1]!=ref) return 5;
        if(a4[0]!=11||a4[2]!=33||a8[0]!=11||a8[2]!=33)return 6;
        if(n==3){a=0;b=~0ull;}else if(n==7){a=~0ull;b=~0ull;}
        else { a=a*6364136223846793005ull+1; b=(a<<17)^(b>>21)^n; }
    }
    return 0;
}
'''


def main(air,gcc):
    with tempfile.TemporaryDirectory(prefix='air-c23-carry-') as name:
        work=Path(name)
        (work/'carry.c').write_text(SOURCE)
        (work/'harness.c').write_text(HARNESS)
        (work/'bad.c').write_text('void f(int *p) { (void)__builtin_ia32_sbb_u32(0,1,1,p); }\n')
        sp.run([gcc,'-O2','-c','harness.c','-o','harness.o'],cwd=work,check=True)
        for cc in (air,gcc):
            for opt in ('-O0','-O2'):
                args=[cc,'-std=gnu11',opt,'-fno-builtin']
                sp.run([*args,'-c','carry.c','-o','carry.o'],cwd=work,check=True)
                sp.run([gcc,'harness.o','carry.o','-o','carry'],cwd=work,check=True)
                sp.run([work/'carry'],cwd=work,check=True)
                dis=sp.check_output(['objdump','-dr','carry.o'],cwd=work,text=True)
                assert not re.search(r'\b(?:adcx|adox)\w*\s',dis), (cc,opt)
                if cc==air:
                    invalid=sp.run([*args,'-fsyntax-only','bad.c'],cwd=work,capture_output=True)
                    assert invalid.returncode and b'writable compatible' in invalid.stderr, invalid.stderr


if __name__ == '__main__':
    main(*sys.argv[1:])
