"""Run AIRcc functions and fixed-width allocator probes with the AArch64 GCC ABI."""
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

CC = str(Path(sys.argv[1]).resolve())
EMIT = str(Path(sys.argv[2]).resolve())
GCC = 'aarch64-linux-gnu-gcc'
QEMU = 'qemu-aarch64'
if not shutil.which(GCC) or not shutil.which(QEMU):
    if os.environ.get("AIR_REQUIRE_A64_CROSS") == "1":
        raise SystemExit("required AArch64 GCC or QEMU unavailable")
    print("AArch64 GCC or QEMU unavailable, skipping execution")
    sys.exit(0)

KERNELS = r"""
typedef unsigned long U;
extern U opaque(U);
U swap(U a, U b, U n) {
    while (n--) { U t=a; a=b; b=t; }
    return a*7+b;
}
U chain(const unsigned *p, U n, U a) {
    unsigned s= 0UL;
    for (U i= 0UL; i<n; ++i) s += p[i]+(unsigned)a;
    return s;
}
U through(U a, U b, U n) {
    U t= 0UL;
    for (U i= 0UL; i<n; ++i) {
        U z=t+a;
        t=opaque(z) ^ (z+b);
    }
    return t;
}
double realfp(double x, double y, U n) {
    while(n--) { double tmp=x; x=y+0.125; y=tmp; }
    return x + y*3;
}
"""
KERNELS += 'U many(const U *p, U n) {\n'
KERNELS += ''.join(f'    U a{i} = 0;\n' for i in range(16))
KERNELS += '    for (U i=0; i<n; ++i) {\n'
KERNELS += ''.join(f'        a{i} += p[{i}];\n' for i in range(16))
KERNELS += '    }\n    return ' + '+'.join(f'a{i}*{i+3}' for i in range(16)) + ';\n}\n'

HARNESS = r"""
#include <assert.h>
#include <string.h>
typedef unsigned long U;
typedef double (*Kernel)(U, unsigned char *, double, void (*)(void));
#define DECL(name) extern double name(U, unsigned char *, double, void (*)(void))
DECL(plain); DECL(critical); DECL(pressure); DECL(clobbered);
DECL(trial_plain); DECL(trial_critical); DECL(trial_pressure); DECL(trial_clobbered);
extern U swap(U, U, U);
extern U chain(const unsigned *, U, U);
extern U many(const U *, U);
extern U through(U,U,U);
extern double realfp(double, double, U);
extern void smash(void);
U opaque(U x) { smash(); return x * 13 + 19; }
int main(void) {
    Kernel f[] = {plain, critical, pressure, clobbered,
                  trial_plain, trial_critical, trial_pressure, trial_clobbered};
    for (unsigned j = 0; j < 8; ++j) {
        for (unsigned n = 0; n < 24; ++n) {
            unsigned char a[258], b[258];
            for (unsigned i = 0; i < sizeof a; ++i) a[i] = b[i] = i * 29 + n;
            if (n&1) for (unsigned i = 0; i < (j%4 == 2 ? 16 : 2); ++i)
                memcpy(b+1+i*16, a+1+(i^1)*16, 16);
            assert(f[j](n,a+1,0.25,smash) == n + 0.25);
            assert(!memcmp(a,b,sizeof a));
        }
    }
    unsigned data[513];
    U w[16], s = 0, t = 0, h = 0, a = 0xabcdef0123456789UL, b = 11;
    double x = 1.25, y = 0.5;
    for (unsigned i = 0; i < 16; ++i) { w[i] = a*(i+1); h += w[i]*(i+3); }
    for (unsigned n = 0; n <= 512; ++n) {
        assert(swap(a,b,n) == ((n&1) ? b*7+a : a*7+b));
        assert(chain(data,n,a) == s);
        assert(through(a,b,n) == t);
        assert(realfp(1.25,0.5,n) == x + y*3);
        assert(many(w,n) == h*n);
        data[n] = (unsigned)(n * a);
        s = (unsigned)(s + data[n] + (unsigned)a);
        U z = t+a;
        t = opaque(z) ^ (z+b);
        double tmp = x; x = y+0.125; y = tmp;
    }
}
"""

# The low D halves of v8-v15 survive AAPCS64 calls. Destroy every upper
# half, all remaining SIMD registers and the caller-saved x0-x17.
smash = '.text\n.global smash\nsmash:\n'
for i in range(18):
    smash += f'mov x{i}, #777\n'
