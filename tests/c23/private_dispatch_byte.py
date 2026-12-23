#!/usr/bin/env python3
"""Exercise physical-word byte slicing and negative controls against native GCC."""
import platform
import re
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path
def source(name,mode='ok'):
    ty={'vol':'volatile unsigned','atomic':'_Atomic(unsigned)','signed':'int'}.get(mode,'unsigned')
    val={'pointer':'p[-1]','global':'g','multi':'(i ^ (i + 1))'}.get(mode,'i')
    cases=[];mask='127u' if mode=='mask' else 'm' if mode=='dynamic' else '255u'
    for k in range(24):
        sh='fetch()' if mode=='effect' else '7' if mode=='shift7' else '16' if k%2==0 else '24'
        cases.append(f'case {k}: s = s*5u + (({val} >> {sh}) & {mask}) + {k}u; break;')
    return ('unsigned '+name+'(const unsigned *p,unsigned n,unsigned seed,unsigned m){'+ty + (' i;' if mode=='unknown' else ' i=seed;') + 'unsigned s=seed;'
            +('escape(&i);' if mode=='escape' else '')
            +'while(n--){'+('if(seed!=0)' if mode in ('separate','unknown') else '')+'i=*p++;'
            +('if(seed==99) goto alt;' if mode=='alt' else '')+'switch(i&31u){'+''.join(cases).replace('case 0:', 'case 0: alt:' if mode=='alt' else 'case 0:')+'default:s+=3;} } return s;}\n')
prefix='extern void escape(unsigned*); extern unsigned fetch(void); extern unsigned g;\n'
modes='ok vol atomic signed pointer global multi mask dynamic effect shift7 escape separate alt unknown'.split()
HARNESS = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
unsigned g;
static unsigned calls;
void escape(unsigned *p){*p ^= 0x66cc77aau; ++calls;}
unsigned fetch(void){unsigned s=(calls++ & 1u)?24:16;return s;}
typedef unsigned (*Fn)(const unsigned *, unsigned, unsigned, unsigned);
DECLS
static Fn aa[]={AIR_FNS}, gg[]={REF_FNS};
static unsigned count=0, state=0x932a1573u;
static unsigned next(void){state^=state<<13;state^=state>>17;return state^=state<<5;}
static void test(unsigned f,const unsigned *p,unsigned n,unsigned seed,unsigned mask){
  unsigned initial=next()&31u; calls=initial;
  unsigned a=aa[f](p,n,seed,mask), ca=calls; calls=initial;
  unsigned b=gg[f](p,n,seed,mask);
  if(a!=b||ca!=calls){fprintf(stderr,"f=%u n=%u seed=%u: %x/%x calls=%u/%u\n",f,n,seed,a,b,ca,calls);exit(1);}
  ++count;
}
int main(void){
  long ps=sysconf(_SC_PAGESIZE);if(ps<512)return 2;
  unsigned char *map=mmap(NULL,3*ps,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  if(map==MAP_FAILED||mprotect(map+ps,ps,PROT_READ|PROT_WRITE))return 2;
  unsigned *edge=(unsigned*)(map+2*ps), *p=edge-64;
  for(unsigned f=0;f<sizeof aa/sizeof *aa;f++){
    test(f,edge,0,1,255);
    for(unsigned t=0;t<512;t++){
      for(unsigned j=0;j<64;j++)p[j]=next();
      g=next(); unsigned n=next()%65, seed=next()|1;
      if(f!=UNKNOWN_F&&(t&31u)==0)seed=0;
      if((t&31u)==1)seed=99;
      test(f,edge-n,n,seed,next());
    }
  }
  /* Both selected bytes vary independently; neighboring byte and other
     low opcode bits stay distinguishable. Both arms end at a guard page. */
  for(unsigned k=0;k<65536;k++){
    edge[-1]=(k<<16)|0xac20u; test(0,edge-1,1,next(),255);
    edge[-1]=(k<<16)|0x4511u; test(0,edge-1,1,next(),255);
  }
  printf("%u comparisons: outputs and callback counts agree with GCC\n",count);
  return munmap(map,3*ps)!=0;
}
"""


def main():
    cc, gcc, enabled = sys.argv[1:]
    if platform.machine() != "x86_64" or platform.system() != "Linux" or not shutil.which("objdump"):
        return 77
    decls = "".join(f'unsigned {p}_{x}(const unsigned*,unsigned,unsigned,unsigned);\n'
                    for p in ("fn","ref") for x in modes)
    with tempfile.TemporaryDirectory(prefix="c23-dispatch-byte-") as t:
        t = Path(t)
        def run(*cmd):
            return sp.check_output(cmd,cwd=t,text=True,timeout=60)
        (t/"cases.c").write_text(prefix+"".join(source("fn_"+x,x) for x in modes))
        (t/"h.c").write_text(HARNESS.replace("DECLS",decls)
                              .replace("AIR_FNS",",".join("fn_"+x for x in modes))
                              .replace("REF_FNS",",".join("ref_"+x for x in modes))
                              .replace("UNKNOWN_F",str(modes.index("unknown"))))
        run(cc,"-O2","--no-air-c-scoped-mem2reg","-std=gnu11","-c","cases.c","-o","air.o")
        run(gcc,"-O2","-std=gnu11",*["-Dfn_"+x+"=ref_"+x for x in modes],"-c","cases.c","-o","ref.o")
        run(gcc,"-O2","-no-pie","h.c","air.o","ref.o","-o","run")
        print(run(str(t/"run")).strip())
        # Match only direct byte loads from an RBP-relative stack home.
        dis = run("objdump","-d","-Mintel","--disassemble=fn_ok","air.o")
        n = len(re.findall(r"movzx\s+\w+,BYTE PTR \[rbp-0x[0-9a-f]+\]",dis))
        if (enabled=="1" and n!=24) or (enabled!="1" and n!=0):
            raise AssertionError(f"fn_ok has {n} direct frame byte reads; feature enabled={enabled}")
        print(f"fn_ok: {n} direct frame byte reads")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
