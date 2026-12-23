#!/usr/bin/env python3
"""A real aircc dispatch table should use the x64 scaled load; never relax the read."""
import argparse
import os
from pathlib import Path
import re
import subprocess as sp
import tempfile

opts = argparse.ArgumentParser()
opts.add_argument('--cc', required=True)
opts.add_argument('--enabled', type=int, choices=(0, 1), required=True)
opts.add_argument('--baseline')  # extra differential evidence, not required by CTest
a = opts.parse_args()
source = r'''
extern void observe(void **);
int run(unsigned *p, void ***table) {
#if defined(VOL)
    static void *volatile tab[4] = { &&zero, &&one, &&two, &&three };
#else
    static void *tab[4] = { &&zero, &&one, &&two, &&three };
#endif
    if (table) { *table=(void **)tab; return 0; }
    unsigned k = (*p)++ & 3u;
#ifdef OPAQUE
    __asm__ volatile("" ::: "memory","cc");
#endif
#if defined(ATOM)
    goto *__atomic_load_n(&tab[k], __ATOMIC_ACQUIRE);
#elif defined(BARRIER)
    void **slot = (void **)&tab[k];
    void *volatile enter = &&landing;
    goto *enter;
landing:
    goto **slot;
#elif defined(SHARED)
    void **slot = (void **)&tab[k];
    observe(slot);
    goto **slot;
#else
    goto *tab[k];
#endif
zero: return 7;
one: return 19;
two: return 53;
three: return 101;
}
'''
driver = r'''
#include <stdio.h>
extern int run(unsigned *,void ***);
static unsigned seen;
static void *last;
void observe(void **slot) { seen++; last=*slot; }
int main(void) {
    unsigned p=0; void **tab;
    if (run(&p,&tab)!=0 || p) return 1;
    const int vals[]={7,19,53,101};
    void *saved[4]={tab[0],tab[1],tab[2],tab[3]};
    for(unsigned a=0;a<4;a++)for(unsigned b=a+1;b<4;b++)if(saved[a]==saved[b]) return 2;
    for(unsigned r=0;r<4;r++){
      for(unsigned j=0;j<4;j++)tab[j]=saved[(r+j)&3];
      for(unsigned n=0;n<1024;n++){
        unsigned k=p&3, prev=p;
        if(run(&p,0)!=vals[(r+k)&3]||p!=prev+1) return 3;
#ifdef SHARED
        if(seen!=p||last!=tab[k]) return 4;
#endif
      }
    }
    puts("4096 dispatch results and index effects OK"); return 0;
}
'''
def run(*args, **kw):
    return sp.run(args, check=True, stdout=sp.PIPE, stderr=sp.PIPE, **kw).stdout
# Require an indirect jump loading its target directly with pointer scale.
fold = re.compile(r'\bjmp[q]?\s+\*\([^),]+,[^),]+,8\)')
with tempfile.TemporaryDirectory() as td:
    t=Path(td); src=t/'program.c'; src.write_text(source)
    drv=t/'driver.c'; drv.write_text(driver)
    for name in ('plain','OPAQUE','VOL','ATOM','SHARED','BARRIER','DEBUG','UNWIND'):
        obj=t/(name+'.o'); exe=t/(name+'.exe')
        defs=[] if name=='plain' else ['-D'+name]; flags={'DEBUG':['-g'],'UNWIND':['-fasynchronous-unwind-tables']}.get(name,[])
        build=['-std=gnu11','-O2',*defs,*flags,'-c',src]
        run(a.cc,'--air-x64-label-dispatch',*build,'-o',obj)
        asm=run('objdump','-d','--no-show-raw-insn','--disassemble=run',obj).decode()
        shape=bool(fold.search(asm))
        assert shape==(bool(a.enabled) and name=='plain'),(name,asm)
        run(os.environ.get('HOST_CC','cc'),'-O2','-no-pie',*defs,drv,obj,'-o',exe)
        out=run(exe).decode().strip(); assert out=='4096 dispatch results and index effects OK'
        if a.baseline:
            old=t/(name+'-old.o'); run(a.baseline,*build,'-o',old)
            if a.enabled and name=='plain': assert not fold.search(run('objdump','-d','--no-show-raw-insn','--disassemble=run',old).decode())
            else: assert old.read_bytes()==obj.read_bytes(),name
        print(name, out, 'indexed memory jump:', shape)
    src.write_text('void invalid(void){ static void *tab[] = { &&not_declared }; goto *tab[0]; }')
    bad=sp.run([a.cc,'-std=gnu11','-O2','-c',src,'-o',t/'invalid.o'],capture_output=True)
    assert bad.returncode and not (t/'invalid.o').exists(),'undeclared target accepted'
    print('undeclared label rejected')
