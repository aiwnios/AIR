#!/usr/bin/env python3
"""Hosted SysV aggregate carriers, exact fixed calls and hidden returns."""
from pathlib import Path
import argparse, shutil, subprocess as sp, tempfile
p=argparse.ArgumentParser();p.add_argument('aircc');p.add_argument('--baseline');a=p.parse_args();cc=str(Path(a.aircc).resolve())
clang,gcc,opt=(shutil.which(x) for x in ('clang','gcc','opt'))
if not all((clang,gcc,opt)):
 print('SKIP: GCC and LLVM tools required');raise SystemExit(77)
def run(*cmd):
 q=sp.run(cmd,capture_output=True,timeout=120)
 assert q.returncode==0,(cmd,q.stderr.decode(errors='replace'));return q.stdout
common=r'''
typedef struct { float x; } Float;
typedef struct { double x; } Double;
typedef struct { unsigned char x; } Byte;
typedef struct { int x; char y; } IntTail;
typedef struct { float x,y; } FF;
typedef struct { double x,y; } DD;
typedef struct { float x; double y; } FD;
typedef struct { long x; float y; } IF;
typedef struct { double x; long y; } DI;
typedef struct { const char *q; double x; } PD;
typedef struct { long x; short y; } IS;
typedef struct { long a,b,c; } Big;
typedef struct __attribute__((packed)) { char x; long y; } Packed;
typedef float V4 __attribute__((vector_size(16)));
typedef struct { V4 x; } Vector;
'''
functions=r'''
#define CAT_(a,b) a##b
#define CAT(a,b) CAT_(a,b)
#define F(n) CAT(PREFIX,n)
Float F(f)(Float x){x.x+=1;return x;}
Double F(d)(Double x){x.x+=2;return x;}
Byte F(b)(Byte x){x.x+=2;return x;}
IntTail F(it)(IntTail x){x.x+=10;x.y+=1;return x;}
FF F(ff)(FF x){x.x+=1;x.y+=3;return x;}
DD F(dd)(DD x){x.x+=1;x.y+=3;return x;}
FD F(fd)(FD x){x.x+=2;x.y+=4;return x;}
IF F(if)(IF x){x.x+=3;x.y+=5;return x;}
DI F(di)(DI x){x.x+=4;x.y+=6;return x;}
PD F(pd)(PD x){x.q++;x.x+=7;return x;}
IS F(is)(IS x){x.x+=5;x.y+=8;return x;}
Big F(big)(Big x){x.a+=3;x.b+=5;x.c+=7;return x;}
Packed F(pack)(Packed x){x.x+=1;x.y+=4;return x;}
Vector F(vec)(Vector x){return x;}
long F(gp)(long a,long b,long c,long d,long e,long f,DI x,double y){return a+b+c+d+e+f+x.y+(long)(x.x+y);}
long F(sse)(double a,double b,double c,double d,double e,double f,double g,double h,DI x,long y){return (long)(a+b+c+d+e+f+g+h+x.x)+x.y+y;}
long F(ssepair)(double a,double b,double c,double d,double e,double f,double g,DD x,double y){return (long)(a+b+c+d+e+f+g+x.x+x.y+y);}
Big F(sretgp)(long a,long b,long c,long d,long e,DI x,double y){return (Big){a+b+c+d+e,x.y,(long)(x.x+y)};}
Vector F(vex)(double a,double b,double c,double d,double e,double f,double g,double h,Vector x){return x;}
#undef F
#undef CAT
#undef CAT_
'''
# Each candidate calls independent host functions as well as being called.
protos=r'''
extern Float host_f(Float);extern Double host_d(Double);extern Byte host_b(Byte);extern IntTail host_it(IntTail);
extern FF host_ff(FF);extern DD host_dd(DD);extern FD host_fd(FD);extern IF host_if(IF);extern DI host_di(DI);
extern PD host_pd(PD);extern IS host_is(IS);extern Big host_big(Big);extern Packed host_pack(Packed);extern Vector host_vec(Vector);
extern long host_gp(long,long,long,long,long,long,DI,double);
extern long host_sse(double,double,double,double,double,double,double,double,DI,long);
extern long host_ssepair(double,double,double,double,double,double,double,DD,double);
extern Big host_sretgp(long,long,long,long,long,DI,double);
extern Vector host_vex(double,double,double,double,double,double,double,double,Vector);
'''
checks=r'''
int cross(void){
 Float q=host_f((Float){1.5f}); Double r=host_d((Double){2.5}); Byte b=host_b((Byte){42}); IntTail it=host_it((IntTail){5,8});
 FF ff=host_ff((FF){1,2}); DD dd=host_dd((DD){1,2}); FD fd=host_fd((FD){3,4}); IF z=host_if((IF){5,6}); DI y=host_di((DI){7,8});
 PD p=host_pd((PD){"AB",8}); IS is=host_is((IS){9,10}); Big big=host_big((Big){11,12,13}); Packed pk=host_pack((Packed){14,15});
 Big s=host_sretgp(1,2,3,4,5,(DI){10,20},2);
 return q.x==2.5f&&r.x==4.5&&b.x==44&&it.x==15&&it.y==9&&ff.x==2&&ff.y==5&&dd.x==2&&dd.y==5&&fd.x==5&&fd.y==8&&z.x==8&&z.y==11&&y.x==11&&y.y==14&&*p.q=='B'&&p.x==15&&is.x==14&&is.y==18&&big.a==14&&big.b==17&&big.c==20&&pk.x==15&&pk.y==19&&host_gp(1,2,3,4,5,6,(DI){10,20},2)==53&&host_sse(1,2,3,4,5,6,7,8,(DI){10,20},2)==68&&host_ssepair(1,2,3,4,5,6,7,(DD){10,20},2)==60&&s.a==15&&s.b==20&&s.c==12;
}
'''
# Vector transport is separately checked from a host driver, no requirement for
# unrelated vector arithmetic in the candidate body.
vector_check=r'''
Vector crossvec(Vector x){return host_vex(1,2,3,4,5,6,7,8,host_vec(x));}
'''
producer=common+'\n#define PREFIX air_\n'+functions+protos+checks+vector_check
host=common+'\n#define PREFIX host_\n'+functions+protos.replace('host_','air_')+checks.replace('cross(','hostcross(').replace('host_','air_').replace('air_cross','hostcross')+r'''
extern int cross(void);extern Vector crossvec(Vector);
#include <assert.h>
#include <stdio.h>
int main(void){
 assert(cross()&&hostcross());Vector x={(V4){1,2,3,4}};
 Vector y=air_vec(x),z=air_vex(1,2,3,4,5,6,7,8,x),w=crossvec(x);
 for(int i=0;i<4;i++){assert(y.x[i]==x.x[i]);assert(z.x[i]==x.x[i]);assert(w.x[i]==x.x[i]);}
 puts("aggregate ABI matches");
}
'''
neg={'bitfield':'struct S{int x:3;};struct S f(struct S x){return x;}',
 'volatile':'struct S{volatile long x;};struct S f(struct S x){return x;}',
 'atomic':'struct S{_Atomic long x;};struct S f(struct S x){return x;}',
 'nested_reg':'struct S{struct {volatile long x;} y;};struct S f(struct S x){return x;}',
 'regunion':'union S{void*p;long i;};union S f(union S x){return x;}',
 'overlarge':'struct S{long x[17];};struct S f(struct S x){return x;}',
 'x87':'struct S{long double x;};struct S f(struct S x){return x;}',
 'variadic':'struct S{long x;};long f(int n,struct S x,...){return x.x;}',
 'overaligned':'struct __attribute__((aligned(32))) S{long x;};struct S f(struct S x){return x;}' }
