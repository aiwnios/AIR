"""Check narrow default O3 SSA LICM, exact effects, and opt-outs against GCC."""
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess as sp
import sys
import tempfile

if platform.system() != 'Linux' or platform.machine() not in ('x86_64', 'amd64') or not shutil.which('gcc'):
    sys.exit(77)
cc = str(Path(sys.argv[1]).resolve())
unit = r'''
typedef unsigned long long U;
extern U upass(U,U);
extern double dpass(double,U);
U words(unsigned n, U x, U y, U salt) {
    U acc = salt;
    unsigned i = 0;
    do { acc = ((acc >> 3) ^ (x * y + i)) + (acc << 3); }
    while (++i < n);
    return acc;
}
U small_words(unsigned n, U x, U y, U salt) {
    U acc = salt;
    for (unsigned i = 0; i < n; ++i) acc = ((acc >> 3) ^ (x * y + i)) + (acc << 3);
    return acc;
}
U nested(unsigned n, unsigned m, U x, U y, U acc) {
    for (unsigned i = 0; i < n; ++i) {
        U key = x * y + i;
        for (unsigned j = 0; j < m; ++j)
            acc = ((acc >> 3) ^ (key * y + j)) + (acc << 3);
    }
    return acc;
}
unsigned same_alias(unsigned *p, unsigned *q, unsigned n) {
    unsigned sum = 0, i = 0;
    do { sum += *p; *q = i + 1; } while (++i < n);
    return sum;
}
unsigned no_alias(unsigned *restrict p, unsigned *restrict q, unsigned n) {
    unsigned sum = 0, i = 0;
    do { sum += *p; *q = i + 1; } while (++i < n);
    return sum;
}
unsigned skipload(const unsigned *p, unsigned n) {
    unsigned sum = 0, i = 0;
    while (i < n) sum += *p + i++;
    return sum;
}
double changing_rounding(unsigned n, double a, double b, int (*next)(unsigned)) {
    double sum = 0;
    unsigned i = 0;
    do { sum += a / b; next(i); } while (++i < n);
    return sum;
}
double store_then_divide(int *flag, unsigned n, double a, double b) {
    double sum = 0;
    unsigned i = 0;
    do { *flag = 7; sum += a / b + (double)i; } while (++i < n);
    return sum;
}
'''
# Retain a large ordinary CFG after each loop, without changing its
# result: independently compiled callees return their first argument.
def exits(value, tag, callee):
    rows = ''.join(f'case {i}: return {callee}({value},{tag}+{i * 13 + 19});' for i in range(80))
    return f'switch ({tag}%80) {{{rows}}} return {value};'

unit = unit.replace('return acc;\n}', exits('acc','n','upass') + '\n}', 1)
for name,callee in (('same_alias','upass'), ('no_alias','upass'),
                    ('skipload','upass'), ('changing_rounding','dpass'),
                    ('store_then_divide','dpass')):
    a = unit.index(name + '(')
    b = unit.index('\n}', a)
    unit = unit[:a] + unit[a:b].replace('return sum;', exits('sum','n',callee)) + unit[b:]
driver = r'''
#define _GNU_SOURCE
#include <fenv.h>
#include <stdio.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
typedef unsigned long long U;
U upass(U x, U unused) { (void)unused; return x; }
double dpass(double x, U unused) { (void)unused; return x; }
U words(unsigned, U, U, U);
U small_words(unsigned, U, U, U);
U nested(unsigned, unsigned, U, U, U);
unsigned same_alias(unsigned *, unsigned *, unsigned);
unsigned no_alias(unsigned *, unsigned *, unsigned);
unsigned skipload(const unsigned *, unsigned);
double changing_rounding(unsigned, double, double, int (*)(unsigned));
double store_then_divide(int *, unsigned, double, double);
static int change(unsigned i) { (void)i; return fesetround(FE_DOWNWARD); }
static U rng = 0xc04b12430bead81ULL;
static U next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
int main(void) {
    volatile double a = 1, b = 10, q0, q1;
    fesetround(FE_UPWARD); q0 = a / b;
    fesetround(FE_DOWNWARD); q1 = a / b;
    double expect = q0 + q1;
    fesetround(FE_UPWARD);
    double got = changing_rounding(2, a, b, change);
    fesetround(FE_TONEAREST);
    if (got != expect) { fprintf(stderr, "rounding expected %a, got %a\n", expect, got); return 1; }

#ifdef __GLIBC__
    struct rlimit lim = {0, 0};
    setrlimit(RLIMIT_CORE, &lim);
    int *flag = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (flag == MAP_FAILED) return 2;
    pid_t pid = fork();
    if (pid < 0) return 2;
    if (!pid) { feenableexcept(FE_DIVBYZERO); (void)store_then_divide(flag, 1, 1, 0); _exit(33); }
    int w = 0;
    if (waitpid(pid, &w, 0) != pid || !WIFSIGNALED(w) || WTERMSIG(w) != SIGFPE || *flag != 7) {
        fprintf(stderr, "store-before-trap expected 7, got %d\n", *flag); return 3;
    }
    munmap(flag, 4096);
#endif
    for (unsigned i = 0; i < 2048; ++i) {
        U x = next(), y = next(), z = next();
        unsigned n = i % 47, m = i % 29, p = (unsigned)x, q = (unsigned)y, alias = p;
        U w0 = words(n, x, y, z), w1 = nested(n, m, x, y, z);
        w0 ^= small_words(n, x, y, z);
        unsigned v0 = no_alias(&p, &q, n), v1 = same_alias(&alias, &alias, n);
        printf("%llx %llx %u %u %u %u %u\n", w0, w1, v0, v1, q, alias, skipload(n ? &p : 0, n));
    }
}
'''

