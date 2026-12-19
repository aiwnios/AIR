#!/usr/bin/env python3
"""Check fixed entry addresses in a function with live volatile and escaped locals."""
from pathlib import Path
import os
import subprocess as sp
import sys
import tempfile

NATIVE = r"""
extern volatile unsigned foreign;
extern void plant(unsigned*, volatile unsigned*);
extern unsigned change(unsigned);
extern void forget(void);

unsigned private_loop(unsigned seed, unsigned n) {
    unsigned local = seed ^ 7u;
    unsigned sum = seed * 31u;
    for (unsigned i = 0; i < n; ++i) {
        if ((i ^ seed) & 1u) local += foreign;
        else local ^= seed + i;
        sum += local;
    }
    return sum ^ local;
}

unsigned volatile_and_escape(unsigned seed, unsigned n) {
    unsigned local = seed ^ 17u, escaped = seed + 3u;
    volatile unsigned observable = seed ^ 13u;
    /* The host keeps these addresses across later native basic blocks. */
    plant(&escaped, &observable);
    unsigned sum = observable;
    for (unsigned i = 0; i < n; ++i) {
        if ((foreign ^ i) & 1u) local += change(i);
        else local = (local ^ change(i+1u)) * 3u;
        sum += escaped + observable + local;
    }
    forget();
    return sum ^ escaped ^ observable ^ local;
}

unsigned cast_qualified(unsigned seed, unsigned n) {
    unsigned word = seed;
    unsigned sum = 17u;
    /* Volatile qualification introduced through an lvalue cast and byte
       projection, not directly on the backing object's declaration. */
    volatile unsigned char *p = (volatile unsigned char *)&word;
    for (unsigned i = 0; i < n; ++i) {
        *p = (unsigned char)(i + foreign);
        sum ^= (unsigned)*p + word;
    }
    return sum ^ word ^ *p;
}
"""

HOST = r"""
#include <stdio.h>
extern unsigned private_loop(unsigned,unsigned);
extern unsigned volatile_and_escape(unsigned,unsigned);
extern unsigned cast_qualified(unsigned,unsigned);

volatile unsigned foreign;
static unsigned *saved;
static volatile unsigned *saved_v;

void plant(unsigned *p, volatile unsigned *q) { saved=p; saved_v=q; }
unsigned change(unsigned i) {
    foreign = (foreign ^ i) + 35u;
    *saved = (*saved * 7u) ^ foreign;
    *saved_v = (*saved ^ *saved_v) + i;
    return *saved + *saved_v;
}
void forget(void) { saved=0; saved_v=0; }

int main(void) {
    for (unsigned seed=0; seed<59; ++seed)
        for (unsigned n=0; n<29; ++n) {
            unsigned k = seed * 0x9e3779b9u;
            foreign=k ^ n;
            unsigned a=private_loop(k,n);
            unsigned b=volatile_and_escape(k,n);
            unsigned c=cast_qualified(k,n);
            printf("%u:%u:%u:%u%c",a,b,c,foreign,10);
        }
}
"""

def main():
    cc = Path(sys.argv[1]).resolve()
    gcc = sys.argv[2] if len(sys.argv) > 2 else os.environ.get("AIR_C23_GCC_REFERENCE","gcc")
    with tempfile.TemporaryDirectory(prefix="air-volatile-private-") as work:
        d=Path(work)
        source=d/"native.c"; source.write_text(NATIVE)
        host=d/"host.c"; host.write_text(HOST)
        oracle=d/"oracle"
        sp.run([gcc,"-O2",host,source,"-o",oracle],check=True)
        expected=sp.check_output([oracle])
        modes=[["-O0"],["-O1"],["-O2"],["-O2","--air-schedule=egraph"],
               ["-O2","--air-schedule=full"],["-O2","--air-schedule=fast"],
               ["-O3"],["-O2","-g"],["-O2","-fasynchronous-unwind-tables"]]
        for mode in modes:
            obj=d/"native.o"; exe=d/"native"
            sp.run([cc,"-std=gnu23",*mode,"-c",source,"-o",obj],check=True)
            sp.run([gcc,"-O2",host,obj,"-o",exe],check=True)
            assert sp.check_output([exe])==expected,mode
        print("Private frame / volatile aliases: 1,711 GCC oracle rows in each of 9 mode combinations")

if __name__=="__main__":
    main()
