"""Both text dialects and the full ELF IAS must agree with GNU as."""
from pathlib import Path
import argparse, itertools, subprocess as sp, tempfile

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--assemblair", type=Path, required=True)
    opt=parser.parse_args()
    tool=opt.assemblair.resolve()
    rows=[]
    def add(op,*pairs):
        rows.append((op+" "+",".join(a for a,h in pairs),
                     op.upper()+" "+",".join(h for a,h in pairs[::-1])))
    def k(n): return ("%k"+str(n),"K"+str(n))
    for j,w in enumerate("bwdq"):
        for x,y,z in itertools.product((0,3,7),repeat=3):
            for op in ("kadd","kand","kandn","kor","kxor","kxnor"):
                add(op+w,k(x),k(y),k(z))
            if j<3: add("kunpck"+w+"wdq"[j],k(x),k(y),k(z))
        for x,y in itertools.product(range(8),repeat=2):
            for op in ("kmov","knot","ktest","kortest"): add(op+w,k(x),k(y))
            for op in ("kshiftl","kshiftr"):
                for amt in (0,1,7,128,255):
                    add(op+w,("$"+str(amt),str(amt)),k(x),k(y))
        for x in range(8):
            for reg in (("rax","r9","r15") if j==3 else ("eax","r9d","r15d")):
                add("kmov"+w,("%"+reg,reg.upper()),k(x))
                add("kmov"+w,k(x),("%"+reg,reg.upper()))
            for rm in (("(%r13)","[R13]"),("-200(%r13,%r12,8)","[R13+R12*8-200]")):
                add("kmov"+w,rm,k(x))
                add("kmov"+w,k(x),rm)
    with tempfile.TemporaryDirectory() as d:
        wd=Path(d)
        at=wd/"att.s"; hc=wd/"hc.s"
        at.write_text("\n".join(x[0] for x in rows)+"\n")
        hc.write_text("\n".join(x[1] for x in rows)+"\n")
        def run(*cmd): sp.run(cmd,check=True,cwd=wd)
        def binary(obj,dst): run("objcopy","-O","binary","-j",".text",obj,dst)
        run("as","--64",at,"-o","gas.o"); binary("gas.o","gold")
        run(tool,"att",at,"-o","att");run(tool,"holyc",hc,"-o","hc")
        run(tool,"att",at,"--gas","-o","ias.o");binary("ias.o","ias")
        for path in ("att","hc","ias"):
            assert (wd/path).read_bytes()==(wd/"gold").read_bytes(), path
        # These forms cannot be covered by repeating xmm0/ymm0/zmm0.
        # Exercise EVEX register bit 4 separately in each operand field,
        # VSIB's V' high index, compressed disp8*N and a non-divisible disp.
        at.write_text("""vpgatherdd (%r13,%zmm20,4),%zmm31{%k7}
vpscatterdd %zmm17,508(%r13,%zmm31,8){%k5}
vfmaddcph %zmm31,%zmm30,%zmm29
vcvtph2psx 254(%r9),%xmm22{%k4}{z}
vpternlogd $228,8128(%r13),%zmm30,%zmm31{%k7}
""")
        run("as","--64",at,"-o","high-ref.o");binary("high-ref.o","high-ref")
        run(tool,"att",at,"-o","high-att")
        run(tool,"att",at,"--gas","-o","high-ias.o");binary("high-ias.o","high-ias")
        assert (wd/"high-att").read_bytes()==(wd/"high-ias").read_bytes()==(wd/"high-ref").read_bytes()
        for bad in ["kmovq %eax,%k1","kmovd %rax,%k1","kmovb %al,%k1","kandw %k1,%k8,%k2",
                    "kxorw (%rax),%k1,%k2","kmovw %eax,%ecx","knotq %k2,%k1{%k4}",
                    "kshiftrd $256,%k2,%k3","kunpckqq %k0,%k1,%k2","addq %k2,%rax",
                    "vcvtph2psx %ymm2,%xmm22","vfmaddcph %xmm1,%ymm2,%zmm3",
                    "vpscatterdd %zmm1,(%rbx,%zmm2,4){%k5}{z}",
                    "vpgatherdd (%rax,%rax,8),%zmm1{%k4}","vpgatherdd (%r10,%zmm2,4),%zmm0"]:
            at.write_text(bad+"\n")
            for cmd in ([tool,"att",bad],[tool,"att",at,"--gas","-o","bad.o"]):
                assert sp.run(cmd,cwd=wd,capture_output=True).returncode, bad
        at.write_text("kmovq foo+12(%rip),%k7\nkmovq %k3,bar(%rip)\n")
        for command in (["as","--64",at,"-o","ext.o"],[tool,"att",at,"--gas","-o","ext.o"]):
            run(*command)
            rel=sp.check_output(["readelf","-rW","ext.o"],cwd=wd,text=True)
            assert "foo + 8" in rel and "bar - 4" in rel, rel
        # Symbolic base displacements must not use disp8*N, even with a
        # perfectly divisible addend. A PC-relative trailing imm8 counts
        # in RIP bias, while the based ABS32S addend stays unscaled.
        at.write_text(".text\nvaddps ref+64(%r13){1to16},%zmm30,%zmm31\n"
                      "vshufps $3,rref+9(%rip),%zmm30,%zmm31\n"
                      "stmxcsr .Lframe(%rbp)\n.set .Lframe,-8\n")
        desc=lambda path:[l.split()[0:1]+l.split()[2:3]+l.split()[-3:] for l in
                          sp.check_output(["readelf","-rW",path],cwd=wd,text=True).splitlines()
                          if "R_X86_64_" in l]
        run("as","--64",at,"-o","ref.o")
        run(tool,"att",at,"--gas","-o","got.o")
        binary("ref.o","expected");binary("got.o","actual")
        assert (wd/"actual").read_bytes()==(wd/"expected").read_bytes()
        assert desc("ref.o")==desc("got.o") and len(desc("got.o"))==2
        at.write_text(".text\n.globl check_masks\ncheck_masks:\nkmovw %edi,%k3\n"
                      "knotw %k3,%k5\nkmovw %k5,%eax\nret\n")
        run(tool,"att",at,"--gas","-o","probe.o")
        (wd/"probe.c").write_text('''#include <stdio.h>
extern unsigned check_masks(unsigned);
int main(void){
  if (!__builtin_cpu_supports("avx512f")) { puts("execution unavailable: AVX512F"); return 0; }
  for(unsigned i=0;i<65536;i++) if(check_masks(i)!=(65535^i)) return 1;
  puts("executed 65,536 opmask roundtrip/complement cases");
}''')
        run("cc","probe.c","probe.o","-Wl,-z,noexecstack","-o","run");run("./run")
    print(f"{len(rows)} instructions matched GNU as in standalone AT&T, HolyC, and integrated ELF; 5 high-register vector fixtures, 15 negative shapes and symbolic relocation fixtures")
if __name__=="__main__": main()
