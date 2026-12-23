"""ELF constructor/destructor delivery, priority, aliases, and diagnostics."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile

air, host = map(str, sys.argv[1:])
entry = r"""
#include <stdio.h>
#if !__has_attribute(constructor) || !__has_attribute(__destructor__)
#error missing startup attributes
#endif
static void early(void) __attribute__((__constructor__(100 + 1)));
static void early(void) { putchar('A'); }
static inline __attribute__((constructor)) void fallback(void) { putchar('C'); }
[[gnu::destructor(101)]] static void last(void) { puts("X"); }
static void first_exit(void) __attribute__((destructor));
static void first_exit(void) { putchar('Z'); }
int main(void) { putchar('M'); return 0; }
"""
other = r"""
#include <stdio.h>
static void between(void) __attribute__((constructor(200)));
static void between(void) { putchar('B'); }
static void between_exit(void) __attribute__((destructor(200)));
static void between_exit(void) { putchar('Y'); }
"""
with tempfile.TemporaryDirectory() as path:
    wd = Path(path)
    (wd/'entry.c').write_text(entry)
    (wd/'other.c').write_text(other)
    for cc in (host, air):
        for opt in ('-O0','-O2'):
            for f in ('entry','other'):
                sp.run([cc,'-std=gnu23',opt,'-ffunction-sections','-fdata-sections',
                        '-c',f+'.c','-o',f+'.o'],cwd=wd,check=True)
            sp.run([cc,'-Wl,--gc-sections','other.o','entry.o','-o','run'],cwd=wd,check=True)
            assert sp.check_output([wd/'run'],cwd=wd) == b'ABCMZYX\n'
    for source,diagnostic in [
        ('void f(void) __attribute__((constructor(65536)));','priority'),
        ('void f(void) __attribute__((constructor(101),constructor(102)));','conflicting constructor'),
        ('void f(int a) __attribute__((destructor));','no arguments'),
        ('int x __attribute__((constructor));','function declaration'),
    ]:
        (wd/'bad.c').write_text(source)
        result=sp.run([air,'-std=gnu23','-fsyntax-only','bad.c'],cwd=wd,capture_output=True,text=True)
        assert result.returncode and diagnostic in result.stderr,result.stderr
