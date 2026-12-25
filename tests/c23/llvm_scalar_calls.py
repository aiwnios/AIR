#!/usr/bin/env python3
"""Typed AIR LLVM scalar direct-vararg and fixed-indirect ABI oracle."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

p = argparse.ArgumentParser()
p.add_argument("aircc")
p.add_argument("--stock", help="independently built compiler for native object equality")
p.add_argument("--clang", default="clang")
p.add_argument("--opt", default="opt")
p.add_argument("--gcc", default="gcc")
a = p.parse_args()
if not all(shutil.which(x) for x in (a.clang, a.opt, a.gcc)):
    print("SKIP: Clang/opt and GCC oracle required")
    raise SystemExit(77)
cc = str(Path(a.aircc).resolve())
stock = str(Path(a.stock).resolve()) if a.stock else None
clang = shutil.which(a.clang)
opt = shutil.which(a.opt)
gcc = shutil.which(a.gcc)

producer = r'''
extern int printf(const char *, ...);
extern long ref_va(signed char, int, ...);
extern double ref_vdouble(int, ...);
extern void ref_vvoid(int, ...);
typedef long (*Mix)(signed char,unsigned short,void*,int,unsigned long,float,double,long,unsigned long,int,float,double,unsigned char,long);
typedef long (*VRef)(signed char,int,...);
long a_varargs(void *p) {
  return ref_va(-9,17,(signed char)-12,(unsigned short)65530,(_Bool)1,
                (unsigned)4000000000U,(long)-123456,(unsigned long)987654,p,
                (float)1.25,2.,3.,4.,5.,6.,7.,8.,9.,10.);
}
long a_zero_tail(void) {return ref_va(-9,0);}
double a_double_tail(void) {return ref_vdouble(1,(float)-3.5);}
void a_void_tail(void) {ref_vvoid(1,(signed short)-33);}
int a_print(int x) {return printf("scalar %d %.2f %d\n",(signed char)x,(float)1.25,(unsigned short)60000);}
long a_indirect(Mix f, void *p) {
  return f(-120,61000,p,-3,777,18.f,-9.,-100,300,-40,1.25f,22.75,201,-1234);
}
float a_indirect_f32(float (*f)(float),float x){return f(x);}
double a_indirect_f64(double (*f)(double),double x){return f(x);}
_Bool a_indirect_bool(_Bool (*f)(signed char),signed char x){return f(x);}
void a_indirect_void(void (*f)(int),int x){f(x);}
void *a_indirect_ptr(void *(*f)(void *),void *x){return f(x);}
long a_vindirect(VRef f,void *p) {
  return f(-9,17,(signed char)-12,(unsigned short)65530,(_Bool)1,
                (unsigned)4000000000U,(long)-123456,(unsigned long)987654,p,
                (float)1.25,2.,3.,4.,5.,6.,7.,8.,9.,10.);
}
long a_vindirect_zero(VRef f){return f(-9,0);}
extern void (*generic)(void);
long a_vindirect_generic(void){return ((VRef)generic)(-9,0);}
double a_vindirect_double(double (*f)(int,...)){return f(1,(float)-3.5);}
void a_vindirect_void(void (*f)(int,...)){f(1,(short)-33);}
void *a_vindirect_ptr(void *(*f)(float,int,...),void *p){return f(1.25f,42,p);}
float a_vindirect_float(float (*f)(int,...)){return f(1,(float)3.75);}
signed char a_vindirect_narrow(signed char (*f)(int,...)){return f(1,(short)-19);}
'''
oracle = r'''
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
typedef long (*Mix)(signed char,unsigned short,void*,int,unsigned long,float,double,long,unsigned long,int,float,double,unsigned char,long);
typedef long (*VRef)(signed char,int,...);
extern long a_varargs(void*);
extern long a_zero_tail(void);
extern double a_double_tail(void);
extern void a_void_tail(void);
extern int a_print(int);
extern long a_indirect(Mix,void*);
extern float a_indirect_f32(float (*)(float),float);
extern double a_indirect_f64(double (*)(double),double);
extern _Bool a_indirect_bool(_Bool (*)(signed char),signed char);
extern void a_indirect_void(void (*)(int),int);
extern void *a_indirect_ptr(void *(*)(void *),void *);
extern long a_vindirect(VRef,void *),a_vindirect_zero(VRef),a_vindirect_generic(void);
extern double a_vindirect_double(double (*f)(int,...));
extern void a_vindirect_void(void (*f)(int,...));
extern void *a_vindirect_ptr(void *(*f)(float,int,...),void *);
extern float a_vindirect_float(float (*f)(int,...));
extern signed char a_vindirect_narrow(signed char (*f)(int,...));
static int marker,calls;
#define REQUIRE(c) do {if(!(c)) abort();} while(0)
long ref_va(signed char tag,int fixed,...) {
  REQUIRE(tag==-9);
  if(!fixed)return 1234567;
  REQUIRE(fixed==17);
  va_list ap;va_start(ap,fixed);
  REQUIRE(va_arg(ap,int)==-12);
  REQUIRE(va_arg(ap,int)==65530);
  REQUIRE(va_arg(ap,int)==1);
  REQUIRE(va_arg(ap,unsigned)==4000000000U);
  REQUIRE(va_arg(ap,long)==-123456);
  REQUIRE(va_arg(ap,unsigned long)==987654);
  REQUIRE(va_arg(ap,void*)==&marker);
  REQUIRE(va_arg(ap,double)==1.25);
  for(int j=2;j<=10;j++)REQUIRE(va_arg(ap,double)==(double)j);
  va_end(ap);return 123456789;
}
void (*generic)(void)=(void(*)(void))ref_va;
static void *ref_vptr(float f,int tag,...){REQUIRE(f==1.25f&&tag==42);va_list ap;va_start(ap,tag);void *p=va_arg(ap,void*);va_end(ap);return p;}
static float ref_vfloat(int tag,...){REQUIRE(tag==1);va_list ap;va_start(ap,tag);double f=va_arg(ap,double);va_end(ap);return (float)f;}
static signed char ref_vnarrow(int tag,...){REQUIRE(tag==1);va_list ap;va_start(ap,tag);int x=va_arg(ap,int);va_end(ap);return (signed char)x;}
double ref_vdouble(int tag,...) {REQUIRE(tag==1);va_list ap;va_start(ap,tag);double x=va_arg(ap,double);va_end(ap);return x;}
void ref_vvoid(int tag,...) {REQUIRE(tag==1);va_list ap;va_start(ap,tag);REQUIRE(va_arg(ap,int)==-33);va_end(ap);calls++;}
static long mix(signed char a,unsigned short b,void *p,int c,unsigned long d,float e,double f,long g,unsigned long h,int i,float j,double k,unsigned char l,long m) {
  REQUIRE(p==&marker);
  return a+b+c+(long)d+(long)e+(long)f+g+(long)h+i+(long)j+(long)k+l+m;
}
static float idf(float x){return x;}
static double idd(double x){return x;}
static _Bool nz(signed char x){return x!=0;}
static void inc(int x){calls+=x;}
static void *idp(void*x){return x;}
int main(void) {
  REQUIRE(a_varargs(&marker)==123456789);
  REQUIRE(a_zero_tail()==1234567);
  REQUIRE(a_double_tail()==-3.5);
  a_void_tail();REQUIRE(calls==1);
  REQUIRE(a_print(-7)>0);
  long result=a_indirect(mix,&marker);
  REQUIRE(result==mix(-120,61000,&marker,-3,777,18.f,-9.,-100,300,-40,1.25f,22.75,201,-1234));
  uint32_t fb=0x80000000u;float f,g;memcpy(&f,&fb,4);g=a_indirect_f32(idf,f);REQUIRE(!memcmp(&f,&g,4));
  uint64_t db=UINT64_C(0x7ff8123456789abc);double d,e;memcpy(&d,&db,8);e=a_indirect_f64(idd,d);REQUIRE(!memcmp(&d,&e,8));
  REQUIRE(!a_indirect_bool(nz,0)&&a_indirect_bool(nz,-1));
  a_indirect_void(inc,7);REQUIRE(calls==8);
  REQUIRE(a_indirect_ptr(idp,&marker)==&marker && !a_indirect_ptr(idp,0));
  REQUIRE(a_vindirect(ref_va,&marker)==123456789&&a_vindirect_zero(ref_va)==1234567&&a_vindirect_generic()==1234567);
  REQUIRE(a_vindirect_double(ref_vdouble)==-3.5);a_vindirect_void(ref_vvoid);REQUIRE(calls==9);
  REQUIRE(a_vindirect_ptr(ref_vptr,&marker)==&marker && a_vindirect_ptr(ref_vptr,0)==0);
  REQUIRE(a_vindirect_float(ref_vfloat)==3.75f&&a_vindirect_narrow(ref_vnarrow)==-19);
  printf("calls %d result %ld\n",calls,result);return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="air-llvm-scalar-calls-") as tmp:
    wd=Path(tmp)
    (wd/"producer.c").write_text(producer)
    (wd/"oracle.c").write_text(oracle)
    env=dict(os.environ,AIRCC_CLANG=clang)
    def run(*cmd, expect_fail=False):
        r=subprocess.run(cmd,cwd=wd,env=env,text=True,capture_output=True,timeout=60)
        if bool(r.returncode)!=expect_fail:
            raise AssertionError((cmd,r.returncode,r.stdout,r.stderr))
        return r.stdout
    run(gcc,"-O2","producer.c","oracle.c","-o","ref")
    expected=run("./ref")
    run(clang,"-O2","producer.c","oracle.c","-o","refclang")
    assert run("./refclang")==expected
    for tier in ("0","2","3"):
        if stock:
            run(stock,"-O"+tier,"-c","producer.c","-o","stock-native.o")
            run(cc,"-O"+tier,"-c","producer.c","-o","current-native.o")
            assert (wd/"stock-native.o").read_bytes()==(wd/"current-native.o").read_bytes()
        run(cc,"-O"+tier,"-emit-llvm","-S","producer.c","-o","air.ll")
        ir=(wd/"air.ll").read_text()
        assert "CIR -> AIR -> typed AIR LLVM" in ir
        assert 'call i64 (i8, i32, ...) @ref_va(' in ir
        assert 'call i32 (ptr, ...) @printf(' in ir
        assert 'call double (i32, ...) @ref_vdouble(' in ir
        assert 'call void (i32, ...) @ref_vvoid(' in ir
        assert re.search(r"call i64 %cfn\d+\(",ir),ir
        assert re.search(r"call i64 \(i8, i32, \.\.\.\) %cfn\d+\(",ir),ir
        assert re.search(r"call ptr \(float, i32, \.\.\.\) %cfn\d+\(",ir),ir
        assert re.search(r"call signext i8 \(i32, \.\.\.\) %cfn\d+\(",ir),ir
        run(opt,"-passes=verify","-disable-output","air.ll")
        run(cc,"-O"+tier,"-emit-llvm","-c","producer.c","-o","air.bc")
        run(opt,"-passes=verify","-disable-output","air.bc")
        run(clang,"--target=x86_64-unknown-linux-gnu","-c","air.bc","-o","air.o")
        for host in (gcc,clang):
            run(host,"-O2","oracle.c","air.o","-o","app")
            assert run("./app")==expected
        print("O"+tier,"separate GCC+Clang ABI, GP+SSE direct and indirect varargs PASS",flush=True)
    negatives={
      "indirect_aggregate_tail":"struct A{int a;}; int f(int (*p)(int,...),int x){struct A a={4};return p(x,a);}",
      "unprototyped":"int f(int (*p)()){return p(2);}",
      "aggregate_tail":"struct A { int x; }; extern int v(int,...); int f(void){struct A a={4};return v(1,a);}",
      "wide_tail":"extern int v(int,...); int f(void){return v(1,(__int128)2);}",
    }
    for name,source in negatives.items():
      (wd/"bad.c").write_text(source)
      dest=wd/"bad.ll";dest.unlink(missing_ok=True)
      run(cc,"-O2","-emit-llvm","-S","bad.c","-o","bad.ll",expect_fail=True)
      assert not dest.exists(),name
print("AIR LLVM scalar call ABI PASS (3 tiers, four explicit unsupported cases)")
