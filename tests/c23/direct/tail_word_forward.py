"""Private-word to unsigned-byte forwarding: object, debug and alias oracles."""
from pathlib import Path
import tempfile,subprocess as sp,sys,os,re,shutil
cc=os.path.abspath(sys.argv[1]);host=shutil.which("gcc")
if not host or sp.run([host,"-E","-P","-xc","-"],input="__has_attribute(preserve_none)\n",text=True,capture_output=True).stdout.strip()!="1":sys.exit(77)
header="""
#define PN __attribute__((preserve_none))
#define T __attribute__((musttail))
typedef unsigned long U;
typedef union { unsigned short w; struct {unsigned char lo,hi;} b; } W16;
typedef union { unsigned w; struct {unsigned char a,b,c,d;} bytes; } W32;
typedef union { U w; struct {unsigned char lo,pad[6],hi;} b; } W64;
extern U PN sink(U,U),good(U,U),four(U,U),eight(U,U),twice(U,U),aliasing(U,U),partial(U,U),qual(U,U),cross(U,U);
void touch(W16*);
int choice(U);
"""
unit=header+"""
U PN good(U a,U b){ W16 q; q.w=(unsigned short)a; U x=q.b.lo,y=q.b.hi; T return sink(x+7*y,b); }
U PN four(U a,U b){ W32 q; q.w=(unsigned)a; U x=q.bytes.a+5*q.bytes.c,y=q.bytes.b+7*q.bytes.d; T return sink(x,y+b); }
U PN eight(U a,U b){W64 q;q.w=a;U x=q.b.lo,y=q.b.hi;T return sink(x,y+b);}
U PN twice(U a,U b){W16 q;q.w=(unsigned short)a;U x=q.b.lo;q.w=(unsigned short)b;U y=q.b.hi;T return sink(x,y);}
U PN aliasing(U a,U b){ W16 q;q.w=(unsigned short)a;touch(&q);U x=q.b.lo,y=q.b.hi;T return sink(x,y+b); }
U PN partial(U a,U b){W16 q;q.w=(unsigned short)a;q.b.hi=(unsigned char)b;T return sink(q.b.lo,q.b.hi);}
U PN qual(U a,U b){ volatile W16 q;q.w=(unsigned short)a;U x=q.b.lo,y=q.b.hi;T return sink(x,y+b); }
U PN cross(U a,U b){W16 q;q.w=(unsigned short)a;if(choice(b)){T return sink(q.b.lo,b);}T return sink(q.b.hi,b); }
"""
driver=header+"""
#include <stdio.h>
U PN sink(U x,U y){return 11*x+17*y;}
void touch(W16 *t){t->w=(unsigned short)(t->w*19+567);}
int choice(U n){return (n&1)!=0;}
int main(void){U h=0x9a4567;for(U i=0;i<257;++i)
 h=good(h,i)^four(i,h)^eight(h,i)^twice(i,h)^aliasing(h,i)^partial(i,h)^qual(h,i)^cross(h,i);
 printf("%lu\\n",h);}
"""
def run(*a):return sp.check_output(a,text=True,stderr=sp.PIPE,timeout=35)
with tempfile.TemporaryDirectory() as td:
 os.chdir(td);Path("word.c").write_text(unit);Path("host.c").write_text(driver)
 run(host,"-O2","word.c","host.c","-o","ref");want=run("./ref")
 for flags,active in ((["-O3","-g"],True),(["-O3","-g0"],True),(["-O3","-g","--no-air-tail-word-forward"],False),(["-O2","-g"],False)):
  run(cc,*flags,"-fverbose-asm","-S","word.c","-o","word.s");asm=Path("word.s").read_text()
  seen=set(re.findall(r"# AIR tail-word extract (\w+):",asm))
  if active:assert {"good","four","eight","twice"}<=seen and not (seen&{"partial","aliasing","qual","cross"}),(flags,seen)
  else:assert not seen,(flags,seen)
  run(cc,*flags,"-c","word.c","-o","word.o");run(host,"host.c","word.o","-o","exe");assert run("./exe")==want
print("private 16/32/64-bit word byte reads, repeated writers, alias/volatile/partial/join exclusions, tiers and GCC oracle passed")
