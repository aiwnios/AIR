"""Independent native short-home correctness and typed policy controls."""
from pathlib import Path
import subprocess as sp
import re
import sys
import tempfile

cc,gcc=sys.argv[1:3]
flags=("dead-entry-homes","sroa-small-partitions")
source=r'''
#include <stdint.h>
uint64_t deadarg(uint64_t a,uint64_t b,uint64_t c,uint32_t *p){
    uint64_t x=a,y=b,z=c;
    return (y-UINT64_C(36028797018963967))*13-z;
}
uint32_t private12(uint32_t a,uint32_t b,uint32_t c){
    struct T { uint32_t a,b,c; } x={a-67108863u,b,c}, y=x;
    y.b=y.a-y.c;
    return y.b-(x.b>>1);
}
uint32_t copied12(uint32_t a,uint32_t b,uint32_t c){
    struct T { uint32_t a,b,c; } x={a,b,c}, y=x, z=y;
    y.c+=a; z.a^=c;
    return x.c+y.c+z.a+z.b;
}
uint64_t effects(uint64_t unused,uint64_t v,volatile uint64_t *p){
    uint64_t x=*p; uint64_t y=v+1; (void)x;
    *p=y; return v^y;
}
'''
check=r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
uint64_t deadarg(uint64_t,uint64_t,uint64_t,uint32_t*);
uint32_t private12(uint32_t,uint32_t,uint32_t);
uint32_t copied12(uint32_t,uint32_t,uint32_t);
uint64_t effects(uint64_t,uint64_t,volatile uint64_t*);
static uint64_t state=0x291e99182731ULL;
static uint64_t next(void){state^=state<<13;state^=state>>7;state^=state<<17;return state;}
int main(void){
  for(unsigned i=0;i<65536;i++){
    uint64_t a=next(),b=next(),c=next();uint32_t x=(uint32_t)a,y=(uint32_t)b,z=(uint32_t)c;
    if(i<64){a=b=c=UINT64_C(1)<<i;x=(uint32_t)a;y=(uint32_t)b;z=(uint32_t)c;}
    uint32_t cell=0x1234;
    if(deadarg(a,b,c,&cell)!=(b-UINT64_C(36028797018963967))*13-c||cell!=0x1234) return 1;
    if(private12(x,y,z)!=(uint32_t)(x-67108863u-z-(y>>1)))return 2;
    if(copied12(x,y,z)!=(uint32_t)(z+(z+x)+(x^z)+y))return 3;
    volatile uint64_t v=a;if(effects(c,b,&v)!=(b^(b+1))||v!=b+1)return 4;
  }
  puts("262144 exact short-home results");return 0;
}
'''
negative=r'''
#include <stdint.h>
uint32_t padded(uint32_t a,uint32_t b,uint32_t c){
 struct R{unsigned char a;uint32_t b,c;} x={(unsigned char)a,b,c},y=x;
 y.b+=y.c;return y.b+x.a;
}
uint32_t qualified(uint32_t a,uint32_t b,uint32_t c){
 struct R{volatile uint32_t a;uint32_t b,c;} x={a,b,c},y=x;
 y.b+=y.c;return y.b+x.a;
}
uint32_t address_taken(uint32_t a,uint32_t b,uint32_t c,void(*f)(uint32_t*)){f(&a);return a+b+c;}
uint32_t dynamic(uint32_t a,uint32_t b,uint32_t c){
 uint32_t *p=__builtin_alloca(16);p[0]=b;return p[0]+c;
}
'''

def run(*args):return sp.check_output(args,cwd=path)
def body(asm,name):
 return asm.split(f'<{name}>:',1)[1].split('\n\n',1)[0]
with tempfile.TemporaryDirectory() as work:
 path=Path(work);(path/'unit.c').write_text(source);(path/'check.c').write_text(check);(path/'negative.c').write_text(negative)
 run(gcc,'-O2','-c','check.c','-o','check.o')
 def obj(opts,src='unit.c'):
  run(cc,*opts,'-c',src,'-o','test.o')
  return (path/'test.o').read_bytes()
 for mode in (['-O3'],['-O2'],['-O3','-g'],['-O3','--air-schedule=fast'],['-O3','-mabi=sysv']):
  baseline=obj(mode+[f'--no-air-{f}' for f in flags])
  for suffix in ([],[f'--air-{f}' for f in flags],['--no-air-'+flags[0]],['--no-air-'+flags[1]]):
   actual=obj(mode+suffix)
   run(gcc,'check.o','test.o','-o','test')
   assert run('./test')==b'262144 exact short-home results\n',mode+suffix
   assert (actual!=baseline) == (mode==['-O3']),mode+suffix
  if mode==['-O3']:
   obj(mode+[f'--no-air-{f}' for f in flags]);oldasm=run('objdump','-dr','-Mintel','test.o').decode()
   obj(mode);asm=run('objdump','-dr','-Mintel','test.o').decode()
   assert not re.search(r'\[(?:[er]bp|[er]sp)[+\]-]',body(asm,'deadarg')),body(asm,'deadarg')
   stack=r'\[(?:[er]bp|[er]sp)[+\]-]'
   assert len(re.findall(stack,body(asm,'private12'))) < len(re.findall(stack,body(oldasm,'private12'))),body(asm,'private12')
 # The padded, volatile and escaped records/objects may not enter the new shape.
 # Other optimization paths are held fixed.
 assert obj(['-O3','--no-air-dead-entry-homes'], 'negative.c') == obj(['-O3','--no-air-dead-entry-homes','--no-air-sroa-small-partitions'],'negative.c')
 print('262144 exact results per mode; independent gates, negative records and stack shape passed')
