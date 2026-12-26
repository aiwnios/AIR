#!/usr/bin/env python3
"""Check pure intrinsics bitwise, including MXCSR flags, against GCC real headers."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile
p=Path(__file__).resolve().parents[2] / 'c23/frontend/include'
air=Path(sys.argv[1]).resolve()
avx='--avx2' in sys.argv
argv=[a for a in sys.argv[2:] if a!='--avx2']
gcc=argv[0] if argv else 'gcc'
defs={}
for h in (('immintrin',) if avx else ('xmmintrin','emmintrin')):
 for l in (p/(h+'.h')).read_text().splitlines():
  m=re.match(r"__AIR_X86_I (.+?) (_mm(?:256)?_\w+)\((.+?)\) \{",l)
  if m:defs[m[2]]=(m[1], [] if m[3]=='void' else [a.rsplit(' ',1)[0] for a in m[3].split(', ')])
tmp=tempfile.TemporaryDirectory(prefix='air-x86-intrinsics-')
out=Path(tmp.name)
cases=[]
for n,(rt,args) in defs.items():
 if rt=='void' or n in ('_mm_getcsr',) or any('*' in t for t in args): continue
 cases.append((n,rt,args))
code=['#include <immintrin.h>' if avx else '#include <emmintrin.h>','#include <string.h>', 'int EXEC(int n,unsigned char *out,const unsigned char *src){switch(n){']
for i,(n,rt,args) in enumerate(cases):
 code.append(f'case {i}: {{')
 for j,t in enumerate(args):
  code.append(f'{t} v{j};memcpy(&v{j},src+{32*j},sizeof(v{j}));')
 code.append(f'{rt} r={n}('+','.join('v'+str(j) for j in range(len(args)))+');memcpy(out,&r,sizeof(r));return sizeof(r);}')
code+=['default:return -1;}}']
(out/'diff.c').write_text('\n'.join(code)+'\n')
names=', '.join('"'+n+'"' for n,_,_ in cases)
(out/'main.c').write_text('''#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
int testgcc(int,unsigned char*,const unsigned char*);int testair(int,unsigned char*,const unsigned char*);
static uint64_t state=15439890;
static uint64_t rng(void){state^=state<<13;state^=state>>7;state^=state<<17;return state;}
static void csr(unsigned in){__asm__ volatile ("ldmxcsr %0"::"m"(in):"memory");}
static unsigned getcsr(void){unsigned r;__asm__ volatile ("stmxcsr %0":"=m"(r));return r;}
static const char*names[]={'''+names+'''};
/* The compiler may commute operands of ADD/MUL or choose any FMA
 * encoding. With multiple NaN operands, accept only an independently
 * quieted input NaN as the payload for these arithmetic instructions.
 * All other operations, finite results, and MXCSR bits compare exactly. */
static int payloads(const char*n,int size,const unsigned char*a,const unsigned char*b,const unsigned char*src){
 int fma=strstr(n,"_fm")||strstr(n,"_fnm");if(!strstr(n,"_ps")||!(fma||strstr(n,"_add_ps")||strstr(n,"_mul_ps")))return 0;
 for(int j=0;j<size;j+=4){uint32_t x,y;memcpy(&x,a+j,4);memcpy(&y,b+j,4);if(x==y)continue;
 int nx=0,ny=0,count=0;for(int z=0;z<(fma?3:2);z++){uint32_t v;memcpy(&v,src+z*32+j,4);
 if((v&0x7fffffffu)>0x7f800000u){v|=0x00400000u;nx|=(x==v);ny|=(y==v);count++;}}
 if(count<2||!nx||!ny)return 0;}return 1;
}
int main(void){unsigned legal=0;unsigned char src[1024],a[32],b[32];unsigned err=0;
for(unsigned i=0;i<sizeof(names)/sizeof(*names);i++){
int diff=0,flags=0;
for(unsigned t=0;t<400;t++){for(unsigned j=0;j<sizeof(src);j+=8){uint64_t w=rng();if(t<8)w=(uint64_t[]){0,0x8000000080000000ull,0x7f8000007f800000ull,0x7fc001237fc00001ull,0x7f8000017f800321ull,0xff800000ff800000ull,0x7ff0000000000001ull,0x7ff8000000000034ull}[(t+j/16)%8];memcpy(src+j,&w,8);}
unsigned ctl=0x1f80|((t%4)<<13);
csr(ctl);int n=testgcc(i,a,src);unsigned ac=getcsr();csr(ctl);int m=testair(i,b,src);unsigned bc=getcsr();csr(0x1f80);
if(n!=m)diff++;else if(memcmp(a,b,n)){if(payloads(names[i],n,a,b,src))legal++;else diff++;}if(ac!=bc)flags++;
}if(diff||flags){printf("%s result=%d flags=%d\\n",names[i],diff,flags);err++;}
}printf("%zu ops, %u discrepancies (%u alternate allowed NaN payload samples)\\n",sizeof(names)/sizeof(*names),err,legal);return !!err;}
''')

assert len(cases)>=230
flags=['-O2','-std=gnu17']+(['-mavx2','-mfma'] if avx else ['-msse2','-mno-avx'])
for cc,entry,obj in [(gcc,'testgcc','gcc.o'),(air,'testair','air.o')]:
    sp.run([cc,*flags,'-DEXEC='+entry,'-c','diff.c','-o',obj],cwd=out,check=True)
sp.run([gcc,'main.c','gcc.o','air.o','-o','diff'],cwd=out,check=True)
sp.run([out/'diff'],cwd=out,check=True)