with tempfile.TemporaryDirectory() as td:
 d=Path(td);src=d/'src.c';src.write_text(producer);h=d/'host.c';h.write_text(host)
 for tier in ('-O0','-O2','-O3'):
  ll=d/'out.ll';obj=d/'out.o';exe=d/'test';ref=d/'clang.ll'
  run(cc,'-std=gnu11',tier,'-S','-emit-llvm',str(src),'-o',str(ll));ir=ll.read_text()
  for pattern in ('define float @air_f(float ', 'define double @air_d(double ', 'define i8 @air_b(i8 ', 'define <2 x float> @air_ff(<2 x float> ', 'define { double, double } @air_dd(double ', 'define { float, double } @air_fd(float ', 'define { i64, float } @air_if(i64 ', 'define { double, i64 } @air_di(double ', 'define { ptr, double } @air_pd(ptr ', 'define { i64, i16 } @air_is(i64 ', 'define void @air_big(ptr sret([24 x i8]) align 8 ', 'define void @air_pack(ptr sret([9 x i8]) align 1 ', 'define <4 x float> @air_vec(<4 x float> '):
   assert pattern in ir,pattern
  run(opt,'-passes=verify','-disable-output',str(ll));run(clang,tier,'-c',str(ll),'-o',str(obj))
  for compiler in (gcc,clang):
   run(compiler,tier,str(h),str(obj),'-o',str(exe));out=run(str(exe))
   run(compiler,tier,str(h),str(src),'-o',str(exe));assert run(str(exe))==out
  if a.baseline:
   old=d/'old.o';new=d/'new.o'
   run(a.baseline,tier,'-std=gnu11','-c',str(src),'-o',str(old));run(cc,tier,'-std=gnu11','-c',str(src),'-o',str(new));assert old.read_bytes()==new.read_bytes()
  print(tier,out.decode().strip())
  if shutil.which('ld.lld'):
   for mode in ('full','thin'):
    bc=d/(mode+'.bc');run(cc,'-std=gnu11',tier,'-c','-emit-llvm','-flto='+mode,str(src),'-o',str(bc));assert bc.read_bytes()[:4]==b'BC\xc0\xde'
    run(clang,tier,'-flto='+mode,'-fuse-ld=lld',str(h),str(bc),'-o',str(exe));assert run(str(exe))==out
    print(tier,mode,'LTO matches')
 for name,data in neg.items():
  bad=d/(name+'.c');bad.write_text(data);out=d/(name+'.ll');q=sp.run([cc,'-std=gnu11','-S','-emit-llvm',str(bad),'-o',str(out)],capture_output=True,timeout=30)
  assert q.returncode and (not out.exists() or not out.stat().st_size),(name,q.stderr)
  print(name,'rejected')
