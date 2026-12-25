#!/usr/bin/env python3
"""Separate-TU SysV aggregate+i128 bank interaction, including hidden sret."""
import argparse, pathlib, shutil, subprocess as sp, tempfile
p=argparse.ArgumentParser();p.add_argument('aircc');p.add_argument('--baseline');a=p.parse_args()
cc=str(pathlib.Path(a.aircc).resolve())
if not all(shutil.which(x) for x in ('gcc','clang','opt')):raise SystemExit(77)
def run(*args):
 q=sp.run(args,capture_output=True,timeout=240)
 assert q.returncode==0,(args,q.stderr.decode(errors='replace'));return q.stdout
types=r'''
typedef unsigned __int128 W;
typedef struct { double d; long x; } Mix;
typedef struct { long a,b; } Pair;
typedef struct { long a,b,c; } Big;
'''
# Clang19's five-GP i128 caller convention disagrees with GCC/native. Keep
# those actually exhausted i128 arms in GCC/native comparisons, never infer
# Clang compatibility from a same-Clang compilation.
def prot(prefix,exhausted):
 s=f'''
W {prefix}_reg(Mix,long,long,long,W,long);
Mix {prefix}_agg(W,Pair,double);
W {prefix}_pair(W,W,long,Pair,long);
Big {prefix}_sret(W,Mix,long,long);
W {prefix}_sse(double,double,double,double,double,double,double,double,Mix,W,long);
'''
 if exhausted:s+=f'''
W {prefix}_roll(Mix,long,long,long,long,W,long,W);
Big {prefix}_sretroll(long,long,long,long,W,long,Mix);
'''
 return s
defs=r'''
W P_reg(Mix m,long a,long b,long c,W w,long z){return w*19+(W)(m.x*13+(long)m.d*11+a*7+b*5+c*3+z);}
Mix P_agg(W w,Pair p,double d){return (Mix){d+p.b,(long)(w>>64)+p.a+(long)(w&255)};}
W P_pair(W a,W b,long c,Pair p,long z){return a*7+b*13+(W)(c*19+p.a*11+p.b*5+z*3);}
Big P_sret(W w,Mix m,long x,long y){return (Big){(long)(w>>64)+x,m.x+y,(long)(w&255)+(long)m.d};}
W P_sse(double a,double b,double c,double d,double e,double f,double g,double h,Mix m,W w,long z){
 return w*23+(W)((long)(a+b+c+d+e+f+g+h+m.d)+m.x*17+z*13);
}
#if EXHAUSTED
W P_roll(Mix m,long a,long b,long c,long d,W w,long z,W q){return w*19+q*23+(W)((long)m.d+m.x*13+a*11+b*7+c*5+d*3+z);}
Big P_sretroll(long a,long b,long c,long d,W w,long tail,Mix m){
 return (Big){(long)(w>>64)+a+b+c+d,tail+m.x,(long)(w&255)+(long)m.d};
}
#endif
'''
cross=r'''
W P_cross(unsigned x){
 W w=((W)(1234567U+x)<<64)|((W)7654321U+x),q=((W)(7654321U+x)<<64)|((W)12345U+x);
 Mix m={3.5,(long)x+17};
 Pair p={(long)x+11,(long)x+29};
 W r=Q_reg(m,1,2,3,w,4)^Q_pair(w,q,5,p,6)^Q_sse(1,2,3,4,5,6,7,8,m,w,9);
 Mix k=Q_agg(q,p,1.5);
 Big b=Q_sret(w,m,7,8);
 r+=(W)((long)k.d+k.x+b.a+b.b+b.c);
#if EXHAUSTED
 r^=Q_roll(m,1,2,3,4,w,5,q);
 b=Q_sretroll(1,2,3,4,q,9,m);
 r+=(W)(b.a+b.b+b.c);
#endif
 return r;
}
'''
main=r'''
#include <stdio.h>
extern W air_cross(unsigned);
extern W ref_cross(unsigned);
int main(void){
 W a=0,b=0;
 for(unsigned i=0;i<257;i++){
   W x=air_cross(i),y=ref_cross(i);
   if(x!=y)return 1;
   a=a*31+x;b=b*31+y;
 }
 printf("%016llx%016llx\n",(unsigned long long)(a>>64),(unsigned long long)a);
 return a!=b;
}
'''
with tempfile.TemporaryDirectory() as td:
 d=pathlib.Path(td)
 for ex in (0,1):
  src=d/'air.c';host=d/'ref.c';m=d/'main.c'
  src.write_text(types+f'\n#define EXHAUSTED {ex}\n'+prot('ref',ex)+defs.replace('P_','air_')+cross.replace('P_','air_').replace('Q_','ref_'))
  host.write_text(types+f'\n#define EXHAUSTED {ex}\n'+prot('air',ex)+defs.replace('P_','ref_')+cross.replace('P_','ref_').replace('Q_','air_'))
  m.write_text(types+main)
  for tier in ('-O0','-O2','-O3'):
   ll=str(d/'air.ll');obj=str(d/'air.o');nat=str(d/'native.o');old=str(d/'old.o');orac=str(d/'oracle.o');exe=str(d/'a.out')
   srcs=str(src),str(host),str(m)
   run(cc,tier,'-std=gnu11','-S','-emit-llvm',str(src),'-o',ll)
   text=pathlib.Path(ll).read_text()
   if ex:
    assert 'byval(i128) align 16' in text and 'sret([24 x i8]) align 8' in text
   run('opt','-passes=verify','-disable-output',ll)
   run('clang',tier,'-c',ll,'-o',obj)
   run(cc,tier,'-std=gnu11','-c',str(src),'-o',nat)
   if a.baseline:
    run(a.baseline,tier,'-std=gnu11','-c',str(src),'-o',old)
    assert pathlib.Path(old).read_bytes()==pathlib.Path(nat).read_bytes()
   run('gcc',tier,'-c',str(src),'-o',orac)
   run('gcc',tier,orac,srcs[1],srcs[2],'-o',exe);ref=run(exe)
   for compiler in (('gcc','clang') if not ex else ('gcc',)):
    run(compiler,tier,obj,srcs[1],srcs[2],'-o',exe);assert run(exe)==ref
   run(cc,tier,'-c',srcs[1],'-o',str(d/'ref-native.o'))
   run('gcc',tier,obj,str(d/'ref-native.o'),srcs[2],'-o',exe);assert run(exe)==ref
   run('gcc',tier,nat,srcs[1],srcs[2],'-o',exe);assert run(exe)==ref
   run(cc,tier,'-S','-emit-llvm',srcs[1],'-o',str(d/'ref.ll'))
   run('opt','-passes=verify','-disable-output',str(d/'ref.ll'));run('clang',tier,'-c',str(d/'ref.ll'),'-o',str(d/'ref-llvm.o'))
   run('gcc',tier,nat,str(d/'ref-llvm.o'),srcs[2],'-o',exe);assert run(exe)==ref
   print(tier,'five-GP exhaust' if ex else 'ordinary',ref.decode().strip())
