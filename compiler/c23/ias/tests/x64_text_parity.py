"""Snapshot and verify the legacy x64 IAS status, bytes and fixup contract.

Record at a known-good commit with --snapshot; compare a new tree against
it with --compare. New VEX/EVEX forms have their own external byte oracle.
"""
import argparse
import json
from pathlib import Path
import subprocess as sp
import tempfile

NULLARY = (
    "ret retq nop leave pause ud2 endbr64 cld std pushfq popfq cltq cqto cltd "
    "scasb lodsb stosb movsb movsw movsl movsq fldz fld1 fchs faddp fmulp fsubrp fdivrp"
).split()
PREFIXES = ("rep", "repe", "repz", "repne", "repnz")
CONDS = ("o no b ae e ne be a s ns p np l ge le g c nae nb nc z nz na nbe pe po nge nl ng nle").split()
EXTS = dict(movzbl=("b", "l"), movzbq=("b", "q"), movzwl=("w", "l"),
            movzwq=("w", "q"), movsbl=("b", "l"), movsbq=("b", "q"),
            movswl=("w", "l"), movswq=("w", "q"), movslq=("l", "q"))
ADDR = ("(%rax)", "(%rsp)", "(%rbp)", "(%r12)", "(%r13)", "-128(%r15)",
        "127(%rbx,%r11,8)", "128(%rax,%r12,8)", "-129(%r12,%r9,4)",
        "0x12345678(,%r12,4)", "-2147483648(%rbx,%rcx,2)",
        "2147483647(%r8,%r14)", "123(%rip)", "extern_data-8(%rip)",
        "Case_Sensitive$+6(%rbx,%rcx,8)")
FP = ("fldt flds fldl fstpt fstps fstpl fildq fistpq fldcw fnstcw").split()
GPRS = {"b": ("%al", "%bl", "%r9b", "%spl"), "w": ("%ax", "%bx", "%r9w", "%sp"),
        "l": ("%eax", "%ebx", "%r9d", "%esp"), "q": ("%rax", "%rbx", "%r9", "%rsp")}

def corpus():
    rows = list(NULLARY)
    for p in PREFIXES:
        rows.extend([p] + [f"{p} {i}" for i in ("scasb", "lodsb", "stosb", "movsb",
                                               "movsw", "movsl", "movsq", "addq")])
    for c in CONDS:
        rows.extend([f"j{c} external@PLT+7", f"j{c} .+129", f"j{c} .+130",
                     f"set{c} %al", f"set{c} %spl", f"set{c} 4(%r8,%r9,2)"])
    for op in ("call", "callq", "jmp", "jmpq", "jle", "jne"):
        rows.extend(f"{op} {arg}" for arg in (
            "target", "Case_Sensitive$", ".Lhere-2147483648", "17f+7", "12b-6",
            ".-126", ".-127", ".+129", ".+130", ".-2147483648", ".+2147483647",
            "*%r9", "*16(%r9,%r11,4)", "*target-8(%rip)", "*%eax", "*%rsp"))
    for addr in ADDR:
        rows.extend(f"{op} {addr}" for op in FP)
        rows.extend([f"pushq {addr}", f"popq {addr}"])
    rows.extend(["pushq %r11", "popq %r8", "push %rax", "pop %rbp",
                 "fstp %st(1)", "fstp %st", "fucomip %st(1),%st"] +
                [f"{op} %st,%st(1)" for op in ("faddp", "fmulp", "fsubrp", "fdivrp")])
    for op in ("movsd", "movss", "movaps", "movups"):
        rows.extend([f"{op} %xmm1,%xmm15"] +
                    [f"{op} {a},%xmm15" for a in ADDR] +
                    [f"{op} %xmm15,{a}" for a in ADDR])
    for op, (src, dst) in EXTS.items():
        rows.extend([f"{op} {GPRS[src][2]},{GPRS[dst][2]}",
                     f"{op} 17(%r12,%r10,8),{GPRS[dst][1]}"])
    for w, (a, b, hi, low) in GPRS.items():
        for op in ("mov", "xchg", "add", "or", "adc", "sbb", "and", "sub", "xor", "cmp", "test"):
            rows.extend([f"{op}{w} {a},{hi}", f"{op}{w} {hi},{low}",
                         f"{op}{w} {low},{b}", f"{op}{w} {a},{a}"])
            for addr in ADDR:
                rows.extend([f"{op}{w} {addr},{hi}", f"{op}{w} {hi},{addr}"])
            if op != "xchg":
                for n in ("-129", "-128", "-1", "0", "127", "128", "255", "256",
                          "0x80000000", "0xffffffff", "0xffffffffffffffff"):
                    rows.extend([f"{op}{w} ${n},{a}", f"{op}{w} ${n},{hi}",
                                 f"{op}{w} ${n},data-3(%rip)"])
        for op in ("inc", "dec", "not", "neg", "mul", "imul", "div", "idiv"):
            rows.extend([f"{op}{w} {hi}", f"{op}{w} {low}", f"{op}{w} -129(%r12,%r14,2)"])
        if w != "b":
            rows.extend([f"lea{w} {addr},{hi}" for addr in ADDR])
            for op in ("bt", "bts", "btr", "btc"):
                rows.extend([f"{op}{w} $31,{hi}", f"{op}{w} {a},{hi}",
                             f"{op}{w} $255,wordtab(%rip)"])
            for op in ("bsf", "bsr", "imul"):
                rows.extend([f"{op}{w} {a},{hi}", f"{op}{w} 4(%r8,%r9,2),{hi}"])
            rows.extend([f"shld{w} %cl,{hi},{b}", f"shld{w} %cl,{hi},-8(%r12,%r14,8)"])
        for op in ("rol", "ror", "rcl", "rcr", "shl", "shr", "sal", "sar"):
            rows.extend(f"{op}{w} {n},{hi}" for n in ("%cl", "%dl", "$0", "$1", "$2", "$255", "$256"))
            rows.append(f"{op}{w} $3,end_slot-2(%rip)")
    for n in ("-9223372036854775808", "-2147483649", "-2147483648", "2147483647",
              "2147483648", "0xffffffffffffffff"):
        rows.extend([f"movabsq ${n},%r9", f"movq ${n},%r9", f"movq ${n},8(%r13)"])
    rows.extend([
        "", "   ", "movq %rax,", "movq ,%rax", "movq %rax,%rcx,%rdx,%rbx",
        "movq (%rax,%rcx,4,%rdx),%rdx", "movq 0(%rax,%rsp,2),%r15",
        "movq 0(%rax,%rcx,3),%r15", "movq 0(%rax,%ecx,2),%r15",
        "movq (,%rcx,8),%rax", "movq (),%rax", "movq (%rax,%rip,2),%rax",
        "movq (%r16),%rax", "movq %r01,%rax", "movq %eax,%rax",
        "movq 1(%rbx), 2(%rdi)", "movq (%rip,%rax),%rcx",
        "movq foo@PLT(%rip),%rax", "movq 2147483648(%rax),%rax",
        "movq -2147483649(%rax),%rax", "movq (%rax,%rcx,4), %ymm0",
        "xchgb %ah,%bl", "xchgb %ah,%spl", "xchgb %ah,%r8b",
        "xchgb %ah,(%r8)", "xchgb %ah,1(%rbx,%r12,4)",
        "movq %rax,%rdx)", "movq (%rax,%rdx", "movq $0x,%rax",
        "addq $18446744073709551616,%rax", "call foo+2147483648",
        "call foo@PLTextra", "ret junk", "hlt", "not_an_opcode %rbx,%rax",
        "call " + "x" * 256, "nop " + "x" * 1021,
    ])
    return tuple(dict.fromkeys(rows))

