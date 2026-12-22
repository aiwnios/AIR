"""GNU/LLVM oracle for the unmasked, full-width ZMM candidate slice."""
import argparse
from pathlib import Path
import platform
import shutil
import subprocess as sp
import sys
import tempfile

sys.dont_write_bytecode = True
from test_avx import command, form, oracle, reject

REGS = [(0, 1, 2), (8, 1, 2), (16, 1, 2), (24, 1, 2),
        (0, 8, 2), (0, 16, 2), (0, 24, 2), (0, 1, 8), (0, 1, 16), (0, 1, 24)]
# Full ZMM tuple: disp8 times 64, inclusive limits -8192..8128 and only
# when the disp32 numerical value is divisible by 64. RIP is always disp32.
MEM = [("[r12+8128]", "8128(%r12)"), ("[r12+8192]", "8192(%r12)"),
       ("[r12+127]", "127(%r12)"), ("[r13-8192]", "-8192(%r13)"),
       ("[r13-8256]", "-8256(%r13)"), ("[r13]", "(%r13)"),
       ("[r8+r9*4-128]", "-128(%r8,%r9,4)"), ("[rip+64]", "64(%rip)")]
NEGATIVE = [
    ("vaddps zmm32,zmm1,zmm2", "vaddps %zmm2,%zmm1,%zmm32"),
    ("vaddps zmm1,ymm2,zmm3", "vaddps %zmm3,%ymm2,%zmm1"),
    ("vshufps zmm0,zmm1,zmm2,256", "vshufps $256,%zmm2,%zmm1,%zmm0"),
    ("vaddps zmm1,zmm2", "vaddps %zmm2,%zmm1"),
    ("vaddps zmm0,zmm1,zmm2,7", "vaddps $7,%zmm2,%zmm1,%zmm0"),
    ("vaddps zmm3,zmm2,[rax+rsp*2]", "vaddps (%rax,%rsp,2),%zmm2,%zmm3"),
    ("vaddps zmm3,zmm2,[rax+2147483648]", "vaddps 2147483648(%rax),%zmm2,%zmm3"),
]

def run_native(wd, values):
    src, c, exe = (wd / name for name in ("run-evex.s", "run-evex.c", "run-evex"))
    asm = [".intel_syntax noprefix", ".text", ".globl probe_evex",
           ".type probe_evex,@function", "probe_evex:",
           "vmovups zmm30,[rsi]", "vmovups zmm29,[rdx]"]
    for i, (value, reg) in enumerate(zip(values, (31, 28, 27))):
        asm.append(".byte " + ",".join(hex(b) for b in value))
        asm.append(f"vmovups [rdi+{64*i}],zmm{reg}")
    asm += ["vzeroupper", "ret", '.section .note.GNU-stack,"",@progbits']
    src.write_text("\n".join(asm) + "\n")
    c.write_text("""
#include <stdint.h>
#include <string.h>
extern void probe_evex(uint32_t *, const float *, const float *);
static uint32_t bits(float v) { uint32_t out; memcpy(&out, &v, 4); return out; }
int main(void) {
    if (!__builtin_cpu_supports("avx512f")) return 77;
    float a[16], b[16];
    uint32_t y[48];
    for (unsigned i=0; i<16; i++) { a[i]=3*i+1; b[i]=32-i; }
    probe_evex(y,a,b);
    for (unsigned i=0; i<16; i++) {
        unsigned lane=i&~3u, j=i&3u;
        uint32_t shuf=bits(j<2?a[lane+3-j]:b[lane+3-j]);
        if (y[i] != bits(a[i]+b[i])) return 1;
        if (y[16+i] != bits(a[i])+bits(b[i])) return 2;
        if (y[32+i] != shuf) return 3;
    }
    return 0;
}
""")
    command(["cc", "-O2", src, c, "-o", exe])
    p = sp.run([exe], capture_output=True, timeout=10)
    if p.returncode == 77:
        print("EVEX execution skipped (CPU or OS does not enable AVX512F)")
    else:
        assert p.returncode == 0, p
        print("native EVEX: all 48 ZMM add/packed-add/shuffle result lanes matched")

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--assemblair", type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("--aircc", type=lambda p: Path(p).resolve(strict=True))
    args = parser.parse_args()
    ops = (("vaddps", None), ("vpaddd", None), ("vshufps", 27))
    cases = [form(op, "zmm", *triple, imm)
             for op, imm in ops for triple in REGS]
    cases += [form(op, "zmm", 31, 30, mem, imm)
              for op, imm in ops for mem in MEM]
    cases += [form(op, "zmm", 29, 22, 23, imm) for imm in (0, 127, 128, 255)
              for op in ("vshufps",)]
    runtime = [form(op, "zmm", dst, 30, 29, imm)
               for (op, imm), dst in zip(ops, (31, 28, 27))]
    cases += runtime
    with tempfile.TemporaryDirectory(prefix="assemblair-evex-") as tmp:
        wd = Path(tmp)
        reference = oracle(wd, [intel for intel, _, _ in cases])
        values = reference[-len(runtime):]
        if args.assemblair:
            checked = 0
            actual = []
            for (intel, holy, att), expected in zip(cases, reference):
                targets = (("att", att),) if "[rip" in holy else (("holyc", holy), ("att", att))
                for target, stmt in targets:
                    value = bytes.fromhex(command([args.assemblair, target, stmt]).decode())
                    assert value == expected, (target, intel, value.hex(), expected.hex())
                    checked += 1
                actual.append(value)
            values = actual[-len(runtime):]
            for holy, att in NEGATIVE:
                reject([args.assemblair, "holyc", holy])
                reject([args.assemblair, "att", att])
            print(f"Assemblair EVEX: {checked} exact positive encodings; {len(NEGATIVE)*2} rejects")
        if args.aircc:
            source, obj, raw = (wd / name for name in ("candidate.s", "candidate.o", "candidate.bin"))
            source.write_text(".text\n" + "\n".join(att for _, _, att in cases) + "\n")
            command([args.aircc, "-fintegrated-as", "-c", source, "-o", obj])
            command(["objcopy", "-O", "binary", "-j", ".text", obj, raw])
            assert raw.read_bytes() == b"".join(reference), "EVEX AIR IAS .text differs"
            print(f"AIR IAS EVEX: {len(cases)} exact encodings through -fintegrated-as")
        if platform.system() == "Linux" and platform.machine() == "x86_64" and shutil.which("cc"):
            run_native(wd, values)

if __name__ == "__main__":
    main()
