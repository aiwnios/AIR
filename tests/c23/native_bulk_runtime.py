#!/usr/bin/env python3
"""Private runtime linkage does not export/interpose standard memory names."""
import subprocess as sp,sys,tempfile
from pathlib import Path
OPS=r"""#include <stddef.h>
void *copy(void*d,const void*s,size_t n){return __builtin_memcpy(d,s,n);}
void *move(void*d,const void*s,size_t n){return __builtin_memmove(d,s,n);}
void *fill(void*d,int v,size_t n){return __builtin_memset(d,v,n);}
void *fixed_large(void*d,const void*s){return __builtin_memcpy(d,s,131072);}
void fixed_inline(void*d,const void*s){__builtin_memcpy_inline(d,s,131072);}
"""
MAIN=r"""#include <stddef.h>
#include <stdint.h>
void *copy(void*,const void*,size_t);void *move(void*,const void*,size_t);void *fill(void*,int,size_t);void *fixed_large(void*,const void*);void fixed_inline(void*,const void*);
enum{N=262144+64};static unsigned char a[N],b[N];
unsigned ordinary_calls;
void *memcpy(void*d,const void*s,size_t n){(void)s;(void)n;ordinary_calls++;return d;}
int check(void){
 for(unsigned k=0;k<N;k++)b[k]=(unsigned char)(k*19+3);
 size_t ns[]={0,1,7,31,32,63,64,127,128,1024,131071,131072,131073,262144};
 for(unsigned k=0;k<sizeof ns/sizeof *ns;k++){
   size_t n=ns[k];for(unsigned j=0;j<N;j++)a[j]=0x71;
   if(copy(a+3,b+5,n)!=a+3)return 1;
   for(size_t j=0;j<n;j++)if(a[3+j]!=b[5+j])return 2;
   if(a[2]!=0x71||a[3+n]!=0x71)return 3;
   if(fill(a+3,-2,n)!=a+3)return 4;
   for(size_t j=0;j<n;j++)if(a[3+j]!=254)return 5;
   for(unsigned j=0;j<N;j++)a[j]=b[j];
   if(move(a+5,a+3,n)!=a+5)return 6;
   for(size_t j=0;j<n;j++)if(a[5+j]!=b[3+j])return 7;
   for(unsigned j=0;j<N;j++)a[j]=b[j];
   if(move(a+3,a+5,n)!=a+3)return 8;
   for(size_t j=0;j<n;j++)if(a[3+j]!=b[5+j])return 9;
 }
 if(copy(0,0,0)||move(0,0,0)||fill(0,1,0))return 10;
 if(fixed_large(a,b)!=a)return 11;for(unsigned j=0;j<131072;j++)if(a[j]!=b[j])return 12;
 fixed_inline(a,b);for(unsigned j=0;j<131072;j++)if(a[j]!=b[j])return 13;
 return ordinary_calls?14:0;
}
int main(void){return check();}
"""
START=r""".text
.global _start
_start:
  xor %ebp,%ebp
  and $-16,%rsp
  call check
  mov %eax,%edi
  mov $60,%eax
  syscall
.section .note.GNU-stack,"",@progbits
"""
GUARD=r"""#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
void *copy(void*,const void*,size_t);void *move(void*,const void*,size_t);void *fill(void*,int,size_t);
int main(void){
 size_t pg=(size_t)sysconf(_SC_PAGESIZE),cap=((262144+pg-1)/pg)*pg;
 unsigned char *a=mmap(0,cap+2*pg,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0),*b=mmap(0,cap+2*pg,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
 if(a==MAP_FAILED||b==MAP_FAILED||mprotect(a+pg,cap,PROT_READ|PROT_WRITE)||mprotect(b+pg,cap,PROT_READ|PROT_WRITE))return 1;
 size_t ns[]={131071,131072,131073,262140};
 for(unsigned k=0;k<sizeof ns/sizeof *ns;k++)for(unsigned side=0;side<2;side++){
   size_t n=ns[k];unsigned char *p=a+pg+(side?cap-n:0),*q=b+pg+(side?cap-n:0);
   for(size_t j=0;j<cap;j++){a[pg+j]=0x71;b[pg+j]=(unsigned char)(j*31);}
   if(copy(p,q,n)!=p)return 2;
   for(size_t j=0;j<n;j++)if(p[j]!=q[j])return 3;
   if(fill(p,-257,n)!=p)return 4;
   for(size_t j=0;j<n;j++)if(p[j]!=255)return 5;
   if(side?p[-1]!=0x71:p[n]!=0x71)return 6;
   for(size_t j=0;j<cap;j++)a[pg+j]=(unsigned char)(j*17);
   unsigned char *x=a+pg+(side?cap-n-1:0);
   if(move(x+1,x,n)!=x+1)return 7;
   for(size_t j=0;j<n;j++)if(x[1+j]!=(unsigned char)((x-(a+pg)+j)*17))return 8;
 }
 return 0;
}
"""

