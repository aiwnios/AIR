#!/usr/bin/env python3
"""Native x86 record inputs must deliver object bytes, not a CIR address."""

import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile


TYPES = r"""
typedef union { unsigned char u; signed char s; } U1;
typedef struct { unsigned char a, b; } S2;
typedef struct __attribute__((packed)) { unsigned char a; unsigned short b; unsigned char c; } P4;
typedef struct { double f; } F8;
typedef union { unsigned long u; unsigned int pair[2]; } U8;
"""

KERNEL = r"""
unsigned char byte_arg(const U1 *p) {
    unsigned char out;
    asm("movb %[input],%[output]" : [output] "=r"(out) : [input] "r"(*p));
    return out;
}
unsigned short word_arg(const S2 *p) {
    unsigned short out;
    asm("movw %1,%0" : "=r"(out) : "q"(*p));
    return out;
}
unsigned int packed_arg(const P4 *p) {
    unsigned int out;
    asm("movl %1,%0" : "=r"(out) : "a"(*p));
    return out;
}
unsigned long double_bits(const F8 *p) {
    unsigned long out;
    asm("movq %1,%0" : "=r"(out) : "r"(*p));
    return out;
}
unsigned long union_arg(const U8 *p, unsigned long mask) {
    unsigned long out;
    asm("movq %1,%0\nxorq %2,%0" : "=&r"(out) : "r"(*p), "r"(mask) : "cc");
    return out;
}
unsigned long memory_control(const volatile U8 *p) {
    unsigned long out;
    asm("movq %1,%0" : "=r"(out) : "m"(*p));
    return out;
}
unsigned long tied_control(const U8 *p) {
    unsigned long out;
    asm("" : "=r"(out) : "0"(*p));
    return out;
}
/* This mirrors mimalloc's barrier: even an unmentioned operand must
   evaluate its address expression exactly once. */
extern const U8 *next(const U8 *);
extern U8 make(unsigned long);
void unmentioned(const U8 *p) {
    asm("" : : "r"(*next(p)));
}
unsigned long temporary_arg(unsigned long x) {
    unsigned long out;
    asm("movq %1,%0" : "=r"(out) : "r"(make(x)));
    return out;
}
unsigned long selected_arg(const U8 *a, const U8 *b, int choose) {
    unsigned long out;
    asm("movq %1,%0" : "=r"(out) : "r"(choose ? *a : *b));
    return out;
}
"""

HOST = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern unsigned char byte_arg(const U1 *);
extern unsigned short word_arg(const S2 *);
extern unsigned int packed_arg(const P4 *);
extern unsigned long double_bits(const F8 *);
extern unsigned long union_arg(const U8 *, unsigned long);
extern unsigned long memory_control(const volatile U8 *);
extern unsigned long tied_control(const U8 *);
extern void unmentioned(const U8 *);
extern unsigned long temporary_arg(unsigned long);
extern unsigned long selected_arg(const U8 *, const U8 *, int);

static unsigned calls;
const U8 *next(const U8 *p) { ++calls; return p; }
U8 make(unsigned long x) { ++calls; return (U8){.u=x ^ 0xdecafbad3333ul}; }

