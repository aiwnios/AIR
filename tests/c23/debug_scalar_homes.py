"""Optimized line/forced-frame builds: C object privacy is not frame-pointer omission."""
import os
import pathlib
import re
import subprocess as sp
import sys
import tempfile

cc,host=map(os.path.abspath,sys.argv[1:3])
unit=r'''
typedef unsigned long U;
extern void bump(U*,U);
__attribute__((noinline)) U fixed(U x,U i){
    U a=x,b=x*7,c=x^23;
    if(i&1)bump(&a,i);
    if(i&2)bump(&b,i);
    if(i&4)bump(&c,i);
    return a+b+c;
}
__attribute__((noinline)) U step(U seed,U *alias,unsigned count){
    U a=seed+3,b,esc=seed*7,acc=1;
    if(seed&1)b=a+17;else b=a^53;
    while(count--){
        acc=(acc+b)^seed;
        bump(&esc,acc);
        a=(*alias+a)^esc;
        if(a&1)b+=a;else b^=a+3;
    }
    return a^b^esc^acc;
}
__attribute__((noinline)) U direct_leaf(U x,U y){
    U z=x+y; return (z^x)+y;
}
__attribute__((noinline)) U indirect(U x,U (*fn)(U,U)){U a=x+1;return fn(a,x);}
__attribute__((noinline)) U observed(U x){
    volatile U a=x; a+=1; return a;
}
__attribute__((noinline)) U with_asm(U x){
    U a=x+1; __asm__ volatile("" : "+r"(a) :: "memory"); return a;
}
'''
driver=r'''
#include <stdio.h>
typedef unsigned long U; extern U fixed(U,U),step(U,U*,unsigned),direct_leaf(U,U),indirect(U,U(*)(U,U)),observed(U),with_asm(U);
void bump(U *p,U x){*p=(*p+x)*0x100000001b3UL;}
int main(void){U h=1;for(unsigned i=0;i<8192;i++){
 U alias=h*6364136223846793005UL;h^=step(h,&alias,i%23);
 h+=fixed(h,i);
 h+=indirect(i,direct_leaf)^observed(h)^with_asm(alias);
}printf("%016lx\n",h);}
'''
with tempfile.TemporaryDirectory() as td:
    d=pathlib.Path(td)
    def run(*cmd):return sp.check_output(cmd,cwd=d,text=True,stderr=sp.PIPE)
    (d/'unit.c').write_text(unit);(d/'h.c').write_text(driver)
    run(host,'-O2','-c','h.c','-o','h.o');run(host,'-O2','unit.c','h.o','-o','ref')
    expected=run('./ref')
    for flags,active in [(('-O3','-g','-fno-omit-frame-pointer'),True),
                         (('-O3','-fno-omit-frame-pointer'),True),
                         (('-O3','-g'),True),(('-O2','-g'),False),
                         (('-O2','-g','-fno-omit-frame-pointer'),True),
                         (('-O2','-fno-omit-frame-pointer','--no-air-c-direct-scalar-homes'),False),
                         (('-O2','-g','--air-c-direct-scalar-homes'),True),
                         (('-O3','-g','--no-air-c-direct-scalar-homes'),False),
                         (('-O3','-g','--no-air-c-scoped-mem2reg'),False),
                         (('-O3','-g','-fasynchronous-unwind-tables'),False)]:
        run(cc,*flags,'-fverbose-asm','-S','unit.c','-o','unit.s')
        asm=(d/'unit.s').read_text();pat=r'AIR direct scalar homes step: immutable=(\d+) mutable=(\d+)'
        m=re.search(pat,asm); assert bool(m)==active,(flags,m)
        if active:assert int(m[1])+int(m[2])>0
        if active:assert 'AIR direct scalar homes indirect:' in asm
        for n in ('observed','with_asm'):assert f'AIR direct scalar homes {n}:' not in asm
        run(host,'unit.s','h.o','-o','run');assert run('./run')==expected,flags
        if '-fno-omit-frame-pointer' in flags:
            dump=run('objdump','-d','--disassemble=step','run')
            assert re.search(r'push\s+%rbp',dump),flags
        if '-g' in flags and '-O3' in flags:
            # The objects escape to a separate TU. Keep their contents in
            # memory but form each address in the arm that actually needs it.
            dump=run('objdump','-d','--disassemble=fixed','run')
            local_args=re.findall(r'lea\s+-0x[0-9a-f]+\(%rbp\),%rdi',dump)
            assert (len(local_args)==3)==active,(flags,dump)
        if '-g' in flags:assert 'unit.c' in run('readelf','-wL','run')
print('direct/escaped/volatile/frame/ABI checks:',expected.strip())
