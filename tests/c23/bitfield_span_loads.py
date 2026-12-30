"""Native private policy: exact byte span, caller-layout and guard-page oracle."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

cc, gcc = sys.argv[1:3]
on, off = '--air-bitfield-span-loads', '--no-air-bitfield-span-loads'
header = """
struct A { unsigned a:8, field:3, z:21; };
struct B { unsigned a:5, field:9, z:18; };
struct C { unsigned a:16, field:12, z:4; unsigned trailing; };
struct D { unsigned a:24, field:7, z:1; unsigned trailing; };
unsigned fa(const struct A *);
unsigned fb(const struct B *);
unsigned fc(const struct C *);
unsigned fd(const struct D *);
"""
unit = header + """
unsigned fa(const struct A *p){return p->field;}
unsigned fb(const struct B *p){return p->field;}
unsigned fc(const struct C *p){return p->field;}
unsigned fd(const struct D *p){return p->field;}
"""
negative = header + """
struct __attribute__((packed)) Packed { unsigned prev:9, value:7; };
struct Wide { unsigned prev:1, value:22; };
struct Signed { unsigned prev:9; signed value:7; };
struct V { unsigned prev:11; volatile unsigned value:3; };
struct Outer { struct A a; };
extern const struct A *get(void);
unsigned packed(const struct Packed *p){return p->value;}
unsigned wide(const struct Wide *p){return p->value;}
int signed_field(const struct Signed *p){return p->value;}
unsigned volatile_record(volatile struct A *p){return p->field;}
unsigned volatile_field(struct V *p){return p->value;}
unsigned nested(const struct Outer *p){return p->a.field;}
unsigned other_base(const struct A **p){return (*p)->field;}
unsigned effect(void){return get()->field;}
unsigned local(unsigned x,unsigned y){struct A a={x,y,3};a.field^=x;return a.field;}
"""
check = header + r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
int main(void) {
    unsigned seed=7, count=0;
    for(unsigned i=0;i<65536;i++){
        seed=seed*1664525u+1013904223u;
        struct A a={i,seed,i>>1}; struct B b={seed,i,seed>>5};
        struct C c={seed,i,11,0}; struct D d={i,seed,1,0};
        if(fa(&a)!=a.field||fb(&b)!=b.field||fc(&c)!=c.field||fd(&d)!=d.field) return 1;
        count+=4;
    }
    /* Start with real initialized objects; then forbid access to the
       trailing member's page. A word at byte 2 or byte at 3 is safe, but
       a widened read at the same address would cross the page boundary. */
    long pg=sysconf(_SC_PAGESIZE);if(pg<256)return 2;
    unsigned char *m=mmap(0,pg*2,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(m==MAP_FAILED)return 3;
    struct C *c=(struct C *)(m+pg-4); struct D *d=(struct D *)(m+pg-4);
    struct C a={11,3401,7,0x778899};memcpy(c,&a,sizeof a);
    if(mprotect(m+pg,pg,PROT_NONE)||fc(c)!=3401)return 4;
    if(mprotect(m+pg,pg,PROT_READ|PROT_WRITE))return 5;
    struct D b={99,93,1,0x334455};memcpy(d,&b,sizeof b);
    if(mprotect(m+pg,pg,PROT_NONE)||fd(d)!=93)return 6;
    printf("%u pointer bit-field results and 2 boundary reads\n",count);
}
"""
def run(*args):return sp.check_output(args,cwd=work)
with tempfile.TemporaryDirectory() as tmp:
    work=Path(tmp)
    for n,s in [('unit.c',unit),('negative.c',negative),('oracle.c',check)]:
        (work/n).write_text(s)
    run(gcc,'-std=gnu11','-O2','-c','oracle.c','-o','oracle.o')
    run(gcc,'-std=gnu11','-O2','unit.c','oracle.o','-o','ref');gold=run('./ref')
    def emit(opts,src='unit.c'):
        run(cc,*opts,'-c',src,'-o','unit.o')
        return (work/'unit.o').read_bytes()
    for opts,active in [(['-O3'],True),(['-O2'],False),(['-O3','-g'],False),
                        (['-O3','--air-schedule=fast'],False),(['-O3','-mabi=sysv'],False)]:
        v=[]
        for policy in ([],[on],[off]):
            v.append(emit(opts+policy))
            run(gcc,'unit.o','oracle.o','-o','out')
            assert run('./out')==gold,(opts,policy)
        assert v[0]==v[1] and (v[1]!=v[2])==active,opts
    assert emit(['-O3',on],'negative.c')==emit(['-O3',off],'negative.c')
    emit(['-O3',on])
    for f,width,offset in [('fa','BYTE',1),('fb','WORD',0),('fc','WORD',2),('fd','BYTE',3)]:
        dis=run('objdump','-d','--no-show-raw-insn','-Mintel','--disassemble='+f,'unit.o').decode()
        # All four are identity leaf reads. Test physical access widths and
        # addresses, not all opcodes or a brittle full assembly spelling.
        loads=re.findall(r'\b(mov[a-z]*)\s+[a-z0-9]+,(BYTE|WORD|DWORD|QWORD) PTR \[rdi(?:\+0x([0-9a-f]+))?\]',dis)
        assert [(w,int(d or '0',16)) for _,w,d in loads]==[(width,offset)],(f,dis)
print(gold.decode().strip()+' per arm; qualifier, layout and policy controls passed')
