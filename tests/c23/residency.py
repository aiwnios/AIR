"""Backend oracle: demand actual native SSA placement, not simply equal fallback output."""
import os
from pathlib import Path
import runpy
import subprocess as sp
import sys
import tempfile

graph = runpy.run_path(str(Path(__file__).with_name('cross_alloc.py')))['graph']
cc = str(Path(sys.argv[1]).resolve())
pre = 'typedef unsigned long U;\n'
with tempfile.TemporaryDirectory() as work:
    d = Path(work)
    unit = pre + 'extern double bump(U,double);\n' + '\n'.join(x for i in range(6) for x in graph(i))
    (d/'unit.c').write_text(unit)
    declarations = ''.join(f'U graph{i}(U,U,double);\n' for i in range(6))
    calls = ''.join(f'printf("%lu\\n",graph{i}(j,j%93,3.0));' for i in range(6))
    # The reference compiler must not accidentally preserve a caller-saved
    # location whose value AIR needs on the other side of a call.
    volatile_gprs=('rax','rdi','rsi','rdx','rcx','r8','r9','r10','r11')
    volatile_xmms=tuple('xmm'+str(i) for i in range(16))
    scramble=';'.join('xor %%'+r+',%%'+r for r in volatile_gprs)+';'+\
             ';'.join('pxor %%'+r+',%%'+r for r in volatile_xmms)
    destroyed=','.join('"'+r+'"' for r in (*volatile_gprs,*volatile_xmms,'cc'))
    bump='double bump(U x,double d){ __asm__ volatile ("'+scramble+'" : : : '+destroyed+'); return (double)(x%7)+d/3.; }'
    driver = '#include <stdio.h>\n' + pre + declarations + bump + '\nint main(void){for(U j=0;j<256;j++){' + calls + '}}'
    (d/'driver.c').write_text(driver)
    def run(*cmd,env=None):
        return sp.run(cmd,cwd=d,env=env,check=True,capture_output=True,timeout=120)
    run('gcc','-O2','unit.c','driver.c','-o','oracle')
    reference=run('./oracle').stdout
    env=dict(os.environ,AIR_RA_TRACE='1',AIR_ALLOC_VERIFY='1',AIR_CROSS_SSA_TRACE='1')
    env.pop('AIR_X64_SSA_RESIDENCY',None)
    env.pop('AIR_RA_DEBUG_FUNCTIONS',None)
    # Default under -O2 and -O3 without explicit opt-in flags or env.
    for level in ('-O2','-O3','-O3-aggressive'):
        r=run(cc,level,'-c','unit.c','-o','unit.o',env=env)
        if r.stderr.count(b'ssa-residency applied') != 6:
            raise RuntimeError(f'{level}: not every graph used the allocator:\n{r.stderr.decode()}')
        run('gcc','-no-pie','unit.o','driver.c','-o','app')
        if run('./app').stdout!=reference:
            raise RuntimeError(f'{level}: native results differ from GCC')
    # -O1 stays on the basic allocator by default.
    r1=run(cc,'-O1','-c','unit.c','-o','unit_o1.o',env=env)
    if b'ssa-residency applied' in r1.stderr:
        raise RuntimeError(f'-O1 should stay on basic allocator:\n{r1.stderr.decode()}')
    run('gcc','-no-pie','unit_o1.o','driver.c','-o','app_o1')
    if run('./app_o1').stdout!=reference:
        raise RuntimeError('-O1: native results differ from GCC')
    # Former process-local overrides cannot affect native C placement.
    legacy=dict(env,AIR_X64_SSA_RESIDENCY='0',AIR_RA_DEBUG_FUNCTIONS='no_such_function')
    for level in ('-O2','-O3','-O3-aggressive'):
        run(cc,level,'-c','unit.c','-o','default.o',env=env)
        r0=run(cc,level,'-c','unit.c','-o','legacy.o',env=legacy)
        if r0.stderr.count(b'ssa-residency applied') != 6:
            raise RuntimeError(f'{level}: retired environment overrides changed admission')
        if (d/'legacy.o').read_bytes() != (d/'default.o').read_bytes():
            raise RuntimeError(f'{level}: retired environment overrides changed codegen')
    # Explicit typed feature policy remains the diagnostic/target veto.
    for flags in (('--no-air-cross-ssa',),('--no-air-cross-alloc',),('--air-schedule=fast',)):
        r0=run(cc,'-O3',*flags,'-c','unit.c','-o','off.o',env=env)
        if b'ssa-residency applied' in r0.stderr:
            raise RuntimeError(f'{flags}: unexpected residency activation')
        run('gcc','-no-pie','off.o','driver.c','-o','app_off')
        if run('./app_off').stdout!=reference:
            raise RuntimeError(f'{flags}: native results differ from GCC')
