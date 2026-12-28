"""Independent, seeded row-major Where and major-cell checks. Usage: ... airpl."""
import itertools
import math
from pathlib import Path
import random
import subprocess
import sys
import tempfile


def ints(v):
    return ' '.join(str(i).replace('-', '¯') for i in v) or '⍬'


def array(shape, values):
    return '(' + ints(shape) + '⍴' + (ints(values) if values else '0') + ')'


def check(exe):
    rng = random.Random(9411)
    lines, labels = [], []

    def compare(expr, expected):
        statement = f'({expr})≡{expected}'
        labels.append(statement)
        lines.append('⎕←' + statement)

    for io in (0, 1):
        lines.append(f'⎕IO←{io}')
        for _ in range(90):
            rank = rng.randrange(1, 5)
            cols = tuple(rng.randrange(0, 4) for _ in range(rank-1))
            nc = math.prod(cols)
            nr = rng.randrange(min(16, 1 + 32 // max(1, nc)))  # keep each input below parser limits
            def cell():
                return tuple(rng.choice([0,1,1,0,2]) for _ in range(nc))
            pool = [cell() for _ in range(5)]
            rows = [rng.choice(pool) for _ in range(nr)]
            other = [rng.choice(pool) for _ in range(rng.randrange(9))]
            shape = (nr, *cols)
            v = tuple(itertools.chain.from_iterable(rows))
            y = array(shape, v)
            z = array((len(other), *cols), tuple(itertools.chain.from_iterable(other)))
            mask = [int(a not in rows[:i]) for i,a in enumerate(rows)]
            seen = [a for a, yes in zip(rows, mask) if yes]
            compare('≠'+y, array((nr,), mask))
            compare('⍧'+y, array((nr,), mask))
            compare('∪'+y, array((len(seen),*cols), tuple(itertools.chain.from_iterable(seen))))
            compare(y+'⍧'+z, array((nr,), [other.count(a) for a in rows]))
            if rank == 1:
                xv, yv = [c[0] for c in rows], [c[0] for c in other]
                for op, result in [('∪',xv+[n for n in yv if n not in xv]),
                                   ('∩',[n for n in xv if n in yv]),('~',[n for n in xv if n not in yv])]:
                    compare(y+op+z,array((len(result),),result))
            coords = [c for c,n in zip(itertools.product(*(range(io,io+d) for d in shape)),v) for _ in range(n)]
            if rank == 1:
                compare('⍸'+y,array((len(coords),),[c[0] for c in coords]))
            elif coords:
                # Express one coordinate explicitly as a singleton vector of boxes.
                if len(coords)==1: expect='(1⍴⊂'+ints(coords[0])+')'
                else: expect='('+' '.join('('+ints(c)+')' for c in coords)+')'
                compare('⍸'+y,expect)
            else: compare('⍴⍸'+y,array((1,),[0]))
    with tempfile.TemporaryDirectory() as tmp:
        f=Path(tmp)/'cases.apl';f.write_text('\n'.join(lines)+'\n',encoding='utf-8')
        for flags in (['--ref'],['--force-jit'],['--force-jit','--strict-fp']):
            p=subprocess.run([exe,*flags,str(f)],capture_output=True,text=True)
            out=p.stdout.splitlines()
            if p.returncode or out!=['1']*len(labels):
                i=next((i for i,v in enumerate(out) if v!='1'),len(out))
                raise AssertionError((flags, i, labels[i:i+1], out[i:i+1], p.stderr[-500:]))
            print(' '.join(flags),len(labels),'checks passed')

    # g's output is observable: right argument before left, one call per
    # operand for Over; monadic Behind must not evaluate its argument twice.
    script = "g←{⎕←⍵ ⋄ ⍵}\n⎕←5 (-⍥g) 3\n⎕←8 (g⍛-) 5\n⎕←(g⍛+) 4\n"
    with tempfile.TemporaryDirectory() as tmp:
        f=Path(tmp)/'effects.apl';f.write_text(script, encoding='utf-8')
        for flags in (['--ref'],['--force-jit'],['--force-jit','--strict-fp']):
            p=subprocess.run([exe,*flags,str(f)],capture_output=True,text=True,check=True)
            assert p.stdout.splitlines()==['3','5','2','8','3','4','8'],(flags,p.stdout,p.stderr)
        print('Over and Behind side-effect order/count: PASS')


if __name__ == '__main__':
    check(sys.argv[1])
