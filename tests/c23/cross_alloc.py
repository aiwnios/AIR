"""Differential native runs on multi-entry SCCs with live backedge permutations."""
import os
from pathlib import Path
import platform
import random
import re
import shutil
import subprocess
import sys
import tempfile

if sys.platform != "linux" or platform.machine() != "x86_64" or not shutil.which("gcc"):
    sys.exit(77)


def graph(index, count=72):
    rng = random.Random(8012 + index)
    # The successor ring makes the entire region strongly connected.
    # Both entries are reachable, so neither header dominates the other.
    yield f"""U graph{index}(U x,U fuel,double d) {{
        U a=x+1,b=x+2,c=x+3,t;
        double e=d+1;
        if(x&1) goto B{count // 2};
    """
    for i in range(count):
        yield f"""B{i}:
        if(!fuel--) return a + 3*b + 7*c + x + (U)(d+e);
        t=a; a=b; b=c; c=t;
        x = (x ^ a) * {rng.randrange(3, 200, 2)}ul + {i};
        d += (double)(x&3);
        """
        if i % 9 == 0:
            yield 'e += bump(x,d);'
        if i % 3 == 0:
            yield f"""switch(x&7){{
                case 0: case 4: goto B{rng.randrange(count)};
                case 2: goto B{rng.randrange(count)};
                default: goto B{(i+1)%count};
            }}"""
        else:
            yield f'if(x&8) goto B{rng.randrange(count)}; goto B{(i+1)%count};'
    yield '}'


def main():
    cc = str(Path(sys.argv[1]).resolve())
    count = 6
    pre = 'typedef unsigned long U;\n'
    unit = pre + 'extern double bump(U,double);\n' + '\n'.join(
        text for i in range(count) for text in graph(i))
    driver = '#include <stdio.h>\n' + pre + """
    double bump(U x,double d){
        __asm__ volatile("pxor %%xmm8,%%xmm8; pxor %%xmm9,%%xmm9;"
                         "pxor %%xmm10,%%xmm10; pxor %%xmm11,%%xmm11;"
                         "pxor %%xmm12,%%xmm12; pxor %%xmm13,%%xmm13"
                         :::"xmm8","xmm9","xmm10","xmm11","xmm12","xmm13");
        return d + (double)(x&7);
    }
    """
    driver += ''.join(f'extern U graph{i}(U,U,double);\n' for i in range(count))
    driver += 'int main(void){for(U j=0;j<256;j++){\n'
    driver += ''.join(f'printf("%lu\\n",graph{i}(j,j%93,3.0));\n' for i in range(count))
    driver += '}}'
    with tempfile.TemporaryDirectory() as work:
        def run(*cmd, **kw):
            return subprocess.run(cmd, cwd=work, check=True, capture_output=True, timeout=90, **kw)

        root = Path(work)
        (root / 'unit.c').write_text(unit)
        (root / 'main.c').write_text(driver)
        run('gcc', '-O2', 'unit.c', 'main.c', '-o', 'oracle')
        ref = run('./oracle').stdout
        for level in ('-O2', '-O3'):
            prior = None
            for mode, snapshot, direct in (('0',None,None), ('1',None,None),
                ('1',False,False), ('1',True,False), ('1',False,True), ('1',True,True)):
                env = dict(os.environ, AIR_CROSS_SSA='1', AIR_CROSS_SSA_TRACE='1',
                           AIR_CROSS_SSA_ALLOC=mode)
                flags = []
                if snapshot is not None:
                    flags.append(('--air-' if snapshot else '--no-air-')+'cross-snapshots')
                if direct is not None:
                    flags.append(('--air-' if direct else '--no-air-')+'cross-direct-exports')
                result = run(cc, level, *flags, '-c', 'unit.c', '-o', 'unit.o', env=env)
                if mode == '1':
                    used = re.findall(rb'cross-alloc graph[0-9]+ allocated=1 .*residents=[1-9]\d* '
                                      rb'merged=[1-9]\d* stack=[1-9]\d*', result.stderr)
                    assert len(used) == count, result.stderr
                    if snapshot is None: prior = (root/'unit.o').read_bytes()
                    elif not snapshot and not direct: assert prior == (root/'unit.o').read_bytes()
                    elif snapshot:
                        assert re.search(rb'cross-snapshot x64 .*reads=[1-9]\d*', result.stderr),result.stderr
                if not snapshot: assert b'cross-snapshot ' not in result.stderr
                if not direct:
                    assert not re.search(rb'cross-placement .*exports=[1-9]\d*',result.stderr)
                run('gcc', '-no-pie', 'unit.o', 'main.c', '-o', 'test')
                assert run('./test').stdout == ref, (level, mode, snapshot, direct)
            for mode in ('0', '1'):
                env = dict(os.environ, AIR_CROSS_SSA='1', AIR_CROSS_SSA_ALLOC=mode)
                run(cc, level, '-fprofile-generate=graph.prof', '-c', 'unit.c',
                    '-o', mode+'.o', env=env)
            assert (root / '0.o').read_bytes() == (root / '1.o').read_bytes()
        clean = dict(os.environ,AIR_CROSS_SSA='0',AIR_CROSS_SSA_ALLOC='0',
                     AIR_CROSS_SSA_SIMD='0',AIR_CROSS_SSA_TRACE='1')
        run(cc,'-O3','-c','unit.c','-o','base.o',env=clean)
        no_trial = run(cc,'-O3','--air-cross-snapshots','--air-cross-direct-exports',
                       '-c','unit.c','-o','alone.o',env=clean)
        assert b'cross-snapshot ' not in no_trial.stderr
        assert b'cross-placement ' not in no_trial.stderr
        assert (root/'base.o').read_bytes()==(root/'alone.o').read_bytes()



if __name__ == '__main__':
    main()
