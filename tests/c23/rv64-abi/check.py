#!/usr/bin/env python3
"""Qualify AIRcc RV64 LP64D; never substitute GCC for candidate codegen."""
import argparse
import os
from pathlib import Path
import shutil
import signal
import struct
import subprocess as sp
import time

FIXTURES = Path(__file__).resolve().parent
EXPECTED = b"C23 ABI: 24576 checks, 4096 vectors\n"
FLAGS = ("-march=rv64gc", "-mabi=lp64d")
CFLAGS = ("-std=c23", "-O2")
EM_RISCV = 243
EM_X86_64 = 62


def require(cond, why):
    if not cond:
        raise SystemExit(why)


def path(value):
    p = Path(shutil.which(value) or value).absolute()
    require(p.exists(), f"missing path: {p}")
    return p  # preserve GCC/lld driver-mode symlinks in argv[0]


def elf(pathname, machine, obj):
    data = pathname.read_bytes()
    require(len(data) >= 64 and data[:6] == b"\x7fELF\x02\x01", f"{pathname} is not ELF64 LE")
    kind, em = struct.unpack_from("<HH", data, 16)
    flags = struct.unpack_from("<I", data, 48)[0]
    require(em == machine and (kind == 1 if obj else kind in (2, 3)),
            f"{pathname}: unexpected ELF type {kind}, e_machine {em}")
    if machine == EM_RISCV:
        require(flags & 6 == 4, f"{pathname}: not RV64 double-float ABI (e_flags {flags:#x})")


class Recorder:
    def __init__(self, a):
        self.a = a
        self.out = a.out
        self.out.mkdir(parents=True, exist_ok=False)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("AIRCC_")}
        self.env.update(LC_ALL="C", AIRCC_CLANG=str(self.out / "no-clang-fallback"))

    def exec(self, label, cmd, ok=True, env=None):
        cmd = [str(x) for x in cmd]
        start = time.perf_counter()
        p = sp.run(cmd, cwd=self.out, env=env or self.env, capture_output=True, timeout=60)
        wall = time.perf_counter()-start
        (self.out / (label+".stdout")).write_bytes(p.stdout)
        (self.out / (label+".stderr")).write_bytes(p.stderr)
        (self.out / (label+".receipt")).write_text(f"{cmd!r}\nexit={p.returncode} wall_s={wall:.6f}\n")
        if ok:
            require(p.returncode == 0,
                    f"{label} exited {p.returncode} ({self.out}):\n{p.stderr.decode(errors='replace')}")
        return p, wall

def bank_assembly(run, airc, target, coff=False):
    """Emit code through AIR itself; later binutils can package raw bytes."""
    source = [".text"]
    for name, name_air in (("banks", "banks"), ("forward", "callback")):
        stem = "air-" + name
        sym = "air_native_" + name
        run.exec(stem+"-emit", (airc, "emit", target,
                               FIXTURES/("int-float-"+name_air+".air"), stem+".bin"))
        source += [".balign 16", f".globl {sym}"]
        source += ([f".def {sym}; .scl 2; .type 32; .endef"] if coff
                   else [f".type {sym},%function"])
        source += [f"{sym}:", f'.incbin "{stem}.bin"']
        if not coff:
            source += [f".size {sym},.-{sym}"]
    if not coff:
        source += ['.section .note.GNU-stack,"",%progbits']
    (run.out/"air-bank.s").write_text("\n".join(source)+"\n")


