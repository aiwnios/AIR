"""Check typed independent reductions through AIRcc, including both page boundaries."""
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
typedef unsigned long U;
typedef unsigned char B;

U two(const unsigned *p, const unsigned *q, U n) {
    unsigned a = 0xfffffffeu, b = 15;
    for (U i = 0; i < n; ++i) { a += p[i]; b += q[i]; }
    return ((U)a << 32) | b;
}
U three(const unsigned *p, const unsigned short *q, const B *r, U n) {
    unsigned a = 11, b = 0xfffffff0u, c = 0xfffeffffu;
    for (U i = 0; i < n; ++i) { a += p[i]; b += q[i]; c += r[i]; }
    return ((U)a << 32) ^ ((U)b << 16) ^ c;
}
U four(const U *p, const U *q, const U *r, const U *s, U n) {
    U a = 7, b = 8, c = 9, d = 10;
    for (U i = 0; i < n; ++i) { a += p[i]; b += q[i]; c += r[i]; d += s[i]; }
    return a + 3*b + 5*c + 7*d;
}
U descending(const unsigned *p, U n) {
    unsigned a = 0xfffffffeu;
    while (n > 0) { --n; a += p[n]; }
    return a + n;
}
U backwards(const int *p, const int *q, U n) {
    int a = -9, b = 11;
    while (n > 0) { --n; a += p[n]; b += q[n]; }
    return (U)a + (U)b*5;
}
void stripe(const B *p, U n, U *out) {
    unsigned a = 3, b = 0xfffffffeu, c = 5, d = 0xfffffff0u;
    while (n >= 16) {
        b += (unsigned)p[1]+p[5]+p[9]+p[13];
        a += (unsigned)p[0]+p[4]+p[8]+p[12];
        c += (unsigned)p[2]+p[6]+p[10]+p[14];
        d += (unsigned)p[3]+p[7]+p[11]+p[15];
        p += 16;
        n -= 16;
    }
    out[0] = a; out[1] = b; out[2] = c; out[3] = d;
    out[4] = n; out[5] = (U)p;
}
void revstripe(const B *p, U n, U *out) {
    unsigned a = 3, b = 0xfffffffeu, c = 5, d = 0xfffffff0u;
    while (n >= 16) {
        p -= 16;
        b += (unsigned)p[1]+p[5]+p[9]+p[13];
        a += (unsigned)p[0]+p[4]+p[8]+p[12];
        c += (unsigned)p[2]+p[6]+p[10]+p[14];
        d += (unsigned)p[3]+p[7]+p[11]+p[15];
        n -= 16;
    }
    out[0] = a; out[1] = b; out[2] = c; out[3] = d;
    out[4] = n; out[5] = (U)p;
}
U prefix(const unsigned *p, const unsigned *q, U n) {
    unsigned a = 0, b = 0;
    for (U i = 0; i < n; ++i) { a += p[i]; b += q[i] + a; }
    return ((U)a << 32) | b;
}
U truncated(const unsigned *p, const unsigned *q, U n) {
    unsigned a = 0, b = 0;
    for (U i = 0; i < n; ++i) { a += (unsigned short)p[i]; b += q[i]; }
    return a + b;
}
U observable(const volatile unsigned *p, U n) {
    unsigned a = 5;
    while (n > 0) { --n; a += p[n]; }
    return a;
}
U writing(unsigned *p, unsigned *q, U n) {
    unsigned a = 0, b = 0;
    for (U i = 0; i < n; ++i) { a += p[i]; b += q[i]; q[i+1] = a; }
    return a + b;
}
U sparse(const B *p, int n) {
    unsigned a = 0;
    for (int i = n - 200; i > 0; i -= 200) a += p[i];
    return a;
}
U predec(const unsigned *p, U n) {
    unsigned a = 0;
    while (n > 0) { a += p[n]; --n; }
    return a;
}
"""
# The reverse loop uses the updated pointer. A duplicate byte, a different
# stride, or a dependence between columns invalidates the packing proof.
stripe = KERNELS[KERNELS.index('void stripe'):KERNELS.index('void revstripe')]
KERNELS += stripe.replace('stripe', 'hole').replace('p[15]', 'p[14]')
KERNELS += stripe.replace('stripe', 'gap').replace('p += 16', 'p += 17')
KERNELS += stripe.replace('stripe', 'dependent').replace('p[15]', 'p[15]+a')
KERNELS += stripe.replace('stripe', 'signedbyte').replace('const B', 'const signed char')
KERNELS += stripe.replace('stripe', 'observed').replace('const B', 'const volatile B')
KERNELS += stripe.replace('stripe', 'wrongtrip').replace('n >= 16', 'n >= 15')

HARNESS = r"""
#include <sys/mman.h>
#include <unistd.h>
#include <assert.h>
#include <string.h>

