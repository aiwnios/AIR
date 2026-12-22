#!/usr/bin/env python3
"""Compare x86 byte/word rotates over all masked counts with GCC."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile


SOURCE = r'''
#define L8 __builtin_ia32_rolqi
#define R8 __builtin_ia32_rorqi
#define L16 __builtin_ia32_rolhi
#define R16 __builtin_ia32_rorhi
_Static_assert(_Generic(L8(1,1),unsigned char:1,default:0), "byte result");
_Static_assert(_Generic(R16(1,1),unsigned short:1,default:0), "word result");
extern __inline __attribute__((gnu_inline,always_inline)) unsigned short wrap(unsigned short v,int n) {
    return L16(v,n);
}
static unsigned reference(unsigned word,int n,unsigned bits) {
    unsigned mask=(1u<<bits)-1;
    unsigned count=(unsigned)n&(bits-1);
    for (unsigned i=0;i<count;i++) word=((word<<1)|(word>>(bits-1)))&mask;
    return word;
}
int main(void) {
    for (int n=-70;n<70;n++) for (unsigned x=0;x<256;x++) {
        if (L8(x,n)!=reference(x,n,8) || R8(x,n)!=reference(x,-n,8)) return 1;
        unsigned y=(x*19723u)&65535u;
        if (wrap(y,n)!=reference(y,n,16) || R16(y,n)!=reference(y,-n,16)) return 2;
    }
    volatile int extreme=-2147483647-1;
    if (L8(1,extreme)!=1 || R16(0x7000,extreme)!=0x7000) return 3;
    volatile unsigned char value=0x40;
    volatile int count=1;
    if (L8(++value,count++)!=0x82 || value!=0x41 || count!=2) return 4;
    return 0;
}
'''


def main(air,gcc):
    with tempfile.TemporaryDirectory(prefix='air-c23-rotate-') as name:
        work=Path(name)
        (work/'rotate.c').write_text(SOURCE)
        for cc in (air,gcc):
            for opt in ('-O0','-O2'):
                sp.run([cc,'-std=gnu11',opt,'-fno-builtin','rotate.c','-o','rotate'],cwd=work,check=True)
                sp.run([work/'rotate'],cwd=work,check=True)


if __name__ == '__main__':
    main(*sys.argv[1:])