int main(void) {
    const long page=sysconf(_SC_PAGESIZE);
    char *buf=mmap(NULL, 2*page, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if(buf==MAP_FAILED||mprotect(buf+page,page,PROT_NONE)) return 1;
    char *end=buf+page;
    for(unsigned long i=0;i<257;++i) {
        const unsigned long bits=0xfedcbafe8165ul * (i+17ul);
        const U1 b={.u=(unsigned char)bits};
        const S2 w={(unsigned char)bits,(unsigned char)(bits>>8)};
        const P4 p={(unsigned char)bits,(unsigned short)(bits>>8),(unsigned char)(bits>>24)};
        const U8 u={.u=bits}, other={.u=~bits};
        const unsigned long fbits=0x3ff0000000000000ul|(bits&0x000ffffffffffffful);
        F8 f;
        memcpy(&f,&fbits,sizeof f);
        memcpy(end-sizeof b,&b,sizeof b); /* any over-read faults at this boundary */
        if(byte_arg((const U1 *)(end-sizeof b))!=(unsigned char)bits) return 2;
        memcpy(end-sizeof w,&w,sizeof w);
        if(word_arg((const S2 *)(end-sizeof w))!=(unsigned short)bits) return 3;
        memcpy(end-sizeof p,&p,sizeof p);
        if(packed_arg((const P4 *)(end-sizeof p))!=(unsigned int)bits) return 4;
        memcpy(end-sizeof p-1,&p,sizeof p);
        if(packed_arg((const P4 *)(end-sizeof p-1))!=(unsigned int)bits) return 5;
        memcpy(end-sizeof f,&f,sizeof f);
        if(double_bits((const F8 *)(end-sizeof f))!=fbits) return 6;
        memcpy(end-sizeof u,&u,sizeof u);
        unsigned long masked=union_arg((const U8 *)(end-sizeof u),i);
        if(masked!=(bits^i)||memory_control(&u)!=bits||tied_control(&u)!=bits) return 7;
        unsigned before=calls;
        unmentioned(&u);
        if(calls!=before+1||temporary_arg(i)!=(i^0xdecafbad3333ul)||calls!=before+2) return 8;
        unsigned long selected=selected_arg(&u,&other,(int)(i&1));
        if(selected!=((i&1)?bits:~bits)) return 9;
        printf("%lx:%lx:%u\n",masked,selected,calls);
    }
    return munmap(buf,2*page)!=0;
}
"""

NEGATIVES = {
    "wide": ('struct big {long x[2];} *p', '"r"(*p)', "1, 2, 4, or 8 bytes"),
    "odd": ('struct odd {char x[3];} *p', '"r"(*p)', "1, 2, 4, or 8 bytes"),
    "empty": ('struct empty {} *p', '"r"(*p)', "1, 2, 4, or 8 bytes"),
    "volatile": ('volatile U8 *p', '"r"(*p)', "record asm register inputs are unsupported"),
    "conditional_volatile": ('volatile U8 *p', '"r"(p ? *p : (U8){0})', "record asm register inputs are unsupported"),
    "volatile_field": ('struct held {volatile U8 part;} *p', '"r"(p->part)', "record asm register inputs are unsupported"),
    "atomic": ('_Atomic(U8) *p', '"r"(*p)', "record asm register inputs are unsupported"),
}


def main():
    cc = Path(sys.argv[1]).resolve()
    gcc = os.environ.get("AIR_C23_GCC_REFERENCE", "gcc")
    with tempfile.TemporaryDirectory(prefix="air-asm-record-") as tmp:
        d=Path(tmp)
        source=d/"native.c"; source.write_text(TYPES+KERNEL)
        host=d/"host.c"; host.write_text(TYPES+HOST)
        exe=d/"probe"; obj=d/"probe.o"
        modes=([gcc, "-O0"], [gcc, "-O2"],
               [cc, "-O0"], [cc, "-O2"], [cc, "-O3", "-g", "-fasynchronous-unwind-tables"],
               [cc, "-O2", "--air-schedule=full"], [cc, "-O2", "--air-schedule=fast"])
        expected=None
        for compiler,*mode in modes:
            sp.run([compiler,"-std=gnu23","-fPIE",*mode,"-c",source,"-o",obj],check=True)
            sp.run([gcc,"-O2","-pie",host,obj,"-o",exe],check=True)
            result=sp.check_output([exe],timeout=10)
            assert len(result.splitlines())==257
            if expected is None: expected=result
            assert result==expected,(compiler,mode)
        for tag,(param,operand,message) in NEGATIVES.items():
            src=d/(tag+".c")
            src.write_text(TYPES+f'void f({param}) {{ asm("" : : {operand}); }}')
            obj.unlink(missing_ok=True)
            p=sp.run([cc,"-std=gnu23","-O2","-c",src,"-o",obj],capture_output=True,text=True)
            assert p.returncode and message in p.stderr and not obj.exists(),(tag,p.stderr)
        output=d/"output.c"
        output.write_text(TYPES+'void f(U8 *p) { asm("" : "=r"(*p)); }')
        p=sp.run([cc,"-std=gnu23","-O2","-c",output,"-o",obj],capture_output=True,text=True)
        assert p.returncode and "cannot satisfy asm constraint" in p.stderr and not obj.exists(),p.stderr
    print("GCC-matched asm record input: 257 rows in seven native modes, eight negative cases")


if __name__=="__main__":
    main()
