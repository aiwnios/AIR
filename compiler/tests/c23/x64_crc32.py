#!/usr/bin/env python3
"""Exercise scoped CRC32C lowering without requiring SSE4.2 on the test host."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile


SOURCE = r'''
#ifdef __CRC32__
#error baseline unexpectedly has CRC32
#endif
#if __has_builtin(__builtin_ia32_crc32qi)
#error CRC32C should not be advertised in an unselected target
#endif
#pragma GCC push_options
#pragma GCC target("crc32")
#ifndef __CRC32__
#error selected target not reflected in the pragma macro
#endif
#if !__has_builtin(__builtin_ia32_crc32qi) || !__has_builtin(__builtin_ia32_crc32di)
#error missing builtin probes in target scope
#endif
#ifdef __SSE4_2__
#error crc32 alone did not enable the SSE4.2 feature set
#endif
extern __inline __attribute__((gnu_inline, always_inline)) unsigned wrap(unsigned a,unsigned v) {
    return __builtin_ia32_crc32qi(a,v);
}
unsigned c1(unsigned a,unsigned long long v) { return wrap(a,v); }
unsigned c2(unsigned a,unsigned long long v) { return __builtin_ia32_crc32hi(a,v); }
unsigned c4(unsigned a,unsigned long long v) { return __builtin_ia32_crc32si(a,v); }
unsigned long long c8(unsigned long long a,unsigned long long v) { return __builtin_ia32_crc32di(a,v); }
unsigned retained(unsigned,unsigned long long);
#pragma GCC push_options
#pragma GCC reset_options
#ifdef __CRC32__
#error reset leaked the optional target
#endif
int baseline(int x) { return x * 7 - 1; }
#pragma GCC pop_options
#ifndef __CRC32__
#error nested scope did not restore the outer target
#endif
unsigned c2again(unsigned a,unsigned long long v) { return __builtin_ia32_crc32hi(a,v); }
#pragma GCC pop_options
#ifdef __CRC32__
#error optional target leaked after pop_options
#endif
/* A previous declaration can carry the function-specific option. */
unsigned retained(unsigned a,unsigned long long v) { return __builtin_ia32_crc32si(a,v); }
'''

HARNESS = r'''
#include <cpuid.h>
#include <stdint.h>
extern int baseline(int);
extern unsigned c1(unsigned,unsigned long long), c2(unsigned,unsigned long long),
                c4(unsigned,unsigned long long), c2again(unsigned,unsigned long long),
                retained(unsigned,unsigned long long);
extern unsigned long long c8(unsigned long long,unsigned long long);
static uint32_t reference(uint32_t acc, uint64_t value,unsigned n) {
    for (unsigned j=0;j<n;j++,value>>=8) {
        acc ^= value & 255;
        for (unsigned k=0;k<8;k++) acc=(acc>>1)^((0u-(acc&1u))&0x82f63b78u);
    }
    return acc;
}
int main(void) {
    unsigned a,b,c,d;
    if (baseline(6)!=41) return 1;
    if (!__get_cpuid(1,&a,&b,&c,&d) || !(c & bit_SSE4_2)) return 0;
    uint64_t v=0x9fe74b5e0fc1a6c1ULL;
    for (unsigned i=0;i<10000;i++,v=v*6364136223846793005ULL+1) {
        unsigned start=(unsigned)(v>>29);
        if (c1(start,v)!=reference(start,v,1)) return 2;
        if (c2(start,v)!=reference(start,v,2) || c2again(start,v)!=reference(start,v,2)) return 3;
        if (c4(start,v)!=reference(start,v,4) || retained(start,v)!=reference(start,v,4)) return 4;
        if (c8(0xfaceface00000000ULL|start,v)!=reference(start,v,8)) return 5;
    }
    return 0;
}
'''

BAD = {
    'unselected.c': 'unsigned f(unsigned a) { return __builtin_ia32_crc32qi(a,1); }',
    'inside.c': 'void f(void) {\n#pragma GCC target("crc32")\n}',
    'inline-mismatch.c': '''#pragma GCC push_options
#pragma GCC target("crc32")
extern __inline __attribute__((always_inline,gnu_inline)) unsigned w(unsigned a) {
    return __builtin_ia32_crc32qi(a, 1);
}
#pragma GCC pop_options
unsigned f(unsigned a) { return w(a); }
''',
}


def run(cc, *args, cwd, ok=True):
    cmd = [cc, *args]
    result = sp.run(cmd, cwd=cwd, text=True, capture_output=True)
    assert (result.returncode == 0) == ok, (cmd, result.returncode, result.stderr)
    return result


def main(air, gcc):
    with tempfile.TemporaryDirectory(prefix='air-c23-crc32-') as name:
        work = Path(name)
        (work / 'crc.c').write_text(SOURCE)
        (work / 'harness.c').write_text(HARNESS)
        # CRC32 must be opt-in, and CPUID must run before any optional ISA.
        # A GCC configured for x86-64-v3 would otherwise start with CRC32.
        run(gcc, '-march=x86-64', '-O2', '-c', 'harness.c', '-o', 'harness.o', cwd=work)
        for f, source in BAD.items():
            (work / f).write_text(source)
        for compiler in (air, gcc):
            target = ('-march=x86-64',) if compiler == gcc else ()
            for opt in ('-O0', '-O2'):
                args = (compiler, '-std=gnu11', opt, '-fno-builtin', *target)
                run(*args, '-c', 'crc.c', '-o', 'crc.o', cwd=work)
                dis = sp.check_output(['objdump', '-dr', 'crc.o'], cwd=work, text=True)
                for name in ('c1','c2','c4','c8','c2again','retained','baseline'):
                    body = dis.split(f'<{name}>:', 1)[1].split('\n\n',1)[0]
                    assert (bool(re.search(r'\bcrc32\w*\s+',body)) == (name!='baseline')), body
                run(gcc, 'harness.o', 'crc.o', '-o', 'crc', cwd=work)
                sp.run([work / 'crc'], cwd=work, check=True)
                run(*args, '-Werror', '-c', '-D__CRC32__=1', 'unselected.c', cwd=work, ok=False)
                run(*args, '-c', 'inside.c', cwd=work, ok=False)
                run(*args, '-c', 'inline-mismatch.c', cwd=work, ok=False)
            if compiler == air:
                run(air, '-E', 'crc.c', '-o', 'crc.i', cwd=work)
                run(air, '-O2','-c','crc.i','-o','crc.o',cwd=work)
                run(gcc, 'harness.o', 'crc.o', '-o', 'crc', cwd=work)
                sp.run([work / 'crc'], cwd=work, check=True)


if __name__ == '__main__':
    main(*sys.argv[1:])
