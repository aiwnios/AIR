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
                            (['-O2','-fno-omit-frame-pointer'],True),
                            (['-O2'],False),(['-O3','--air-schedule=fast'],False)]:
            cmd(cc,*opt,*defs,'-c','unit.c','-o','unit.o',cwd=d)
            cmd(host,'unit.o','driver.c','-o','app',cwd=d);assert cmd('./app',cwd=d)==expected
            asm=cmd('objdump','-d','--no-show-raw-insn','--disassemble=run','app',cwd=d)
            count=len(re.findall(r'\b(?:call|jmp)\s+\w+ <take>',asm))
            # The bounded budget permits at most 768 sites; it is not blanket inline.
            assert (0<count<n) if enabled else (count==n), (defs,opt,count)
            assert '<fenced>' in asm and '<external>' in asm,(defs,opt)
    # Conditional record helpers have a separate, smaller splice budget.
    # Exercise a guarded call and a two-return record across the split.
    for helper,result,limit in (
        ("static U tested(U x){return ((x*37)^(x>>3))+47;}","tested(w.bits)",768),
        ("static Word tested(U x){Word tmp={0}; unsigned t=(unsigned)(x>>13)&127;"
         "tmp.bits=(x<<3)|t; return tmp;}","tested(w.bits).bits",768),
        ("static Word tested(Word w){if(w.bits&1)w.bits=external(w);return w;}",
         "tested(w).bits+w.bits",96),
        ("static Word tested(U x){Word a={x+1},b={x^23};if(x&2)return a;return b;}",
         "tested(w.bits).bits",96),
        ("static U tested(Word w){if(w.bits&1){if(w.bits&4)return external(w);"
         "return w.bits+11;}return w.bits^17;}", "tested(w)",320),
    ):
        arm=unit.replace("U run(unsigned i,U x){",helper+"\nU run(unsigned i,U x){")
        arm=arm.replace("return take(w)+","return ("+result+")+");(d/'arm.c').write_text(arm)
        for defs in ([],['-DTABLE']):
            cmd(host,'-O0',*defs,'arm.c','driver.c','-o','oracle',cwd=d)
            expected=cmd('./oracle',cwd=d);counts=[]
            for flags in (['--no-air-large-dispatch-leaves'],[]):
                cmd(cc,'-O3','-g',*flags,*defs,'-c','arm.c','-o','arm.o',cwd=d)
                cmd(host,'arm.o','driver.c','-o','app',cwd=d);assert cmd('./app',cwd=d)==expected
                asm=cmd('objdump','-d','--no-show-raw-insn','--disassemble=run','app',cwd=d)
                counts.append(len(re.findall(r'\b(?:call|jmp)\s+\w+ <tested>',asm)))
            assert 0<counts[0]-counts[1]<=limit and counts[1]>0,(defs,counts)
print("large dispatch: bounded leaves and conditional helpers, veto, switch/computed goto and values passed")
