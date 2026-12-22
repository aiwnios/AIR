#!/usr/bin/env python3
"""AArch64 Linux and Win64 target qualification, separate from AIRcc hosts."""
import argparse
from pathlib import Path
import struct
import subprocess as sp

from check import CFLAGS, EXPECTED, FIXTURES, Recorder, bank_assembly, elf, path, require

EXPECTED_AIR = b"direct AIR scalar backend: 8192 inbound/outbound argument checks\n"
AARCH64 = ("--target=aarch64-linux-gnu",)
FREESTANDING = ("-ffreestanding", "-fno-stack-protector", "-DAIR_ABI_FREESTANDING")
TRIPLES = {"aarch64": "aarch64-linux-gnu", "win64": "x86_64-w64-mingw32"}


def coff(file, obj):
    data = file.read_bytes()
    require(len(data) >= 64, f"{file}: truncated AMD64 COFF/PE")
    if obj:
        require(data[:2] == b"\x64\x86", f"{file}: not AMD64 COFF")
    else:
        pos, = struct.unpack_from("<I", data, 60)
        require(data[:2] == b"MZ" and data[pos:pos+6] == b"PE\0\0\x64\x86"
                and data[pos+24:pos+26] == b"\x0b\x02", f"{file}: not AMD64 PE32+")


def init_wine(run):
    for k in ("DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY"):
        run.env.pop(k, None)
    run.env.update(WINEPREFIX=str(run.out/"wine-prefix"), WINEDEBUG="-all",
                   WINEDLLOVERRIDES="mscoree,mshtml=")


