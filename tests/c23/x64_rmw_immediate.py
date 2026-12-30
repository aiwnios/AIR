"""Check same-width ordinary memory RMW immediate folding against GCC."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

CC, GCC = map(lambda arg: str(Path(arg).resolve()), sys.argv[1:3])
FUNCTIONS = r'''
#include <stdint.h>
void add8(uint64_t *p){*p+=1;}
void sub8(uint64_t *p){*p-=17;}
void add4(uint32_t *p){*p+=0x80000000u;}
void sub4(uint32_t *p){*p-=0x80000000u;}
void add_field(uint64_t *p){p[1]+=1;}
void add_index(uint64_t *p,unsigned n){p[n]+=1;}
void volatile_add(volatile uint64_t *p){*p+=1;}
uint64_t used_load(uint64_t *p){uint64_t x=*p;*p=x+1;return x;}
uint64_t used_sum(uint64_t *p){uint64_t x=*p+1;*p=x;return x;}
void alias_load(uint64_t *p,uint64_t *q){uint64_t x=*p;*q=42;*p=x+1;}
void add_wide_imm(uint64_t *p){*p+=UINT64_C(0x100000000);}
void different_address(uint64_t *p,uint64_t *q){*q=*p+1;}
void narrow(uint16_t *p){*p+=1;}
void atomic_inc(_Atomic uint64_t *p){++*p;}
'''
HARNESS = r'''
#include <stdint.h>
#include <stdio.h>
void add8(uint64_t*),sub8(uint64_t*),add_field(uint64_t*),add_index(uint64_t*,unsigned),volatile_add(volatile uint64_t*),alias_load(uint64_t*,uint64_t*),add_wide_imm(uint64_t*),different_address(uint64_t*,uint64_t*),narrow(uint16_t*),atomic_inc(_Atomic uint64_t*);
void add4(uint32_t*),sub4(uint32_t*);uint64_t used_load(uint64_t*),used_sum(uint64_t*);
int main(void){uint64_t vs[]={0,1,UINT64_MAX,UINT64_C(0x8000000000000000),UINT64_C(0xffffffff),UINT64_C(12345678901234)};uint64_t rng=0x9e3779b97f4a7c15ULL; for(unsigned i=0;i<4096;i++){rng^=rng<<13; rng^=rng>>7; rng^=rng<<17; uint64_t v=i<sizeof(vs)/sizeof(vs[0])?vs[i]:rng;uint64_t a[2]={v,v},x=v,y=v,z=v,t=v,k=v;uint32_t u=(uint32_t)v;uint16_t w=(uint16_t)v;_Atomic uint64_t q=v;add8(&a[0]);sub8(&a[1]);add4(&u);sub4(&u);add_field(a);add_index(a,0);volatile_add(&x);uint64_t l=used_load(&y),s=used_sum(&z);alias_load(&t,&t);add_wide_imm(&k);different_address(&a[0],&a[1]);narrow(&w);atomic_inc(&q);printf("%llu %llu %u %llu %llu %llu %llu %llu %llu %llu %u %llu\n",(unsigned long long)a[0],(unsigned long long)a[1],u,(unsigned long long)x,(unsigned long long)y,(unsigned long long)z,(unsigned long long)l,(unsigned long long)s,(unsigned long long)t,(unsigned long long)k,w,(unsigned long long)q);} }
'''

with tempfile.TemporaryDirectory(prefix="air-rmw-") as temp:
    d = Path(temp)
    (d / "functions.c").write_text(FUNCTIONS)
    (d / "main.c").write_text(HARNESS)
    sp.run([GCC, "-O2", "functions.c", "main.c", "-o", "gcc"], cwd=d, check=True)
    expected = sp.check_output([d / "gcc"], cwd=d)
    for opt in ("-O0", "-O2", "-O3"):
        sp.run([CC, opt, "-c", "functions.c", "-o", "functions.o"], cwd=d, check=True)
        sp.run([GCC, "-O2", "functions.o", "main.c", "-o", "air"], cwd=d, check=True)
        assert sp.check_output([d / "air"], cwd=d) == expected, opt
        if opt != "-O3":
            continue
        def has_memory_rmw(name):
            text = sp.check_output(["objdump", "-d", "-Mintel", "--disassemble="+name,
                                    d / "functions.o"], text=True)
            return bool(re.search(r"\b(?:(?:add|sub)\s+(?:DWORD|QWORD) PTR \[[^]]+\],0x|(?:inc|dec)\s+(?:DWORD|QWORD) PTR \[[^]]+\])", text))
        for name in ("add8", "sub8", "add4", "sub4", "add_field"):
            assert has_memory_rmw(name), name
        for name in ("volatile_add", "used_load", "used_sum", "alias_load",
                     "add_wide_imm", "different_address", "atomic_inc", "narrow"):
            assert not has_memory_rmw(name), name
    print("4096 data rows at O0/O2/O3; five RMW shapes and eight rejection shapes PASS")
