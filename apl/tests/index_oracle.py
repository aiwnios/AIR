"""Independent row-major oracle for simple bracket indexing; no Dyalog required."""
import itertools
import math
import random
import subprocess
import sys
import tempfile


def apl(vec):
    return ' '.join(map(str, vec)) if vec else '⍬'


def array(shape, values):
    return '(' + apl(shape) + '⍴' + (apl(values) if values else '0') + ')'


def main(exe):
    rng = random.Random(127093)
    script = []
    cases = 0
    for origin in (0, 1):
        script.append(f'⎕IO←{origin}')
        for trial in range(260):
            shape = [rng.randrange(0, 6) for _ in range(rng.randrange(1, 5))]
            source = list(range(1, 1 + math.prod(shape)))
            picks, output_shape, spec = [], [], []
            for size in shape:
                form = rng.randrange(4)
                if form == 0:
                    spec.append(''); picks.append(list(range(size))); output_shape.append(size)
                else:
                    if not size: cellshape = [0]
                    else: cellshape = [rng.randrange(0, 4) for _ in range(form - 1)]
                    sel = [rng.randrange(size) for _ in range(math.prod(cellshape))]
                    picks.append(sel); output_shape.extend(cellshape)
                    spec.append(array(cellshape,[v + origin for v in sel]))
            out, positions = [], []
            for coord in itertools.product(*picks):
                k = 0
                for extent, c in zip(shape,coord): k = k * extent + c
                out.append(source[k]); positions.append(k)
            src = array(shape,source)
            if trial % 2:  # Negative final stride, keeping the oracle independent of view details.
                src = '(⌽'+src+')'
                for i,v in enumerate(out):
                    out[i] = v + shape[-1] - 1 - 2 * ((v-1) % shape[-1])
            script.append('⎕←('+src+'['+';'.join(spec)+'])≡'+array(output_shape,out))
            cases += 1
            # Compare a transactional write with a detached row-major copy. Alternating
            # cases select scalar extension or a replacement with the exact result shape.
            if trial % 2:
                before = [v + shape[-1]-1 - 2*((v-1)%shape[-1]) for v in source]
            else: before = list(source)
            after = list(before)
            replacement = [rng.randrange(11, 99) for _ in out]
            if trial % 3:
                rhs = array(output_shape,replacement)
            else:
                scalar = rng.randrange(11,99); rhs = str(scalar)
                replacement = [scalar]*len(positions)
            for k,v in zip(positions,replacement): after[k] = v
            script.extend(['X←'+src, 'Old←X', 'X['+';'.join(spec)+']←'+rhs,
                           '⎕←X≡'+array(shape,after), '⎕←Old≡'+array(shape,before)])
            cases += 2
    with tempfile.NamedTemporaryFile(mode='w',suffix='.apl') as f:
        f.write('\n'.join(script)+'\n'); f.flush()
        for args in (['--ref'],['--force-jit'],['--force-jit','--strict-fp']):
            p=subprocess.run([exe,*args,f.name],capture_output=True,text=True,check=True)
            lines=p.stdout.splitlines()
            if lines!=['1']*cases:
                bad=next((i for i,v in enumerate(lines) if v!='1'),len(lines))
                raise AssertionError((args,bad,[x for x in script if x.startswith('⎕←')][bad:bad+1],lines[bad:bad+1]))
            print('simple index:',args,cases,'exact shape/value cases PASS')

    # The outer expression is shy, but can be used or explicitly printed.
    # The observable trace also catches speculative duplicate evaluation.
    for args in (['--ref'], ['--force-jit'], ['--force-jit','--no-idioms']):
        for expr, want in [
            ('M←2 2⍴0 ⋄ M[2;1]←8',''),
            ('M←2 2⍴0 ⋄ 3+M[2;1]←8','11'),
            ('M←2 2⍴0 ⋄ ⎕←M[2;1]←8','8'),
            ('M←2 2⍴0 ⋄ M[(⎕←2);(⎕←1)]←⎕←7 ⋄ ⎕←M','7\n1\n2\n0 0\n7 0'),
        ]:
            got=subprocess.run([exe,*args,'-e',expr],capture_output=True,text=True,check=True)
            assert got.stdout.strip()==want,(args,expr,got.stdout,want)
    print('indexed assignment: CLI echo and once-only side effects PASS')


if __name__ == '__main__':
    main(sys.argv[1])
