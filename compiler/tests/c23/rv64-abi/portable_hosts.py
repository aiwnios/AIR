#!/usr/bin/env python3
"""Compare standalone airc and IAS API across Linux x64, RV64, and Wine hosts."""
import argparse
from pathlib import Path
import shutil

from check import EM_RISCV, EM_X86_64, FIXTURES, Recorder, elf, path, require
from extra_targets import coff, init_wine

TARGETS = {"x64-sysv": "x64-data", "x64-win64": "x64-data",
           "rv64": "rv64-relative", "aarch64": "aarch64-relative"}
RELOC_IR = """air 3
fn f u64
block 0
0 = data_addr u64 0 0 0 13 4
ret 0
"""
GAS = """
.text
.globl air_sum
.type air_sum,@function
air_sum:
  movq oracle_global(%rip), %rax
  addq %rdi, %rax
  ret
.size air_sum,.-air_sum
.section .note.GNU-stack,"",@progbits
"""
GAS_ORACLE = """
extern long air_sum(long);
long oracle_global = 31;
int main(void) { return air_sum(11)!=42; }
"""


class HostMatrix(Recorder):
    def __init__(self, a):
        super().__init__(a)
        elf(a.native, EM_X86_64, False)
        elf(a.rv64, EM_RISCV, False)
        coff(a.win64, False)
        init_wine(self)
        self.hosts = {
            "linux-x64": (a.native,),
            "linux-rv64-qemu": (a.qemu, "-L", a.sysroot, a.rv64),
            "win64-wine": (a.wine, a.win64),
        }
        for item in ("int-float-banks.air", "int-float-callback.air"):
            shutil.copyfile(FIXTURES/item, self.out/item)
        (self.out/"reloc.air").write_text(RELOC_IR)

    def airc_test(self):
        comparisons = 0
        reference_opcodes = None
        for host, exe in self.hosts.items():
            p,_ = self.exec(host+"-opcodes", (*exe, "opcodes"))
            opcodes = p.stdout.replace(b"\r\n", b"\n")
            if reference_opcodes is None:
                reference_opcodes = opcodes
            require(reference_opcodes==opcodes and b"op add\n" in opcodes,
                    f"{host}: opcode table differs")
            self.exec(host+"-ir-validation", (*exe, "check", "int-float-callback.air"))
            for target, reloc_name in TARGETS.items():
                stem = host+"-"+target
                for fixture in ("banks", "callback"):
                    out = stem+"-"+fixture+".bin"
                    self.exec(stem+"-"+fixture, (*exe, "emit", target, "int-float-"+fixture+".air", out))
                    comparisons += self.same(host, target+"-"+fixture+".bin")
                self.exec(stem+"-reloc", (*exe, "emit-reloc", target, "reloc.air",
                                         stem+"-reloc.bin", stem+".map"))
                comparisons += self.same(host, target+"-reloc.bin")
                comparisons += self.same(host, target+".map")
                side = (self.out/(stem+".map")).read_text().splitlines()
                require(len(side)==2 and side[0]==f"air-relocs 1 {target}"
                        and side[1].split()[0]==reloc_name
                        and side[1].split()[2:4]==["13","4"],
                        f"{host}/{target}: expected real relocation, got {side}")
            bad = self.out/(host+"-must-not-exist.bin")
            p,_ = self.exec(host+"-fail-closed", (*exe, "emit", "rv64", "reloc.air", bad.name), ok=False)
            require(p.returncode and b"unresolved relocations" in p.stderr and not bad.exists(),
                    f"{host}: unresolved emit did not fail cleanly")
        print(f"Standalone airc: 3 host executables, 4 output targets, {comparisons} exact binary/map comparisons")

    def same(self, host, suffix):
        if host=="linux-x64":
            return 0
        ref = self.out/("linux-x64-"+suffix)
        got = self.out/(host+"-"+suffix)
        require(ref.read_bytes()==got.read_bytes(), f"cross-host bytes differ: {got}")
        return 1

    def ias_test(self):
        a = self.a
        elf(a.native_ias, EM_X86_64, False)
        elf(a.rv64_ias, EM_RISCV, False)
        (self.out/"x64.s").write_text(GAS)
        (self.out/"x64-oracle.c").write_text(GAS_ORACLE)
        self.exec("native-x64-IAS", (a.native_ias, "x64.s", "ias-host.o"))
        self.exec("qemu-rv64-IAS", (a.qemu, "-L", a.sysroot, a.rv64_ias, "x64.s", "ias-rv64.o"))
        elf(self.out/"ias-host.o", EM_X86_64, True)
        elf(self.out/"ias-rv64.o", EM_X86_64, True)
        require((self.out/"ias-host.o").read_bytes()==(self.out/"ias-rv64.o").read_bytes(),
                "x86 ELF produced by RV64 IAS host differs")
        p,_ = self.exec("IAS-relocations", ("readelf", "-Wr", "ias-rv64.o"))
        require(b"R_X86_64_PC32" in p.stdout and b"oracle_global - 4" in p.stdout,
                "IAS emitted no valid external RIP-relative fixup")
        self.exec("IAS-native-link", (path("gcc"), "x64-oracle.c", "ias-rv64.o", "-o", "ias-run"))
        self.exec("IAS-target-execute", (self.out/"ias-run",))
        print("IAS API probe: RV64 host emits identical x86-64 ELF, PC32 relocation links and executes")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("native", "rv64", "win64", "native-ias", "rv64-ias"):
        parser.add_argument("--"+name, type=path, required=not name.endswith("-ias"))
    parser.add_argument("--qemu", type=path, default="qemu-riscv64")
    parser.add_argument("--sysroot", type=path, default="/usr/riscv64-linux-gnu")
    parser.add_argument("--wine", type=path, default="wine")
    parser.add_argument("--out", required=True, type=lambda s: Path(s).resolve())
    args = parser.parse_args()
    require(bool(args.native_ias)==bool(args.rv64_ias), "pass both IAS wrappers or neither")
    run = HostMatrix(args)
    run.airc_test()
    if args.native_ias:
        run.ias_test()


if __name__ == "__main__":
    main()
