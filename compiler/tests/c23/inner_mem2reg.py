"""Nonentry initialized locals made by the native C inliner, not hoisted C stores."""
import os
import re
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

cc=Path(sys.argv[1]).resolve()
gcc=shutil.which("gcc") or "cc"
on="--air-c-inner-mem2reg"
off="--no-air-c-inner-mem2reg"
unit=r"""
#define INLINE static __attribute__((always_inline)) inline
INLINE unsigned digits(unsigned seed, unsigned n){
    unsigned i;
    for(i=seed&3u;i<n;i++) seed=seed*31u+i;
    return seed;
}
INLINE unsigned split(unsigned v){
    if (v&1u) return v+1u;
    return v*39u;
}
unsigned outer(unsigned seed,unsigned count){
    for(unsigned k=0;k<count;k++) seed ^= digits(seed+k,(seed>>13)&15u);
    return seed;
}
unsigned no_init_in_declaration(unsigned seed,unsigned count){
    for(unsigned k=0;k<count;k++) seed=split(seed+k);
    return seed;
}
extern unsigned opaque(unsigned *);
unsigned escape_control(unsigned seed,unsigned count){
    for(unsigned k=0;k<count;k++){unsigned i=k;
        if(seed&1u)opaque(&i);
        seed+=i;}
    return seed;
}
unsigned volatile_control(unsigned seed,unsigned count){
    for(unsigned k=0;k<count;k++){volatile unsigned i=k;
        if(seed&1u)i+=seed;
        seed+=i;}
    return seed;
}
unsigned entry_label_control(unsigned seed,unsigned count){
    static void *const targets[]={&&one,&&two};
    goto *targets[seed&1u];
one: for(unsigned k=0;k<count;k++)seed=digits(seed+k,k&15u);return seed;
two: return seed+count;
}
"""
driver=r"""
#include <stdio.h>
extern unsigned outer(unsigned,unsigned),no_init_in_declaration(unsigned,unsigned),
  escape_control(unsigned,unsigned),volatile_control(unsigned,unsigned),entry_label_control(unsigned,unsigned);
unsigned opaque(unsigned *p){*p^=0x9e3779b9u;return *p;}
int main(void){
  unsigned x=257u,d=0;
  for(unsigned i=0;i<4096;i++){
    x=x*1664525u+1013904223u;
    unsigned n=(x>>21)&15u;
    d^=outer(x,n)+no_init_in_declaration(x,n);
    d=d*31u+escape_control(x,n)+volatile_control(x,n)+entry_label_control(x,n);
  }
  printf("%u\n",d);
}
"""
def run(*a):return sp.check_output(a,text=True)
with tempfile.TemporaryDirectory() as t:
    os.chdir(t)
    Path('case.c').write_text(unit);Path('main.c').write_text(driver)
    run(gcc,'-O2','-std=gnu11','case.c','main.c','-o','gcc')
    expected=run('./gcc')
    for opt in ('-O2','-O3'):
        for flags in ([],[off],[on],[on,off],[on,'--no-air-c-scoped-mem2reg'],[on,'-g']):
            run(cc,opt,*flags,'-std=gnu11','-c','case.c','-o','obj.o')
            run(gcc,'-O2','main.c','obj.o','-o','app')
            assert run('./app')==expected,(opt,flags)
            if not flags:base=Path('obj.o').read_bytes()
            if flags in ([off],[on,off]):assert base==Path('obj.o').read_bytes()
        run(cc,opt,on,'-fverbose-asm','-std=gnu11','-S','case.c','-o','asm.s')
        asm=Path('asm.s').read_text()
        tally=dict((s,int(n)) for s,n in re.findall(r'AIR C nonentry initialization (\w+): homes=(\d+)',asm))
        assert tally['outer']>0,(opt,tally)
        for neg in ('no_init_in_declaration','escape_control','volatile_control','entry_label_control'):
            assert tally.get(neg)==0,(opt,tally)
        print(opt,tally,expected.strip())