with tempfile.TemporaryDirectory() as work:
    d = Path(work)
    (d / 'unit.c').write_text(unit)
    (d / 'driver.c').write_text(driver)
    def run(*cmd, env=None):
        p = sp.run(cmd, cwd=d, capture_output=True, timeout=120, env=env)
        if p.returncode:
            raise RuntimeError(f'{cmd}: {p.returncode}\n{p.stderr.decode()}')
        return p
    run('gcc', '-O0', '-frounding-math', 'unit.c', 'driver.c', '-lm', '-o', 'oracle')
    reference = run('./oracle').stdout
    clean = {k: v for k, v in os.environ.items() if not k.startswith('AIR_')}
    trace = dict(clean, AIR_ALLOC_VERIFY='1', AIR_CROSS_SSA_TRACE='1')
    for mode, flags, env, active in (
        ('o3', ['-O3'], trace, True),
        ('o3-aggressive', ['-O3-aggressive'], trace, True),
        ('no-licm', ['-O3','--no-air-licm'], trace, False),
        ('no-cross', ['-O3','--no-air-cross-ssa'], trace, False),
        ('no-alloc', ['-O3','--no-air-cross-alloc'], trace, False),
        ('retired-residency-env', ['-O3'], dict(trace,AIR_X64_SSA_RESIDENCY='0'), True),
        ('retired-licm-env', ['-O3'], dict(trace,AIR_X64_SSA_LICM='0'), True),
        ('retired-force-licm-env', ['-O2'], dict(trace,AIR_X64_SSA_LICM='1'), False),
        ('legacy-o2', ['-O2'], trace, False),
        ('fast-o3', ['-O3','--air-schedule=fast'], trace, False),
    ):
        result = run(cc, *flags, '-ftrapping-math', '-c', 'unit.c', '-o', 'unit.o', env=env)
        rows = {n.decode(): (int(h), int(loads)) for n, h, loads in re.findall(
            rb'^cross (\w+) applied=1 .*licm=(\d+) loads=(\d+)', result.stderr, re.M)}
        if 'small_words' in rows:
            raise RuntimeError(f'{mode}: unexpected expanded scalar SSA admission')
        if active:
            if not rows.get('words', (0, 0))[0] or not rows.get('no_alias', (0, 0))[1]:
                raise RuntimeError(f'{mode}: no default O3 word and load hoist:\n{result.stderr.decode()}')
            for n in ('changing_rounding', 'store_then_divide', 'same_alias', 'skipload'):
                if rows.get(n, (0, 0))[1] or (n in ('changing_rounding', 'store_then_divide') and rows.get(n, (0, 0))[0]):
                    raise RuntimeError(f'{mode}: unexpected hoist for {n}: {rows[n]}')
        elif any(h or loads for h, loads in rows.values()):
            raise RuntimeError(f'{mode}: LICM opt-out was ignored: {rows}')
        run('gcc', '-O0', '-frounding-math', 'unit.o', 'driver.c', '-lm', '-o', 'app')
        if run('./app').stdout != reference:
            raise RuntimeError(f'{mode}: 2048-row GCC comparison mismatch')
