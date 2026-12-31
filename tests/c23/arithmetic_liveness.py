#!/usr/bin/env python3
"""Actual native C outcomes for interleaved De Morgan and extension/COPY rewrites."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile

SOURCE = r"""
#include <stdint.h>
uint64_t arith_nand64(uint64_t a, uint64_t b, uint64_t c) {
    return ~(b+a) | ~(c+c);
}
uint32_t arith_nor32(uint32_t a, uint32_t b, uint32_t c) {
    return ~(a-b) & ~(c+c);
}
/* Third ABI argument is in RDX. A division can clobber it before the
   extension if scheduling retargets the narrow COPY without updating liveness. */
uint32_t div_word(uint64_t ignored, uint64_t b, uint64_t c) {
    uint32_t y=b, z=c;
    return y/(z|1u) ^ (uint16_t)z;
}
uint32_t div_sbyte(uint64_t ignored, uint64_t b, uint64_t c) {
    uint32_t y=b, z=c;
    return y/(z|1u) ^ (int8_t)z;
}
/* Retain the original mixed-width expression, using only unsigned math. */
uint64_t mixed(uint64_t a, uint64_t b, uint64_t c) {
    uint32_t x=a, y=b, z=c;
    return (((x >> (y & 31)) + y/(z|1u)) << (((uint16_t)z & (y >> (z & 31))) & 31))
         & (UINT32_C(4108030294) >> ((uint32_t)((uint64_t)y / 1025u) & 31));
}
"""

DRIVER = r"""
#include <stdint.h>
#include <stdio.h>
uint64_t arith_nand64(uint64_t,uint64_t,uint64_t), mixed(uint64_t,uint64_t,uint64_t);
uint32_t arith_nor32(uint32_t,uint32_t,uint32_t), div_word(uint64_t,uint64_t,uint64_t),
         div_sbyte(uint64_t,uint64_t,uint64_t);
static uint64_t state=42;
static uint64_t sample(void) { state=state*UINT64_C(6364136223846793005)+1; return state; }
int main(void) {
    static const uint64_t edge[]={0,1,2,31,32,63,127,128,255,256,1024,1025,65535,65536,
        UINT32_C(0x80000000),UINT32_MAX,UINT64_C(1)<<32,UINT64_C(1)<<63,UINT64_MAX};
    const unsigned n=sizeof edge/sizeof edge[0];
    for (unsigned i=0; i<n*n*n+16384; ++i) {
        uint64_t a,b,c;
        if(i<n*n*n) { a=edge[i%n]; b=edge[i/n%n]; c=edge[i/n/n]; }
        else { a=sample(); b=sample(); c=sample(); }
        uint32_t x=a,y=b,z=c, q=y/(z|1u);
        uint32_t sb=(z&128) ? ((z&255)|UINT32_C(0xffffff00)) : (z&255);
        uint32_t l=(x>>(y%32))+q, k=(z&65535u)&(y>>(z%32));
        unsigned s=((uint64_t)y/1025u)%32;
        uint64_t m=(uint32_t)(l<<(k%32)) & (UINT32_C(4108030294)>>s);
        if(arith_nand64(a,b,c)!=~((b+a)&(c+c)) || arith_nor32(x,y,z)!=~((x-y)|(z+z))
           || div_word(a,b,c)!=(q^(z&65535u)) || div_sbyte(a,b,c)!=(q^sb)
           || mixed(a,b,c)!=m) {
            fprintf(stderr,"arithmetic mismatch at case %u\n",i);
            return 1;
        }
    }
    return 0;
}
"""

def main(air, host):
    with tempfile.TemporaryDirectory(prefix="air-arithmetic-") as temp:
        d=Path(temp)
        (d/"subject.c").write_text(SOURCE)
        (d/"oracle.c").write_text(DRIVER)
        sp.run([host,"-O0","-c","oracle.c","-o","oracle.o"],cwd=d,check=True)
        for tier in ("-O0","-O2","-O3","-O3-aggressive"):
            sp.run([air,"-std=gnu23",tier,"-c","subject.c","-o","subject.o"],cwd=d,check=True)
            sp.run([host,"oracle.o","subject.o","-o","check"],cwd=d,check=True)
            sp.run([d/"check"],cwd=d,check=True,timeout=30)

if __name__=="__main__":
    main(*sys.argv[1:])
