#!/usr/bin/env python3
"""Compare the residual AT&T encoder to GAS. Requires x86-64 ELF host tools."""
import ctypes as C
from pathlib import Path
import struct
import subprocess as sp
import tempfile

SRC = Path(__file__).resolve().parent
class Insn(C.Structure):
    _fields_ = [('bytes', C.c_ubyte * 15), ('size', C.c_uint),
                ('fixup_kind', C.c_int), ('reloc_offset', C.c_uint),
                ('addend', C.c_longlong), ('symbol', C.c_char * 256)]

def run(*cmd, **kw):
    return sp.run(cmd, check=True, **kw)

def fields(path):
    """ELF64 section name -> (type, file offset, size, link, entry size)."""
    data = path.read_bytes()
    off = struct.unpack_from('<Q', data, 40)[0]
    stride, count, names = struct.unpack_from('<HHH', data, 58)
    hdr = [struct.unpack_from('<IIQQQQIIQQ', data, off + n*stride) for n in range(count)]
    def string(table, x):
        a = table[4]+x
        return data[a:data.index(b'\0', a)].decode()
    text = next((h for h in hdr if string(hdr[names], h[0]) == '.text'))
    payload = data[text[4]:text[4]+text[5]]
    rel = next((h for h in hdr if string(hdr[names], h[0]) == '.rela.text'), None)
    if rel is None:
        return payload, []
    sym = hdr[rel[6]]
    rows = []
    for i in range(rel[4], rel[4]+rel[5], rel[9]):
        site, info, addend = struct.unpack_from('<QQq', data, i)
        idx = struct.unpack_from('<I', data, sym[4]+(info>>32)*sym[9])[0]
        rows.append((site, info & 0xffffffff, addend, string(hdr[sym[6]], idx)))
    return payload, rows

