"""Large x64 dispatches: exact private homes, extracted unsigned fields, escaped controls."""
import os
import pathlib
import re
import subprocess as sp
import sys
import tempfile

cc, host = map(os.path.abspath, sys.argv[1:3])
N = 72
# Interleave two C-visible stores between the packed reads and the dispatch.
# mutate() is in a separately compiled TU and both reads and writes its argument.
def generate(indirect):
    labels = ",".join(f"&&L{i}" for i in range(N))
    jump = f"goto *labels[op%{N}];" if indirect else "goto next;"
    entries = []
    for i in range(N):
        tag = f"L{i}:" if indirect else f"case {i}:"
        entries.append(f"""{tag} {{
            union Code u; u.word=*pc++;
            unsigned lo=u.byte.lo; unsigned hi=u.byte.hi;
            st=(st^{(i+1)*137}UL)+(lo^hi)+*other;
            if ((lo&3)==1) mutate(&escaped, hi+st);
            op=(unsigned)(st+escaped+hi);
            if (--count) {{ {jump} }}
            return st+escaped+op+(unsigned)(pc-start);
        }}""")
    cases="\n".join(entries)
    setup=(f"static void *const labels[]={{{labels}}}; {jump}\n"+cases if indirect
           else f"next: switch(op%{N}) {{\n"+cases+"\n} return 0;")
    return f"""
typedef unsigned long U;
union Code {{ unsigned short word; struct {{ unsigned char lo,hi; }} byte; }};
extern void mutate(U*,U);
U dispatch(unsigned op,unsigned count,const unsigned short *start,U seed,const U *other){{
    if(!count)return seed;
    const unsigned short *pc=start;
    U st,escaped=seed+7;
    if(op&1) st=seed^13; else st=seed+29;
    {setup}
}}
"""

harness = """
#include <stdio.h>
typedef unsigned long U;
extern U dispatch(unsigned,unsigned,const unsigned short*,U,const U*);
void mutate(U *p,U m){*p=(*p^m)*0x100000001b3UL;}
int main(void){
  unsigned short a[100];U r=23;
  for(unsigned k=0;k<256;k++){
    for(unsigned j=0;j<100;j++){r=r*6364136223846793005UL+1;a[j]=(unsigned short)(r>>23);}
    U other=(r>>17)+k;
    for(unsigned i=0;i<72;i++)r^=dispatch(i,(i+k)%100,a,r,&other);
  }
  printf("%016lx\\n",r);return 0;
}
"""

