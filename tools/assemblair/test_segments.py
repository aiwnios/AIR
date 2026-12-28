"""Long-mode FS/GS override bytes, fixups, and actual TLS loads."""
import argparse, itertools, shutil, subprocess as sp, tempfile
from pathlib import Path
from header_census import audit, ias, recipes

def main():
    p=argparse.ArgumentParser()
    p.add_argument("--assemblair",type=Path,required=True)
    p.add_argument("--aircc",type=Path)
    opt=p.parse_args()
    tool=opt.assemblair.resolve()
    with tempfile.TemporaryDirectory() as d:
        wd=Path(d); src=wd/"test.s"
        def run(*cmd): return sp.check_output(cmd,cwd=wd,stderr=sp.STDOUT)
        alts=["rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi"]+["r"+str(i) for i in range(8,16)]
        gpr32=["eax","ecx","edx","ebx","esp","ebp","esi","edi"]+["r"+str(i)+"d" for i in range(8,16)]
        # Every legal GPR base/index pair, every SIB scale, signed disp8
        # boundaries, absolute, RIP and address-size overrides.
        rows=set()
        for seg in ("fs","gs"):
            for regs in (alts,gpr32):
                for b,i,scale in itertools.product(regs+[""],regs+[""],(1,2,4,8)):
                    if i==regs[4] or (not i and scale!=1) or not(b or i):continue
                    address="("+(("%"+b) if b else "")+((",%"+i+","+str(scale)) if i else "")+")"
                    rows.add(f"movq %{seg}:128{address},%r10")
                for b,disp in itertools.product(regs,(-2147483648,-129,-128,-1,0,1,127,128,2147483647)):
                    rows.add(f"movq %{seg}:{disp}(%{b}),%r10")
            for n in (0,-1,-2147483648,2147483647):
                for r in ("al","ax","eax","rax","r15"):
                    rows.add(f"mov %{seg}:{n},%{r}")
                rows.add(f"movq %{seg}:{n}(%rip),%r9")
            for stmt in ("movb (%rax),%ah","movb %spl,(%r13)","addq $1,(%r11)","popcntw (%eax),%ax",
                         "movdqu (%rax),%xmm0","vaddps (%eax),%ymm1,%ymm0",
                         "vaddps 8128(%r13),%zmm30,%zmm31{%k4}","vpgatherdd (%r13,%zmm20,4),%zmm31{%k7}",
                         "vpscatterdd %zmm17,508(%r13,%zmm31,8){%k5}"):
                import re
                rows.add(re.sub(r"(?<![\w\d])-?\d*\(",lambda m:"%"+seg+":"+m[0],stmt,count=1))
            for stmt in recipes()[0]:
                if "-64(%r13)" in stmt:rows.add(stmt.replace("-64(%r13)","%"+seg+":-64(%r13)"))
        result=audit(sorted(rows),ias(wd,Path(__file__).resolve().parent),wd)
        assert not result.get("unsupported") and not result.get("different") and not result.get("gas-rejected"), {k:v[:12] for k,v in result.items() if k!="exact"}
        print(f"{len(result['exact'])} GAS-exact placements over base/index/scale, displacements, legacy, SIMD and masks")
        # A representative bulk fixture independently matches LLVM as well.
        literal="""movq %fs:(%r11),%r10
movw %fs:(%eax),%ax
movq %gs:0,%rax
movq %fs:0x80000000,%rax
movq %fs:0xffffffff80000000,%r8
movq %fs:foo,%rax
movabsq %fs:foo,%rax
movabsq %rax,%fs:0x123456789
lock addw $1,%fs:(%rax)
movdqu %fs:(%rax),%xmm0
popcntw %fs:(%eax),%ax
vaddps %fs:(%eax),%ymm1,%ymm0
vpgatherdd %fs:(%r13,%zmm20,4),%zmm31{%k7}
movq %fs:foo(%eip),%rax
movq %fs:foo(%eax),%rax
vshufps $3,%fs:foo+9(%rip),%zmm30,%zmm31
movq %fs:tls@TPOFF,%rax
"""
        src.write_text(literal)
        run("as",src,"-o","ref.o")
        run(tool,"att",src,"--gas","-o","native.o")
        def section(obj):
            run("objcopy","-O","binary","-j",".text",obj,"section")
            return (wd/"section").read_bytes()
        def rel(obj):
            return [tuple(line.split()[i] for i in (0,2,4,5,6)) for line in run("readelf","-rW",obj).decode().splitlines() if "R_X86_64_" in line]
        assert section("native.o")==section("ref.o")
        assert rel("native.o")==rel("ref.o")
        if shutil.which("llvm-mc"):
            run("llvm-mc","-triple=x86_64","-filetype=obj",src,"-o","llvm.o")
            assert section("native.o")==section("llvm.o")
            # GAS uses unsigned R_X86_64_32 for an addr32 based
            # displacement; LLVM currently emits signed R_X86_64_32S.
            # The address is zero-extended, so retain GAS semantics.
            alt=rel("llvm.o");ref=rel("native.o")
            assert len(alt)==len(ref)
            for x,y in zip(alt,ref):
                assert x==y or (y[1]=="R_X86_64_32" and x==y[:1]+("R_X86_64_32S",)+y[2:]),(x,y)
        if opt.aircc:
            run(opt.aircc.resolve(),"-fintegrated-as","--air-as=/bin/false","-c",src,"-o","cc.o")
            assert section("cc.o")==section("ref.o") and rel("cc.o")==rel("ref.o")
        src.write_text("""fs rep movsw
fs movsl
gs rep lodsb
movsb %fs:(%rsi),%es:(%rdi)
addr32 fs rep movsb
addr32 movq %fs:foo,%rax
addr32 movq %fs:0xffffffff,%r10
fs movq (%rax),%rcx
gs movq 0,%rax
fs addr32 movq 0,%rax
fs vaddps (%r13),%ymm1,%ymm0
fs lock addq $1,(%rax)
lock fs addw $1,(%rax)
""")
        run("as",src,"-o","ref.o")
        run(tool,"att",src,"--gas","-o","native.o")
        assert section("native.o")==section("ref.o") and rel("native.o")==rel("ref.o")
        for a,b in (("movq %fs:(%r11),%r10","mov r10,fs:[r11]"),
                    ("movw %gs:7(%eax),%ax","mov ax,gs:[eax+7]"),
                    ("movq %fs:0,%rax","mov rax,fs:[0]"),
                    ("vaddps %gs:64(%r13),%zmm30,%zmm31{%k7}","vaddps zmm31{k7},zmm30,gs:[r13+64]")):
            assert run(tool,"att",a)==run(tool,"holyc",b),(a,b)
        bad=["movq %fs:%rax,%r10","movq %fs:%gs:(%rax),%rax","movq %fs:(%rax,%ecx,4),%rax",
             "movq %fs:(%eax,%rcx,4),%rax","movq %fs:(%rax,%rsp,4),%rax","movq %fs:0x80000000,%r8",
             "movq %fs:foo@TPOFF(%rip),%rax","movq %fs:(%rax),%gs:(%rax)",
             "movb %fs:(%r13),%ah","lock movq %fs:(%rax),%rcx",
             "lock addq %fs:(%rax),%rcx","fs rep stosb","addr32 movq %fs:(%rax),%rcx",
             "movsb %fs:(%rax),%es:(%rdi)","addr32 movq %fs:0x100000000,%r8"]
        for stmt in bad:
            src.write_text(stmt+"\n")
            assert sp.run([tool,"att",src,"--gas","-o","bad.o"],cwd=wd,capture_output=True).returncode,stmt
        # Never change the process's FS base. The linker resolves a real
        # local-exec TLS offset; a GPR offset from thread pointer exercises
        # the same register-addressed form CPython uses.
        src.write_text(""".text
.globl test_tls
test_tls:
 movq %fs:tls@TPOFF,%rax
 ret
.globl test_reg
test_reg:
 movq %fs:(%rdi),%rax
 ret
.section .note.GNU-stack,"",@progbits
""")
        (wd/"test.c").write_text("""
#include <stdint.h>
_Thread_local uint64_t tls = UINT64_C(0x1234567887654321);
extern uint64_t test_tls(void),test_reg(uintptr_t);
int main(void){
   uintptr_t off=(uintptr_t)&tls-(uintptr_t)__builtin_thread_pointer();
   for(uint64_t i=0;i<65536;i++){tls^=i;if(test_tls()!=tls||test_reg(off)!=tls)return 1;}
   return 0;
}
""")
        run(tool,"att",src,"--gas","-o","native.o")
        run("cc","test.c","native.o","-o","test")
        run("./test")
        print("GAS/LLVM, relocation table, raw dialects, 15 negative shapes, 65,536 actual TLS values passed")
if __name__=="__main__":main()
