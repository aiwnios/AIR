#!/usr/bin/env python3
"""Native bulk SIMD uses exact bounded chunks and no external memory calls."""
import subprocess as sp, sys, tempfile
from pathlib import Path
OPS = r"""#include <stddef.h>
void *copy(void *d,const void*s,size_t n){return __builtin_memcpy(d,s,n);}
void *move(void *d,const void*s,size_t n){return __builtin_memmove(d,s,n);}
void *fill(void *d,int c,size_t n){return __builtin_memset(d,c,n);}
void small(void *d,const void*s){__builtin_memcpy_inline(d,s,8);__builtin_memset_inline((char*)d+8,511,8);}
void *big(void *d,const void*s){return __builtin_memcpy(d,s,257);}
"""
ORACLE = r"""#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
void *copy(void*,const void*,size_t);void *move(void*,const void*,size_t);void *fill(void*,int,size_t);void small(void*,const void*);void *big(void*,const void*);
int main(void){
 size_t pg=(size_t)sysconf(_SC_PAGESIZE);unsigned char *a=mmap(0,pg*3,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0),*b=mmap(0,pg*3,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
 if(a==MAP_FAILED||b==MAP_FAILED||mprotect(a+pg,pg,PROT_READ|PROT_WRITE)||mprotect(b+pg,pg,PROT_READ|PROT_WRITE))return 1;
 unsigned char *ref=malloc(pg);if(!ref)return 1;unsigned ct=0;
 if(copy(0,0,0)!=0||move(0,0,0)!=0||fill(0,123,0)!=0)return 2;
 for(unsigned n=0;n<1024;n++)for(unsigned side=0;side<2;side++){
   unsigned char *p=a+pg+(side?pg-n:0),*q=b+pg+(side?pg-n:0);
   for(size_t j=0;j<pg;j++){a[pg+j]=0x81;b[pg+j]=(unsigned char)(j*31+n);}
   if(copy(p,q,n)!=p||memcmp(p,q,n))return 3;
   if(fill(p,-257,n)!=p)return 4;
   for(unsigned j=0;j<n;j++)if(p[j]!=255)return 5;
   if(n<pg&&(side?p[-1]:p[n])!=0x81)return 6;
   for(unsigned shift=1;shift<=9;shift+=4){
     for(size_t j=0;j<pg;j++)a[pg+j]=ref[j]=(unsigned char)(j*17+n);
     unsigned from=side?0:shift,to=side?shift:0;
     memmove(ref+to,ref+from,n);
     if(move(a+pg+to,a+pg+from,n)!=a+pg+to||memcmp(a+pg,ref,pg))return 7;
     ct++;
   }
 }
 small(a+pg,b+pg);if(memcmp(a+pg,b+pg,8))return 8;for(int j=8;j<16;j++)if(a[pg+j]!=255)return 9;
 if(big(a+pg,b+pg)!=a+pg||memcmp(a+pg,b+pg,257))return 10;
 printf("%u exact guarded copy/fill/move cases\n",ct);free(ref);munmap(a,pg*3);munmap(b,pg*3);return 0;
}
"""
def main():
 air,host=sys.argv[1:]
 flags=set(Path('/proc/cpuinfo').read_text().split()) if Path('/proc/cpuinfo').exists() else set()
 v3={'avx2','bmi1','bmi2','fma','f16c','movbe','lzcnt'} <= flags or {'avx2','bmi1','bmi2','fma','f16c','movbe','abm'} <= flags
 v4=v3 and {'avx512f','avx512bw','avx512cd','avx512dq','avx512vl'} <= flags
 with tempfile.TemporaryDirectory() as td:
  def run(*cmd):
   p=sp.run(cmd,cwd=td,capture_output=True,text=True)
   if p.returncode:raise RuntimeError((cmd,p.returncode,p.stderr))
   return p.stdout
  p=Path(td);(p/'ops.c').write_text(OPS);(p/'oracle.c').write_text(ORACLE)
  (p/'plain.c').write_text('extern void *memcpy(void*,const void*,unsigned long); void *plain(void*d,const void*s,unsigned long n){return memcpy(d,s,n);}')
  for tier in ('-O2','-O3'):
   for isa,reg,can_run in [('x86-64','',True),('x86-64-v3','ymm',v3),('x86-64-v4','zmm',v4)]:
    baseline=['-march='+isa,tier,'-c','ops.c']
    run(air,*baseline,'-o','default.o')
    run(air,*baseline,'--no-air-native-bulk-memory','-o','off.o')
    assert (p/'default.o').read_bytes()==(p/'off.o').read_bytes()
    run(air,*baseline,'--air-native-bulk-memory','-o','on.o')
    assert not run('nm','-u','on.o').strip()
    asm=run('objdump','-drw','on.o')
    if reg:assert '%'+reg in asm and 'vzeroupper' in asm,asm
    else:assert (p/'off.o').read_bytes()==(p/'on.o').read_bytes()
    if can_run:
     for mode in ('off','on'):
      run(host,'-O2','oracle.c',mode+'.o','-o','oracle');print(run('./oracle').strip())
   run(air,tier,'-march=x86-64-v4','-mno-avx512f','-mno-avx2','-mno-avx','--air-native-bulk-memory','-c','ops.c','-o','veto.o')
   asm=run('objdump','-drw','veto.o');assert '%ymm' not in asm and '%zmm' not in asm
   run(air,tier,'-march=x86-64-v4','--air-native-bulk-memory','-c','plain.c','-o','plain.o')
   assert 'memcpy' in run('nm','-u','plain.o')
if __name__=='__main__':main()