with tempfile.TemporaryDirectory() as td:
    d = pathlib.Path(td)
    def run(*cmd):
        return sp.check_output(cmd,cwd=d,text=True,stderr=sp.PIPE)
    (d/'h.c').write_text(harness)
    run(host,'-O2','-c','h.c','-o','h.o')
    for indirect in (False,True):
        (d/'k.c').write_text(generate(indirect))
        run(host,'-O2','k.c','h.o','-o','ref')
        want=run('./ref')
        for flags,active in [(('-O2',),True), (('-O3',),True), (('-O3','-g'),True),
                            (('-O2','--no-air-c-large-dispatch'),False),
                            (('-O3','--no-air-c-large-dispatch'),False),
                            (('-O2','-g','-fno-omit-frame-pointer'),True),
                            (('-O2','--air-c-large-dispatch'),True),
                            (('-O3','-fasynchronous-unwind-tables'),False),
                            (('-O3','--no-air-c-scoped-mem2reg'),False)]:
            run(cc,*flags,'-fverbose-asm','-S','k.c','-o','k.s')
            asm=(d/'k.s').read_text()
            # On this small fixture the existing non-debug scoped planner already
            # claims these scalars; optimized -g exercises the new planner alone.
            fast='AIR large dispatch slots dispatch:' in asm
            assert not fast or active,(indirect,flags)
            if '-g' in flags: assert fast,(indirect,flags)
            assert ('AIR dispatch packed words dispatch:' in asm)==active,(indirect,flags)
            run(host,'k.s','h.o','-o','run')
            assert run('./run')==want,(indirect,flags)
        # Large -g functions retain line IDs while the virtual slot solver
        # handles the finite indirect target set, loops and ambiguous joins.
        for flags,enabled in [((),True),(('--no-air-global-ssa',),False),
                              (('--no-air-indirect-ssa',),not indirect)]:
            run(cc,'-O3','-g',*flags,'-fverbose-asm','-S','k.c','-o','k.s')
            asm=(d/'k.s').read_text()
            match=re.search(r'# AIR SSA dispatch: slots=(\d+)',asm)
            assert bool(match and int(match.group(1)))==enabled,(indirect,flags,match)
            run(host,'-g','k.s','h.o','-o','run')
            assert run('./run')==want,(indirect,flags)
            assert 'k.c' in run('readelf','--debug-dump=decodedline','run')
        print(('computed goto' if indirect else 'switch'),want.strip(),flush=True)

        # A caller can reorder every legal target; the value live on those
        # dynamic edges still needs one stable home. Handler-local joins
        # can use ordinary SSA/parallel edge transfers.
        source=generate(indirect).replace('static void *const labels[]','static void *labels[]')
        source=source.replace('; goto *labels[op%', '; permute(labels,op,seed); goto *labels[op%',1)
        source='extern void permute(void **,unsigned,unsigned long);\n'+source
        source=source.replace('st=(st^','if ((st^lo)&1) hi=(hi^op)+3; else hi+=(lo^op); st=(st^')
        driver=harness+f"""\nvoid permute(void **t, unsigned a,unsigned long s){{
            a%={N}; unsigned b=(unsigned)(s%{N}); void *v=t[a];t[a]=t[b];t[b]=v;
        }}\n"""
        (d/'h.c').write_text(driver);(d/'k.c').write_text(source)
        run(host,'-O2','-c','h.c','-o','h.o')
        run(host,'-O2','k.c','h.o','-o','ref'); expected=run('./ref')
        env=dict(os.environ,AIR_CROSS_SSA_TRACE='1',AIR_ALLOC_VERIFY='1')
        flags=('-O3','-g','--air-cross-ssa','--air-cross-alloc')
        result=sp.run((cc,*flags,'-fverbose-asm','-S','k.c','-o','k.s'),
                      cwd=d,env=env,check=True,capture_output=True,text=True)
        assert 'cross-alloc dispatch allocated=1' in result.stderr,result.stderr[-700:]
        run(host,'-g','k.s','h.o','-o','run')
        assert run('./run')==expected,(indirect,'mutable labels and phis')
        result=sp.run((cc,*flags,'-fasynchronous-unwind-tables','-fverbose-asm','-S','k.c','-o','k_cfi.s'),
                      cwd=d,env=env,check=True,capture_output=True,text=True)
        if indirect:
            # Computed-goto large dispatch remains off under async-unwind.
            assert 'cross-alloc dispatch allocated=1' not in result.stderr
        else:
            # Direct switch dispatch now activates x64ra even under CFI unwind tables.
            assert 'cross-alloc dispatch allocated=1' in result.stderr,result.stderr[-700:]
            assert '.cfi_startproc' in (d/'k_cfi.s').read_text()
            run(host,'-g','k_cfi.s','h.o','-o','run_cfi')
            assert run('./run_cfi')==expected,(indirect,'cfi switch')
        # Restore the common harness for the next positive/negative mode.
        (d/'h.c').write_text(harness);run(host,'-O2','-c','h.c','-o','h.o')

        if indirect:
            # SROA splits independent fields, not copies or pointer escapes;
            # LICM has a real, unique preheader for a purely integer expression.
            src=generate(True).replace('U st,escaped=seed+7;',
                'U st,escaped=seed+7; struct {U x,y;} state; state.x=seed; state.y=seed+9;')
            src=src.replace('op=(unsigned)(st+escaped+hi);',
                'state.x^=(lo+seed)*(seed|3);state.y+=hi^state.x;'
                'st+=state.y*7+(seed+11)*(seed^3);op=(unsigned)(st+escaped+hi);')
            for escape in (False,True):
                body=src if not escape else src.replace('state.y+=hi^state.x;',
                    'state.y+=hi^state.x;mutate(&state.x,hi);')
                (d/'k.c').write_text(body);run(host,'-O0','k.c','h.o','-o','ref')
                rs=sp.run((cc,'-O3','-g','-fno-omit-frame-pointer','--air-c-large-dispatch',
                    '-fverbose-asm','-S','k.c','-o','k.s'),cwd=d,
                    env=dict(os.environ,AIR_SROA_TRACE='1'),capture_output=True,check=True,text=True)
                asm=(d/'k.s').read_text()
                assert ('AIR_SROA_TRACE locals_split=1 slices_created=2' in rs.stderr)==(not escape),rs.stderr
                if not escape:assert re.search(r'AIR LICM dispatch: hoists=[1-9]',asm)
                run(host,'k.s','h.o','-o','run');assert run('./run')==run('./ref')


# Cross the old 65,536-value sparse admission and the whole-function
# allocator threshold. A thousand mutable-state handlers are deliberately
# not optimized to a single jump. Keep runtime checks short.
N=1000
with tempfile.TemporaryDirectory() as td:
    d=pathlib.Path(td)
    (d/'h.c').write_text(harness.replace('i<72','i<1000').replace('k<256','k<4'))
    run(host,'-O2','-c','h.c','-o','h.o')
    for indirect in (False,True):
        (d/'k.c').write_text(generate(indirect))
        run(cc,'-O3','-g','-fverbose-asm','-S','k.c','-o','k.s')
        asm=(d/'k.s').read_text()
        size=re.search(r'# AIR dispatch CFG dispatch: blocks=(\d+) values=(\d+) vars=(\d+) marks=(\d+)',asm)
        assert size and int(size[1])>4096 and int(size[2])>65536,(indirect,size)
        assert int(size[4])==(N if indirect else 0)
        assert re.search(r'# AIR SSA dispatch: slots=[1-9]',asm)
        run(host,'-O0','k.c','h.o','-o','ref')
        run(host,'k.s','h.o','-o','run')
        assert run('./run')==run('./ref'),indirect