# Hand-computed checks against independent machine field/fixup contracts,
# so merely reproducing the baseline is insufficient for these boundary cases.
EXACT = {
    "call target@PLT+7": "1|e800000000|2|1|3|target",
    "jle target-8": "1|0f8e00000000|2|2|-12|target",
    "movq target+5(%rip),%r9": "1|4c8b0d00000000|1|3|1|target",
    "cmpq $127,target-3(%rip)": "1|48833d000000007f|1|3|-8|target",
    "movl %eax,target+7(%r12,%rcx,2)": "1|4189844c00000000|3|4|7|target",
    "je .+129": "1|747f|0|0|0|",
    "je .+130": "1|0f847c000000|0|0|0|",
    "jne .-126": "1|7580|0|0|0|",
    "movq $2147483648,%r9": "1|49b90000008000000000|0|0|0|",
    "movq $-2147483648,8(%r13)": "1|49c7450800000080|0|0|0|",
    "xchgb %ah,%bl": "1|86e3|0|0|0|",
    "xchgb %ah,%spl": "0",
    "xchgb %ah,1(%rbx,%r12,4)": "0",
}

def outputs(args, wd, rows, typed_route):
    ias = args.source_root / "compiler/c23/ias"
    probe = wd / ("probe-typed" if typed_route else "probe-direct")
    sources = [Path(__file__).with_name("x64_text_probe.c"), ias / "ias_x64.c"]
    flags = []
    if typed_route:
        sources.append(args.source_root / "compiler/tools/assemblair/assemblair.c")
        flags.append("-DAIR_EXPERIMENTAL_ASSEMBLAIR=1")
    sp.run([args.cc, "-std=c11", "-O2", "-I", ias, *flags, *sources, "-o", probe],
           check=True, timeout=90)
    p = sp.run([probe], input="\n".join(rows) + "\n", text=True, capture_output=True,
               check=True, timeout=20)
    lines = p.stdout.splitlines()
    assert len(lines) == len(rows), (len(lines), len(rows), p.stderr)
    return dict(zip(rows, lines))

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="cc")
    parser.add_argument("--source-root", default=Path(__file__).resolve().parents[4],
                        type=lambda s: Path(s).resolve())
    action = parser.add_mutually_exclusive_group()
    action.add_argument("--snapshot", type=Path)
    action.add_argument("--compare", type=Path)
    args = parser.parse_args()
    rows = tuple(dict.fromkeys((*corpus(), *EXACT)))
    result = {}
    with tempfile.TemporaryDirectory(prefix="x64-ias-parity-") as tmp:
        for route in ("default", "experimental-typed-first"):
            result[route] = outputs(args, Path(tmp), rows, route != "default")
            for asm, expected in EXACT.items():
                assert result[route][asm] == expected, (route, asm, result[route][asm], expected)
    if args.snapshot:
        args.snapshot.write_text(json.dumps(result, indent=2) + "\n")
    if args.compare:
        baseline = json.loads(args.compare.read_text())
        assert baseline.keys() == result.keys()
        mismatches = []
        for route in result:
            assert baseline[route].keys() == result[route].keys()
            mismatches.extend((route, asm, baseline[route][asm], got)
                              for asm, got in result[route].items() if baseline[route][asm] != got)
        for row in mismatches[:30]:
            print("DIFF", *row, sep=" | ")
        assert not mismatches, f"{len(mismatches)} changed status/byte/fixup results"
    print(f"{len(rows)} x64 IAS cases × {len(result)} routes; {len(EXACT)} hard field/fixup controls")

if __name__ == "__main__":
    main()
