"""All canonical branch predicates must preserve numerical and FP-status behavior."""
import subprocess as sp
import sys
import tempfile
from pathlib import Path

cc, host = sys.argv[1:3]
unit = r"""extern void arm(unsigned,unsigned);
#define C1(i,o) if(a o b)arm(i,1);else arm(i,0)
#define CMP(name,T) void name(T a,T b){C1(1,<);C1(2,<=);C1(3,>);C1(4,>=);C1(5,==);C1(6,!=);}
CMP(c8,signed char) CMP(u8,unsigned char) CMP(c16,short) CMP(u16,unsigned short)
CMP(c32,int) CMP(u32,unsigned int) CMP(c64,long) CMP(u64,unsigned long)
CMP(f32,float) CMP(f64,double) CMP(ptr,int *)
void cm(double _Complex a,double _Complex b){C1(5,==);C1(6,!=);}
void hint(int a,int b){if(__builtin_expect(a<b,1))arm(7,1);else arm(7,0);}
void vol(volatile int *p){if(p[0] && (p[1] >= p[2] || (p[3] < 2 && p[4]==0)))arm(8,1);else arm(8,0);}
"""
driver = r"""#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <fenv.h>
#include <complex.h>
static uint64_t h=1;static unsigned n=0,fenvh;
void arm(unsigned id,unsigned yes){h=h*UINT64_C(0x9e3779b97f4a7c15)+id*2+yes;++n;}
#define D(name,T) void name(T,T)
D(c8,signed char);D(u8,unsigned char);D(c16,short);D(u16,unsigned short);D(c32,int);D(u32,unsigned);D(c64,long);D(u64,unsigned long);D(f32,float);D(f64,double);D(ptr,int*);D(cm,double _Complex);void hint(int,int);void vol(volatile int*);
int main(void){
 static const uint64_t vals[]={0,1,7,0x7f,0x80,0xff,0x100,0x7fff,0x8000,0xffff,0x7fffffff,0x80000000u,0xffffffffu,UINT64_C(0x7fffffffffffffff),UINT64_C(0x8000000000000000),UINT64_MAX};
 static const uint64_t floats[]={0,UINT64_C(1)<<63,1,UINT64_C(0x3ff0000000000000),UINT64_C(0xbff0000000000000),UINT64_C(0x7ff0000000000000),UINT64_C(0xfff0000000000000),UINT64_C(0x7ff8000000000001),UINT64_C(0x7ff0000000000001)};
 int arr[17]={0};for(unsigned k=0;k<8;k++)for(unsigned i=0;i<16;i++)for(unsigned j=0;j<16;j++){
  uint64_t a=vals[i],b=vals[j];c8(a,b);u8(a,b);c16(a,b);u16(a,b);c32(a,b);u32(a,b);c64(a,b);u64(a,b);ptr(arr+i,arr+j);hint(a,b);volatile int v[5]={(int)a,(int)b,(int)~b,(int)(a-b),(int)(b+a)};vol(v);
 }
 for(unsigned i=0;i<9;i++)for(unsigned j=0;j<9;j++){double x,y;memcpy(&x,&floats[i],8);memcpy(&y,&floats[j],8);feclearexcept(FE_ALL_EXCEPT);f64(x,y);f32((float)x,(float)y);cm(CMPLX(x,y),CMPLX(y,x));fenvh=fenvh*31+!!fetestexcept(FE_INVALID);}
 printf("%016lx %u %u\n",(unsigned long)h,n,fenvh);
}
"""

def run(*cmd):
    return sp.check_output(cmd,cwd=work)
with tempfile.TemporaryDirectory() as tmp:
    work=Path(tmp);(work/"compare.c").write_text(unit);(work/"main.c").write_text(driver)
    run(host,"-O0","-c","main.c","-o","main.o")
    run(host,"-O0","compare.c","main.o","-lm","-o","ref")
    expected=run("./ref").split()[:2]
    for args in (["-O3","-g"],["-O3"],["-O2"]):
        outputs=[];objs=[]
        for flags in ([],["--no-air-logical-value-chains"]):
            run(cc,*args,*flags,"-c","compare.c","-o","unit.o")
            run(host,"main.o","unit.o","-lm","-o","app")
            out=run("./app").split();assert out[:2]==expected,args
            outputs.append(out);objs.append((work/"unit.o").read_bytes())
        # FE_INVALID reporting on signaling NaNs is compared to the same
        # producer with the transform vetoed; it need not equal GCC's choice.
        assert outputs[0]==outputs[1],args
        if args==["-O2"]:assert objs[0]==objs[1],args
print("matched 115822 branch decisions and preserved floating exception behavior")