for i in range(32):
    smash += f'ins v{i}.d[1], x0\n' if 8 <= i <= 15 else f'movi v{i}.16b, #165\n'
smash += 'ret\n'

with tempfile.TemporaryDirectory() as work:
    root = Path(work)
    (root / 'kernels.c').write_text(KERNELS)
    (root / 'main.c').write_text(HARNESS)
    (root / 'smash.s').write_text(smash)
    env = dict(os.environ, AIR_CROSS_SSA='1', AIR_CROSS_SSA_TRACE='1',
               AIR_CROSS_SSA_ALLOC='1', AIR_CROSS_SSA_SIMD='1')

    def run(*cmd, mode=env):
        return sp.run(cmd, cwd=root, env=mode, capture_output=True, text=True, check=True)

    log = run(EMIT, 'generated.s').stderr
    assert 'neon=2 spilled=0' in log and 'neon=0 spilled=2' in log, log
    run(GCC, '-O2', '-c', 'main.c', 'smash.s', 'generated.s')
    for level in ('-O2', '-O3'):
        for compiler, opts, enabled in [
            (GCC, [], False),
            (CC, ['--target=aarch64-linux-gnu','--air-cross-ssa','--no-air-cross-alloc','--air-cross-simd'], False),
            (CC, ['--target=aarch64-linux-gnu','--air-cross-ssa','--air-cross-alloc','--air-cross-simd'], True),
            (CC, ['--target=aarch64-linux-gnu','--air-cross-ssa','--air-cross-alloc','--air-cross-simd','--no-air-cross-snapshots'], True),
            (CC, ['--target=aarch64-linux-gnu','--air-cross-ssa','--air-cross-alloc','--air-cross-simd','--air-cross-snapshots'], True),
        ]:
            log = run(compiler, level, *opts, '-c', 'kernels.c', '-o', 'unit.o').stderr
            if enabled:
                assert re.search(r'cross-a64 .*resident_phis=[1-9]', log), log
                assert re.search(r'cross-a64 .*fp=[1-9]', log), log
                if '--air-cross-snapshots' in opts:
                    assert re.search(r'cross-snapshot a64 .*reused=[1-9]\d*',log),log
                else:
                    assert 'cross-snapshot ' not in log
                    if '--no-air-cross-snapshots' in opts:
                        assert prior == (root/'unit.o').read_bytes()
                    else: prior = (root/'unit.o').read_bytes()
            else:
                assert 'cross-a64' not in log
            run(GCC, '-static', 'main.o', 'smash.o', 'generated.o', 'unit.o', '-o', 'check')
            run(QEMU, './check')

    clean=dict(os.environ,AIR_CROSS_SSA_TRACE='1')
    for key in ('AIR_CROSS_SSA','AIR_CROSS_SSA_ALLOC','AIR_CROSS_SSA_SIMD','AIR_CROSS_SSA_LOOP_LOANS'):
        clean.pop(key,None)
    off=dict(clean,AIR_CROSS_SSA='0',AIR_CROSS_SSA_ALLOC='0',AIR_CROSS_SSA_SIMD='0')
    def policy(label,opts,mode,expected):
        obj=label+'.o'
        log=run(CC,'--target=aarch64-linux-gnu',*opts,'-c','kernels.c','-o',obj,mode=mode).stderr
        assert ('cross-a64 blocks=' in log)==expected,log
        run(GCC,'-static','main.o','smash.o','generated.o',obj,'-o','check')
        run(QEMU,'./check')
        return (root/obj).read_bytes()
    normal=policy('policy-base',['-O3'],clean,False)
    assert normal==policy('policy-base-legacy-on',['-O3'],env,False)
    agg=policy('policy-aggressive',['-O3-aggressive'],clean,True)
    assert agg==policy('policy-aggressive-legacy-off',['-O3-aggressive'],off,True)
    assert agg==policy('policy-explicit',['-O3-aggressive','--air-cross-ssa','--air-cross-alloc','--air-cross-simd'],off,True)
    agg_off=policy('policy-agg-off',['--air-tier3','--no-air-cross-alloc'],clean,False)
    assert agg_off==policy('policy-off',['--air-tier3','--no-air-cross-alloc'],env,False)
    print('AArch64 aggressive cross policy/precedence: PASS')