typedef unsigned long U;
typedef unsigned char B;
U two(const unsigned *, const unsigned *, U);
U three(const unsigned *, const unsigned short *, const B *, U);
U four(const U *, const U *, const U *, const U *, U);
U descending(const unsigned *, U);
U backwards(const int *, const int *, U);
void stripe(const B *, U, U *);
void revstripe(const B *, U, U *);
U prefix(const unsigned *, const unsigned *, U);
U writing(unsigned *, unsigned *, U);

static B *page(void) {
    U size = sysconf(_SC_PAGESIZE);
    B *p = mmap(0, 3*size, PROT_NONE, MAP_ANONYMOUS|MAP_PRIVATE, -1, 0);
    assert(p != MAP_FAILED && !mprotect(p+size, size, PROT_READ|PROT_WRITE));
    return p+size;
}
int main(void) {
    B *pages[9];
    for (int i = 0; i < 9; ++i) pages[i] = page();
    for (int side = 0; side < 2; ++side) for (U n = 0; n <= 511; ++n) {
#define BUF(T,j) ((T *)(pages[j] + (side ? sysconf(_SC_PAGESIZE)-n*sizeof(T) : 0)))
        B *r = BUF(B,0);
        unsigned short *w = BUF(unsigned short,1);
        unsigned *p = BUF(unsigned,2), *q = BUF(unsigned,3);
        int *x = BUF(int,4), *y = BUF(int,5);
        U *u = BUF(U,6), *v = BUF(U,7), *t = BUF(U,8);
        unsigned a = 0xfffffffeu, b = 15, c = 0xfffffff0u, d = 0xfffeffffu;
        unsigned e = 0, f = 0;
        long g = -9, h = 11;
        U i0 = 7, i1 = 8, i2 = 9, i3 = 10;
        for (U i = 0; i < n; ++i) {
            a += p[i] = i * 0x9e3779b9u + n;
            b += q[i] = ~(unsigned)(i * 73u);
            c += w[i] = (unsigned short)(i * 127 + n);
            d += r[i] = (B)(i * 53 + n);
            e += p[i]; f += q[i] + e;
            /* Every scalar prefix fits, but partial SIMD lanes wrap. */
            g += x[i] = (i & 1) ? 2000000000 : -2000000000;
            h += y[i] = (int)(i % 23) - 10;
            i0 += u[i] = i * 0xdef123456789abcdUL;
            i1 += v[i] = ~u[i] + n;
            i2 += t[i] = 15*i + 3;
            i3 += u[i];
        }
        assert(two(p, q, n) == (((U)a << 32) | b));
        assert(two(p, p, n) == (((U)a << 32) | (unsigned)(e+15)));
        if (n > 1) {
            unsigned lo = e - p[0] + 15, hi = a - p[n-1];
            assert(two(p, p+1, n-1) == (((U)hi << 32) | lo));
        }
        assert(three(p, w, r, n) == (((U)(unsigned)(e+11) << 32) ^ ((U)c << 16) ^ d));
        assert(four(u,v,t,u,n) == i0 + 3*i1 + 5*i2 + 7*i3);
        assert(descending(p,n) == a);
        assert(backwards(x,y,n) == (U)g + (U)h*5);
        assert(prefix(p,q,n) == (((U)e << 32) | f));
        for (int rev = 0; rev < 2; ++rev) {
            U out[6];
            unsigned sums[] = {3, 0xfffffffeu, 5, 0xfffffff0u};
            U tail = n % 16;
            for (U j = 0; j < n-tail; ++j) sums[j%4] += r[j + (rev ? tail : 0)];
            if (rev) revstripe(r+n,n,out); else stripe(r,n,out);
            for (int j = 0; j < 4; ++j) assert(out[j] == sums[j]);
            assert(out[4] == tail && out[5] == (U)(r + (rev ? tail : n-tail)));
        }
        if (n) {
            unsigned want[512], s = 0, z = 0;
            memcpy(want,p,n*sizeof(*p));
            for (U i = 0; i+1 < n; ++i) { s += want[i]; z += want[i]; want[i+1] = s; }
            assert(writing(p,p,n-1) == (unsigned)(s+z));
            assert(!memcmp(want,p,n*sizeof(*p)));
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
    sp.run(['gcc', '-O2', '-c', 'main.c'], cwd=root, check=True)
    for level in ('-O2', '-O3'):
        sp.run(['gcc', level, '-no-pie', 'unit.c', 'main.o', '-o', 'oracle'], cwd=root, check=True)
        sp.run(['./oracle'], cwd=root, check=True)
        for arch, feature, reg in [('x86-64', 'sse2', 'xmm'), ('haswell', 'avx2', 'ymm'),
                                   ('skylake-avx512', 'avx512f', 'zmm')]:
            for mode in ('default', 'off', 'native', 'novec'):
                env = dict(os.environ, AIR_ALLOC_VERIFY='1', AIR_CV_TRACE='1', AIR_CROSS_SSA_TRACE='1')
                opts = ['--air-cross-ssa', '--air-cross-alloc']
                if mode != 'default':
                    opts.append('--no-air-cross-simd' if mode == 'off' else '--air-cross-simd')
                if mode == 'novec': opts.append('--no-air-loop-vectorize')
                obj = mode + '.o'
                proc = sp.run([cc, level, '-march=' + arch, *opts, '-c', 'unit.c', '-o', obj],
                              env=env, cwd=root, check=True, capture_output=True, text=True)
                lines = [s for s in proc.stderr.splitlines() if s.startswith('cross-simd ')]
                if mode == 'native':
                    wide = reg != 'xmm'
                    assert len(lines) == (7 if wide else 3), proc.stderr
                    assert all('phis=0 ' not in s and 'spilled=0 ' in s for s in lines)
                    asm = sp.check_output(['objdump', '-d', '-Mintel', obj], cwd=root, text=True)

                    def body(name):
                        return asm.split('<' + name + '>:')[1].split('\n\n')[0]

                    for name in ('two', 'backwards', 'descending'):
                        assert re.search(r'\bv?paddd\s+' + reg, body(name)), body(name)
                    if wide:
                        assert 'vpaddq' in body('four')
                        assert 'vpmovzxwd' in body('three') and 'vpmovzxbd' in body('three')
                    for name in ('stripe', 'revstripe'):
                        assert body(name).count('vpmovzxbd') == (2 if wide else 0), body(name)
                        if wide:
                            # The edge-copy block can turn a taken JAE into
                            # a forward JB followed by a backward JMP.
                            rows = [(int(m[1], 16), m[2]) for m in re.finditer(
                                r"(?m)^\s*([0-9a-f]+):[^\n]*?\t([^\t\n]+)$", body(name))]
                            loops = []
                            for pc, ins in rows:
                                br = re.match(r"(?:jae|jmp)\s+([0-9a-f]+)\s+<", ins)
                                if br and int(br[1], 16) < pc:
                                    span = "\n".join(op for pos, op in rows if int(br[1], 16) <= pos <= pc)
                                    if span.count("vpmovzxbd") == 2:
                                        loops.append(span)
                            assert len(loops) == 1, body(name)
                            loop = loops[0]
                            assert loop.count('vpaddd') == 2 and '[rbp' not in loop and '[rsp' not in loop
                    for name in ('prefix', 'truncated', 'observable', 'writing', 'sparse', 'predec',
                                 'hole', 'gap', 'dependent', 'signedbyte', 'observed', 'wrongtrip'):
                        assert not re.search(r'\bv?padd|vpmovzx', body(name)), body(name)
                else:
                    assert not lines
                if mode == 'off':
                    assert (root / obj).read_bytes() == (root / 'default.o').read_bytes()
                if feature in flags and mode != 'default':
                    sp.run(['gcc', '-no-pie', 'main.o', obj, '-o', 'check'], cwd=root, check=True)
                    sp.run(['./check'], cwd=root, check=True)
