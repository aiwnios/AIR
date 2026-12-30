"""Native C integer operands: low-bit rewrites preserve other uses and effects."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

cc = Path(sys.argv[1]).resolve()
on, off = "--air-lowbits-operands", "--no-air-lowbits-operands"
source = r"""
void ua(unsigned *p, unsigned a, unsigned b) { *p = a+b; }
void sa(int *p, int a, int b) { *p = a+b; }
unsigned sub(unsigned long x, unsigned long y) { return (unsigned)x-(unsigned)y; }
unsigned mul(unsigned long x, unsigned long y) { return (unsigned)x*(unsigned)y; }
unsigned band(unsigned long x, unsigned long y) { return (unsigned)x&(unsigned)y; }
unsigned bor(unsigned long x, unsigned long y) { return (unsigned)x|(unsigned)y; }
unsigned bxor(unsigned long x, unsigned long y) { return (unsigned)x^(unsigned)y; }
unsigned tiny(unsigned long x, unsigned long y) { return (unsigned char)x+(unsigned)y; }
long shared(int a, int b, int *out) { *out=a+b; return (long)a*100000L; }
unsigned effect(volatile unsigned *p) { return (*p)++ + 11u; }
extern unsigned next(unsigned);
unsigned effectcall(unsigned x) { return next(x) + 37u; }
"""
driver = r"""
#include <stdint.h>
#include <stdio.h>
extern void ua(unsigned*,unsigned,unsigned), sa(int*,int,int);
extern unsigned sub(unsigned long,unsigned long),mul(unsigned long,unsigned long),
  band(unsigned long,unsigned long),bor(unsigned long,unsigned long),bxor(unsigned long,unsigned long),
  tiny(unsigned long,unsigned long),effect(volatile unsigned*),effectcall(unsigned);
extern long shared(int,int,int*);
extern void dirty_u(unsigned *,unsigned long,unsigned long),dirty_s(int *,unsigned long,unsigned long);
__asm__(".text\n.globl dirty_u\ndirty_u: jmp ua\n.globl dirty_s\ndirty_s: jmp sa\n");
static unsigned calls;
unsigned next(unsigned x){++calls;return x^0xdeadbeefu;}
int main(void){
  uint64_t x=UINT64_C(0xe322bb19a038aa07), h=0;
  for(unsigned i=0;i<65536;i++){
    x=x*UINT64_C(6364136223846793005)+1;
    uint64_t y=(x^(x>>31))*UINT64_C(0x9e3779b97f4a7c15);
    unsigned a=x,b=y,r=0;
    dirty_u(&r,x,y); if(r!=a+b)return 1;
    int sa=(int)(a&65535u)-32768,sb=(int)(b&65535u)-32768,sout=0;
    dirty_s(&sout,(x&~(uint64_t)UINT32_MAX)|(unsigned)sa,
                  (y&~(uint64_t)UINT32_MAX)|(unsigned)sb);
    if(sout!=sa+sb||shared(sa,sb,&sout)!=(long)sa*100000L||sout!=sa+sb)return 2;
    if(sub(x,y)!=a-b||mul(x,y)!=a*b||band(x,y)!=(a&b)||bor(x,y)!=(a|b)||
       bxor(x,y)!=(a^b)||tiny(x,y)!=(unsigned char)a+b)return 3;
    volatile unsigned v=a;
    if(effect(&v)!=a+11u||v!=a+1u||effectcall(b)!=(b^0xdeadbeefu)+37u||calls!=i+1)return 4;
    h=h*33u+mul(x,y)+r+(uint64_t)(unsigned)sout;
  }
  printf("%llu\n",(unsigned long long)h);
}
"""
negative = r"""
unsigned long wide(unsigned a,unsigned b){return (unsigned long)a+(unsigned long)b;}
unsigned divi(unsigned a,unsigned b){return a/b;}
unsigned modi(unsigned a,unsigned b){return a%b;}
int cmp(int a,int b){return a<b;}
unsigned shr(unsigned a,unsigned b){return a>>b;}
int sext(signed char a){return (int)a;}
_Bool boolean(unsigned a){return (_Bool)a;}
"""
cyclic = r"""
unsigned walk(unsigned x,unsigned n){
    for (unsigned i=0;i<n;++i) x=(x*1664525u+1013904223u)^i;
    return x;
}
"""
dispatch = r"""
unsigned walk(unsigned x,unsigned n){
    static void *ops[]={&&a,&&b};
    while (n--) {
        goto *ops[x&1u];
a:      x=x*1664525u+1013904223u;continue;
b:      x=(x^n)+11u;
    }
    return x;
}
"""
with tempfile.TemporaryDirectory() as td:
    t=Path(td)
    (t/"unit.c").write_text(source)
    (t/"negative.c").write_text(negative)
    (t/"driver.c").write_text(driver)
    def run(*cmd):
        return sp.check_output(cmd,cwd=t,text=True)
    def obj(src,*flags):
        run(cc,*flags,"-c",src,"-o","unit.o")
        return (t/"unit.o").read_bytes()
    run("gcc","-O2","driver.c","unit.c","-o","oracle")
    expected=run("./oracle")
    for tier in ("-O2","-O3"):
        stock=obj("unit.c",tier,off)
        assert stock==obj("unit.c",tier,on,off)
        default=obj("unit.c",tier)
        assert default==obj("unit.c",tier,off,on)
        run("gcc","-O2","driver.c","unit.o","-o","app")
        assert run("./app")==expected
        run(cc,tier,on,"-S","-fverbose-asm","unit.c","-o","a.s")
        hits=set(re.findall(r"# AIR low-bits operands (\w+): bypassed=[1-9]",(t/"a.s").read_text()))
        if default!=stock:
            assert {"ua","sa","mul","band","bor","bxor","sub"} <= hits,hits
        else:
            # Native 32-bit AIR_I32/AIR_U32 eliminates 32-bit ZEXT/SEXT operand
            # churn directly without needing lowbits_operand bypassing.
            dis=run("objdump","-d","--no-show-raw-insn","unit.o")
            for fn in ("ua","sa","sub","mul","band","bor","bxor"):
                body=dis.split(f"<{fn}>:\n",1)[1].split("\n\n",1)[0]
                assert not re.search(r"\bmovsxd\b|\bmovslq\b|\bmov\s+%(e\w+|r\d+d),%\1\b",body),(fn,body)
        assert obj("negative.c",tier)==obj("negative.c",tier,off)
    (t/"loop.c").write_text(cyclic)
    assert obj("loop.c","-O2")==obj("loop.c","-O2",off)
    run(cc,"-O2","-g","-S","-fverbose-asm","loop.c","-o","a.s")
    assert "# AIR low-bits operands walk" not in (t/"a.s").read_text()
    for flags in (("-O0",),("-O1",),("-O2","-fasynchronous-unwind-tables")):
        assert obj("unit.c",*flags)==obj("unit.c",*flags,on)==obj("unit.c",*flags,off),flags
    for tier in ("-O2","-O3"):
        assert obj("unit.c",tier,"-g")==obj("unit.c",tier,"-g",on)
        if default!=stock:
            assert obj("unit.c",tier,"-g")!=obj("unit.c",tier,"-g",off)
    print("GCC parity, poisoned ABI high halves, width and effect checks:",expected.strip())