class Targets(Recorder):
    def __init__(self, a):
        super().__init__(a)
        self.win = a.target == "win64"
        self.ref = a.reference or path("x86_64-w64-mingw32-gcc" if self.win else "clang")
        self.launcher = a.launcher or path("wine" if self.win else "qemu-aarch64")
        self.linker = a.linker or (self.ref if self.win else path("ld.lld"))
        if self.win:
            init_wine(self)
            self.assembler = a.assembler or path(sp.check_output([self.ref, "-print-prog-name=as"],
                                                                 text=True).strip())
            self.compile_flags = CFLAGS
            self.binary = ".exe"
        else:
            self.assembler = a.assembler or self.ref
            self.compile_flags = (*AARCH64, *CFLAGS, *FREESTANDING)
            self.binary = ""
        for key, tool in (("reference", self.ref), ("launcher", self.launcher), ("linker", self.linker)):
            self.exec(key+"-version", (tool, "--version"))

    def check_format(self, name, obj):
        f = self.out / name
        if self.win:
            coff(f, obj)
        else:
            elf(f, 183, obj)  # EM_AARCH64

    def assemble(self, name, source, output):
        flags = () if self.win else (*AARCH64, "-c", "-x", "assembler")
        self.exec(name+"-assemble", (self.assembler, *flags, source, "-o", output))
        self.check_format(output, True)

    def start(self, name, expected):
        if self.win:
            return []
        # Explicit freestanding Linux arm64 process entry, no libc/sysroot.
        # The success line is only printed after the C main returns zero.
        source = self.out/(name+"-entry.s")
        message = expected.decode().strip().replace('"', '\\"')
        source.write_text(f"""
.text
.global _start
.type _start,%function
_start:
  bl main
  cbnz w0, abi_fail
  mov w0,#1
  adr x1, .Lpass
  mov w2, #(.Lend - .Lpass)
  mov w8,#64
  svc #0
  mov w0,#0
  b .Lexit
.global abi_fail
.type abi_fail,%function
abi_fail:
  mov w0,#1
.Lexit:
  mov w8,#93
  svc #0
.Lpass:
  .ascii "{message}\\n"
.Lend:
.section .note.GNU-stack,"",%progbits
""")
        out = name+"-entry.o"
        self.assemble(name+"-entry", source, out)
        return [out]

    def link(self, name, *objects, expected=EXPECTED):
        out = name + self.binary
        flags = () if self.win else ("-m", "aarch64linux", "-static", "-e", "_start")
        self.exec(name+"-link", (self.linker, *flags, *objects, *self.start(name, expected), "-o", out))
        self.check_format(out, False)
        return out

    def execute(self, label, name, expected):
        p, wall = self.exec(label, (self.launcher, self.out/name))
        require(p.stdout.replace(b"\r\n", b"\n")==expected, f"{label} incorrect stdout: {p.stdout!r}")
        print(f"{label}: {p.stdout.decode().strip()} (process wall {wall*1000:.1f} ms)")

    def c_reference(self):
        for name in ("producer", "consumer"):
            self.exec(name+"-reference-codegen", (self.ref, *self.compile_flags, "-fno-lto",
                      "-ffp-contract=off", "-S", FIXTURES/(name+".c"), "-o", name+"-ref.s"))
            self.assemble(name+"-reference", name+"-ref.s", name+"-ref.o")
        if self.win:
            inspect = (path("x86_64-w64-mingw32-objdump"), "-r")
            kind = b"IMAGE_REL_AMD64_"
        else:
            inspect = ("readelf", "-Wr")
            kind = b"R_AARCH64_"
        p, _ = self.exec("producer-relocations", (*inspect, "producer-ref.o"))
        require(kind in p.stdout and b"abi_bias" in p.stdout, "reference omitted expected external relocation")
        self.execute("cross-C-reference", self.link("control", "producer-ref.o", "consumer-ref.o"), EXPECTED)

    def direct_air(self):
        bank_assembly(self, self.a.airc, "x64-win64" if self.win else "aarch64", self.win)
        self.assemble("air-bank", "air-bank.s", "air-bank.o")
        self.exec("air-bank-host-codegen", (self.ref, *self.compile_flags, "-c",
                                            FIXTURES/"banks_host.c", "-o", "bank-host.o"))
        self.execute("direct-AIR-not-AIRcc", self.link("air-bank", "air-bank.o", "bank-host.o",
                                                   expected=EXPECTED_AIR), EXPECTED_AIR)

    def driver(self):
        a = self.a
        self.exec("default-triple", (a.aircc, "-dumpmachine"))
        target = (a.aircc, *a.target_flag)
        for side in ("producer", "consumer"):
            p, _ = self.exec(side+"-AIRcc-target", (*target, *CFLAGS, "-c",
                                FIXTURES/(side+".c"), "-o", side+"-aircc.o"), ok=False)
            if p.returncode and a.expect_blocked and b"unsupported option" in p.stderr:
                require(not (self.out/(side+"-aircc.o")).exists(), "rejected target published an artifact")
                if self.win:
                    self.linux_msabi()
                print(f"AIRcc {a.target}: target flag rejected; no OS port or fallback used")
                return
            require(not p.returncode, f"AIRcc {a.target}: {p.stderr.decode(errors='replace')}")
            self.check_format(side+"-aircc.o", True)
        require(not a.expect_blocked, "AIRcc target now emits objects; remove --expect-blocked")
        self.execute("AIRcc-producer", self.link("mixed-a", "producer-aircc.o", "consumer-ref.o"), EXPECTED)
        self.execute("AIRcc-consumer", self.link("mixed-b", "producer-ref.o", "consumer-aircc.o"), EXPECTED)
        output = "aircc-linked" + self.binary
        link_flags = [] if self.win else ["-nostdlib", "-static"]
        self.exec("AIRcc-driver-link", (*target, *link_flags, "producer-aircc.o", "consumer-aircc.o",
                                      *self.start("aircc", EXPECTED), "-o", output))
        self.check_format(output, False)
        self.execute("AIRcc-link", output, EXPECTED)

    def linux_msabi(self):
        (self.out/"sanity.c").write_text("int abi_sanity(int a,int b){return a-b;}\n")
        (self.out/"sanity-host.c").write_text(
            "__attribute__((ms_abi)) int abi_sanity(int,int);\n"
            "int main(void){return abi_sanity(35,12)!=23;}\n")
        self.exec("native-AIRcc-msabi", (self.a.aircc, *CFLAGS, "-mabi=ms", "-c",
                                       "sanity.c", "-o", "msabi.o"))
        elf(self.out/"msabi.o", 62, True)
        self.exec("native-ELF-disasm", ("objdump", "-dr", "msabi.o"))
        self.exec("native-msabi-link", (path("gcc"), *CFLAGS, "sanity-host.c", "msabi.o", "-o", "msabi"))
        self.exec("native-msabi-execution", (self.out/"msabi",))
        print("AIRcc -mabi=ms passes a Linux ELF MS-ABI leaf; it does not emit Windows COFF")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=TRIPLES, required=True)
    for name in ("airc", "aircc", "reference", "assembler", "linker", "launcher"):
        parser.add_argument("--"+name, type=path, required=name in ("aircc", "airc"))
    parser.add_argument("--out", required=True, type=lambda s: Path(s).resolve())
    parser.add_argument("--target-flag", action="append")
    parser.add_argument("--expect-blocked", action="store_true")
    args = parser.parse_args()
    args.target_flag = args.target_flag or ["--target="+TRIPLES[args.target]]
    r = Targets(args)
    r.c_reference()
    r.direct_air()
    r.driver()


if __name__ == "__main__":
    main()
