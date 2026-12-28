"""Seeded independent binary64 oracle for the optional exact SIMD sum proof.
Usage: python3 exact_sum_grid.py build/airpl
"""
import math
import random
import subprocess
import sys
import tempfile

rng = random.Random(529103)
lines = ['⎕CT←0']

def fmt(x):
    return repr(x).replace('-', '¯')

def bind(var, xs):
    lines.append(var + '←' + ' '.join(map(fmt, xs)))

for i in range(180):
    n = rng.randint(32, 90)
    q = rng.choice([-500, -30, -5, -1, 0, 3, 37, 490])
    b = rng.choice([8, 24, 31, 51, 52])
    def vector():
        return [math.ldexp(float(rng.randrange(-(1 << b), 1 << b)), q) for _ in range(n)]
    a, w = vector(), vector()
    choice = i % 4
    if choice == 0:
        expr = '+/V'; vs = a
    elif choice == 1:
        expr = '+/V+W'; vs = [x+y for x, y in zip(a, w)]
    elif choice == 2:
        expr = '+/V×W'; vs = [x*y for x, y in zip(a, w)]
    else:
        expr = '+/(V-W)×(V-W)'; vs = [(x-y)*(x-y) for x, y in zip(a, w)]
    acc = vs[0]
    for value in vs[1:]: acc += value
    if not math.isfinite(acc): continue  # extended-range oracle is a separate concern
    bind('V', a); bind('W', w)
    lines.append('⎕←(' + expr + ')≡' + fmt(acc))

count = sum(l.startswith('⎕←') for l in lines)
with tempfile.NamedTemporaryFile(mode='w', suffix='.apl', encoding='utf-8') as f:
    f.write('\n'.join(lines)+'\n'); f.flush()
    for mode in (['--ref'], ['--force-jit'], ['--force-jit', '--no-cross-ssa']):
        p = subprocess.run([sys.argv[1], '--dyalog-fold', *mode, f.name], capture_output=True, text=True, check=True)
        results = p.stdout.splitlines()
        assert results == ['1']*count, (mode, [(i, s) for i, s in enumerate(results) if s != '1'][:5], p.stderr)
        print(mode, count, 'exact binary64 sum results: PASS')
