"""ELF symbol semantics and executable differential for the in-process parser."""
import os
from pathlib import Path
import subprocess as sp
import tempfile

def run(argv, **kw):
    return sp.run(argv, check=True, **kw)

def main():
    here = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory() as d:
        wd = Path(d)
        # Keep production entry in-process; this test-specific helper supplies stdio.
        (wd/'main.c').write_text('''#include "ias.h"
#include <stdlib.h>
int main(int argc,char **v) {
    char msg[512]; FILE *in=fopen(v[1],"rb"),*out=fopen(v[2],"wb");
    int n=air_ias_assemble(in,out,v[1],argc>3?(unsigned)strtoul(v[3],0,0):0,msg,sizeof msg);
    if(n) fprintf(stderr,"%s\\n",msg);
    return fclose(out)||fclose(in)||n?1:0;
}
''')
        cc = os.environ.get('CC','cc')
        run([cc,'-std=c11','-O2','-Wall','-Wextra','-Werror','-I',here,
             here/'ias.c',here/'ias_cfi.c',here/'ias_dwarf.c',here/'ias_x64.c',
             here/'x64_encode.c',here/'target_aarch64.c',here/'target_rv64.c',
             here/'ias_elf.c',wd/'main.c','-o',wd/'ias'])
        asm=wd/'fixture.s'
        asm.write_text('''.text
.globl f
.type f,@function
f:
    jmp 1f
    .byte 0x0f,0x0b
1:  movl $42,%eax
    ret
.size f,.-f
.globl delta_move
delta_move: mov $0x1E-1,%eax
mov $.Lmove_end-.Lmove_begin,%eax
.Lmove_begin: .byte 0x90,0x90,0x90
.Lmove_end: ret
.weak alias
.set alias,f
.section ".rodata","a",@progbits
.balign 16
.globl info
.type info,@object
info: .quad 1f-info; .ascii "AB;#C"
1: .string "!"
.size info,.-info
.pushsection .data.rel.ro,"aw",@progbits
.globl callback
callback: .quad alias
.popsection
.data
.globl addr
addr: .quad .Lused+1
.Lused: .byte 0,7
.section .note.GNU-stack,"",@progbits
''')
        (wd/'check.c').write_text('''#include <string.h>
#include <stdint.h>
extern int f(void),alias(void),(*callback)(void),delta_move(void);
extern const unsigned char info[],*addr;
int main(void){uint64_t gap;memcpy(&gap,info,8);
return f()!=42||alias()!=42||callback()!=42||delta_move()!=3||gap!=13||memcmp(info+8,"AB;#C!",7)||*addr!=7;}
''')
        for variant in ('gas','ias','keep'):
            obj=wd/(variant+'.o')
            run(['as','--64',asm,'-o',obj] if variant=='gas' else
                 [wd/'ias',asm,obj]+(['1'] if variant=='keep' else []))
            run([cc,wd/'check.c',obj,'-o',wd/'check'])
            run([wd/'check'])
            syms=sp.check_output(['readelf','-Ws',obj],text=True)
            assert (' .Lused' in syms)==(variant=='keep')
            assert ' FUNC ' in next(l for l in syms.splitlines() if l.endswith(' alias'))
        # Unwind across an IAS frame into its C caller, not just a parse test.
        asm.write_text('''.text
.globl ias_bridge
.type ias_bridge,@function
ias_bridge:
.cfi_startproc
pushq %rbp
.cfi_def_cfa_offset 16
.cfi_offset %rbp,-16
movq %rsp,%rbp
.cfi_def_cfa_register %rbp
call inspect_frames
popq %rbp
.cfi_restore %rbp
.cfi_def_cfa %rsp,8
ret
.cfi_endproc
.size ias_bridge,.-ias_bridge
.section .note.GNU-stack,"",@progbits
''')
        (wd/'unwind.c').write_text('''#include <unwind.h>
#include <stdint.h>
extern int ias_bridge(void);
static unsigned mask;
static _Unwind_Reason_Code visit(struct _Unwind_Context *c, void *unused) {
  (void)unused;
  uintptr_t fn=(uintptr_t)_Unwind_GetRegionStart(c);
  extern int invoke_bridge(void);
  if(fn==(uintptr_t)ias_bridge)mask|=1;
  if(fn==(uintptr_t)invoke_bridge)mask|=2;
  return _URC_NO_REASON;
}
int inspect_frames(void){_Unwind_Backtrace(visit,0);return mask;}
__attribute__((noinline)) int invoke_bridge(void){return ias_bridge()+1;}
int main(void){return invoke_bridge()!=4;}
''')
        for variant in ('gas','ias'):
            obj=wd/(variant+'.o')
            run(['as','--64',asm,'-o',obj] if variant=='gas' else [wd/'ias',asm,obj])
            run([cc,'-O1','-fasynchronous-unwind-tables',wd/'unwind.c',obj,'-o',wd/'check'])
            run([wd/'check'])
        # Link two IAS objects to exercise relocations between debug sections as
        # well as DW_LNE_set_address fixups. Text-only decoded rows are not enough:
        # addr2line finds each unit through its compilation-unit DIE.
        objects=[]
        for fn, row in [('first',17),('second',43)]:
            obj=wd/(fn+'.o')
            asm.write_text(f'.file 1 "/src/{fn}.c"\n.text\n.globl {fn}\n.type {fn},@function\n'
                           f'{fn}:\n.loc 1 {row} 7 view -0\n.byte 0xc3\n.size {fn},.-{fn}\n'
                           '.section .note.GNU-stack,"",@progbits\n')
            run([wd/'ias',asm,obj]); objects.append(obj)
        (wd/'entry.c').write_text('int main(void){return 0;}')
        exe=wd/'debug'
        run([cc,wd/'entry.c',*objects,'-o',exe])
        syms=sp.check_output(['nm','-n',exe],text=True).splitlines()
        for fn, row in [('first',17),('second',43)]:
            pc=next(l.split()[0] for l in syms if l.endswith(' T '+fn))
            loc=sp.check_output(['addr2line','-e',exe,pc],text=True).strip()
            assert loc==f'/src/{fn}.c:{row}',loc
        # Final output knows the compiler literal, while the verifier's
        # measurement copy intentionally omits the surrounding TU definitions.
        side = '''.text
661: .byte 41
662: .byte 42
.pushsection __side,"a",@progbits
663: .long 661b-663b,.Lc23_string.7-663b
.popsection
.globl delta
delta: .byte 662b-661b
.set duplicate, delta
.set duplicate, delta
.set replaced, delta
.globl replaced
replaced: .byte 19
.set _hidden, replaced
.section .note.GNU-stack,"",@progbits
'''
        (wd/'side.c').write_text('''extern unsigned char delta, replaced;
extern unsigned char __start___side[];
int main(void){ const int *entry=(const int *)__start___side;
return delta!=1||replaced!=19||
       *(__start___side+entry[0])!=41||*(__start___side+entry[1])!='A';}
''')
        asm.write_text(side)
        obj=wd/'measure.o'
        for variant in ('gas','ias'):
            run(['as','--64',asm,'-o',obj] if variant=='gas' else [wd/'ias',asm,obj,'2'])
            rel=sp.check_output(['readelf','-Wr',obj],text=True)
            assert 'R_X86_64_PC32' in rel and '.Lc23_string.7 + 4' in rel, rel
        result=sp.run([wd/'ias',asm,obj],capture_output=True)
        assert result.returncode and not obj.stat().st_size
        asm.write_text('.section .rodata\n.Lc23_string.7: .asciz "A string"\n'+side)
        for variant in ('gas','ias'):
            run(['as','--64',asm,'-o',obj] if variant=='gas' else [wd/'ias',asm,obj])
            run([cc,wd/'side.c',obj,'-o',wd/'check']); run([wd/'check'])
        for bad in (side.replace('.Lc23_string.7', '.Lc23_string.bad'), side.replace('.Lc23_string.7', '777f'),
                    side.replace('__side,"a"', '__side,"ax"'), side.replace('.long', '.quad'),
                    side.replace('.pushsection __side,"a",@progbits', '.text').replace('.popsection','')):
            asm.write_text(bad)
            result=sp.run([wd/'ias',asm,obj,'2'],capture_output=True)
            assert result.returncode and not obj.stat().st_size, bad
        # .L is just a spelling convention if the author explicitly exports it.
        (wd/'host.c').write_text('''extern int exported(void) asm(".Lexported");
extern int check_weak(void);
int main(void){return exported()!=17||check_weak()!=29;}
''')
        for variant in ('gas','ias'):
            objects=[]
            for unit, src in enumerate((
                '.text\n.globl .Lexported\n.Lexported: mov $17,%eax; ret\n'
                '.weak .Lshared\n.Lshared: mov $29,%eax; ret\n',
                '.text\n.globl check_weak\n.weak .Lshared\n'
                'check_weak: jmp .Lshared\n'
            )):
                asm.write_text(src+'.section .note.GNU-stack,"",@progbits\n')
                obj=wd/(f'export-{unit}.o');objects.append(obj)
                run(['as','--64',asm,'-o',obj] if variant=='gas' else [wd/'ias',asm,obj])
            run([cc,wd/'host.c',*objects,'-o',wd/'check']);run([wd/'check'])
        asm.write_text('.text\nnop\nlea .Lto(%rip),%eax\nlea .(%rip),%ecx\nsub %ecx,%eax\n'
                       '.Lto: jmp .+6\n.long 123\nmov .-4(%rip),%eax\n')
        snapshots=[]
        for variant in ('gas','ias'):
            obj=wd/'dot.o'
            run(['as','--64',asm,'-o',obj] if variant=='gas' else [wd/'ias',asm,obj])
            assert 'no relocations' in sp.check_output(['readelf','-Wr',obj],text=True)
            data=wd/'dot.bin'
            run(['objcopy','-O','binary','--only-section=.text',obj,data]); snapshots.append(data.read_bytes())
        assert snapshots[0]==snapshots[1]
        # GAS treats even explicitly OBJECT/FUNC symbols in TLS storage as TLS.
        asm.write_text('.section .tdata,"awT",@progbits\n.balign 4\n.globl cell, typed, inferred_alias\n'
                       'cell: .long 71\n.type typed,@object\ntyped: .long 23\n.set inferred_alias,cell\n'
                       '.section .note.GNU-stack,"",@progbits\n')
        (wd/'tls.c').write_text('''extern _Thread_local int cell,typed,inferred_alias;
int main(void){return cell!=71||typed!=23||inferred_alias!=71;}
''')
        for variant in ('gas','ias'):
            obj=wd/'tls.o'
            run(['as','--64',asm,'-o',obj] if variant=='gas' else [wd/'ias',asm,obj])
            syms=sp.check_output(['readelf','-Ws',obj],text=True).splitlines()
            for nm in ('cell','typed','inferred_alias'):
                assert ' TLS ' in next(l for l in syms if l.endswith(' '+nm))
            run([cc,wd/'tls.c',obj,'-o',wd/'check']);run([wd/'check'])
        asm.write_text('.weak missing_alias\n.set missing_alias,unmeasured_target\n')
        for variant in ('gas','ias'):
            obj=wd/'dead.o'
            run(['as','--64',asm,'-o',obj] if variant=='gas' else [wd/'ias',asm,obj])
            syms=sp.check_output(['readelf','-Ws',obj],text=True)
            assert 'missing_alias' not in syms
            assert 'GLOBAL' in next(l for l in syms.splitlines() if l.endswith(' unmeasured_target'))
        # A referenced alias of an undefined target is redirected to it.
        asm.write_text('.set ext_alias,external_target\n.quad ext_alias\n')
        for variant in ('gas','ias'):
            obj=wd/'extalias.o'
            run(['as','--64',asm,'-o',obj] if variant=='gas' else [wd/'ias',asm,obj])
            rel=sp.check_output(['readelf','-Wr',obj],text=True)
            assert 'external_target' in rel and 'ext_alias' not in rel
        for src in ('.foo\n','.byte 8junk','.bss\n.byte 1','q:q:', 'jmp 1f',
                    '.cfi_startproc', '.ascii "oops', '.set a,b\n.set b,a',
                    '.reloc ., R_X86_64_PC32, f-4\n.byte 0', '.byte 0,;', '.file 1 "xx"\n.loc 1 4 5 view 2', '.loc 2 3 4 view -0',
                    '.text\nx: mov $y-x,%eax\n.data\ny: .quad 0',
                    '.set al,.Lmissing'):
            asm.write_text(src)
            obj=wd/'bad.o'
            proc=sp.run([wd/'ias',asm,obj],capture_output=True)
            assert proc.returncode and not obj.stat().st_size and bytes(str(asm),'ascii') in proc.stderr, src
        print('IAS parser: GNU-as oracle, PIE, aliases, local labels, keep-locals, section differences, unwind across IAS frame, two-unit addr2line, side-section relocation, 21 rejection cases OK')
if __name__=='__main__':
    main()
