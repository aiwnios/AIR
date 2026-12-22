"""Independent GNU/LLVM byte oracle for Assemblair/AIR IAS VEX instruction forms."""
import argparse
from pathlib import Path
import platform
import re
import shutil
import subprocess as sp
import tempfile

OPS = {"vaddps": None, "vpaddd": None, "vshufps": 0x1b, "vblendps": 0xa5}

# (Intel spelling, HolyC spelling, AT&T spelling)
def form(op, width, dst, src1, rm, imm=None):
    dst, src1 = (f"{width}{n}" for n in (dst, src1))
    if isinstance(rm, int):
        att_rm = "%" + f"{width}{rm}"
        intel_rm = holy_rm = f"{width}{rm}"
    else:
        holy_rm, att_rm = rm
        intel_rm = width + "word ptr " + holy_rm
    suffix = f",{imm}" if imm is not None else ""
    return (f"{op} {dst},{src1},{intel_rm}{suffix}",
            f"{op} {dst},{src1},{holy_rm}{suffix}",
            f"{op} " + (f"${imm}," if imm is not None else "") +
            f"{att_rm},%{src1},%{dst}")

MEMORY = [
    ("[rsp]", "(%rsp)"), ("[r12+127]", "127(%r12)"),
    ("[r13]", "(%r13)"), ("[rbp-129]", "-129(%rbp)"),
    ("[r8+r9*4-128]", "-128(%r8,%r9,4)"),
    ("[rax+r12*8+128]", "128(%rax,%r12,8)"),
    ("[rip+123]", "123(%rip)"),
]
CASES = [
    form(op, width, dst, src1, rm, imm)
    for op, imm in OPS.items()
    for width in ("xmm", "ymm")
    for dst, src1, rm in ((0, 1, 2), (15, 2, 3), (2, 15, 3),
                           (10, 14, 15), (3, 0, 0), (12, 12, 12))
]
CASES += [
    form(op, width, 15 if i % 2 else 4, 9, addr, imm)
    for op, imm in OPS.items() for width in ("xmm", "ymm")
    for i, addr in enumerate(MEMORY)
]
# Check the actual imm8 field at its boundaries, not only a mask like 0x1b.
CASES += [form(op, width, 9, 15, 8, imm)
          for op in ("vshufps", "vblendps")
          for width in ("xmm", "ymm") for imm in (0, 127, 128, 255)]
RUNTIME = (
    form("vaddps", "ymm", 9, 3, 8),
    form("vpaddd", "ymm", 10, 13, MEMORY[4]),
    form("vshufps", "ymm", 15, 3, 8, 0x1b),
    form("vblendps", "ymm", 7, 3, 8, 0xa5),
)

# Audited but outside the first slice: group immediate (dst in vvvv), mixed
# XMM/YMM operand widths, and an opcode with reserved vvvv.
EXTRA_REF = (
    "vpslld ymm9,ymm14,5",
    "vpslld ymm9,ymm14,xmm8",
    "vpshufd ymm9,YMMWORD PTR [r8+r9*4-128],27",
)
NEGATIVE = (
    ("vaddps xmm0,xmm1", "vaddps %xmm1,%xmm0"),
    ("vaddps ymm0,xmm1,ymm2", "vaddps %ymm2,%xmm1,%ymm0"),
    ("vpaddd mm0,mm1,mm2", "vpaddd %mm2,%mm1,%mm0"),
    ("vpshufw mm0,mm1,27", "vpshufw $27,%mm1,%mm0"),
    ("vcvtpd2pi mm0,xmm1", "vcvtpd2pi %xmm1,%mm0"),
    ("vaddps xmm32,xmm1,xmm2", "vaddps %xmm2,%xmm1,%xmm32"),
    ("vshufps ymm0,ymm1,ymm2,256", "vshufps $256,%ymm2,%ymm1,%ymm0"),
    ("vblendps xmm0,xmm1,xmm2,256", "vblendps $256,%xmm2,%xmm1,%xmm0"),
)

def command(cmd, **kwargs):
    return sp.run(cmd, check=True, capture_output=True, timeout=30, **kwargs).stdout

def oracle(wd, intel):
    asm = ".intel_syntax noprefix\n.text\n" + "\n".join(intel) + "\n"
    source, obj, raw = (wd / name for name in ("oracle.s", "oracle.o", "oracle.bin"))
    source.write_text(asm)
    command(["as", "--64", "-o", obj, source])
    command(["objcopy", "-O", "binary", "-j", ".text", obj, raw])
    # GNU disassembly with a wide line makes instruction boundaries explicit.
    listing = command(["objdump", "-d", "-Mintel", "--insn-width=16", obj]).decode()
    gas = [bytes.fromhex(m) for m in re.findall(
        r"^\s*[0-9a-f]+:\s*((?:[0-9a-f]{2} )+)\s", listing, re.MULTILINE)]
    assert len(gas) == len(intel), listing
    assert b"".join(gas) == raw.read_bytes()
    if shutil.which("llvm-mc"):
        llvm_listing = command(["llvm-mc", "-triple=x86_64", "-show-encoding",
                                "--output-asm-variant=1"], input=asm.encode()).decode()
        llvm = [bytes(int(b, 16) for b in sequence.split(","))
                for sequence in re.findall(r"encoding: \[([^\]]+)\]", llvm_listing)]
        assert len(llvm) == len(gas), llvm_listing
        commutations = 0
        for line, a, b in zip(intel, gas, llvm):
            if a != b:
                # LLVM deliberately commutes only this runtime vector to use
                # C5 (source 2 then fits without a B bit). GNU preserves order.
                allowed = ("vaddps ymm9,ymm3,ymm8", "c4416458c8", "c53c58cb")
                assert (line, a.hex(), b.hex()) == allowed, (line, a.hex(), b.hex())
                commutations += 1
        print(f"GNU+LLVM: {len(gas)} positive encodings; {commutations} permitted commutations")
    else:
        print(f"GNU: {len(gas)} positive encodings (llvm-mc not installed)")
    return gas

