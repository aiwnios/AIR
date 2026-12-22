#!/usr/bin/env python3
"""A GNU extern inline wrapper may use uint128 without a wide call ABI."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile


SOURCE = r'''
typedef unsigned long long ull;
typedef unsigned __int128 u128;
extern __inline __attribute__((gnu_inline,always_inline)) ull mulwide(ull a,ull b,ull *hi) {
    u128 product=(u128)a*b;
    *hi=(ull)(product>>64);
    return (ull)product;
}
ull native_product(ull a,ull b,ull *hi) { return mulwide(a,b,hi); }
int evaluate_once(void) {
    ull a=~0ull,b=2,out[]={19,23,29},*p=out+1;
    ull low=mulwide(a++,b++,p++);
    return !a&&b==3&&p==out+2&&out[0]==19&&out[1]==1&&out[2]==29&&low==~0ull-1;
}
'''

HARNESS = r'''
typedef unsigned long long ull;
typedef unsigned __int128 u128;
extern ull native_product(ull,ull,ull *);
extern int evaluate_once(void);
int main(void) {
    ull a=~0ull,b=~0ull,hi;
    if(!evaluate_once())return 1;
    for (unsigned i=0;i<20000;i++) {
        u128 want=(u128)a*b;
        if(native_product(a,b,&hi)!=(ull)want || hi!=(ull)(want>>64))return 2;
        a=a*6364136223846793005ull+1;
        b=b*2862933555777941757ull+3037000493ull;
    }
    return 0;
}
'''


def main(air,gcc):
    with tempfile.TemporaryDirectory(prefix='air-inline-u128-') as name:
        work=Path(name)
        (work/'wrapper.c').write_text(SOURCE)
        (work/'harness.c').write_text(HARNESS)
        sp.run([gcc,'-O2','-c','harness.c','-o','harness.o'],cwd=work,check=True)
        for cc in (air,gcc):
            for opt in ('-O0','-O2'):
                sp.run([cc,'-std=gnu11',opt,'-c','wrapper.c','-o','wrapper.o'],cwd=work,check=True)
                undef=sp.check_output(['nm','-u','wrapper.o'],cwd=work,text=True)
                assert 'mulwide' not in undef,(cc,opt,undef)
                sp.run([gcc,'harness.o','wrapper.o','-o','wrapper'],cwd=work,check=True)
                sp.run([work/'wrapper'],cwd=work,check=True)


if __name__ == '__main__':
    main(*sys.argv[1:])
