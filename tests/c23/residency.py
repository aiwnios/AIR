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
    driver = '#include <stdio.h>\n' + pre + declarations + '''
double bump(U x,double d){
    __asm__ volatile ("pxor %%xmm8,%%xmm8; pxor %%xmm9,%%xmm9" : : : "xmm8","xmm9");
    return (double)(x%7)+d/3.;
}
int main(void){for(U j=0;j<256;j++){''' + calls + '}}'
    (d/'driver.c').write_text(driver)
    def run(*cmd,env=None):
        return sp.run(cmd,cwd=d,env=env,check=True,capture_output=True,timeout=120)
    run('gcc','-O2','unit.c','driver.c','-o','oracle')
    reference=run('./oracle').stdout
    env=dict(os.environ,AIR_X64_SSA_RESIDENCY='1',AIR_RA_TRACE='1',AIR_ALLOC_VERIFY='1',AIR_CROSS_SSA_TRACE='1')
    env.pop('AIR_RA_DEBUG_FUNCTIONS',None)
    for level in ('-O2','-O3'):
        r=run(cc,level,'--air-cross-ssa','--air-cross-alloc','-c','unit.c','-o','unit.o',env=env)
        if r.stderr.count(b'ssa-residency applied') != 6:
            raise RuntimeError(f'{level}: not every graph used the allocator:\n{r.stderr.decode()}')
        run('gcc','-no-pie','unit.o','driver.c','-o','app')
        if run('./app').stdout!=reference:
            raise RuntimeError(f'{level}: native results differ from GCC')
