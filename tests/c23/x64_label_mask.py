#!/usr/bin/env python3
"""A real computed goto must not disable literal TEST/Jcc in other blocks."""
from pathlib import Path
import os
import re
import subprocess as sp
import sys
import tempfile

cc = sys.argv[1]
src = r'''
extern unsigned long yes(unsigned long), no(unsigned long);
unsigned long classify(unsigned long x, unsigned k, unsigned long *survives) {
    static void *dest[] = { &&byte, &&word, &&high, &&keep, &&bit32, &&bit63, &&bit7 };
    goto *dest[k % 7];
byte:
#ifdef OPAQUE
    __asm__ volatile ("nop" ::: "cc", "memory");
#endif
    if (x & 0x40ul) return yes(x); return no(x);
word:
    if (!(x & 0x8000ul)) return yes(x); return no(x);
high:
    if (x & 0x80000000ul) return yes(x); return no(x);
keep:
    x &= 0x3ful; *survives=x;
    if (x) return yes(x); return no(x);
bit32:
    if (x & 0x100000000ul) return yes(x); return no(x);
bit7:
    if (x & 0x80ul) return yes(x); return no(x);
bit63:
    if (x & 0x8000000000000000ul) return yes(x); return no(x);
}
'''
harness = r'''
#include <stdint.h>
#include <stdio.h>
extern unsigned long classify(unsigned long,unsigned,unsigned long *);
unsigned long yes(unsigned long x){return x ^ 0xea113322abcdefaaul;}
unsigned long no(unsigned long x){return x + 0x1173892ul;}
int main(void){
    uint64_t r=0xcafebbccddee1199ull;
    for(unsigned i=0;i<16448;++i){
        r^=r<<13; r^=r>>7; r^=r<<17;
        unsigned long x=i<64 ? 1ul<<i : r;
        for(unsigned k=0;k<7;++k){
            unsigned long arg=x, before=0xdad7ee1ul, seen=before; int pred=0;
            switch(k){
            case 0: pred=!!(x&0x40ul); break;
            case 1: pred=!(x&0x8000ul); break;
            case 2: pred=!!(x&0x80000000ul); break;
            case 3: arg=x&63; pred=!!arg; break;
            case 4: pred=!!(x&(1ul<<32)); break;
            case 5: pred=!!(x&(1ul<<63)); break;
            default: pred=!!(x&0x80ul); break;
            }
            if(classify(x,k,&seen)!=(pred?yes(arg):no(arg))) return 1;
            if(seen!=(k==3?arg:before)) return 2;
        }
    }
    puts("115136 matched"); return 0;
}
'''
def run(*a):
    return sp.check_output(a)
with tempfile.TemporaryDirectory() as td:
    t=Path(td); c=t/'probe.c'; c.write_text(src); h=t/'driver.c'; h.write_text(harness)
    obj=t/'probe.o'; base=t/'base.o'
    for mode, flags in [('active',['-O3']),('off',['-O3','--no-air-x64-label-mask']),
                        ('o2',['-O2']),('debug',['-O3','-g']),
                        ('unwind',['-O3','-fasynchronous-unwind-tables']),
                        ('opaque',['-O3','-DOPAQUE'])]:
        run(cc,'-std=gnu11',*flags,'-c',c,'-o',obj)
        run(cc,'-std=gnu11',*flags,'--no-air-x64-label-mask','-c',c,'-o',base)
        asm=run('objdump','-drw','-Mintel','--disassemble=classify',obj).decode()
        # One TEST against each mask; the nonencodable high masks and the
        # shared store keep their actual masked values.
        for mask in ('40','80','8000','80000000'):
            hit=bool(re.search(r'\btest\s+\w+,0x'+mask+r'\b',asm))
            assert hit==(mode=='active'), (mode,mask,asm)
        assert (obj.read_bytes()!=base.read_bytes())==(mode=='active'),mode
        exe=t/'test'; run(os.environ.get('HOST_CC','cc'),'-O2','-no-pie',h,obj,'-o',exe)
        assert run(exe).strip()==b'115136 matched',mode
