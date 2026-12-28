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
    # A pure word SCC: three rotating roots plus fuel fit the native
    # callee-save bank; computed successor tests and duplicate switch keys
    # exercise direct transfers without unrelated FP/stack copies.
    edge = ['U edgegraph(U x,U fuel){ U a=x+1,b=x+2,c=x+3,t; if(x&1) goto E36;']
    rng = random.Random(7731)
    for i in range(72):
        edge.append(f'E{i}: if(!fuel--) return a+3*b+7*c; t=a;a=b;b=c;c=t;')
        if i%3==0:
            edge.append(f'switch(a&7){{case 0:case 4:goto E{rng.randrange(72)};'
                        f'case 2:goto E{rng.randrange(72)};default:goto E{(i+1)%72};}}')
        else:
            edge.append(f'if(a&1)goto E{rng.randrange(72)}; goto E{(i+1)%72};')
    edge.append('}')
    unit += '\n'+'\n'.join(edge)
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
    driver += 'extern U edgegraph(U,U);\nint main(void){for(U j=0;j<256;j++){\n'
    driver += ''.join(f'printf("%lu\\n",graph{i}(j,j%93,3.0));\n' for i in range(count))
    driver += 'printf("%lu\\n",edgegraph(j,j%93));}}'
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
                env = dict(os.environ, AIR_CROSS_SSA_TRACE='1')
                flags = ['--air-cross-ssa', '--air-cross-alloc' if mode == '1' else '--no-air-cross-alloc']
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
                flags = ['--air-cross-ssa', '--air-cross-alloc' if mode == '1' else '--no-air-cross-alloc']
                run(cc, level, *flags, '-fprofile-generate=graph.prof', '-c', 'unit.c',
                    '-o', mode+'.o')
            assert (root / '0.o').read_bytes() == (root / '1.o').read_bytes()

            flags = ['--air-cross-ssa','--air-cross-alloc','--no-air-cross-simd','--no-air-cross-loop-loans']
            edge_objects = {}
            for edge_mode, switches in (
                ('default',[]),('off',['--no-air-cross-edge-transfers']),
                ('on',['--air-cross-edge-transfers']),
                ('cancel',['--air-cross-edge-transfers','--no-air-cross-edge-transfers'])):
                env = dict(os.environ,AIR_CROSS_SSA_TRACE='1',AIR_ALLOC_VERIFY='1')
                result = run(cc,level,*flags,*switches,'-c','unit.c','-o','edge.o',env=env)
                hits = re.findall(rb'cross-edge-transfer x64 edges=([1-9]\d*) moves=([1-9]\d*) removed=([1-9]\d*)',result.stderr)
                if edge_mode in ('default','on'):
                    # Direct native unit pins exact split/permutation proof;
                    # here exercise the real compiler selector and oracle.
                    assert hits,result.stderr
                    assert all(int(removed)==2*int(moves) for _,moves,removed in hits)
                else: assert not hits,result.stderr
                edge_objects[edge_mode]=(root/'edge.o').read_bytes()
                run('gcc','-no-pie','edge.o','main.c','-o','test')
                assert run('./test').stdout==ref,(level,edge_mode)
            assert edge_objects['default']==edge_objects['on']
            assert edge_objects['off']==edge_objects['cancel']

        clean = dict(os.environ,AIR_CROSS_SSA='0',AIR_CROSS_SSA_ALLOC='0',
                     AIR_CROSS_SSA_SIMD='0',AIR_CROSS_SSA_TRACE='1')
        run(cc,'-O3','--no-air-cross-ssa','-c','unit.c','-o','base.o',env=clean)
        no_trial = run(cc,'-O3','--no-air-cross-ssa','--air-cross-snapshots','--air-cross-direct-exports',
                       '-c','unit.c','-o','alone.o',env=clean)
        assert b'cross-snapshot ' not in no_trial.stderr
        assert b'cross-placement ' not in no_trial.stderr
        assert (root/'base.o').read_bytes()==(root/'alone.o').read_bytes()



        # Explicit aggressive tier enables the actual large-function cross
        # allocator. The native CLI ignores old activation env, even when
        # no individual switch was supplied. Last explicit switch wins.
        keys=('AIR_CROSS_SSA','AIR_CROSS_SSA_ALLOC','AIR_CROSS_SSA_SIMD','AIR_CROSS_SSA_LOOP_LOANS')
        clean=dict(os.environ, AIR_CROSS_SSA_TRACE='1')
        for key in keys: clean.pop(key,None)
        legacy_on=dict(clean, **{k:'1' for k in keys})
        legacy_off=dict(clean, **{k:'0' for k in keys})
        def policy(label, flags, env, allocated, crossed):
            log=run(cc,*flags,'-c','unit.c','-o',label+'.o',env=env).stderr
            assert bool(re.search(rb'cross graph[0-9]+ applied=',log)) == crossed, log
            assert bool(re.search(rb'cross-alloc graph[0-9]+ allocated=1 ',log)) == allocated, log
            run('gcc','-no-pie',label+'.o','main.c','-o','test')
            assert run('./test').stdout==ref, (label,flags)
            return (root/(label+'.o')).read_bytes()
        o1_basic=policy('o1-basic',['-O1'],clean,False,False)
        assert o1_basic==policy('o1-legacy-on',['-O1'],legacy_on,False,False)
        o2_default=policy('o2-default',['-O2'],clean,True,True)
        assert o2_default==policy('o2-legacy-off',['-O2'],legacy_off,True,True)
        ordinary=policy('ordinary',['-O3'],clean,True,True)
        assert ordinary==policy('ordinary-legacy-on',['-O3'],legacy_on,True,True)
        assert ordinary==policy('ordinary-legacy-off',['-O3'],legacy_off,True,True)
        explicit_off=policy('explicit-off',['-O3','--no-air-cross-ssa'],legacy_on,False,False)
        assert ordinary==policy('last-tier',['-O3-aggressive','-O3'],clean,True,True)
        agg=policy('agg',['-O3-aggressive'],clean,True,True)
        assert agg==policy('agg-legacy-off',['-O3-aggressive'],legacy_off,True,True)
        assert agg==policy('alias',['--air-tier3'],clean,True,True)
        assert agg==policy('cli-on',['-O3-aggressive','--air-cross-ssa','--air-cross-alloc',
            '--air-cross-simd','--air-cross-loop-loans'],legacy_off,True,True)
        policy('alloc-off',['--air-tier3','--no-air-cross-alloc'],legacy_on,False,True)
        agg_off=policy('agg-off',['--air-tier3','--no-air-cross-ssa'],clean,False,False)
        assert agg_off==policy('ssa-off',['--air-tier3','--no-air-cross-ssa'],legacy_on,False,False)
        assert agg_off==policy('parent-veto',['--air-tier3','--no-air-cross-ssa','--air-cross-snapshots','--air-cross-direct-exports'],clean,False,False)
        assert explicit_off==policy('last-off',['-O3','--air-cross-ssa','--no-air-cross-ssa'],legacy_on,False,False)
        # Native C parent options do not configure the separate legacy JIT.
        for mode in ('--jit','-std=holyc'):
            rejected=subprocess.run([cc,'-O2',mode,'--air-cross-ssa','-c','unit.c','-o','bad.o'],
                cwd=work,env=clean,capture_output=True,timeout=60)
            assert rejected.returncode and b'native cross feature switches require native C AOT' in rejected.stderr,rejected.stderr
        print('aggressive cross allocator policy/precedence: PASS')



        # Explicit aggressive tier enables the actual large-function cross
        # allocator. The native CLI ignores old activation env, even when
        # no individual switch was supplied. Last explicit switch wins.
        keys=('AIR_CROSS_SSA','AIR_CROSS_SSA_ALLOC','AIR_CROSS_SSA_SIMD','AIR_CROSS_SSA_LOOP_LOANS')
        clean=dict(os.environ, AIR_CROSS_SSA_TRACE='1')
        for key in keys: clean.pop(key,None)
        legacy_on=dict(clean, **{k:'1' for k in keys})
        legacy_off=dict(clean, **{k:'0' for k in keys})
        def policy(label, flags, env, allocated, crossed, snapshots=False):
            log=run(cc,*flags,'-c','unit.c','-o',label+'.o',env=env).stderr
            assert bool(re.search(rb'cross graph[0-9]+ applied=',log)) == crossed, log
            assert bool(re.search(rb'cross-alloc graph[0-9]+ allocated=1 ',log)) == allocated, log
            assert bool(re.search(rb'cross-snapshot x64 .*reads=[1-9]\d*',log)) == snapshots,log
            run('gcc','-no-pie',label+'.o','main.c','-o','test')
            assert run('./test').stdout==ref, (label,flags)
            return (root/(label+'.o')).read_bytes()
        ordinary=policy('ordinary',['-O3'],clean,True,True)
        assert ordinary==policy('ordinary-legacy-on',['-O3'],legacy_on,True,True)
        explicit_off=policy('explicit-off',['-O3','--no-air-cross-ssa'],legacy_on,False,False)
        assert ordinary==policy('last-tier',['-O3-aggressive','-O3'],clean,True,True)
        assert explicit_off==policy('snapshots-alone',['-O3','--no-air-cross-ssa','--air-cross-snapshots'],clean,False,False)
        assert explicit_off==policy('edge-alone',['-O3','--no-air-cross-ssa','--air-cross-edge-transfers'],clean,False,False)
        agg=policy('agg',['-O3-aggressive'],clean,True,True)
        assert agg==policy('agg-legacy-off',['-O3-aggressive'],legacy_off,True,True)
        assert agg==policy('alias',['--air-tier3'],clean,True,True)
        policy('aggressive-snapshots',['-O3-aggressive','--air-cross-snapshots'],clean,True,True,True)
        assert agg==policy('aggressive-snapshots-off',['-O3-aggressive','--air-cross-snapshots','--no-air-cross-snapshots'],clean,True,True)
        assert agg==policy('cli-on',['-O3-aggressive','--air-cross-ssa','--air-cross-alloc',
            '--air-cross-simd','--air-cross-loop-loans'],legacy_off,True,True)
        policy('alloc-off',['--air-tier3','--no-air-cross-alloc'],legacy_on,False,True)
        agg_off=policy('agg-off',['--air-tier3','--no-air-cross-ssa'],clean,False,False)
        assert agg_off==policy('ssa-off',['--air-tier3','--no-air-cross-ssa'],legacy_on,False,False)
        assert explicit_off==policy('last-off',['-O3','--air-cross-ssa','--no-air-cross-ssa'],legacy_on,False,False)
        print('aggressive cross allocator policy/precedence: PASS')


        # The direct physical adapter is aggressive-default but still a
        # child request. Explicitly veto SIMD/loans to test a positive
        # scalar acceptance rather than relying on an incidental fallback.
        def edge_policy(label, f, expect):
            env=dict(clean,AIR_ALLOC_VERIFY='1')
            log=run(cc,*f,'-c','unit.c','-o',label+'.o',env=env).stderr
            hits=re.findall(rb'cross-edge-transfer x64 edges=([1-9]\d*) moves=([1-9]\d*) removed=([1-9]\d*)',log)
            if expect is not None: assert bool(hits)==expect,(label,log)
            assert all(int(removed)==2*int(moves) for _,moves,removed in hits)
            run('gcc','-no-pie',label+'.o','main.c','-o','test')
            assert run('./test').stdout==ref,(label,f)
            return (root/(label+'.o')).read_bytes(),hits
        scalar=['-O3-aggressive','--no-air-cross-simd','--no-air-cross-loop-loans']
        default=edge_policy('edge-agg-default',scalar,True)
        assert default==edge_policy('edge-agg-on',scalar+['--air-cross-edge-transfers'],True)
        veto=edge_policy('edge-agg-off',scalar+['--no-air-cross-edge-transfers'],False)
        assert veto==edge_policy('edge-agg-cancel',scalar+['--air-cross-edge-transfers','--no-air-cross-edge-transfers'],False)
        assert default==edge_policy('edge-agg-reenable',scalar+['--no-air-cross-edge-transfers','--air-cross-edge-transfers'],True)
        assert default==edge_policy('edge-agg-alias',['--air-tier3',*scalar[1:]],True)
        for parent in ('--no-air-cross-ssa','--no-air-cross-alloc'):
            edge_policy('edge-parent-veto-'+parent,scalar+[parent,'--air-cross-edge-transfers'],False)
        last=['-O3-aggressive','-O3',*scalar[1:]]
        assert edge_policy('edge-last-tier',last,True)==edge_policy('edge-last-tier-on',last+['--air-cross-edge-transfers'],True)
        edge_policy('edge-last-tier-off',last+['--no-air-cross-edge-transfers'],False)
        # Actual aggressive defaults may choose a different allocator
        # path. Default and explicit enable must still agree exactly.
        assert edge_policy('edge-agg-native',['-O3-aggressive'],None)==edge_policy('edge-agg-native-on',['-O3-aggressive','--air-cross-edge-transfers'],None)
        edge_policy('edge-agg-native-veto',['-O3-aggressive','--no-air-cross-edge-transfers'],False)
        print('aggressive resident phi-edge default/veto: PASS')


if __name__ == '__main__':
    main()
