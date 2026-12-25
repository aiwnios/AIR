#!/usr/bin/env python3
"""Exact SysV F80 scalar internals and conservative ABI rejection."""
import argparse,pathlib,subprocess as sp,shutil,tempfile
p=argparse.ArgumentParser();p.add_argument('aircc');p.add_argument('--clang',default='clang');p.add_argument('--opt',default='opt');p.add_argument('--gcc',default='gcc');a=p.parse_args()
if not all(shutil.which(x) for x in (a.clang,a.opt,a.gcc)):raise SystemExit(77)
cc=str(pathlib.Path(a.aircc).resolve())
def run(*cmd):
 r=sp.run(cmd,capture_output=True,timeout=120)
 assert r.returncode==0,(cmd,r.returncode,r.stderr.decode(errors='replace'));return r.stdout
src=r"""
#include <stdint.h>
#include <string.h>
uint64_t precise(uint64_t u, int64_t s, double x, float y, unsigned char *out){
 long double a=u,b=s,c=x,d=y;
 long double r=(a+b)*1.0000000000000000001L+(c-d)/3.0L;
 if(r<0)r=-r;
 memcpy(out,&r,10);
 return (uint64_t)r;
}
int compare(double x,double y){
 long double a=x,b=y;
 return (a==b)+2*(a!=b)+4*(a<b)+8*(a<=b)+16*(a>b)+32*(a>=b)+64*(!!a);
}
void calculate(const long double *in,long double *out,int n){
 long double a=*in;
 while(n-->0) a=a*1.1L+0.125L;
 *out=a;
}
double narrow(double x){long double a=x;return (double)(a/3.L);}
float narrowf(float x){long double a=x;return (float)(a*1.9L);}
int64_t signedout(uint64_t x){long double a=x;return (int64_t)(a-9223372036854775808.L);}
unsigned boolout(double x){long double a=x;return (_Bool)a;}
"""
host=r"""
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include <string.h>
#include <assert.h>
#include <float.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/mman.h>
extern uint64_t precise(uint64_t,int64_t,double,float,unsigned char*);
extern int compare(double,double);
extern void calculate(const long double*,long double*,int);
extern double narrow(double);
extern float narrowf(float);
extern int64_t signedout(uint64_t);
extern unsigned boolout(double);
int main(void){
 assert(LDBL_MANT_DIG==64&&sizeof(long double)==16);
 const double f[]={0.0,-0.0,1.0,-1.0,INFINITY,-INFINITY,NAN,0x1p-1022};
 for(unsigned i=0;i<8;i++)for(unsigned j=0;j<8;j++)printf("%d %u\n",compare(f[i],f[j]),boolout(f[i]));
 for(int j=0;j<200;j++){
  uint64_t u=(UINT64_C(1)<<63)+(uint64_t)j*1701;
  unsigned char b[16];memset(b,0xAB,16);
  uint64_t r=precise(u,-(j*31),j*0.25,j*0.125f,b);
  printf("%llu ",(unsigned long long)r);
  for(unsigned k=0;k<10;k++)printf("%02x",b[k]);
  assert(b[10]==0xAB);
  printf(" %lld %a %a\n",(long long)signedout(u),narrow(j*0.5),(double)narrowf(j*0.4f));
 }
 long double v[]={0,-0.0L,0x1.000000000000001p0L,0x1p-16382L,-0x1p-16382L};
 for(unsigned i=0;i<sizeof(v)/sizeof(v[0]);i++)for(int n=0;n<10;n++){
  long double out;memset(&out,0xA5,16);calculate(&v[i],&out,n);
  for(unsigned k=0;k<10;k++)printf("%02x",((unsigned char*)&out)[k]);
  putchar('\n');
 }
}
"""
# No ABI inference from extended values; volatile/atomic and boundary types remain unsupported.
bad=['long double f(long double x){return x;}','extern int ext(long double);int f(double x){return ext(x);}','extern long double ext(void);double f(void){return ext();}','double f(volatile long double *p){return *p;}','void f(volatile long double *p,double x){*p=x;}','double f(_Atomic long double *p){return *p;}']
with tempfile.TemporaryDirectory(prefix='air-f80-') as tmp:
 d=pathlib.Path(tmp);s=d/'f80.c';h=d/'host.c';s.write_text(src);h.write_text(host);ll=d/'f80.ll';obj=d/'f80.o';exe=d/'app'
 for tier in ('-O0','-O2','-O3'):
  run(a.gcc,tier,str(s),str(h),'-o',str(exe));expected=run(str(exe))
  run(a.clang,tier,str(s),str(h),'-o',str(exe));assert run(str(exe))==expected
  run(cc,tier,'-std=gnu11','-S','-emit-llvm',str(s),'-o',str(ll));ir=ll.read_text()
  assert '0xK3FFF8000000000000001' in ir and 'fmul x86_fp80' in ir and 'fptoui x86_fp80' in ir
  assert 'fcmp une x86_fp80' in ir and 'fpext double' in ir and 'fptrunc x86_fp80' in ir
  run(a.opt,'-passes=verify','-disable-output',str(ll));run(a.clang,tier,'-c',str(ll),'-o',str(obj))
  for compiler in (a.gcc,a.clang):
   run(compiler,tier,str(h),str(obj),'-o',str(exe));actual=run(str(exe));assert actual==expected,(tier,compiler)
  # Native is independently supported via its existing x87 legalizer.
  run(cc,tier,'-c',str(s),'-o',str(obj));run(a.gcc,tier,str(h),str(obj),'-o',str(exe));assert run(str(exe))==expected
  print(tier,'314 differential rows exact, all predicates/NaNs/Inf/signed zeros, extended precision, narrowing, signed/unsigned and native x87',flush=True)
 for j,body in enumerate(bad):
  s.write_text(body);ll.unlink(missing_ok=True)
  q=sp.run([cc,'-O2','-S','-emit-llvm',str(s),'-o',str(ll)],capture_output=True,timeout=30)
  assert q.returncode!=0 and not ll.exists(),(j,q.stderr)
 print('six unsupported F80 ABI/volatile/atomic source classes rejected')