def reject(cmd):
    p = sp.run(cmd, capture_output=True, timeout=10)
    if p.returncode <= 0 or p.stdout or not p.stderr:
        raise AssertionError((cmd, p.returncode, p.stdout, p.stderr))

def runtime(wd, code):
    # The vector instructions under test are assembled by the candidate;
    # reference GAS supplies only ABI setup/loads/stores and vzeroupper.
    asm = [".intel_syntax noprefix", ".text", ".globl probe",
           ".type probe,@function", "probe:", "vmovups ymm3,[rsi]",
           "vmovups ymm13,[rsi]", "vmovups ymm8,[rdx]", "lea r8,[rdx+128]", "xor r9d,r9d"]
    for i, (actual, reg) in enumerate(zip(code, (9, 10, 15, 7))):
        asm.append(".byte " + ",".join(hex(b) for b in actual))
        asm.append(f"vmovups [rdi+{32*i}],ymm{reg}")
    asm += ["vzeroupper", "ret", '.section .note.GNU-stack,"",@progbits']
    source, driver, exe = (wd / name for name in ("run.s", "run.c", "run"))
    source.write_text("\n".join(asm) + "\n")
    driver.write_text(r"""
#include <stdint.h>
#include <string.h>
extern void probe(uint32_t *, const float *, const float *);
static uint32_t bits(float v) { uint32_t out; memcpy(&out, &v, 4); return out; }
int main(void) {
    if (!__builtin_cpu_supports("avx2")) return 77;
    const float a[] = {1,2,3,4,5,6,7,8}, b[] = {100,101,102,103,104,105,106,107};
    uint32_t got[32];
    probe(got, a, b);
    for (unsigned i = 0; i < 8; ++i) {
        unsigned lane = i & ~3u, j = i & 3u;
        uint32_t shuf = bits(j < 2 ? a[lane + 3 - j] : b[lane + 3 - j]);
        if (got[i] != bits(a[i] + b[i])) return 1;
        if (got[8+i] != bits(a[i]) + bits(b[i])) return 2;
        if (got[16+i] != shuf) return 3;
        if (got[24+i] != bits((0xa5u >> i) & 1 ? b[i] : a[i])) return 4;
    }
    return 0;
}
""")
    command(["cc", "-O2", source, driver, "-o", exe])
    p = sp.run([exe], capture_output=True, timeout=10)
    if p.returncode == 77:
        print("AVX2 execution skipped (CPU or OS does not enable it)")
    else:
        assert p.returncode == 0, p
        print("native AVX2: all 32 result lanes matched")

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--assemblair", type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("--aircc", type=lambda p: Path(p).resolve(strict=True))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="assemblair-avx-") as tmp:
        wd = Path(tmp)
        cases = CASES + list(RUNTIME)
        reference = oracle(wd, [i for i, _, _ in cases] + list(EXTRA_REF))
        if args.assemblair:
            outputs = []
            positive = 0
            for (intel, holy, att), expected in zip(cases, reference):
                # Existing AT&T addressing recognizes numeric RIP displacements.
                # The existing HolyC resolved-address parser does not yet.
                targets = (("att", att),) if "[rip" in holy else (("holyc", holy), ("att", att))
                for target, stmt in targets:
                    actual = bytes.fromhex(command([args.assemblair, target, stmt]).decode())
                    assert actual == expected, (target, intel, actual.hex(), expected.hex())
                    positive += 1
                outputs.append(actual)
            for holy, att in NEGATIVE:
                for target, stmt in (("holyc", holy), ("att", att)):
                    reject([args.assemblair, target, stmt])
            print(f"Assemblair: {positive} exact positive encodings; {len(NEGATIVE)*2} rejects")
            if platform.system() == "Linux" and platform.machine() == "x86_64" and shutil.which("cc"):
                runtime(wd, outputs[-len(RUNTIME):])
        if args.aircc:
            source, obj, raw = (wd / name for name in ("candidate.s", "candidate.o", "candidate.bin"))
            source.write_text(".text\n" + "\n".join(att for _, _, att in cases) + "\n")
            command([args.aircc, "-fintegrated-as", "-c", source, "-o", obj])
            command(["objcopy", "-O", "binary", "-j", ".text", obj, raw])
            assert raw.read_bytes() == b"".join(reference[:len(cases)]), "AIR IAS .text differs"
            print(f"AIR IAS: {len(cases)} exact encodings through -fintegrated-as")
        if (not (args.assemblair or args.aircc) and platform.system() == "Linux"
                and platform.machine() == "x86_64" and shutil.which("cc")):
            runtime(wd, reference[len(CASES):len(cases)])

if __name__ == "__main__":
    main()
