#!/usr/bin/env python3
"""Real i128 arithmetic and reciprocal x86-64 SysV separate-TU ABI tests."""
import argparse,pathlib,subprocess as sp,shutil,tempfile,re
p=argparse.ArgumentParser();p.add_argument('aircc');p.add_argument('--clang',default='clang');p.add_argument('--gcc',default='gcc');p.add_argument('--opt',default='opt');p.add_argument('--baseline');a=p.parse_args()
if not all(shutil.which(x) for x in (a.clang,a.gcc,a.opt)):raise SystemExit(77)
cc=str(pathlib.Path(a.aircc).resolve())
def run(*cmd):
 r=sp.run(cmd,capture_output=True,timeout=180)
 assert r.returncode==0,(cmd,r.returncode,r.stderr.decode(errors='replace'));return r.stdout
src=r"""
typedef unsigned __int128 U; typedef __int128 I;
U calculate(U x,U y,unsigned n,int op){
 switch(op){
 case 0:return x+y;case 1:return x-y;case 2:return x*y;
 case 3:return x/y;case 4:return x%y;
 case 5:return x&y;case 6:return x|y;case 7:return x^y;
 case 8:return x<<n;case 9:return x>>n;case 10:return -x;
 default:return ~x;
 }
}
I signops(I x,I y,unsigned n,int op){
 switch(op){case 0:return x+y;case 1:return x-y;case 2:return x*y;case 3:return x/y;case 4:return x%y;case 5:return x>>n;default:return -x;}
}
int cmp(U x,U y){return (x==y)+2*(x!=y)+4*(x<y)+8*(x<=y)+16*(x>y)+32*(x>=y)+64*(!!x);}
int scmp(I x,I y){return (x==y)+2*(x!=y)+4*(x<y)+8*(x<=y)+16*(x>y)+32*(x>=y)+64*(!!x);}
U shifts(U x,U n){return (x<<n)^(x>>n);}
U const128(void){return ((U)0xfedcba9876543210ULL<<64)|0x0123456789abcdefULL;}
U fromu(unsigned long long x){return x;}
I froms(long long x){return x;}
U wide_from_fp(double x){return (U)x;}
I wide_from_fpf(float x){return (I)x;}
float touf(U x){return (float)x;}
double tosd(I x){return (double)x;}
long long narrow(U x){return (long long)x;}
unsigned short narrow16(U x){return (unsigned short)x;}
_Bool truth(U x){return x;}
void copy128(U*p,const U*q,int n){U x=*q;while(n-->0)x=x*11+3;*p=x;}
U reg4(long a,long b,long c,long d,U x,long y,double z){
 return x*19+(U)(a*13+b*11+c*7+d*5+y*3+(long)z);
}
U roll5(long a,long b,long c,long d,long e,U x,long y,U q,double z){
 return x*19+q*23+(U)(a*13+b*11+c*7+d*5+e*41+y*3+(long)z);
}
U roll6(long a,long b,long c,long d,long e,long f,U x,long y,U q,double z){
 return x*19+q*23+(U)(a*13+b*11+c*7+d*5+e*41+f*37+y*3+(long)z);
}
extern U foreign5(long,long,long,long,long,U,long,U,double);
extern U foreign6(long,long,long,long,long,long,U,long,U,double);
typedef U (*F)(long,long,long,long,long,U,long,U,double);
U caller6(U x,U y){
 return foreign6(2,3,4,5,6,7,y,8,x,9.0);
}
int overflow(U x,U y,U*out,int op){
 if(op==0)return __builtin_add_overflow(x,y,out);
 if(op==1)return __builtin_sub_overflow(x,y,out);
 return __builtin_mul_overflow(x,y,out);
}
int soverflow(I x,I y,I*out,int op){
 if(op==0)return __builtin_add_overflow(x,y,out);
 if(op==1)return __builtin_sub_overflow(x,y,out);
 return __builtin_mul_overflow(x,y,out);
}
int mixed(U x,long long y,I*out){return __builtin_add_overflow(x,y,out);}
U caller(U x,U y,F fp){
 return foreign5(1,2,3,4,5,x,6,y,7.0)^foreign6(2,3,4,5,6,7,y,8,x,9.0)^fp(3,4,5,6,7,x,8,y,9.0);
}
"""
host=r"""
#include <stdio.h>
#include <stdint.h>
#include <math.h>
typedef unsigned __int128 U;typedef __int128 I;
extern U calculate(U,U,unsigned,int),shifts(U,U),const128(void),fromu(unsigned long long),wide_from_fp(double);
extern I signops(I,I,unsigned,int),froms(long long),wide_from_fpf(float);
extern int cmp(U,U),scmp(I,I);extern float touf(U);extern double tosd(I);
extern long long narrow(U);extern unsigned short narrow16(U);extern _Bool truth(U);
extern void copy128(U*,const U*,int);
extern U reg4(long,long,long,long,U,long,double);
extern U roll5(long,long,long,long,long,U,long,U,double),roll6(long,long,long,long,long,long,U,long,U,double);
U foreign5(long a,long b,long c,long d,long e,U x,long y,U q,double z){return x*19+q*23+(U)(a*13+b*11+c*7+d*5+e*41+y*3+(long)z);}
U foreign6(long a,long b,long c,long d,long e,long f,U x,long y,U q,double z){return x*19+q*23+(U)(a*13+b*11+c*7+d*5+e*41+f*37+y*3+(long)z);}
typedef U (*F)(long,long,long,long,long,U,long,U,double);
extern U caller(U,U,F),caller6(U,U);
extern int overflow(U,U,U*,int),soverflow(I,I,I*,int),mixed(U,long long,I*);
static void show(U x){printf("%016llx%016llx\n",(unsigned long long)(x>>64),(unsigned long long)x);}
int main(void){
 static unsigned ns[]={0,1,31,63,64,65,95,127};
 U xs[]={0,1,(U)-1,(U)1<<127,((U)1<<64)-1,(U)1<<64,((U)0xdeadbeefcafebabeULL<<64)|0xc6f102c1cd6d23eeULL};
 unsigned rows=0;
 for(unsigned i=0;i<7;i++)for(unsigned j=0;j<7;j++){
  U x=xs[i],y=xs[j];if(!y)y=1;
  for(unsigned k=0;k<8;k++){for(int op=0;op<12;op++){show(calculate(x,y,ns[k],op));rows++;}
    show(shifts(x,(U)ns[k]));rows++;
  }
  printf("%d\n",cmp(x,xs[j]));rows++;
  for(int op=0;op<3;op++){U o;I si;int ov=overflow(x,xs[j],&o,op);printf("%d ",ov);show(o);ov=soverflow((I)x,(I)xs[j],&si,op);printf("%d ",ov);show((U)si);rows+=2;}
  I mi;int m=mixed(x,-17,&mi);printf("%d ",m);show((U)mi);rows++;
 }
 for(int i=-5;i<=5;i++)for(int j=-5;j<=5;j++){
  I x=((I)i)*((I)1<<75)+9,y=(I)j*1237+1;
  for(int op=0;op<7;op++){show((U)signops(x,y,ns[(i+5)%8],op));rows++;}
  printf("%d\n",scmp(x,(I)j*((I)1<<70)));rows++;
 }
 for(unsigned i=0;i<7;i++){
  U x=xs[i],y=xs[(i+2)%7],out;
  double d=ldexp(1.25, 30+i*12);float f=ldexpf(-1.25f,15+i*12);
  show(wide_from_fp(d));show((U)wide_from_fpf(f));show(fromu((unsigned long long)x));show((U)froms(-((long long)i*17)));
  printf("%a %a %lld %u %u\n",(double)touf(x>>1),tosd((I)x),narrow(x),(unsigned)narrow16(x),(unsigned)truth(x));
  copy128(&out,&x,i);show(out);
  show(reg4(2,3,5,7,x,11,13.0));
#ifndef UNAFFECTED_CLANG
  show(roll5(2,3,5,7,11,x,13,y,17.0));show(caller(x,y,foreign5));rows+=2;
#endif
  show(roll6(2,3,5,7,11,13,x,17,y,19.0));show(caller6(x,y));rows+=9;
 }
 show(const128());rows++;
 printf("rows=%u\n",rows);
}
"""
bad=[
("volatile","typedef unsigned __int128 U; U f(volatile U*p){return *p;}"),
("atomic","typedef unsigned __int128 U; U f(_Atomic U*p){return *p;}"),
("other-width","unsigned _BitInt(65) f(unsigned _BitInt(65) n){return n;}"),
("varargs","typedef unsigned __int128 U;extern void g(int,...);void f(U x){g(1,x);}"),
("f80","typedef unsigned __int128 U; U f(double x){long double a=x;return (U)a;}"),
]
with tempfile.TemporaryDirectory(prefix='air-i128-') as tmp:
 d=pathlib.Path(tmp);s=d/'lib.c';h=d/'host.c';s.write_text(src);h.write_text(host);ll=d/'wide.ll';obj=d/'wide.o';exe=d/'app'
 for tier in ('-O0','-O2','-O3'):
  run(a.gcc,tier,str(s),str(h),'-o',str(exe),'-lm');oracle=run(str(exe))
  run(a.gcc,tier,'-DUNAFFECTED_CLANG',str(s),str(h),'-o',str(exe),'-lm');unaffected=run(str(exe))
  run(a.clang,tier,'-DUNAFFECTED_CLANG',str(s),str(h),'-o',str(exe),'-lm');assert run(str(exe))==unaffected
  run(cc,tier,'-S','-emit-llvm',str(s),'-o',str(ll));ir=ll.read_text()
  assert 'mul i128' in ir and 'udiv i128' in ir and 'sdiv i128' in ir and 'srem i128' in ir and 'ashr i128' in ir
  assert 'fptoui double' in ir and 'fptosi float' in ir and 'sitofp i128' in ir and 'uitofp i128' in ir
  assert re.search(r'define \{ i64, i64 \} @roll5\(i64 %p0, i64 %p1, i64 %p2, i64 %p3, i64 %p4, ptr byval\(i128\) align 16 %p5, i64 %p6, ptr byval\(i128\) align 16 %p7, double %p8\)',ir)
  run(a.opt,'-passes=verify','-disable-output',str(ll));run(a.clang,tier,'-c',str(ll),'-o',str(obj))
  for compiler,opts,expected in ((a.gcc,[],oracle),(a.clang,['-DUNAFFECTED_CLANG'],unaffected)):
   run(compiler,tier,*opts,str(h),str(obj),'-o',str(exe),'-lm');actual=run(str(exe))
   if actual!=expected:
    x=actual.splitlines();y=expected.splitlines();idx=next(i for i,(l,r) in enumerate(zip(x,y)) if l!=r)
    raise AssertionError((tier,compiler,idx,x[idx],y[idx]))
  # A native AIR caller and its externally called foreign functions obey the
  # same authoritative SysV GP rollback contract as GCC.
  host_obj=d/'native-host.o';run(cc,tier,'-c',str(h),'-o',str(host_obj))
  run(a.gcc,str(host_obj),str(obj),'-o',str(exe),'-lm');assert run(str(exe))==oracle
  # This is intentionally a separate native compiler regression arm.
  run(cc,tier,'-c',str(s),'-o',str(obj));before=obj.read_bytes()
  run(a.gcc,tier,str(h),str(obj),'-o',str(exe),'-lm');assert run(str(exe))==oracle
  if a.baseline:
   run(a.baseline,tier,'-c',str(s),'-o',str(obj));assert obj.read_bytes()==before
  print(tier,oracle.splitlines()[-1].decode(),"GCC+AIR reciprocal full rollback, unaffected Clang reciprocal, true i128 IR verified and native unchanged",flush=True)
 for name,body in bad:
  s.write_text(body);ll.unlink(missing_ok=True)
  c=sp.run([cc,'-O2','-S','-emit-llvm',str(s),'-o',str(ll)],capture_output=True,timeout=30)
  assert c.returncode and not ll.exists(),(name,c.stderr)
  print(name,"rejected",c.stderr.decode(errors='replace').strip()[-200:],flush=True)
