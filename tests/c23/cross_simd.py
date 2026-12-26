"""Run typed VPlan loops and their guarded scalar tails through the native driver."""
import os
from pathlib import Path
import platform
import re
import subprocess as sp
import sys
import tempfile

if platform.machine() not in ('x86_64', 'amd64') or sys.platform != 'linux':
    sys.exit(77)

KERNELS = r"""
unsigned sum(const unsigned *a, unsigned long n) {
    unsigned s = 0;
    for (unsigned long i = 0; i < n; ++i) s += a[i];
    return s;
}
unsigned long xors(const unsigned long *a, unsigned long n) {
    unsigned long s = 7;
    for (unsigned long i = 0; i < n; ++i) s ^= a[i];
    return s;
}
void chain(unsigned *d, const unsigned *a, unsigned long n, unsigned v) {
    for (unsigned long i = 0; i < n; ++i) d[i] = ((a[i] + v) ^ 65537u) - v;
}
void fill(unsigned *d, unsigned long n, unsigned v) {
    for (unsigned long i = 0; i < n; ++i) d[i] = v;
}
void floats(double *d, const double *a, unsigned long n, double v) {
    for (unsigned long i = 0; i < n; ++i) d[i] = (v - a[i]) * v;
}
void reverse(unsigned *d, const unsigned *a, unsigned long n, unsigned v) {
    for (unsigned long i = 0; i < n; ++i) d[i] = v - ((v - a[i]) ^ v);
}
"""

# GCC compiles the reference separately. The overlapping cases must take
# the original scalar path and observe preceding writes in iteration order.
HARNESS = r"""
#include <string.h>
extern unsigned sum(const unsigned *, unsigned long);
extern unsigned long xors(const unsigned long *, unsigned long);
extern void chain(unsigned *, const unsigned *, unsigned long, unsigned);
extern void reverse(unsigned *, const unsigned *, unsigned long, unsigned);
extern void fill(unsigned *, unsigned long, unsigned);
extern void floats(double *, const double *, unsigned long, double);
int main(void) {
    unsigned a[540], d[540], want[540], r = 9;
    unsigned long b[540];
    double x[540], y[540];
    for (unsigned i = 0; i < 540; ++i) {
        a[i] = r = r * 1664525u + 1013904223u;
        b[i] = ((unsigned long)r << 32) | (r ^ 0xb9c16af3u);
        x[i] = ((int)(r & 1023) - 511) * 0.25;
    }
    for (unsigned n = 0; n <= 512; ++n) {
        unsigned o = n % 8, s = 0, v = a[n];
        unsigned long t = 7;
        for (unsigned i = 0; i < n; ++i) { s += a[o+i]; t ^= b[o+i]; }
        if (sum(a+o,n) != s || xors(b+o,n) != t) return 1;
        floats(y+o,x+o,n,2.5);
        for (unsigned i = 0; i < n; ++i) if (y[o+i] != (2.5-x[o+i])*2.5) return 2;
        memcpy(d,a,sizeof d); memcpy(want,a,sizeof d);
        fill(d+o,n,v);
        for (unsigned i = 0; i < n; ++i) want[o+i] = v;
        if (memcmp(d,want,sizeof d)) return 3;
        reverse(d+o,a+o,n,v);
        for (unsigned i = 0; i < n; ++i) want[o+i] = v - ((v-a[o+i])^v);
        if (memcmp(d,want,sizeof d)) return 4;
        for (unsigned alias = 0; alias < 3; ++alias) {
            unsigned k = o + (alias == 2);
            chain(d+k,alias ? d+o : a+o,n,v);
            for (unsigned i = 0; i < n; ++i)
                want[k+i] = (((alias ? want[o+i] : a[o+i])+v)^65537u)-v;
            if (memcmp(d,want,sizeof d)) return 5;
        }
    }
}
"""

cc = str(Path(sys.argv[1]).resolve())
flags = Path('/proc/cpuinfo').read_text().split('flags', 1)[-1].splitlines()[0].split()
with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    (root / 'unit.c').write_text(KERNELS)
    (root / 'main.c').write_text(HARNESS)
    for level in ('-O2', '-O3'):
        for arch, feature, reg in [('x86-64', 'sse2', 'xmm'), ('haswell', 'avx2', 'ymm'),
                                   ('skylake-avx512', 'avx512f', 'zmm')]:
            for mode in ('default', 'off', 'native', 'novec'):
                env = dict(os.environ, AIR_CROSS_SSA='1', AIR_CROSS_SSA_ALLOC='1',
                           AIR_CROSS_SSA_TRACE='1', AIR_ALLOC_VERIFY='1', AIR_CROSS_SSA_SIMD='1')
                if mode == 'default':
                    del env['AIR_CROSS_SSA_SIMD']
                elif mode == 'off':
                    env['AIR_CROSS_SSA_SIMD'] = '0'
                opts = ['--no-air-loop-vectorize'] if mode == 'novec' else []
                obj = mode + '.o'
                proc = sp.run([cc, level, '-march=' + arch, *opts, '-c', 'unit.c', '-o', obj],
                              env=env, cwd=root, check=True, capture_output=True, text=True)
                lines = [s for s in proc.stderr.splitlines() if s.startswith('cross-simd ')]
                if mode == 'native':
                    assert len(lines) == 6 and all(re.search(reg + '=[1-9]', s) for s in lines), proc.stderr
                    assert sum('phis=0 ' not in s for s in lines) == 2
                    assert all('spilled=0 ' in s for s in lines)
                    asm = sp.check_output(['objdump', '-d', '-Mintel', obj], cwd=root, text=True)
                    assert re.search(r'\bv?paddd\s+' + reg + r'(?:[89]|1[0-3]),', asm), asm
                else:
                    assert not lines
                if mode == 'off':
                    assert (root / obj).read_bytes() == (root / 'default.o').read_bytes()
                if feature in flags and mode != 'default':
                    sp.run(['gcc', '-O0', '-no-pie', 'main.c', obj, '-o', 'check'], cwd=root, check=True)
                    sp.run(['./check'], cwd=root, check=True)
