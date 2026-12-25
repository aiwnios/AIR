#!/usr/bin/env python3
"""Source UB marker distinct from real trap, legacy bytes and conservative fallback."""
import pathlib,subprocess as sp,sys,tempfile,shutil,re,resource
cc=pathlib.Path(sys.argv[1]).resolve()
resource.setrlimit(resource.RLIMIT_CORE,(0,0))
def run(cmd,**kw):
    return sp.run([str(x) for x in cmd],check=True,capture_output=True,**kw)
with tempfile.TemporaryDirectory(prefix="air-source-unreachable-") as t:
    d=pathlib.Path(t)
    f=d/'test.c'
    f.write_text('''volatile unsigned seen;
unsigned assumed(unsigned x){if(x>9)__builtin_unreachable();return x+1;}
unsigned trapped(unsigned x){if(x>9){seen=x;__builtin_trap();}return x+2;}
unsigned pure_trap(unsigned x){if(x>9)__builtin_trap();return x+2;}
unsigned zero(unsigned n){for(unsigned i=0;i<n;++i){if(i>9)__builtin_trap();seen=i;}return seen;}
unsigned mainlike(unsigned n){return assumed(n)+trapped(n)+zero(0);}
unsigned side_assume(void){if(++seen>9)__builtin_unreachable();return seen;}
''')
    for opt in ('-O0','-O2','-O3'):
        modes={'off':['--no-air-distinct-unreachable'],'on':[],'expliciton':['--no-air-distinct-unreachable','--air-distinct-unreachable'],'explicitoff':['--air-distinct-unreachable','--no-air-distinct-unreachable']}
        for mode,flags in modes.items():
            cir=d/f'{mode}.cir'
            run([cc,opt,*flags,'--emit-cir',f,'-o',cir])
            text=cir.read_text()
            a=text.split('function @assumed(',1)[1].split('function @trapped(',1)[0]
            b=text.split('function @trapped(',1)[1].split('function @zero(',1)[0]
            assert ('source_unreachable' in a)==(mode in ('on','expliciton')),a
            assert 'source_unreachable' not in b and 'unreachable' in b,b
            run([cc,opt,*flags,'-c',f,'-o',d/f'{mode}.o'])
        assert (d/'off.o').read_bytes()==(d/'explicitoff.o').read_bytes()
        assert (d/'on.o').read_bytes()==(d/'expliciton.o').read_bytes()
        harness=d/'harness.c'
        harness.write_text('''extern unsigned mainlike(unsigned),trapped(unsigned),pure_trap(unsigned),zero(unsigned),side_assume(void);
int main(int argc,char **argv){if(argc>2)return pure_trap(10);if(argc>1)return trapped(10);if(zero(0)!=0)return 9;if(mainlike(3)!=9)return 8;return side_assume()!=1;}
''')
        # Test independent arithmetic and source marker+arithmetic combinations.
        run([cc,opt,'--air-vplan-early-canonicalize','-c',f,'-o',d/'early.o'])
        run([cc,opt,'--air-distinct-unreachable','--air-vplan-early-canonicalize','-c',f,'-o',d/'both.o'])
        for mode in ('off','on','early','both'):
            exe=d/'test'
            run(['cc',harness,d/f'{mode}.o','-o',exe])
            run([exe])
            assert sp.run([str(exe),'trap'],capture_output=True).returncode<0
            if mode in ('on','both'):
                assert sp.run([str(exe),'trap','pure'],capture_output=True).returncode<0
    # Native target emitters keep conservative trap fallback; no target execution claim.
    for target in ('aarch64-linux-gnu','riscv64-linux-gnu'):
        run([cc,f'--target={target}','-ffreestanding','-O2','--air-distinct-unreachable','-S',f,'-o',d/'cross.s'])
    node=shutil.which('node')
    if node:
        js=d/'test.mjs'
        js.write_text('''import fs from 'node:fs';let b=fs.readFileSync(process.argv[2]);
let {instance}=await WebAssembly.instantiate(b,{});let e=instance.exports;
if(e.mainlike(3n)!==9n||e.zero(0n)!==0n) throw Error('valid/zero-trip result');
let trapped=false;try{e.trapped(10n)}catch(x){trapped=x instanceof WebAssembly.RuntimeError}
if(!trapped)throw Error('real trap disappeared');
''')
        for target in ('wasm32-wasi','wasm64-wasi'):
            mod=d/'test.wasm'
            # This target does not yet support volatile AIR memory mode.
            wf=d/'wasm.c';wf.write_text(f.read_text().replace('volatile unsigned seen','unsigned seen'))
            run([cc,f'--target={target}','-ffreestanding','-O2','--air-distinct-unreachable','-S',wf,'-o',mod])
            run([node,js,mod])
    print("DISTINCT_UNREACHABLE_PASS native traps, CIR codes, valid values, explicit-off bytes, cross emit, Wasm:",bool(node))
