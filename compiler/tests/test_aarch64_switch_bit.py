"""Link real AIR AArch64 bitset switches with an independent C/QEMU harness."""
import os
from pathlib import Path
import shutil
import struct
import subprocess as sp
import sys
import tempfile


def find(env, name):
    path = shutil.which(os.environ.get(env, name))
    if path is None:
        print(f"AArch64 switch-bit test needs {name}", file=sys.stderr)
        sys.exit(77)
    return path


def run(*cmd):
    p = sp.run(cmd, capture_output=True, timeout=45)
    assert p.returncode == 0, (cmd, p.returncode, p.stdout, p.stderr)
    return p.stdout


def switch_ir(cases, values="", selector=0, param="u64"):
    lines = ["air 3.1", f"fn f u64 {param}"]
    for key, block in cases:
        lines.append(f"switchcase {key} {block}")
    default = max(block for _, block in cases) + 1
    lines += [f"switchmap 0 {len(cases)} {default}", "block 0",
              f"0 = arg {param} 0 0 0 0 0"]
    definitions = values.splitlines()
    lines += definitions
    lines.append(f"switch {selector} 0")
    for block in range(1, default + 1):
        value = len(definitions) + block
        lines += [f"block {block}", f"{value} = imm u64 0 0 0 0 {0 if block == default else block}",
                  f"ret {value}"]
    return "\n".join(lines) + "\n"


def hits(values):
    return [(v, 1) for v in values]


# Match the shared case in compiler/c23/frontend/lex.c's punctlen (the
# punctuation whose second '=' makes a two-byte token).
LEXER = hits((ord("!"), ord("*"), ord("/"), ord("="), ord("^")))
SOURCES = {
    "lexer": switch_ir(LEXER),
    "bounded": switch_ir(hits((0, 4, 5, 6, 7, 9, 11, 15)),
                         "1 = imm u64 0 0 0 0 15\n2 = and u64 0 1 0 0 0", 2),
    "wrapped": switch_ir(hits((-8, -4, 0, 1, 9, 16, 30, 55)), param="i64"),
    # Select on the first read; the discarded second read is still ordered.
    "ordered": switch_ir(LEXER, "1 = load u64 0 0 0 72 0\n2 = load u64 0 0 0 72 0", 1),
    "general": switch_ir([(0, 1), (1024, 2), (1048576, 3)]),
    # An ordinary masked conditional already used TBZ before this change.
    "single": ("air 3\nfn f u64 u64\nblock 0\n0 = arg u64 0 0 0 0 0\n"
               "1 = imm u64 0 0 0 0 137438953472\n2 = and u64 0 1 0 0 0\njnz 2 2\n"
               "block 1\n3 = imm u64 0 0 0 0 0\nret 3\n"
               "block 2\n4 = imm u64 0 0 0 0 1\nret 4\n"),
}
BITSETS = ("lexer", "bounded", "wrapped", "ordered")
C_HARNESS = r"""
typedef unsigned long u64;
extern u64 air_lexer(u64), air_bounded(u64), air_wrapped(u64), air_general(u64);
extern u64 air_single(u64);
extern u64 air_ordered(volatile u64 *);

__attribute__((noinline, used))
u64 ref_lexer(u64 c) {
    switch (c) {
    case '*': case '/': case '=': case '!': case '^': return 1;
    default: return 0;
    }
}
u64 ref_bounded(u64 x) {
    switch (x & 15) {
    case 0: case 4: case 5: case 6: case 7: case 9: case 11: case 15: return 1;
    default: return 0;
    }
}
u64 ref_wrapped(u64 x) {
    switch (x) {
    case (u64)-8: case (u64)-4: case 0: case 1:
    case 9: case 16: case 30: case 55: return 1;
    default: return 0;
    }
}
u64 ref_general(u64 x) {
    switch (x) {
    case 0: return 1;
    case 1024: return 2;
    case 1048576: return 3;
    default: return 0;
    }
}
int main(void) {
    volatile u64 source;
    u64 random=7;
    for (unsigned i=0; i<4352; ++i) {
        random=random*6364136223846793005ul+1;
        u64 x=i<256 ? i-32ul : (i&1 ? random : (random&127)-32ul);
        if (air_lexer(x)!=ref_lexer(x)) return 1;
        if (air_bounded(x)!=ref_bounded(x)) return 2;
        if (air_wrapped(x)!=ref_wrapped(x)) return 3;
        source=x;
        if (air_ordered(&source)!=ref_lexer(x)) return 4;
        if (air_general(x)!=ref_general(x)) return 5;
        if (air_single(x)!=((x>>37)&1)) return 8;
    }
    if (air_general(1024)!=2 || air_general(1048576)!=3) return 6;
    if (air_lexer(1ul<<63) || air_wrapped(1ul<<63)) return 7;
    return 0;
}
"""
ENTRY = r"""
.text
.globl _start
_start:
  bl main
  mov x8,#93
  svc #0
.section .note.GNU-stack,"",%progbits
"""


