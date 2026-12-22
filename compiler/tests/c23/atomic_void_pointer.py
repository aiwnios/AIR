#!/usr/bin/env python3
"""An opaque pointer can carry an atomic object's address without accessing it."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile

ACCEPT = r'''
extern void plain(void *);
extern void cn(const void *);
extern void vol(volatile void *);
extern void both(const volatile void *);
void call(_Atomic(int) *a, _Atomic int *b, const _Atomic(int) *c,
          volatile _Atomic(int) *d, const volatile _Atomic(long) *e) {
  plain(a); plain(b); cn(c); vol(d); both(e);
  void (*indirect)(void *) = plain;
  indirect(b);
}
void *ret(_Atomic int *x) { return x; }
void init(_Atomic(int) *a) { void *v = a; a = v; (void)a; }
'''
REJECT = (
    ('void f(const _Atomic(int) *x) { void *p=x; (void)p; }', 'const'),
    ('void f(volatile _Atomic(int) *x) { void *p=x; (void)p; }', 'volatile'),
    ('const void *f(volatile _Atomic(int) *x) { return x; }', 'volatile'),
    ('volatile void *f(const _Atomic(int) *x) { return x; }', 'const'),
    ('void f(int **x) {const int **p=x; (void)p;}', 'incompatible'),
    ('void f(_Atomic(int) **x) {int **p=x; (void)p;}', 'incompatible'),
    ('void f(int **x) {_Atomic(int) **p=x; (void)p;}', 'incompatible'),
    ('void f(_Atomic(int) *x) {int *p=x; (void)p;}', 'incompatible'),
    ('void f(int *x) {_Atomic(int) *p=x; (void)p;}', 'incompatible'),
)
RUNTIME = r'''
static void *volatile saved;
static const volatile void *volatile observed;
__attribute__((noinline)) void record(void *p) { saved=p; }
__attribute__((noinline)) void observe(const volatile void *p) { observed=p; }
int main(void) {
  _Atomic(int) a=14;
  volatile _Atomic(int) b=27;
  record(&a); observe(&b);
  _Atomic(int) *again=saved;
  const volatile _Atomic(int) *qualified=observed;
  if (again!=&a || qualified!=&b || *again!=14 || *qualified!=27) return 1;
  *again=53;
  return a==53 ? 0 : 2;
}
'''


def main():
    air,gcc=(str(Path(x).resolve()) for x in sys.argv[1:])
    with tempfile.TemporaryDirectory(prefix='air-opaque-atomic-') as name:
        work=Path(name)
        arg=work/'arg.c'
        for cc in (gcc,air):
            for std in ('c11','gnu11','c23','gnu23'):
                if cc==gcc and std.endswith('23'):
                    mode=sp.run((cc,'-std='+std,'-fsyntax-only','-x','c','-'),input='',
                                capture_output=True,text=True,timeout=20)
                    if mode.returncode:
                        std=std[:-2]+'2x'
                base=(cc,'-std='+std,'-Wall','-Werror','-pedantic-errors')
                arg.write_text(ACCEPT)
                sp.run((*base,'-fsyntax-only',arg),check=True,timeout=20)
                for src,want in REJECT:
                    arg.write_text(src)
                    x=sp.run((*base,'-fsyntax-only',arg),capture_output=True,text=True,timeout=20)
                    assert x.returncode and want in x.stderr, (cc,std,src,x.stderr)
            arg.write_text(RUNTIME)
            for opt in ('-O0','-O2'):
                target=work/'exe'
                sp.run((cc,'-std=gnu11',opt,'-Wall','-Werror',arg,'-o',target),check=True,timeout=20)
                sp.run((target,),check=True,timeout=20)


if __name__=='__main__':
    main()
