"""Test actual linked SysV tail transfers, not merely a local conditional jump."""
import argparse
import re
import resource
import subprocess as sp
import tempfile
from pathlib import Path

p = argparse.ArgumentParser()
p.add_argument('cc'); p.add_argument('host')
a = p.parse_args()
sources = {
    'first': """
typedef unsigned long U;
extern U odd(U,U), one(U), two(U), seven(U,U,U,U,U,U,U);
extern U readslot(U *); extern void cleanup(U *); extern int minus_one(void); extern unsigned pick_u(void);
U self(U n,U a){return n ? self(n-1,a*3+n) : a;}
U even(U n,U a){return n ? odd(n-1,a*3+n) : a;}
U nested(U n,U a){return n ? ((n&1) ? one(a) : two(a)) : a;}
U side(unsigned *count,U n,U a){return (++*count,n) ? one(a) : two(a);}
U elvis(U *p,U x){return (*p)++ ?: one(x);}
U plus(U n,U a){return n ? one(a)+9 : two(a);}
U stack(U n,U a){return n ? seven(1,2,3,4,5,6,a) : a;}
U escaped(U n,U a){U local=a+1;return n ? readslot(&local) : one(a);}
U clean(U n,U a){U v __attribute__((cleanup(cleanup)))=n;return n ? one(a) : two(a);}
unsigned long long mixed(int n){return n ? minus_one() : pick_u();}
U vla(U n,U a){volatile unsigned char v[n+1];v[n]=7;return n ? one(a+v[n]) : two(a+v[n]);}
""",
    'second': """
typedef unsigned long U;extern U even(U,U);
U odd(U n,U a){return n ? even(n-1,a*3+n) : a;}
""",
}
driver = """
#include <stdio.h>
#include <stdlib.h>
typedef unsigned long U;
extern U self(U,U), even(U,U), odd(U,U), nested(U,U),side(unsigned*,U,U),
 elvis(U*,U),plus(U,U),stack(U,U),clean(U,U);
extern unsigned long long mixed(int); extern U vla(U,U),escaped(U,U);
U readslot(U *v){return *v+2;}
int minus_one(void){return -1;} unsigned pick_u(void){return 41;}
static unsigned ones,twos,cleaned;
U one(U a){++ones;return a+5;} U two(U a){++twos;return a*2+9;}
U seven(U a,U b,U c,U d,U e,U f,U g){return a+b+c+d+e+f+g;}
void cleanup(U *p){cleaned+=3+(unsigned)*p;}
int main(int argc,char **v){
 U n=strtoul(v[1],0,0),x=7; for(U j=n;j;j--)x=x*3+j;
 if(self(n,7)!=x||even(n,7)!=x||odd(n,7)!=x)return 1;
 unsigned cnt=0; U z=0;
 if(side(&cnt,1,6)!=11||side(&cnt,0,9)!=27||cnt!=2||ones!=1||twos!=1)return 2;
 if(elvis(&z,6)!=11||z!=1||elvis(&z,99)!=1||z!=2||ones!=2)return 3;
 if(nested(3,9)!=14||nested(2,9)!=27||nested(0,9)!=9)return 4;
 if(plus(1,4)!=18||plus(0,4)!=17||stack(1,13)!=34||stack(0,13)!=13)return 5;
 if(clean(1,2)!=7||clean(0,2)!=13||cleaned!=7)return 6;
 if(mixed(1)!=4294967295ULL||mixed(0)!=41)return 7;
 if(vla(3,10)!=22||vla(0,10)!=43)return 8;
 if(escaped(1,9)!=12||escaped(0,9)!=14)return 9;
 printf("depth=%lu self/mutual checksum=%lu; selected arms, conversions and cleanup OK\\n",n,x);
 return 0;
}
"""

def run(*cmd, **kw):
    return sp.check_output(cmd, text=True, **kw)

def limit_stack():
    resource.setrlimit(resource.RLIMIT_STACK, (256*1024, 256*1024))

with tempfile.TemporaryDirectory() as td:
    root = Path(td)
    for name,src in sources.items():
        (root/(name+'.c')).write_text(src)
    (root/'driver.c').write_text(driver)
    for mode,flags,tail in [('o2',['-O2'],True),('off',['-O2','-fno-optimize-sibling-calls'],False),
                            ('o0',['-O0'],False)]:
        objs=[]
        for name in sources:
            obj=root/(name+'-'+mode+'.o'); objs.append(obj)
            run(a.cc,'-std=gnu11',*flags,'-c',root/(name+'.c'),'-o',obj)
        exe=root/('run-'+mode)
        run(a.host,'-O2','-no-pie',root/'driver.c',*objs,'-o',exe)
        def edge(caller,callee,op):
            asm=run('objdump','-d','--no-show-raw-insn','--disassemble='+caller,exe)
            return bool(re.search(r'\b'+op+r'\s+[0-9a-f]+ <'+callee+r'>',asm))
        for caller,callee in [('self','self'),('even','odd'),('odd','even'),
                             ('nested','one'),('nested','two'),('side','one'),('side','two')]:
            assert edge(caller,callee,'jmp' if tail else 'call'),(mode,caller,callee)
            assert not edge(caller,callee,'call' if tail else 'jmp'),(mode,caller,callee)
        for caller,callee in [('plus','one'),('stack','seven'),('clean','one'),('clean','two'),('vla','one'),('vla','two'),('mixed','minus_one'),('escaped','readslot')]:
            assert edge(caller,callee,'call') and not edge(caller,callee,'jmp'),(mode,caller,callee)
        print(mode,run(exe,'1000000' if tail else '73',preexec_fn=limit_stack).strip(),flush=True)