class Run(Recorder):
    def __init__(self, a):
        super().__init__(a)
        self.assembler = a.assembler or path(sp.check_output([a.gcc, "-print-prog-name=as"],
                                                             text=True).strip())
        self.exec("gcc-version", (a.gcc, "--version"))
        self.exec("as-version", (self.assembler, "--version"))
        self.exec("qemu-version", (a.qemu, "--version"))
        self.exec("aircc-version", (a.aircc, "--version"))

    def gcc_elf(self, label, *inputs):
        out = self.out / label
        self.exec(label+"-link", (self.a.gcc, *FLAGS, *inputs, "-o", out))
        elf(out, EM_RISCV, False)
        return out

    def qemu(self, label, image, expected=EXPECTED):
        p, wall = self.exec(label, (self.a.qemu, "-L", self.a.sysroot, image))
        require(p.stdout == expected, f"{label} incorrect stdout: {p.stdout!r}")
        print(f"{label}: {p.stdout.decode().strip()} (QEMU process wall {wall*1000:.1f} ms)")

    def controls(self):
        for name in ("producer", "consumer"):
            self.exec(name+"-gcc-codegen",
                      (self.a.gcc, *FLAGS, *CFLAGS, "-fno-lto", "-ffp-contract=off",
                       "-S", FIXTURES/(name+".c"), "-o", name+"-gcc.s"))
            self.exec(name+"-gas",
                      (self.assembler, *FLAGS, name+"-gcc.s", "-o", name+"-gcc.o"))
            elf(self.out/(name+"-gcc.o"), EM_RISCV, True)
            self.exec(name+"-elf", ("readelf", "-hWr", name+"-gcc.o"))
        # This verifies actual ELF relocations and two independent C TUs,
        # not just the ability to emit a file with e_machine == EM_RISCV.
        rel = (self.out/"producer-elf.stdout").read_bytes()
        require(b"R_RISCV_" in rel and b"abi_bias" in rel, "missing external data relocations")
        self.qemu("gcc-gas-control", self.gcc_elf("gcc-gas", "producer-gcc.o", "consumer-gcc.o"))

    def direct_air(self):
        bank_assembly(self, self.a.airc, "rv64")
        self.exec("air-raw-packaging-control", (self.assembler, *FLAGS, "air-bank.s", "-o", "air-bank.o"))
        elf(self.out/"air-bank.o", EM_RISCV, True)
        self.exec("air-bank-host-codegen", (self.a.gcc, *FLAGS, *CFLAGS, "-c",
                                            FIXTURES/"banks_host.c", "-o", "bank-host.o"))
        self.qemu("direct-air-not-aircc", self.gcc_elf("air-bank", "air-bank.o", "bank-host.o"),
                  b"direct AIR scalar backend: 8192 inbound/outbound argument checks\n")

    def blocked(self):
        # The front door must fail clearly; a tool-path override is not an
        # instruction-selection override and must never be sold as support.
        self.exec("default-triple", (self.a.aircc, "-dumpmachine"))
        self.exec("native-x64-object", (self.a.aircc, *CFLAGS, "-c", FIXTURES/"producer.c", "-o", "native.o"))
        elf(self.out/"native.o", EM_X86_64, True)
        (self.out/"sanity.c").write_text("int abi_sanity(int a,int b){return a-b;}\n")
        (self.out/"sanity-host.c").write_text(
            "int abi_sanity(int,int); int main(void){return abi_sanity(35,12)!=23;}\n")
        self.exec("native-x64-text", (self.a.aircc, *CFLAGS, "-S", "sanity.c", "-o", "native-x64.s"))
        # GNU as can wrap AIRcc's x86 .byte directives in an RV64 ELF;
        # intentionally execute only this minimal negative control, bounded
        # by exec()'s timeout. It must not be taken as successful codegen.
        self.exec("wrong-code-architecture", (self.assembler, *FLAGS, "native-x64.s", "-o", "wrong-bytes.o"))
        wrong = self.gcc_elf("wrong-machine-code", *CFLAGS, "sanity-host.c", "wrong-bytes.o")
        p, _ = self.exec("wrong-code-qemu", (self.a.qemu, "-L", self.a.sysroot, wrong), ok=False)
        require(p.returncode in (-signal.SIGILL, 128+signal.SIGILL),
                f"expected SIGILL from x86 bytes packaged as RV64, got {p.returncode}")
        p, _ = self.exec("wrong-assembler-override",
                         (self.a.aircc, "-fno-integrated-as", "-c", "sanity.c", "-o", "wrong-as.o"),
                         ok=False, env=dict(self.env, AIRCC_AS=str(self.assembler), AIRCC_LINKER=str(self.a.gcc)))
        require(p.returncode and b"--64" in p.stderr and not (self.out/"wrong-as.o").exists(),
                "unexpected assembler-override behavior")
        p, _ = self.exec("driver-rejects-rv64-elf",
                         (self.a.aircc, "producer-gcc.o", "consumer-gcc.o", "-o", "wrong-link"),
                         ok=False, env=dict(self.env, AIRCC_LINKER=str(self.a.gcc)))
        require(p.returncode and b"x86-64 ELF" in p.stderr and not (self.out/"wrong-link").exists(),
                "unexpected ELF input or linker-override behavior")
        print("AIRcc RV64 BLOCKED: unsupported target; default x86 code, --64 assembler flag, x86 ELF input gate")
        print("Negative control: GNU as wrapped x86 bytes as RV64 ELF; QEMU rejected execution with SIGILL")

    def candidate(self):
        a = self.a
        target = (a.aircc, *a.target_flag)
        for name in ("producer", "consumer"):
            p, _ = self.exec(name+"-aircc-compile",
                             (*target, *CFLAGS, "-c", FIXTURES/(name+".c"), "-o", name+"-aircc.o"),
                             ok=False)
            if p.returncode and b"unsupported option" in p.stderr and name == "producer":
                require(not (self.out/"producer-aircc.o").exists(), "rejected target published an artifact")
                if a.expect_blocked:
                    self.blocked()
                    return
            require(not p.returncode, f"AIRcc RV64 codegen/assembly failed: {p.stderr.decode(errors='replace')}")
            elf(self.out/(name+"-aircc.o"), EM_RISCV, True)
            self.exec(name+"-aircc-elf", ("readelf", "-hWr", name+"-aircc.o"))
        self.qemu("aircc-producer-gcc-consumer",
                  self.gcc_elf("mixed-producer", "producer-aircc.o", "consumer-gcc.o"))
        self.qemu("gcc-producer-aircc-consumer",
                  self.gcc_elf("mixed-consumer", "producer-gcc.o", "consumer-aircc.o"))
        self.exec("aircc-driver-link", (*target, "producer-aircc.o", "consumer-aircc.o", "-o", "aircc-linked"))
        elf(self.out/"aircc-linked", EM_RISCV, False)
        self.qemu("aircc-driver-and-objects", self.out/"aircc-linked")
        require(not a.expect_blocked, "RV64 gained support; remove the expect-blocked baseline")


def main():
    a = argparse.ArgumentParser(description=__doc__)
    a.add_argument("--aircc", required=True, type=path)
    a.add_argument("--airc", type=path, help="qualify the separate typed-AIR emitter too")
    a.add_argument("--gcc", default="riscv64-linux-gnu-gcc", type=path)
    a.add_argument("--assembler", type=path)
    a.add_argument("--qemu", default="qemu-riscv64", type=path)
    a.add_argument("--sysroot", default="/usr/riscv64-linux-gnu", type=path)
    a.add_argument("--target-flag", action="append", help="repeat, e.g. --target-flag=--target=riscv64-linux-gnu")
    a.add_argument("--out", required=True, type=lambda s: Path(s).resolve())
    a.add_argument("--expect-blocked", action="store_true", help="run exact current rejection controls instead of requiring a working AIRcc target")
    p = a.parse_args()
    p.target_flag = p.target_flag or ["--target=riscv64-linux-gnu"]
    # Do not keep target QEMU core files from the deliberate bad-code control.
    import resource
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    r = Run(p)
    r.controls()
    if p.airc:
        r.direct_air()
    r.candidate()


if __name__ == "__main__":
    main()
