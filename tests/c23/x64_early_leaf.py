"""Exercise the x86-64 early-return leaf register policy across ABI boundaries."""
import os
import platform
import subprocess
import sys
import tempfile
from pathlib import Path

if platform.system() != "Linux" or platform.machine() not in ("x86_64", "amd64"):
    sys.exit(77)
air = str(Path(sys.argv[1]).resolve())
ref = sys.argv[2]
with tempfile.TemporaryDirectory() as work:
    os.chdir(work)
    Path("leaf.c").write_text(r"""#include <stdint.h>
/* Runtime-variable shifts and division exercise the fixed RCX and RAX:RDX
   paths. The early returns and all integer paths meet the leaf policy. */
unsigned long ret_add(unsigned long a,unsigned long b) {return a+b;}
unsigned long ret_sub(unsigned long a,unsigned long b) {return a-b;}
unsigned long ret_mask(unsigned long a) {return a&15;}
unsigned long ret_xor(unsigned long a,unsigned long b) {return a^b;}
unsigned long decode(const unsigned char *p, unsigned long a, unsigned long b) {
 if (p[0] == 0) return a;
 if (p[0] == 1) return b;
 if (p[0] == 2) return (a << (b & 63)) + a;
 if (p[0] == 3) return (a / (b | 1)) + b;
 if (p[0] == 4) return (a % (b | 1)) ^ p[1];
 if (p[0] == 5) return (a >> (b & 63)) ^ b;
 return ((a ^ b) + p[1]) ^ (a >> (p[0]&63));
}
unsigned long store(unsigned long *p, unsigned long *q, unsigned long b) {
 if (b == 0) return *p + *q;
 if (b & 1) { *p = b; return *q ^ b; }
 if (b & 2) { *q = *p + b; return *p ^ b; }
 *p = *q; *q = b; return *p;
}
#include <stdint.h>
/* Three independent stream positions stay live across several short exits. */
unsigned roll(const unsigned char *p, uint64_t *value) {
 uint64_t a=p[0], b=p[1], c=p[2];
 if (a<128) { *value=a; return 1; }
 a=(a&127u)<<7;
 if (b<128) { *value=a|b; return 2; }
 b=(b&127u)<<7;
 a=(a<<7)|b;
 if (c<128) { *value=a|c;return 3; }
 c=(c&127u)<<7;
 if (p[3]<128) { *value=(a<<7)|c|p[3];return 4; }
 *value=(a<<14)|(c<<7)|((p[3]&127u)<<7)|p[4];return 5;
}
""")
    Path("host.c").write_text(r"""#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
unsigned long ret_add(unsigned long,unsigned long), ret_sub(unsigned long,unsigned long),ret_mask(unsigned long),ret_xor(unsigned long,unsigned long);
unsigned long decode(const unsigned char *, unsigned long, unsigned long);
unsigned long store(unsigned long *,unsigned long *, unsigned long);
unsigned long ref_decode(const unsigned char *, unsigned long, unsigned long);
unsigned long ref_store(unsigned long *,unsigned long *, unsigned long);
unsigned roll(const unsigned char *,uint64_t *);
unsigned ref_roll(const unsigned char *,uint64_t *);
int main(void){
 uint64_t x=1,y=5;unsigned char p[2];
 for(int i=0;i<200000;i++){
  x=x*UINT64_C(6364136223846793005)+1;y=y*UINT64_C(2862933555777941757)+3037000493;
  p[0]=i&15;p[1]=y>>32;
  if(ret_add(x,y)!=x+y || ret_sub(x,y)!=x-y || ret_mask(x)!=(x&15) || ret_xor(x,y)!=(x^y))return 4;
  { unsigned char seed[9];for(int j=0;j<9;j++)seed[j]=(unsigned char)(x>>(j*6));
    uint64_t out,exp;if(roll(seed,&out)!=ref_roll(seed,&exp)||out!=exp)return 3; }
  unsigned long a=x,b=y,c=a,d=b;
  if(decode(p,x,y)!=ref_decode(p,x,y))return 1;
  unsigned long u=store(&a,(i&16)?&a:&b,i&63),v=ref_store(&c,(i&16)?&c:&d,i&63);
  if(u!=v||a!=c||b!=d)return 2;
 }
 puts("200000 fixed-register and aliasing checks passed");
}
""")
    def run(*cmd):
        subprocess.run(cmd, check=True)
    run(ref, "-O2", "-Ddecode=ref_decode", "-Dstore=ref_store", "-Droll=ref_roll", "-Dret_add=ref_ret_add", "-Dret_sub=ref_ret_sub",
        "-Dret_mask=ref_ret_mask", "-Dret_xor=ref_ret_xor",
        "-c", "leaf.c", "-o", "ref.o")
    for opt in ("-O0", "-O2", "-O3", "-O3-aggressive"):
        run(air, opt, "-c", "leaf.c", "-o", "leaf.o")
        run(ref, "-O2", "host.c", "ref.o", "leaf.o", "-o", "check")
        run("./check")
