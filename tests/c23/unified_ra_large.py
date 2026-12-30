"""Compile a sparse dynamically admitted CFG with AIRcc, exercise every branch."""
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

cc, host = sys.argv[1:]
# Two basic blocks per decision: crosses the former 4096-block cliff.
n = 2070
with tempfile.TemporaryDirectory() as name:
    d = Path(name)
    src, obj, driver, exe = (d / f for f in ('giant.c','giant.o','test.c','app'))
    src.write_text(
        'extern unsigned opaque(unsigned); unsigned giant(unsigned x,const unsigned *a){\n'
        + ''.join(f'if(a[{i}]&{1+i%31}u)x=opaque(x^{i}u);\n' for i in range(n))
        + 'return x;}\n'
    )
    driver.write_text('''
      extern unsigned giant(unsigned,const unsigned *);
      unsigned opaque(unsigned x){return x*1664525u+1013904223u;}
      int main(void) {
        unsigned a[N],seed=8;
        for(int k=0;k<8;k++){
          for(unsigned i=0;i<N;i++)a[i]=(seed=opaque(seed))>>(k+1);
          unsigned ref=seed;
          for(unsigned i=0;i<N;i++)if(a[i]&(1u+i%31))ref=opaque(ref^i);
          if(giant(seed,a)!=ref)return 1;
        }
        return 0;
      }
    '''.replace('N',str(n)))
    # Direct branches and one computed-goto dispatch must complete allocation.
    # A pass-state cache used to discard the indirect graph during its first
    # frequency lookup; the fallback preserved outputs and hid the regression.
    for indirect in (False, True):
        data = src.read_text()
        if indirect:
            labels = ','.join(f'&&op{j}' for j in range(16))
            branches = ''.join(f'if((a[1]&3u)=={j}) goto *table[(a[0]+{j}u)&15u];'
                               for j in range(3))
            handlers = ''.join(f'op{j}: x ^= {j}u; goto join;' for j in range(16))
            dispatch = (f'static void *const table[]={{{labels}}}; {branches}'
                        f'goto *table[(a[0]+3u)&15u]; {handlers} join: ')
            src.write_text(data.replace('if(a[0]', dispatch + 'if(a[0]', 1))
            driver.write_text(driver.read_text().replace('unsigned ref=seed;',
                'unsigned ref=seed ^ ((a[0]+(a[1]&3u))&15u);'))
        flags = ['-O3', '-g', '-fno-omit-frame-pointer'] if indirect else ['-O2']
        r = sp.run([cc,*flags,'-c',src,'-o',obj], check=True, capture_output=True,
                   text=True, env={**os.environ,'AIR_RA_TRACE':'1'})
        blocks = [int(x) for x in re.findall(r'ssa-residency applied blocks=(\d+)',r.stderr)]
        if not any(b > 4096 for b in blocks):
            raise AssertionError(f'large function (indirect={indirect}) did not complete '
                                 f'unified allocation: {r.stderr}')
        sp.run([host,'-O1',driver,obj,'-o',exe],check=True)
        sp.run([exe],check=True)
