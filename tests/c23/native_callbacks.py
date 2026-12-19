#!/usr/bin/env python3
"""Exercise private callback devirtualization through AIRcc's native driver."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

cc = sys.argv[1]
src = r"""
typedef int (*callback)(int);
#define PIN __attribute__((noinline))
static PIN int plus(int x) { return x+1; }
static PIN int minus(int x) { return x-1; }
static PIN int fixed(callback x,int a) { return x(a); }
static PIN int forward(callback x,int a) { return fixed(x,a); }
static PIN int two(callback x,int a) { return x(a); }
static PIN int from_runtime(callback x,int a) { return x(a); }
int externally_called(callback x,int a) { return x(a); }
static PIN int assigned(callback x,int a) { if(a) x=minus; return x(a); }
static PIN int by_addr(callback x,int a) { callback *p=&x; if(a) *p=minus; return x(a); }
static PIN int escaped(callback x,int a) { return x(a); }
int (*volatile entry)(callback,int) = escaped;
static PIN int vol(callback volatile x,int a) { return x(a); }
static PIN int depth(callback x,int a) { return x(a); }
static PIN int d1(callback x,int a) { return depth(x,a); }
static PIN int d2(callback x,int a) { return d1(x,a); }
static PIN int d3(callback x,int a) { return d2(x,a); }
static PIN int d4(callback x,int a) { return d3(x,a); }
typedef int (__attribute__((ms_abi)) *ms_callback)(int);
static PIN __attribute__((ms_abi)) int ms_plus(int a) { return a+2; }
static PIN int foreign(ms_callback f,int a) { return f(a); }
static PIN int alias_owner(callback x,int a) { return x(a); }
extern int alias_entry(callback,int) __attribute__((alias("alias_owner")));
static PIN int unknown_target(callback x,int a) { return x(a); }
int public_callback(int x) { return x+9; }
static PIN int recursive(callback x,int a) { return a ? recursive(minus,0) : x(a); }
static __attribute__((noipa)) int noipa_owner(callback x,int a) { return x(a); }
int invoke(callback p) { return from_runtime(p,4); }
int main(void) {
  return forward(plus,4)!=5 || fixed(plus,0)!=1 ||
         two(plus,3)!=4 || two(minus,3)!=2 ||
         assigned(plus,3)!=2 || by_addr(plus,3)!=2 ||
         escaped(plus,4)!=5 || entry(minus,4)!=3 ||
         externally_called(minus,5)!=4 ||
         invoke(minus)!=3 || vol(plus,2)!=3 || d4(plus,3)!=4 ||
         foreign(ms_plus,3)!=5 || alias_owner(plus,4)!=5 || alias_entry(minus,4)!=3 ||
         unknown_target(public_callback,1)!=10 ||
         recursive(plus,1)!=-1 || noipa_owner(plus,0)!=1;
}
"""
def body(ir, name):
    return re.search(r'^function @'+name+r'\([^{}]*\{\n(.*?)^\}',ir,re.M|re.S)[1]
def run(td, label, source, flags, direct):
    c=td/(label+'.c')
    exe=td/(label+'.exe')
    ir=td/(label+'.cir')
    c.write_text(source)
    sp.run([cc,*flags,'--emit-cir',c,'-o',ir],check=True)
    text=ir.read_text()
    for name in ['fixed','two','assigned','by_addr','escaped','from_runtime',
                 'externally_called','vol','recursive','noipa_owner','depth','foreign','alias_owner','unknown_target']:
        b=body(text,name)
        if name=='fixed' and direct:
            assert re.search(r'call (?:\w+ )?@plus ', b) and not re.search(r'call (?:\w+ )?%', b),(label,name,b)
        else:
            assert re.search(r'call (?:\w+ )?%', b),(label,name,b)
    sp.run([cc,*flags,c,'-o',exe],check=True)
    sp.run([exe],check=True)
with tempfile.TemporaryDirectory() as work:
    td=Path(work)
    run(td,'optimized',src,['-O2'],True)
    run(td,'off',src,['-O0'],False)
    run(td,'option_off',src,['-O2','-fno-inline-small-functions'],False)
    # Opaque assembler could directly call a private symbol without a C reference.
    run(td,'asm',src+'\nvoid opaque(void){__asm__ volatile ("nop");}\n',['-O2'],False)
