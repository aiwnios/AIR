#!/usr/bin/env python3
"""Compare integrated DWARF line mapping with GNU as, including ld -r."""
import ctypes as C
from pathlib import Path
import shutil
import subprocess as sp
import tempfile

SRC = Path(__file__).resolve().parent
PARTS = (".debug_line", ".debug_info", ".debug_abbrev", ".debug_ranges")
class File(C.Structure):
    _fields_ = [('number', C.c_uint32), ('path', C.c_char_p)]
class Line(C.Structure):
    _fields_ = [(name,C.c_uint32) for name in ('section','file','line','column')]+[('address',C.c_uint64)]
class Section(C.Structure):
    _fields_ = [('section', C.c_uint32), ('size', C.c_uint64)]
class Func(C.Structure):
    _fields_ = [('name', C.c_char_p), ('section', C.c_uint32),
                ('external', C.c_uint32), ('address', C.c_uint64),
                ('size', C.c_uint64)]
class Blob(C.Structure):
    _fields_ = [('data', C.POINTER(C.c_ubyte)), ('size', C.c_size_t)]
class Reloc(C.Structure):
    _fields_ = [(name,C.c_uint32) for name in ('src','target','debug','width')]+[
        ('site', C.c_uint64), ('addend',C.c_uint64)]
class Table(C.Structure):
    _fields_ = [('parts', Blob * 4), ('relocs', C.POINTER(Reloc)), ('nrelocs', C.c_size_t)]

def run(*cmd, **kw):
    return sp.run(cmd, check=True, stdout=sp.PIPE, text=True, **kw).stdout