def main():
 air,host,archive=sys.argv[1:]
 flags=set(Path('/proc/cpuinfo').read_text().split()) if Path('/proc/cpuinfo').exists() else set()
 v3={'avx2','bmi1','bmi2','fma','f16c','movbe'} <= flags and ('lzcnt' in flags or 'abm' in flags)
 v4=v3 and {'avx512f','avx512bw','avx512cd','avx512dq','avx512vl'} <= flags
 with tempfile.TemporaryDirectory() as td:
  def run(*cmd,ok=True):
   q=sp.run(cmd,cwd=td,capture_output=True,text=True)
   if ok and q.returncode:raise RuntimeError((cmd,q.returncode,q.stderr))
   return q
  p=Path(td)
  for n,s in [('ops.c',OPS),('main.c',MAIN),('start.s',START),('guard.c',GUARD)]: (p/n).write_text(s)
  runtime='--air-native-bulk-memory-runtime';native='--air-native-bulk-memory'
  names={l.split()[-1] for l in run('nm','-g','--defined-only',archive).stdout.splitlines() if ' T ' in l}
  assert not names & {'memcpy','memmove','memset','memcmp','strlen','memchr','strcmp','strncmp'}
  run(host,'-O0','-fno-builtin','-fno-stack-protector','-c','main.c','-o','main.o')
  run(host,'-c','start.s','-o','start.o')
  for tier in ('-O2','-O3'):
   for isa,canrun in [('x86-64',True),('x86-64-v3',v3),('x86-64-v4',v4)]:
    run(air,tier,'-march='+isa,native,runtime,'-c','ops.c','-o','ops.o')
    assert set(run('nm','-u','ops.o').stdout.split()[1::2])=={'__aircc_memcpy_v1','__aircc_memmove_v1','__aircc_memset_v1'}
    asm=run('objdump','-drw','--disassemble=fixed_inline','ops.o').stdout;assert '__aircc_' not in asm
    q=run(air,'ops.o','main.o','-o','missing',ok=False)
    assert q.returncode and '__aircc_memcpy_v1' in q.stderr
    run(air,runtime,'ops.o','main.o','-o','hosted')
    if canrun:run('./hosted')
    run(air,tier,'-march='+isa,native,runtime,'-ffreestanding','-c','ops.c','-o','bareops.o')
    run(air,'-ffreestanding',runtime,'-nostdlib','-static','-no-pie','-Wl,-e,_start','start.o','bareops.o','main.o','-o','bare')
    assert not run('nm','-u','bare').stdout.strip()
    if canrun:
     run('./bare')
     run(host,'-O2','guard.c','ops.o',archive,'-o','guard');run('./guard')
    run(air,tier,'-march='+isa,runtime,'--no-air-native-bulk-memory-runtime','-c','ops.c','-o','veto.o')
    assert not run('nm','-u','veto.o').stdout.strip()
  print("private bulk runtime: separate hosted and bare links, target fallback, threshold guards and standard-symbol isolation passed")
if __name__=='__main__':main()
