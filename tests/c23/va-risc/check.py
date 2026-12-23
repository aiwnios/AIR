#!/usr/bin/env python3
"""Variadic function definitions on AArch64/RV64: AIRcc output vs GCC+QEMU.

Compiles one program with mixed int/double/pointer varargs, more than eight
arguments, named FP arguments before the ellipsis, and va_copy, then runs the
AIRcc and GCC binaries under qemu and requires identical stdout.  Skips (77)
when the cross compiler or qemu is unavailable.
"""
import argparse, os, shutil, subprocess as sp, sys, tempfile
from pathlib import Path

PROG = r"""
#include <stdio.h>
#include <stdarg.h>
static void show(const char *tag, int n, ...) {
  va_list ap, cq;
  va_start(ap, n);
  va_copy(cq, ap);
  printf("%s:", tag);
  for (int i = 0; i < n; i++) {
    if (i % 3 == 0) printf(" i%d", va_arg(ap, int));
    else if (i % 3 == 1) printf(" d%.4f", va_arg(ap, double));
    else printf(" p%s", va_arg(ap, char *));
  }
  printf(" | copy i%d d%.4f", va_arg(cq, int), va_arg(cq, double));
  va_end(cq); va_end(ap); printf("\n");
}
static double mixed(int a, double b, long c, double d, ...) {
  va_list ap; va_start(ap, d);
  double r = a + b + c + d;
  r += va_arg(ap, int); r += va_arg(ap, double);
  r += (long)va_arg(ap, long); r += va_arg(ap, double);
  r += va_arg(ap, int);
  va_end(ap); return r;
}
static long eight(int a, int b, int c, int d, int e, int f, int g, int h, ...) {
  va_list ap; va_start(ap, h);
  long r = a + b + c + d + e + f + g + h;
  r += va_arg(ap, int); r += va_arg(ap, long); r += va_arg(ap, int);
  va_end(ap); return r;
}
int main(void) {
  show("a", 9, 10, 1.5, "x", 20, 2.5, "y", 30, 3.5, "z");
  show("b", 12, 1, 1.25, "p", 2, 2.25, "q", 3, 3.25, "r", 4, 4.25, "s");
  printf("m %.4f\n", mixed(1, 2.5, 3, 4.5, 5, 6.5, 7L, 8.5, 9));
  printf("e %ld\n", eight(1, 2, 3, 4, 5, 6, 7, 8, 9, 10L, 11));
  return 0;
}
"""

TARGETS = {
    'aarch64': ('aarch64-linux-gnu-gcc', 'qemu-aarch64', '/usr/aarch64-linux-gnu'),
    'riscv64': ('riscv64-linux-gnu-gcc', 'qemu-riscv64', '/usr/riscv64-linux-gnu'),
}


def run(cmd, **kw):
    return sp.run(cmd, capture_output=True, text=True, **kw)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--aircc', required=True)
    ap.add_argument('--target', choices=sorted(TARGETS), required=True)
    a = ap.parse_args()
    gcc, qemu, sysroot = TARGETS[a.target]
    if not (shutil.which(gcc) and shutil.which(qemu)):
        return 77
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / 'va.c'
        src.write_text(PROG)
        out = {}
        for name, cc in (('air', [a.aircc, f'--target={a.target}-linux-gnu', '-O2']),
                        ('gcc', [gcc, '-O2'])):
            obj = td / f'{name}.o'
            r = run([*cc, '-std=gnu11', '-D_GNU_SOURCE', '-c', str(src), '-o', str(obj)])
            if r.returncode:
                print(f'{name} compile failed:\n{r.stderr}', file=sys.stderr)
                return 1
            exe = td / f'{name}.exe'
            r = run([gcc, str(obj), '-o', str(exe)])
            if r.returncode:
                print(f'{name} link failed:\n{r.stderr}', file=sys.stderr)
                return 1
            r = run([qemu, '-L', sysroot, str(exe)], timeout=300)
            if r.returncode:
                print(f'{name} run failed rc={r.returncode}\n{r.stderr}', file=sys.stderr)
                return 1
            out[name] = r.stdout
        if out['air'] != out['gcc']:
            print('output mismatch\nAIR:\n' + out['air'] + 'GCC:\n' + out['gcc'], file=sys.stderr)
            return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
