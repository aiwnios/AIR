"""Private aggregate leaves above the ordinary CIR caller size cap."""
from pathlib import Path
import re, subprocess as sp, sys, tempfile

cc, host = map(str, sys.argv[1:3])
n = 1030
unit = """
typedef unsigned long U;
typedef struct { U bits; } Word;
static U take(Word w) { return (w.bits ^ 95UL) & ~3UL; }
static __attribute__((noinline)) U fenced(Word w) { return w.bits + 9; }
extern U external(Word);
U run(unsigned i,U x){
    Word w={x}; if(i>=%d) return fenced(w)+external(w);
""" % n
# Both computed-goto and direct switch versions have over 1024 blocks.
labels = ",".join("&&L%d"%j for j in range(n))
unit += "#ifdef TABLE\nstatic void *const targets[]={"+labels+"}; goto *targets[i];\n#else\nswitch(i){\n"
unit += "".join("case %d: goto L%d;\n"%(j,j) for j in range(n))+"default:return x;}\n#endif\n"
unit += "".join("L%d: return take(w)+%d;\n"%(j,j) for j in range(n))+"}\n"
driver="""
#include <stdio.h>
typedef unsigned long U; typedef struct { U bits; } Word;
U external(Word w){return w.bits*13;}
extern U run(unsigned,U);
int main(void){U h=7;for(unsigned i=0;i<%d;i++)h=h*33+run(i,h);printf("%%lu\\n",h);}
""" % (n+1)
def cmd(*args, cwd):
    return sp.check_output(args,cwd=cwd,text=True)
with tempfile.TemporaryDirectory() as t:
    d=Path(t);(d/'unit.c').write_text(unit);(d/'driver.c').write_text(driver)
    for defs in ([],['-DTABLE']):
        cmd(host,'-O0',*defs,'unit.c','driver.c','-o','oracle',cwd=d)
        expected=cmd('./oracle',cwd=d)
        for opt,enabled in [(['-O3','-g'],True),(['-O3','--no-air-large-dispatch-leaves'],False),
                            (['-O2'],False),(['-O3','--air-schedule=fast'],False)]:
            cmd(cc,*opt,*defs,'-c','unit.c','-o','unit.o',cwd=d)
            cmd(host,'unit.o','driver.c','-o','app',cwd=d);assert cmd('./app',cwd=d)==expected
            asm=cmd('objdump','-d','--no-show-raw-insn','--disassemble=run','app',cwd=d)
            count=len(re.findall(r'\b(?:call|jmp)\s+\w+ <take>',asm))
            # The bounded budget permits at most 768 sites; it is not blanket inline.
            assert (0<count<n) if enabled else (count==n), (defs,opt,count)
            assert '<fenced>' in asm and '<external>' in asm,(defs,opt)
print("large dispatch: private leaf budget, veto, switch/computed goto and values passed")
