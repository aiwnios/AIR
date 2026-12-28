"""Larger native differential for SSA residency; retains inputs, objects and output.
Run manually: python3 -B tests/c23/residency_campaign.py /path/to/aircc NEW_OUT_DIR
"""
import argparse
import os
from pathlib import Path
import random
import re
import runpy
import subprocess as sp

def pressure(seed):
    r=random.Random(31091+seed)
    n=48+seed%5*8
    yield f'U pressure{seed}(U x,U fuel,double d){{ U a=x,b=3+x,c=17-x,e=x^0xabcUL;'
    yield 'U z[4]={x+1,x+2,x+3,x+4};U tail=0; if(x&1)goto L17;'
    for i in range(n):
        k=r.randrange(1,63);odd=r.randrange(3,256,2)
        yield f'L{i}: if(!fuel--)return a+3*b+7*c+13*e+tail+z[(x>>7)&3];'
        yield f'a+=(x^{i});b=(b<<{k})|(b>>{64-k});c^=a+b;e+=c|1;'
        yield f'z[(x>>{k%13})&3]^=e; x=(x+c)*{odd}UL+{i};'
        if i%5==1:
            yield 'if((x&31)==3){tail^=observe(a,b,c,e,x,d); b+=tail;}'
        if i%11==0:
            yield 'if((x&3)==2){U t=a;a=c;c=b;b=t;}'
        yield f'if((x>>{k%21})&4)goto L{r.randrange(n)};goto L{(i+1)%n};'
    yield '}'

def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('aircc',type=Path);ap.add_argument('out',type=Path);ap.add_argument('--seeds',type=int,default=16)
    args=ap.parse_args();d=args.out.resolve();d.mkdir(parents=True,exist_ok=False)
    gen=runpy.run_path(str(Path(__file__).with_name('cross_alloc.py')))['graph']
    names=[];src=['typedef unsigned long U; extern double bump(U,double);extern U observe(U,U,U,U,U,double);']
    for i in range(args.seeds):
        src.extend(gen(i,56+8*(i%5)));src.extend(pressure(i));names.extend((f'graph{i}',f'pressure{i}'))
    (d/'unit.c').write_text('\n'.join(src))
    regs=('rax','rdi','rsi','rdx','rcx','r8','r9','r10','r11')
    xs=tuple('xmm'+str(i) for i in range(16))
    asm=';'.join([*('xor %%'+r+',%%'+r for r in regs),*('pxor %%'+r+',%%'+r for r in xs)])
    clobber='__asm__ volatile ("'+asm+'" : : : '+','.join('"'+r+'"' for r in (*regs,*xs,'cc'))+');'
    driver=['#include <stdio.h>','typedef unsigned long U;',*(f'U {n}(U,U,double);'for n in names),
            'double bump(U x,double d){'+clobber+'return d/3.+(double)(x%7);}',
            'U observe(U a,U b,U c,U e,U x,double d){'+clobber+'return (a|b)^(c+e+x)+(U)d;}',
            'int main(void){for(U j=0;j<256;j++){',*(f'printf("%lu\\n",{n}(j,j%93,3.0));'for n in names),'}}']
    (d/'driver.c').write_text('\n'.join(driver))
    def run(cmd,tag,env=None):
        p=sp.run(list(map(str,cmd)),cwd=d,capture_output=True,env=env,timeout=240)
        (d/(tag+'.log')).write_bytes(p.stderr);(d/(tag+'.out')).write_bytes(p.stdout)
        p.check_returncode();return p
    run(['gcc','-O2','-c','driver.c','-o','driver.o'],'driver')
    run(['gcc','-O2','unit.c','driver.o','-o','oracle'],'oracle-compile')
    reference=run(['./oracle'],'reference').stdout
    env=dict(os.environ,AIR_X64_SSA_RESIDENCY='1',AIR_RA_TRACE='1',AIR_CROSS_SSA_TRACE='1',AIR_ALLOC_VERIFY='1')
    env.pop('AIR_RA_DEBUG_FUNCTIONS',None)
    for level in ('-O2','-O3','-O3-aggressive'):
        arm=level[1:];obj=arm+'.o'
        r=run([args.aircc.resolve(),level,'--air-cross-ssa','--air-cross-alloc','-c','unit.c','-o',obj],arm+'-compile',env)
        hits=set(re.findall(r'cross-alloc (\w+) allocated=1 ',r.stderr.decode()))
        if set(names)-hits:
            raise RuntimeError(f'{arm}: insufficient backend coverage: {sorted(hits)}')
        run(['gcc','-no-pie','driver.o',obj,'-o',arm],arm+'-link')
        result=run(['./'+arm],arm+'-run').stdout
        if result!=reference:
            aa=result.splitlines();bb=reference.splitlines()
            first=next((i for i,(a,b) in enumerate(zip(aa,bb)) if a!=b),None)
            raise RuntimeError(f'{arm} mismatch: row={first} function={names[first%len(names)] if first is not None else "length"}, files={d}')
        print(arm,'functions',len(names),'allocated',len(hits),'excluded',sorted(set(names)-hits),'oracle_rows',len(reference.splitlines()),flush=True)
if __name__=='__main__':main()