def main():
    with tempfile.TemporaryDirectory() as tmp:
        d=Path(tmp)
        run('cc','-std=c17','-Wall','-Wextra','-Werror','-shared','-fPIC','-O2',
            str(SRC/'ias_x64.c'),str(SRC/'x64_encode.c'),'-o',str(d/'enc.so'))
        enc=C.CDLL(str(d/'enc.so')).air_ias_x64_encode
        enc.argtypes=[C.c_char_p,C.POINTER(Insn)]
        def emit(s):
            x=Insn()
            assert enc(s.encode(),C.byref(x)) == 1, s
            # Reference ELF maps the target's PC32/PLT32/absolute-S32 kinds.
            fix=[] if not x.fixup_kind else [(x.reloc_offset,{1:2,2:4,3:11}[x.fixup_kind],x.addend,x.symbol.decode())]
            return bytes(x.bytes[:x.size]),fix
        corpus = """
ret; retq; leave; nop; pause; ud2; endbr64; cld; std; pushfq; popfq; cltq; cqto; cltd;
fldz; fld1; fchs; faddp; fmulp; fsubrp; fdivrp; faddp %st,%st(1); fsubrp %st,%st(1);
fucomip %st(1),%st; fstp %st(0); fldt ext+5(%rip); fildq 8(%rsp); fstps (%r13);
flds (%rdi); fldl (%rsp); fstpt (%rdi); fstpl 0(%rbp); fistpq 8(%rsp); fldcw 10(%rsp);
fnstcw 8(%rsp); movss %xmm0,(%rsp); movsd 24(%rsp),%xmm8; movaps %xmm9,256(%r12);
movups %xmm10,%xmm12; vmovdqa64 %zmm4,%zmm9; movsbq %sil,%r10; movzwq 8(%r13),%r11; movslq %eax,%r13;
movzwl 8(%rsi),%r8d; movzbl %al,%eax; setne %al; setp %dl; setnp %r11b; setnz 21(%rsp);
push %r13; pop %r10; pushq 8(%r9); popq (%rsp); or %rdx,%rax; or $0x0c00,%eax;
movabs $0x8000000000000000,%rdx; movq $0x80000000,%rax; movl $0x80000000,%r8d;
movq $-1,12(%rdi); movw %ax,10(%rsp); movb %dil,%al; movb %al,%spl; mov (%rsi),%rax;
mov $1,%r8d; test %rdx,%rdx; test $32768,%r8d; cmp $127,%ecx; sub $16383,%ecx;
sbb $0,%rdx; neg %ecx; shr %cl,%rax; shl %cl,%rax; shld %cl,%rax,%rdx;
sarq $3,ext+7(%rip); shl $1,%al; imul %r8,%rdx; divq (%rax);
lea ext+12(%rip),%r11; movl $77,ext-8(%rip); call ext@PLT; jmp ext; jne ext;
call *%r10; jmp *16(%r9); movq %r11,(,%r12,8); leaq -237(%r13,%r12,8),%rax;
xchgq %r10,%rax; xchgq %rax,%r10; xchgq %rax,%rax; xchgl %eax,%eax; xchgw %ax,%ax;
xchgw %ax,%r8w; xchgl %eax,%r8d; xchgb %al,%al; xchgb %al,%cl; xchgb %cl,%al;
xchgq %r10,%rbx; xchgq %rbx,%r10; xchgq (%rax),%rcx; xchgq %rcx,(%rax);
xchgq ext(%rip),%r9; xchgb %bpl,8(%r13); xchgq %r8,%r8; xchg %ah,%al;
xchgb (%rbp),%dh; xchgb %ch,%bh; xchgb %spl,%al;
rep; repne; rep movsl; repne scasb; lodsb; stosb; movsw; movsb; rep movsq;
dec %rdi; incb %spl; incl ext+3(%rip); decw 8(%r9,%rcx,2);
btsl $20,(%rax); btrl %ecx,8(%r12); btw %r9w,%r10w; btcq $63,%r8;
bsrq 8(%rsp),%r11; bsfl %ecx,%edx; jmp .+6; jnz .-20; call .+57; jmp .+307;
bswap %eax; bswap %r10d; bswapl %edx; bswap %rax; bswap %r15; bswapq %r9;
cpuid; rdtsc; rdtscp; xgetbv; emms; lfence; mfence; sfence;
xaddb %al,(%rdi); xaddw %ax,8(%rsi); xaddl %ecx,%edx; xaddq %r8,16(%r12); xadd %r9,(%rax);
popcntl %ecx,%eax; popcntq 8(%r12),%r11; popcntw (%rsi),%dx;
tzcntl %r8d,%r9d; tzcntq %rax,%rbx; lzcntl (%rdi),%ecx; lzcntq %r14,%r15;
mov %eax,ext(%rbp); mov ext+31(%r12,%rcx,8),%r13; mov ext-11(,%r12,2),%eax; movl $9,ext+4(%r8)
"""
        lines = [s.strip() for s in corpus.split(';') if s.strip()]
        # Keep many displacements, widths and SIB/REX combinations in one gas call.
        for disp in ['-129','-128','-1','0','1','127','128','8192']:
            for addr in ['(%rbp)','(%r12)','(%r13,%r12,1)','(%r10,%rcx,4)','(,%r12,8)']:
                for suffix,reg in [('b','%r9b'),('w','%r10w'),('l','%r11d'),('q','%r12')]:
                    lines.append('mov'+suffix+' '+disp+addr+','+reg)
        data = bytearray(); rel = []
        for s in lines:
            part, fx = emit(s)
            for x,t,a,name in fx: rel.append((len(data)+x,t,a,name))
            data.extend(part)
        obj = d/'gas.o'
        run('as','--64','-o',obj,input=('\n'.join(lines)+'\n').encode())
        expected, oracle = fields(obj)
        if data != expected:
            for s in lines:
                run('as','--64','-o',obj,input=(s+'\n').encode())
                assert emit(s)[0] == fields(obj)[0], (s,emit(s)[0].hex(),fields(obj)[0].hex())
        assert sorted(rel) == sorted(oracle), (rel,oracle)
        # GAS reserves disp32 for forward absolute symbols, even when a
        # known literal would fit disp8. Patch the field the way IAS does.
        insn='mov %eax,.Lslot(%rbp)'
        body,fixups=emit(insn)
        assert fixups==[(2,11,0,'.Lslot')],fixups
        fixed=bytearray(body)
        struct.pack_into('<i',fixed,fixups[0][0],-104)
        run('as','--64','-o',obj,input=(insn+'\n.set .Lslot,-104\n').encode())
        assert (fixed,[])==fields(obj),(fixed,fields(obj))
        for s in ['movq (%rax),(%rbx)','movb %ah,%r8b','vmovdqa64 %zmm4,%ymm9',
                  'mov %xmm2,%rcx','movq $0x80000000,(%rsp)','andq $0xffffffff,%rdi',
                  'jmp *ext','jne *%rcx','leaq (%rax,%rsp,2),%rax',
                  'movq 0x80000000(%rax),%rcx','ret whatever','movq %r8,%ecx',
                  'xchgw %r9w,%rax', 'xchgq (%rax),(%rbx)', 'xchgb %ah,%spl',
                  'xchgb %ah,8(%r13)', 'xchgb (%rcx,%r9,2),%bh', 'movq %,','call *',
                  'rep mov %rax,%rbx', 'btsb $1,%al', 'mov ext@PLT(%r8),%rax', 'movq (%rsp', 'ret; nop', 'or $7,', 'movq %rax,%r16']:
            x=Insn(); assert enc(s.encode(),C.byref(x))!=1,s
        # Run an ELF function whose instruction payload was produced entirely
        # by this encoder; assembler here only wraps bytes in a test object.
        code=b''.join(emit(s)[0] for s in ['mov %rdi,%r10','xchgq %r10,%rax','add %rsi,%rax',
                            'shl $1,%rax','xor $0x17,%rax','ret'])
        (d/'f.s').write_text('.globl ias_test_fn\n.text\nias_test_fn:\n.byte '+','.join(map(str,code))+
                             '\n.section .note.GNU-stack,"",@progbits\n')
        (d/'t.c').write_text('extern unsigned long ias_test_fn(unsigned long,unsigned long);\n'
                              'int main(void){for(unsigned long i=0;i<257;i++)for(unsigned long j=0;j<251;j++)'
                              'if(ias_test_fn(i,j)!=(((i+j)*2)^0x17))return 1;return 0;}\n')
        run('cc',d/'t.c',d/'f.s','-o',d/'check')
        run(d/'check')
        print(f'{len(lines)} instructions match GNU as, {len(rel)} RELA entries match; 64,507 native results match')
if __name__ == '__main__': main()
