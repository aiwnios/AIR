#!/usr/bin/env python3
"""Check x86 masked counts and folded rotates against GCC."""
from pathlib import Path
import re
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


# Two independent accumulators allow in-place rotates. In live(), the
# unrotated input is still needed after the rotate on every iteration.
LOOPS = r"""
unsigned fold(unsigned x, const unsigned *p, unsigned n) {
    unsigned y = ~x;
    while (n >= 2) {
        unsigned a = x + p[0] * 11u;
        unsigned b = y + p[1] * 11u;
        x = ((a << 9) | (a >> 23)) * 37u;
        y = ((b << 9) | (b >> 23)) * 37u;
        n -= 2;
        p += 2;
    }
    return x ^ y;
}
unsigned long mix(unsigned long x, const unsigned long *p, unsigned n) {
    for (unsigned i = 0; i < n; ++i) {
        unsigned long s = x ^ p[i];
        x = ((s << 13) | (s >> 51)) * 37ul;
    }
    return x;
}
unsigned long live(unsigned long x, const unsigned long *p, unsigned n) {
    for (unsigned i = 0; i < n; ++i) {
        unsigned long s = x + p[i];
        x = ((s << 13) ^ (s >> 51)) + s;
    }
    return x;
}
"""

DRIVER = r"""
#define fold ref_fold
#define mix ref_mix
#define live ref_live
#include "loops.c"
#undef fold
#undef mix
#undef live
extern unsigned fold(unsigned, const unsigned *, unsigned);
extern unsigned long mix(unsigned long, const unsigned long *, unsigned);
extern unsigned long live(unsigned long, const unsigned long *, unsigned);
int main(void) {
    unsigned a[257];
    unsigned long b[257];
    unsigned long seed = 0x8000000000000001ul;
    for (unsigned i = 0; i < 257; ++i) {
        seed = seed * 6364136223846793005ul + 1;
        a[i] = seed >> 20;
        b[i] = seed;
    }
    for (unsigned n = 0; n <= 257; ++n) {
        unsigned long x = b[n % 257];
        if (fold(x, a, n) != ref_fold(x, a, n) ||
            mix(x, b, n) != ref_mix(x, b, n) ||
            live(x, b, n) != ref_live(x, b, n)) return 1;
    }
    return 0;
}
"""


def main(air,gcc):
    with tempfile.TemporaryDirectory(prefix='air-c23-rotate-') as name:
        work=Path(name)
        (work/'rotate.c').write_text(SOURCE)
        for cc in (air,gcc):
            for opt in ('-O0','-O2'):
                sp.run([cc,'-std=gnu11',opt,'-fno-builtin','rotate.c','-o','rotate'],cwd=work,check=True)
                sp.run([work/'rotate'],cwd=work,check=True)

        (work/'loops.c').write_text(LOOPS)
        (work/'driver.c').write_text(DRIVER)
        sp.run([air, '-O3', '-c', 'loops.c', '-o', 'loops.o'], cwd=work, check=True)
        sp.run([gcc, '-O2', 'driver.c', 'loops.o', '-o', 'check'], cwd=work, check=True)
        sp.run([work/'check'], check=True)
        code = sp.check_output(['objdump', '-d', '-Mintel', '--no-show-raw-insn',
                                '--disassemble=fold', 'loops.o'], cwd=work, text=True)
        assert len(re.findall(r'\bror\s', code)) == 2, code
        assert not re.search(r'\bmov\s+\w+,\w+\s+\w+:\s+ror\s', code), code


if __name__ == '__main__':
    main(*sys.argv[1:])