def words(data):
    return [word for word, in struct.iter_unpack("<I", data)]


def branch_bits(code):
    w = words(code)
    # TBZ bit zero, +8 bytes over the unchanged unconditional B slot.
    test = [i for i, insn in enumerate(w) if insn & 0xffffffe0 == 0x36000040]
    logical_and = [i for i, insn in enumerate(w) if insn & 0xfffffc00 == 0x92400000]
    return w, test, logical_and


def emit(airc, arch, directory, name, label):
    raw = directory / f"{label}.{name}.{arch}.bin"
    run(airc, "emit", arch, directory / (name+".air"), raw)
    return raw


def link(airc, directory, label, clang, linker, runner):
    captures = {}
    asm = [".text"]
    for name in SOURCES:
        raw = emit(airc, "aarch64", directory, name, label)
        captures[name] = raw.read_bytes()
        captures[name, "rv64"] = emit(airc, "rv64", directory, name, label).read_bytes()
        asm += [".p2align 2", f".globl air_{name}", f".type air_{name},%function",
                f"air_{name}:", f'.incbin "{raw}"', f".size air_{name}, .-air_{name}"]
    asm += [ENTRY]
    src = directory / (label+".s")
    obj = directory / (label+".o")
    exe = directory / (label+".elf")
    src.write_text("\n".join(asm))
    run(clang, "--target=aarch64-linux-gnu", "-c", src, "-o", obj)
    run(linker, "-m", "aarch64linux", "-static", "-e", "_start",
        obj, directory / "harness.o", "-o", exe)
    run(runner, exe)
    return exe, captures


def main():
    current, *base = (Path(arg).resolve() for arg in sys.argv[1:])
    assert len(base) <= 1
    clang = find("CLANG", "clang")
    linker = find("LD_LLD", "ld.lld")
    runner = find("QEMU_AARCH64", "qemu-aarch64")
    nm = find("LLVM_NM", "llvm-nm")
    with tempfile.TemporaryDirectory(prefix="air-aarch64-switch-bit-") as tmp:
        directory = Path(tmp)
        for name, src in SOURCES.items():
            (directory / (name+".air")).write_text(src)
        src = directory / "harness.c"
        src.write_text(C_HARNESS)
        run(clang, "--target=aarch64-linux-gnu", "-O2", "-ffreestanding", "-fno-lto",
            "-fno-stack-protector", "-c", src, "-o", directory / "harness.o")
        exe, code = link(current, directory, "current", clang, linker, runner)
        for name in BITSETS:
            w, test, old_and = branch_bits(code[name])
            assert len(test) == 1 and not old_and, (name, [hex(insn) for insn in w])
            i = test[0]
            assert w[i-1] & 0xffe0fc00 == 0x9ac02400, (name, hex(w[i-1]))  # LSRV
            assert w[i+1] & 0xfc000000 == 0x14000000  # B
            # The range guard is still present where no operand proof
            # removes it; NZCV is not consumed or changed by TBZ.
            guarded = any(insn & 0xff000010 == 0x54000000 for insn in w[:i])
            assert guarded == (name != "bounded"), (name, w)
            if name == "ordered":
                assert sum(insn & 0xffc00000 == 0xf9400000 for insn in w[:i]) == 2, w
        assert not branch_bits(code["general"])[1]
        assert sum(insn & 0xfff80000 == 0xb6280000 for insn in words(code["single"])) == 1
        sizes = {name: int(size, 16) for name, _, _, size in (
            line.split() for line in run(nm, "--format=posix", "-S", exe).decode().splitlines()
            if line.startswith(("air_lexer ", "ref_lexer ")))}
        if base:
            _, old = link(base[0], directory, "baseline", clang, linker, runner)
            for name in SOURCES:
                assert old[name, "rv64"] == code[name, "rv64"], name
                if name in BITSETS:
                    assert len(old[name]) == len(code[name])+4, name
                    assert not branch_bits(old[name])[1] and len(branch_bits(old[name])[2]) == 1
                else:
                    assert old[name] == code[name], name
            print(f"Lexer AArch64 bytes: AIR {len(old['lexer'])} → {sizes['air_lexer']}, "
                  f"Clang C {sizes['ref_lexer']}; RV64, general switch and ordinary bit branch unchanged")
        else:
            print(f"Lexer AArch64 bytes: AIR {sizes['air_lexer']}, Clang C {sizes['ref_lexer']}")
        print("Four AArch64 bitset switches: 4,352 QEMU values each; volatile loads and fallback retained")


if __name__ == "__main__":
    main()
