"""ISA selection and fixups without requiring three installed cross-toolchains."""
from pathlib import Path
import subprocess as sp
import tempfile
from risc_targets import build_ias

def main():
    with tempfile.TemporaryDirectory() as d:
        wd = Path(d)
        ias = build_ias(wd)
        src, obj = wd / "test.s", wd / "test.o"
        def asm(flag, source, success):
            src.write_text(source)
            r = sp.run([ias, src, obj, hex(flag)], capture_output=True)
            assert (r.returncode == 0) == success, (r.stderr, flag, source)
            if not success:
                assert obj.stat().st_size == 0
        for flag, nop, arch in [(0, "nop", "X86-64"), (256, "nop", "AArch64"),
                                (512, "addi x0,x0,0", "RISC-V")]:
            asm(flag, ".text\n"+nop+"\n", True)
            assert arch in sp.check_output(["readelf","-h",obj], text=True)
        for flag in (256,512):
            asm(flag, ".text\nlock\n", False)
        asm(768, ".text\nnop\n", False)
        # R_RISCV_64 and R_X86_64_PC32 are both 2. A local symbol is still
        # an absolute address, even when its use is in the very same section.
        asm(512, ".data\n.quad .Lhere\n.Lhere: .quad 0\n", True)
        rel = sp.check_output(["readelf","-rW",obj], text=True)
        assert "R_RISCV_64" in rel and (".data + 8" in rel or ("0000000000000008 .Lhere + 0" in rel)), rel
        asm(0, ".text\nlock; addl $1,(%rax)\n", True)
    print("ok: 3 targets, 2 foreign prefixes, reserved target, RV local absolute relocation, x64 standalone prefix")

if __name__ == "__main__":
    main()
