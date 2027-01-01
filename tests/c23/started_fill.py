#!/usr/bin/env python3
"""Existing VPlan runtime-start constant byte fill: guarded entry and tails."""
import os,subprocess as sp,sys,tempfile
from pathlib import Path
OPS=r"""#include <stdint.h>
void started_u(uint64_t *p,unsigned a,unsigned b){for(unsigned i=a;i<b;i++)p[i]=0;}
void started_s(uint64_t *p,int a,int b){for(int i=a;i<b;i++)p[i]=0;}
void started_byte(uint64_t *p,unsigned a,unsigned b){for(unsigned i=a;i<b;i++)p[i]=UINT64_C(0xa5a5a5a5a5a5a5a5);}
void started_volatile(volatile uint64_t *p,unsigned a,unsigned b){for(unsigned i=a;i<b;i++)p[i]=0;}
void started_alias(uint64_t *p,const uint64_t *q,unsigned a,unsigned b){for(unsigned i=a;i<b;i++)p[i]=q[i];}
void started_u64(uint64_t *p,uint64_t a,uint64_t b){for(uint64_t i=a;i<b;i++)p[i]=0;}
"""
ORACLE=r"""#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <limits.h>
void started_u(uint64_t*,unsigned,unsigned);void started_s(uint64_t*,int,int);void started_byte(uint64_t*,unsigned,unsigned);void started_volatile(volatile uint64_t*,unsigned,unsigned);void started_alias(uint64_t*,const uint64_t*,unsigned,unsigned);void started_u64(uint64_t*,uint64_t,uint64_t);
int main(void){
 size_t pg=sysconf(_SC_PAGESIZE);unsigned cap=pg/8;
 unsigned char *m=mmap(0,pg*3,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);if(m==MAP_FAILED||mprotect(m+pg,pg,PROT_READ|PROT_WRITE))return 1;
 uint64_t *p=(uint64_t*)(m+pg),*ref=malloc(pg);if(!ref)return 2;
 unsigned n=0;
 for(unsigned a=0;a<64;a++)for(unsigned len=0;len<=128;len++){
   unsigned b=a+len;if(b>cap)return 3;
   for(int mode=0;mode<5;mode++){
    for(unsigned i=0;i<cap;i++)p[i]=ref[i]=UINT64_C(0x71d2f3e4a5b68739)^i;
    if(mode==0)started_u(p,a,b);
    if(mode==1)started_s(p+64,(int)a-64,(int)b-64);
    if(mode==2)started_byte(p,a,b);
    if(mode==3)started_volatile(p,a,b);
    if(mode==4)started_alias(p+1,p,a,b);
    if(mode==4)for(unsigned j=a;j<b;j++)ref[j+1]=ref[j];
    else for(unsigned j=a;j<b;j++)ref[j]=mode==2?UINT64_C(0xa5a5a5a5a5a5a5a5):0;
    if(memcmp(p,ref,pg))return 4;
    n++;
   }
 }
 for(unsigned len=0;len<=128;len++){
   unsigned a=cap-len;for(unsigned i=0;i<cap;i++)p[i]=ref[i]=i+1;
   started_u(p,a,cap);for(unsigned i=a;i<cap;i++)ref[i]=0;if(memcmp(p,ref,pg))return 5;n++;
 }
 started_u((uint64_t*)UINTPTR_MAX,UINT_MAX,0);
 started_s((uint64_t*)UINTPTR_MAX,INT_MAX,INT_MIN);
 started_u64((uint64_t*)UINTPTR_MAX,UINT64_MAX,0);
 started_u64((uint64_t*)UINTPTR_MAX,UINT64_MAX,UINT64_MAX);
 printf("%u exact range cases\n",n);free(ref);munmap(m,pg*3);return 0;
}
"""
def main():
 air,host=sys.argv[1:]
 flags=set(Path('/proc/cpuinfo').read_text().split()) if Path('/proc/cpuinfo').exists() else set()
 v3={'avx2','bmi1','bmi2','fma','f16c','movbe'} <= flags and ('lzcnt' in flags or 'abm' in flags)
 v4=v3 and {'avx512f','avx512bw','avx512cd','avx512dq','avx512vl'} <= flags
 with tempfile.TemporaryDirectory() as td:
  def run(*cmd,env=None):
   q=sp.run(cmd,cwd=td,env=env,capture_output=True,text=True)
   if q.returncode:raise RuntimeError((cmd,q.returncode,q.stderr))
   return q
  p=Path(td);(p/'ops.c').write_text(OPS);(p/'oracle.c').write_text(ORACLE)
  for tier in ('-O2','-O3'):
   for isa,reg,canrun in [('x86-64-v3','ymm',v3),('x86-64-v4','zmm',v4)]:
    for mode in ('0','1'):
     env=dict(os.environ,AIR_CV_STARTED_FILL_TRIAL=mode,AIR_CV_TRACE='1')
     q=run(air,tier,'-march='+isa,'-c','ops.c','-o',mode+'.o',env=env)
     assert q.stderr.count('AIR_CV_VEC shape=fill')==(4 if mode=='1' else 0),q.stderr
     for sym in ('started_u','started_s','started_byte','started_u64'):
      asm=run('objdump','-drw','--disassemble='+sym,mode+'.o').stdout
      assert ('%'+reg in asm)==(mode=='1'),asm
     for sym in ('started_volatile','started_alias'):
      asm=run('objdump','-drw','--disassemble='+sym,mode+'.o').stdout
      assert '%ymm' not in asm and '%zmm' not in asm,asm
     if canrun:
      run(host,'-O2','oracle.c',mode+'.o','-o','oracle');print(run('./oracle').stdout.strip())
if __name__=='__main__':main()