def main():
    with tempfile.TemporaryDirectory() as tmp:
        d=Path(tmp)
        run('cc','-shared','-fPIC','-O2','-Wall','-Wextra','-Werror',
            str(SRC/'ias_dwarf.c'),'-o',str(d/'dwarf.so'))
        lib=C.CDLL(str(d/'dwarf.so'))
        emit=lib.ias_dwarf_lines
        emit.argtypes=[C.POINTER(File),C.c_size_t,C.POINTER(Line),C.c_size_t,
                       C.POINTER(Section),C.c_size_t,C.POINTER(Table),C.c_char_p,C.c_size_t]
        emit_funcs=lib.ias_dwarf_lines_with_funcs
        emit_funcs.argtypes=[C.POINTER(File),C.c_size_t,C.POINTER(Line),C.c_size_t,
                             C.POINTER(Section),C.c_size_t,C.POINTER(Func),C.c_size_t,
                             C.POINTER(Table),C.c_char_p,C.c_size_t]
        dispose=lib.ias_dwarf_dispose
        dispose.argtypes=[C.POINTER(Table)]
        a,b=d/'fixture-a.c',d/'fixture-b.c'
        for f in (a,b): f.write_text('/* mapping fixture */\n'*500)
        drive = d/'main.c'
        drive.write_text('extern int alpha(void), beta(void);'
                         'int main(void){return !(alpha()==42&&beta()==99);}')
        run('cc','-c',drive,'-o',d/'main.o')
        def fixture(suffix):
            # Two section runs, same-address rows, and returning to a section
            # after emitting the other one. Include large signed deltas.
            asm=['.file 1 "'+str(a)+'"','.file 2 "'+str(b)+'"']
            nodbg=[]; rows=[]
            def both(s):
                asm.append(s);nodbg.append(s)
            def loc(section,file,line,col,pc):
                asm.append(f'.loc {file} {line} {col} view -0')
                rows.append(Line(section,file,line,col,pc))
            both(f'.section .text.alpha{suffix},"ax",@progbits')
            both(f'.globl alpha{suffix}\n.type alpha{suffix},@function\nalpha{suffix}:')
            loc(13,1,415,2,0)
            both('.byte 0xb8,42,0,0,0')
            loc(13,2,199,8,5)
            loc(13,1,10,19,5)
            both(f'.section .text.beta{suffix},"ax",@progbits')
            both(f'.globl beta{suffix}\n.type beta{suffix},@function\nbeta{suffix}:')
            loc(6,2,50,5,0)
            both('.byte 0xb8,99,0,0,0,0xc3')
            both(f'.size beta{suffix},.-beta{suffix}')
            both(f'.section .text.alpha{suffix},"ax",@progbits')
            both('.byte 0xc3')
            both(f'.size alpha{suffix},.-alpha{suffix}')
            both('.section .note.GNU-stack,"",@progbits')
            oracle=d/('gas'+suffix+'.o')
            run('as','--64','-o',oracle,input='\n'.join(asm)+'\n')
            files=(File*2)(File(2,str(b).encode()),File(1,str(a).encode()))
            sections=(Section*2)(Section(13,6),Section(6,6))
            get=(Line*len(rows))(*rows)
            out=Table(); error=C.create_string_buffer(180)
            assert emit(files,2,get,len(get),sections,2,C.byref(out),error,180)==0,error.value
            assert out.nrelocs==9,out.nrelocs
            emitted=d/('ias'+suffix+'.o')
            for n,name in enumerate(PARTS):
                payload=out.parts[n]
                nodbg.append(f'.section {name},"",@progbits')
                for i in range(0,payload.size,24):
                    nodbg.append('.byte '+','.join(map(str,payload.data[i:min(i+24,payload.size)])))
                for r in out.relocs[:out.nrelocs]:
                    if r.src!=n: continue
                    target=PARTS[r.target] if r.debug else {
                        13:'.text.alpha'+suffix,6:'.text.beta'+suffix}[r.target]
                    kind='R_X86_64_32' if r.width==4 else 'R_X86_64_64'
                    nodbg.append(f'.reloc {name}+{r.site},{kind},{target}+{r.addend}')
            dispose(C.byref(out))
            run('as','--64','-o',emitted,input='\n'.join(nodbg)+'\n')
            bad = [((Section*2)(Section(13,4),Section(6,6)), get),
                   ((Section*2)(Section(13,6),Section(13,6)),get),
                   (sections,(Line*2)(Line(13,1,1,1,5),Line(13,1,2,1,4))),
                   (sections,(Line*1)(Line(13,3,1,1,1)))]
            for secs, rs in bad:
                assert emit(files,2,rs,len(rs),secs,2,C.byref(out),error,180)==-1
                assert not any(p.size for p in out.parts)
            return oracle,emitted
        first,second = fixture(''),fixture('2')
        for mode,options in [('pie',[]),('nonpie',['-no-pie'])]:
            exe=[]
            for n in range(2):
                merged=d/f'{mode}-{n}.o'
                run('ld','-r',first[n],second[n],'-o',merged)
                path=d/f'{mode}-{n}'
                run('cc',*options,d/'main.o',merged,'-o',path)
                run(path)
                exe.append(path)
            def samples(path):
                syms={row.split()[-1]:int(row.split()[0],16) for row in
                      run('nm','-n',path).splitlines() if row.split()[-1] in ('alpha','beta','alpha2','beta2')}
                pcs=[hex(syms[s]+i) for s in ('alpha','beta','alpha2','beta2') for i in range(6)]
                return run('addr2line','-e',path,*pcs).splitlines(),syms
            oracle,_=samples(exe[0])
            actual,syms=samples(exe[1])
            assert actual==oracle,(actual,oracle)
            assert f'{a}:415' in actual and f'{a}:10' in actual and f'{b}:50' in actual,actual
            if shutil.which('gdb'):
                result=run('gdb','-batch','-ex',f'info line *{syms["alpha"]:#x}',exe[1])
                assert 'Line 415' in result and str(a) in result,result
        # Verify DW_TAG_subprogram emission via ias_dwarf_lines_with_funcs.
        files=(File*1)(File(1,str(a).encode()))
        sections=(Section*1)(Section(0,16))
        rows=(Line*1)(Line(0,1,10,1,0))
        funcs=(Func*2)(Func(b'local_fn',0,0,0,6),Func(b'global_fn',0,1,6,10))
        out=Table(); error=C.create_string_buffer(180)
        assert emit_funcs(files,1,rows,1,sections,1,funcs,2,C.byref(out),error,180)==0,error.value
        sub_asm=['.text','.type local_fn,@function','local_fn:','.byte 0x90,0x90,0x90,0x90,0x90,0xc3',
                 '.globl global_fn','.type global_fn,@function','global_fn:','.fill 9,1,0x90','.byte 0xc3']
        for n,name in enumerate(PARTS):
            payload=out.parts[n]
            sub_asm.append(f'.section {name},"",@progbits')
            for i in range(0,payload.size,24):
                sub_asm.append('.byte '+','.join(map(str,payload.data[i:min(i+24,payload.size)])))
            for r in out.relocs[:out.nrelocs]:
                if r.src!=n: continue
                target=PARTS[r.target] if r.debug else '.text'
                kind='R_X86_64_32' if r.width==4 else 'R_X86_64_64'
                sub_asm.append(f'.reloc {name}+{r.site},{kind},{target}+{r.addend}')
        dispose(C.byref(out))
        sub_obj=d/'subprog.o'
        run('as','--64','-o',sub_obj,input='\n'.join(sub_asm)+'\n')
        info=run('readelf','--debug-dump=info','-W',sub_obj)
        assert 'DW_TAG_subprogram' in info and 'local_fn' in info and 'global_fn' in info,info
        print('GAS addr2line parity at 48 addresses (PIE/non-PIE, ld -r), native runtime, DW_TAG_subprogram, four rejections')
if __name__ == '__main__': main()
