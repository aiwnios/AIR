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
            out = []
            for coord in itertools.product(*picks):
                k = 0
                for extent, c in zip(shape,coord): k = k * extent + c
                out.append(source[k])
            src = array(shape,source)
            if trial % 2:  # Negative final stride, keeping the oracle independent of view details.
                src = '(⌽'+src+')'
                for i,v in enumerate(out):
                    out[i] = v + shape[-1] - 1 - 2 * ((v-1) % shape[-1])
            script.append('⎕←('+src+'['+';'.join(spec)+'])≡'+array(output_shape,out))
            cases += 1
    with tempfile.NamedTemporaryFile(mode='w',suffix='.apl') as f:
        f.write('\n'.join(script)+'\n'); f.flush()
        for args in (['--ref'],['--force-jit'],['--force-jit','--strict-fp']):
            p=subprocess.run([exe,*args,f.name],capture_output=True,text=True,check=True)
            lines=p.stdout.splitlines()
            if lines!=['1']*cases:
                bad=next((i for i,v in enumerate(lines) if v!='1'),len(lines))
                raise AssertionError((args,bad,[x for x in script if x.startswith('⎕←')][bad:bad+1],lines[bad:bad+1]))
            print('simple index:',args,cases,'exact shape/value cases PASS')


if __name__ == '__main__':
    main(sys.argv[1])
