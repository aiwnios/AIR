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
unsigned long bytesum(const unsigned char *a, unsigned long n, unsigned s) {
    for (unsigned long i = 0; i < n; ++i) s += a[i];
    return s;
}
unsigned long wordsum(const unsigned short *a, unsigned long n, unsigned s) {
    for (unsigned long i = 0; i < n; ++i) s = a[i] + s;
    return s;
}
unsigned long fullsum(const unsigned *a, unsigned long n, unsigned long s) {
    for (unsigned long i = 0; i < n; ++i) s += a[i];
    return s;
}
long signsum(const int *a, int n, int s, float scale, int invert) {
    float y = invert ? -scale : scale;
    for (int i = 0; i < n; ++i) s += a[i];
    return s + (long)y;
}
unsigned long truncated(const unsigned short *a, unsigned long n, unsigned s) {
    for (unsigned long i = 0; i < n; ++i) s += (unsigned char)a[i];
    return s;
}
unsigned long observed(const volatile unsigned char *a, unsigned long n, unsigned s) {
    for (unsigned long i = 0; i < n; ++i) s += a[i];
    return s;
}
unsigned sum(const unsigned *a, unsigned long n) {
    unsigned s = 0;
    for (unsigned long i = 0; i < n; ++i) s += a[i];
    return s;
}
unsigned long sum64(const unsigned long *a, unsigned long n, unsigned long s) {
    for (unsigned long i = 0; i < n; ++i) s += a[i];
    return s;
}
unsigned long xors(const unsigned long *a, unsigned long n, unsigned long s) {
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
#include <sys/mman.h>
#include <unistd.h>
extern unsigned long bytesum(const unsigned char *, unsigned long, unsigned);
extern unsigned long wordsum(const unsigned short *, unsigned long, unsigned);
extern unsigned long fullsum(const unsigned *, unsigned long, unsigned long);
extern long signsum(const int *, int, int, float, int);
extern unsigned long truncated(const unsigned short *, unsigned long, unsigned);
extern unsigned long sum64(const unsigned long *, unsigned long, unsigned long);
extern unsigned long xors(const unsigned long *, unsigned long, unsigned long);
extern unsigned long observed(const volatile unsigned char *, unsigned long, unsigned);

/* A load of the full destination width instead of only the source lanes
 * crosses into PROT_NONE for exact vector trips. Alternate large signed
 * values to wrap vector partials while every scalar prefix fits in int. */
static int reductions(void) {
    long page = sysconf(_SC_PAGESIZE);
    if (page < 4096) return 10;
    unsigned char *mem = mmap(0, 10*page, PROT_NONE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    if (mem == MAP_FAILED) return 11;
    for (int i = 0; i < 10; i += 2)
        if (mprotect(mem+i*page, page, PROT_READ|PROT_WRITE)) return 12;
    if (signsum(NULL,-1,-9,3.0f,1) != -12) return 13;
    for (int n = 0; n <= 512; ++n) {
        unsigned char *b = mem + page - n;
        unsigned short *w = (unsigned short *)(mem + 3*page) - n;
        unsigned *d = (unsigned *)(mem + 5*page) - n;
        int *a = (int *)(mem + 7*page) - n;
        unsigned long *q = (unsigned long *)(mem + 9*page) - n;
        unsigned long sq = ~13ul, xq = 0xb24a814ce1a70709ul;
        unsigned sb = ~17u, sw = ~17u, st = ~17u;
        unsigned long sd = ~7ul;
        int sa = -5;
        for (int i = 0; i < n; ++i) {
            b[i] = i * 41 + n;
            w[i] = i * 1093 + n;
            d[i] = ~0u - i;
            a[i] = (i & 1) ? -1000000001 : 1000000000;
            q[i] = (~0ul - i) * (0x9e3779b97f4a7c15ul ^ n);
            sq += q[i]; xq ^= q[i];
            sb += b[i]; sw += w[i]; st += (unsigned char)w[i];
            sd += d[i]; sa += a[i];
        }
        if (bytesum(b,n,~17u) != sb || observed(b,n,~17u) != sb) return 14;
        if (wordsum(w,n,~17u) != sw || truncated(w,n,~17u) != st) return 15;
        if (fullsum(d,n,~7ul) != sd) return 16;
        if (sum64(q,n,~13ul) != sq || xors(q,n,0xb24a814ce1a70709ul) != xq) return 18;
        if (signsum(a,n,-5,2.0f,n&1) != sa + (n&1 ? -2 : 2)) return 17;
    }
    return munmap(mem,10*page);
}
extern unsigned sum(const unsigned *, unsigned long);
extern void chain(unsigned *, const unsigned *, unsigned long, unsigned);
extern void reverse(unsigned *, const unsigned *, unsigned long, unsigned);
extern void fill(unsigned *, unsigned long, unsigned);
extern void floats(double *, const double *, unsigned long, double);
int main(void) {
    int result = reductions();
    if (result) return result;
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
        if (sum(a+o,n) != s || xors(b+o,n,7) != t) return 1;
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
                env = dict(os.environ, AIR_CROSS_SSA_TRACE='1', AIR_ALLOC_VERIFY='1')
                opts = ['--air-cross-ssa', '--air-cross-alloc']
                if mode != 'default':
                    opts.append('--no-air-cross-simd' if mode == 'off' else '--air-cross-simd')
                if mode == 'novec': opts.append('--no-air-loop-vectorize')
                obj = mode + '.o'
                proc = sp.run([cc, level, '-march=' + arch, *opts, '-c', 'unit.c', '-o', obj],
                              env=env, cwd=root, check=True, capture_output=True, text=True)
                lines = [s for s in proc.stderr.splitlines() if s.startswith('cross-simd ')]
                if mode == 'native':
                    widened = 0 if reg == 'xmm' else 3
                    assert len(lines) == 8 + widened, proc.stderr
                    assert sum(bool(re.search(reg + '=[1-9]', s)) for s in lines) == (11 if reg == 'ymm' else 8)
                    assert sum('phis=0 ' not in s for s in lines) == 4 + widened
                    assert all('spilled=0 ' in s for s in lines)
                    asm = sp.check_output(['objdump', '-d', '-Mintel', obj], cwd=root, text=True)
                    assert re.search(r'\bv?paddd\s+' + reg + r'(?:[0-9]|1[0-3]),', asm), asm
                    for name in ('signsum', 'sum', 'sum64', 'xors'):
                        body = asm.split('<' + name + '>:')[1].split('\n\n')[0]
                        # A scratch vector store is invisible to the allocator's spill count.
                        assert not re.search(r'\bv?mov\w*\s+[XYZ]MMWORD PTR', body), body
                        assert re.search(r'\bv?pshufd\s+.*0x4e', body), body
                        assert re.search(r'\bv?movq\s+r\w+,xmm', body), body
                        if reg != 'xmm':
                            op = 'vpxorq?' if name == 'xors' else 'vpadd[qd]'
                            assert re.search(r'\b' + op + r'\s+[^\n]+,[YZ]MMWORD PTR', body), body
                        else:
                            assert not re.search(r'\b(?:padd[qd]|pxor)\s+[^\n]+,XMMWORD PTR', body), body
                        if reg == 'zmm':
                            assert body.count('vshufi32x4') == 2, body
                        elif reg == 'ymm':
                            assert 'vperm2i128' in body, body
                        else:
                            assert not re.search(r'\bv\w+\s+xmm', body), body
                    for name, op in [('bytesum', 'vpmovzxbd'), ('wordsum', 'vpmovzxwd'),
                                     ('fullsum', 'vpmovzxdq')]:
                        body = asm.split('<' + name + '>:')[1].split('\n\n')[0]
                        assert (op in body) == bool(widened), body
                        if widened:
                            assert 'vperm2i128' in body and 'vmovq' in body, body
                            assert not re.search(r'vmov\w*\s+YMMWORD PTR', body), body
                    for name in ('truncated', 'observed'):
                        body = asm.split('<' + name + '>:')[1].split('\n\n')[0]
                        assert 'vpmovzx' not in body, body
                else:
                    assert not lines
                if mode == 'off':
                    assert (root / obj).read_bytes() == (root / 'default.o').read_bytes()
                if feature in flags and mode != 'default':
                    sp.run(['gcc', '-O0', '-no-pie', 'main.c', obj, '-o', 'check'], cwd=root, check=True)
                    sp.run(['./check'], cwd=root, check=True)

    # Resolved native policy ignores old activation environment, including
    # the default when no explicit feature switch was given.
    keys=('AIR_CROSS_SSA','AIR_CROSS_SSA_ALLOC','AIR_CROSS_SSA_SIMD','AIR_CROSS_SSA_LOOP_LOANS')
    clean=dict(os.environ,AIR_CROSS_SSA_TRACE='1',AIR_ALLOC_VERIFY='1')
    for key in keys: clean.pop(key,None)
    legacy_on=dict(clean,**{k:'1' for k in keys})
    legacy_off=dict(clean,**{k:'0' for k in keys})
    def policy(label,opts,env,expected):
        obj=label+'.o'
        proc=sp.run([cc,'-march=x86-64',*opts,'-c','unit.c','-o',obj],
                    env=env,cwd=root,check=True,capture_output=True,text=True)
        lines=[s for s in proc.stderr.splitlines() if s.startswith('cross-simd ')]
        assert bool(lines)==expected,proc.stderr
        sp.run(['gcc','-O0','-no-pie','main.c',obj,'-o','check'],cwd=root,check=True)
        sp.run(['./check'],cwd=root,check=True)
        return (root/obj).read_bytes()
    ordinary=policy('policy-base',['-O3'],clean,False)
    assert ordinary==policy('policy-base-legacy-on',['-O3'],legacy_on,False)
    agg=policy('policy-tier3',['--air-tier3'],clean,True)
    assert agg==policy('policy-tier3-legacy-off',['--air-tier3'],legacy_off,True)
    assert agg==policy('policy-cli',['-O3-aggressive','--air-cross-ssa','--air-cross-alloc',
        '--air-cross-simd','--air-cross-loop-loans'],legacy_off,True)
    agg_off=policy('policy-tier3-off',['--air-tier3','--no-air-cross-ssa'],clean,False)
    no_simd=policy('policy-no-simd-clean',['-O3-aggressive','--no-air-cross-simd'],clean,False)
    assert no_simd==policy('policy-no-simd',['-O3-aggressive','--no-air-cross-simd'],legacy_on,False)
    assert agg_off==policy('policy-no-alloc',['-O3-aggressive','--no-air-cross-alloc'],legacy_on,False)
    assert agg_off==policy('policy-no-ssa',['-O3-aggressive','--no-air-cross-ssa'],legacy_on,False)
    print('aggressive cross SIMD policy/precedence: PASS')
