"""Public driver regression: stateful CIR import and real ELF namespaces.

Usage: python3 full_lto.py /path/to/aircc /path/to/gcc
"""
import os
import pathlib
import re
import subprocess
import sys
import tempfile

air, host = map(os.path.abspath, sys.argv[1:3])

def run(*cmd):
    return subprocess.run(cmd, check=True, text=True, capture_output=True).stdout

caller = '''
#define LOCAL_MACRO 17
typedef struct Item { int x; } Item;
static int same = 2;
int *ap = &same;
extern int donor(int), lookup(void), publicAlias(int), keep(int), etext(int), clampNeg(int), usesLeaf(int);
typedef struct { long a, b; } Pair;
typedef struct { int v; int *p; } Ref;
extern Pair swapPair(Pair);
extern long mixPair(Pair, int, long);
extern Pair relayPair(long, long);
extern int derefRef(Ref);
int publicShadow(int x) { return x+70; }
int leaf(int x) { return x * 2; }
extern int shadowCaller(int);
int main(void) {
  Item t={2};
  if (donor(3)!=24 || donor(-1)!=22 || *ap!=2 || lookup()!=17) return 1;
  if (publicAlias(3)!=20 || keep(t.x)!=21 || etext(4)!=7) return 2;
  if (shadowCaller(7)!=18 || publicShadow(7)!=77 || LOCAL_MACRO!=17) return 3;
  if (clampNeg(-5)!=5 || clampNeg(3)!=3) return 4;
  if (usesLeaf(5)!=11) return 5;
  Pair q = swapPair((Pair){1, 2});
  if (q.a != 2 || q.b != 1) return 6;
  /* Aggregate mixed with scalars. */
  if (mixPair((Pair){3, 4}, 5, 7) != 26) return 7;
  /* Aggregate return through a call chain (relayPair -> makePair). */
  Pair r = relayPair(7, 8);
  if (r.a != 7 || r.b != 8) return 8;
  /* Struct containing a pointer, dereferenced in the callee. */
  int target = 5;
  if (derefRef((Ref){2, &target}) != 7) return 9;
  return 0;
}
'''
donor = '''
#ifdef LOCAL_MACRO
#error preprocessor state leaked across translation units
#endif
typedef struct Item { long x,y; } Item;
static volatile int same=15;
volatile int *bp=&same;
int donor(int v) { same+=v; return same*2-12; }
int lookup(void) { return *bp; }
static int aliased(int x) { return x+17; }
/* Two-block diamond: one branch, one join and a single return. */
int clampNeg(int x) { if (x < 0) x = -x; return x; }
extern int publicAlias(int) __attribute__((alias("aliased")));
__attribute__((noinline)) int keep(int x) { return x+19; }
int etext(int x) { return x+3; }
static __attribute__((noinline)) int publicShadow(int x) { return x+11; }
int shadowCaller(int x) { return publicShadow(x); }
/* A call inside an imported body: leaf is defined in the other unit. */
extern int leaf(int);
int usesLeaf(int x) { return leaf(x) + 1; }
/* 16-byte struct by value: home + copy + hidden sret home. */
typedef struct { long a, b; } Pair;
typedef struct { int v; int *p; } Ref;
Pair swapPair(Pair p) { Pair r; r.a = p.b; r.b = p.a; return r; }
long mixPair(Pair p, int k, long z) { return p.a * k + p.b + z; }
Pair makePair(long a, long b) { Pair p = {a, b}; return p; }
Pair relayPair(long a, long b) { return makePair(a, b); }
int derefRef(Ref r) { return r.v + *r.p; }
'''
with tempfile.TemporaryDirectory() as td:
    d = pathlib.Path(td)
    a, b = d/'a.c',d/'b.c'
    a.write_text(caller); b.write_text(donor)
    for cc, flags in ((host, ['-O2']), (air, ['-O2'])):
        exe = d/'control'
        run(cc,*flags,str(a),str(b),'-o',str(exe)); run(str(exe))
        asm=run('objdump','-drw','--disassemble=main',str(exe))
        assert '<donor>' in asm, asm
    for level in ('-O2','-O3'):
        for inputs in ((a,b),(b,a)):
            exe=d/'merged'
            run(air,level,'-flto=full',*map(str,inputs),'-o',str(exe))
            run(str(exe))
            main=run('objdump','-drw','--disassemble=main',str(exe))
            # The imported body performs observable volatile reads AND writes.
            assert '<donor>' not in main and '<lookup>' not in main, main
            assert '<clampNeg>' not in main, main
            # Nested import: a body containing a call is imported. The call
            # it contains targets this unit, so the owner filter keeps it.
            assert '<usesLeaf>' not in main, main
            assert '<swapPair>' not in main, main
            assert '<mixPair>' not in main and '<derefRef>' not in main, main
            # relayPair imports and the makePair call spliced in with it is
            # reconsidered from its recomputed signature.
            assert '<relayPair>' not in main and '<makePair>' not in main, main
            for withheld in ('keep','etext'):
                assert '<'+withheld+'>' in main, main
            syms=run('nm','-g','--defined-only',str(exe))
            for retained in ('donor','lookup','publicAlias','keep','etext','publicShadow'):
                assert re.search(r'\bT '+retained+r'$',syms,re.M), syms
    # Binding/section-dependent inputs must be rejected, or fall back with
    # the exact native behavior. Never let a weak definition become strong.
    x,y=d/'weak.c',d/'strong.c'
    x.write_text('__attribute__((weak)) int w(void){return 1;} int use(void){return w();}')
    y.write_text('extern int use(void); int w(void){return 9;} int main(void){return use()!=9;}')
    for cc,flags in ((host,[]),(air,[]),(air,['-flto=full'])):
        exe=d/'weakstrong'
        cp=subprocess.run([cc,'-O2',*flags,str(x),str(y),'-o',str(exe)],capture_output=True,text=True)
        if cp.returncode:
            assert flags and ('weak' in cp.stderr or 'resolution' in cp.stderr), cp.stderr
        else:
            run(str(exe))
    # An unused hidden declaration need not reach its native object at all.
    # It must not turn a separate public definition in another TU into HIDDEN.
    x.write_text('__attribute__((visibility("hidden"))) extern int exported(void); int main(void){return 0;}')
    y.write_text('int exported(void){return 0;}')
    for cc, flags in ((host,[]),(air,[]),(air,['-flto=full'])):
        exe = d/'unusedvis'
        cp=subprocess.run([cc,'-O2',*flags,str(x),str(y),'-o',str(exe)],capture_output=True,text=True)
        if cp.returncode:
            assert flags and 'visibility' in cp.stderr, cp.stderr
        else:
            assert re.search(r'FUNC\s+GLOBAL\s+DEFAULT\s+\d+\s+exported$',run('readelf','-Ws',str(exe)),re.M)
print('Full CIR: stateful donor, TU isolation, static relocations, alias and guarded bindings passed')
