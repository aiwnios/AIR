#!/usr/bin/env python3
"""Check typed x86-64 memory operands against GNU as and actual AIR ELF."""
from dataclasses import dataclass
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

gas_only = sys.argv[1:] == ["--gas-only"]
if not gas_only:
    probe, aircc, host = map(os.path.abspath, sys.argv[1:4])
tools = {t: shutil.which(t) for t in ("as", "nm", "readelf", "objcopy", "objdump")}
missing = [t for t, path in tools.items() if not path]
if missing:
    print("SKIP: missing Assemblair memory QA tools: " + ", ".join(missing))
    sys.exit(77)
where = Path(__file__).resolve().parent
REG = ("rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
       "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15")
LEGAL_INDEX = tuple(r for r in REG if r != "rsp")
DISPS = (0, -1, -128, 127, -129, 128, -(1 << 31), (1 << 31) - 1)


@dataclass(frozen=True)
class Case:
    att: str
    length: int
    holyc: str = ""
    relocation: tuple = ()


def add(base, index, scale, d, force=0):
    """Make address-register roles explicit; index-only must keep a SIB."""
    if index is None:
        att_mem = f"{d}(%{base})"
    else:
        att_mem = f"{d}({'' if base is None else '%' + base},%{index},{scale})"
    holy_addr = (base or "") + (("+" if base else "") + f"{index}*{scale}" if index else "")
    if d:
        holy_addr += f"{d:+d}"
    prefix = f"{{disp{force * 8}}} " if force else ""
    if base is None:
        ndisp = 4
    elif force:
        ndisp = force
    elif d == 0 and base not in ("rbp", "r13"):
        ndisp = 0
    else:
        ndisp = 1 if -128 <= d <= 127 else 4
    sib = int(index is not None or base in ("rsp", "r12"))
    # REX.W/R + MOV opcode + ModRM + optional SIB + selected displacement.
    return Case(prefix+f"movq {att_mem},%r11", 3+sib+ndisp,
                "" if force else f"MOV R11,[{holy_addr.upper()}]")


fixed = [
    Case("movb (%rdi),%r9b", 3, "MOV R9B,[RDI]"),
    Case("movw -128(%rdi),%r9w", 5, "MOV R9W,[RDI-128]"),
    Case("movl 128(%r13),%r9d", 7, "MOV R9D,[R13+128]"),
    Case("movq %r9,-8(%r13,%r12,8)", 5, "MOV [R13+R12*8-8],R9"),
    Case("movb %dil,0(%r12)", 4, "MOV [R12],DIL"),
    Case("movb $0xa6,3(%rdi,%rsi,2)", 5, "MOV U8 [RDI+RSI*2+3],0xa6"),
    Case("movw $0xabcd,0(%rbp)", 6, "MOV I16 [RBP],0xabcd"),
    Case("movl $0x12345678,0(%r13)", 8, "MOV U32 [R13],0x12345678"),
    Case("movq $-1,128(%rsp)", 12, "MOV I64 [RSP+128],-1"),
    Case("leaq -0x81(%rbp,%r12,4),%r9", 8, "LEA R9,[RBP+R12*4-0x81]"),
    Case("leal 127(%r13,%r8,2),%r9d", 5, "LEA R9D,[R13+R8*2+127]"),
    Case("leaw -128(%r12),%r9w", 6, "LEA R9W,[R12-128]"),
    Case("movq 0(%rip),%r11", 7),
    Case("movl -128(%rip),%eax", 6),
    Case("movq ext_array(%rip),%r11", 7, "MOV R11,[RIP+ext_array]",
         relocation=(3, "R_X86_64_PC32", "ext_array", -4)),
    Case("movq ext_array-17(%rip),%r11", 7, "MOV R11,[RIP+ext_array-17]",
         relocation=(3, "R_X86_64_PC32", "ext_array", -21)),
    Case("leaq ext_array+17(%rip),%r9", 7, "LEA R9,[RIP+ext_array+17]",
         relocation=(3, "R_X86_64_PC32", "ext_array", 13)),
    Case("movb $0x5a,ext_array+4(%rip)", 7, "MOV U8 [RIP+ext_array+4],0x5a",
         relocation=(2, "R_X86_64_PC32", "ext_array", -1)),
    Case("movw $0x1234,ext_array+4(%rip)", 9, "MOV U16 [RIP+ext_array+4],0x1234",
         relocation=(3, "R_X86_64_PC32", "ext_array", -2)),
    Case("movl $0x12345678,ext_array+4(%rip)", 10, "MOV U32 [RIP+ext_array+4],0x12345678",
         relocation=(2, "R_X86_64_PC32", "ext_array", -4)),
    Case("movq $-1,ext_array+7(%rip)", 11, "MOV I64 [RIP+ext_array+7],-1",
         relocation=(3, "R_X86_64_PC32", "ext_array", -1)),
]
cases = fixed + [add(b, None, 1, d) for b in REG for d in DISPS]
cases += [add(None, i, s, d) for i in LEGAL_INDEX for s in (1, 2, 4, 8)
          for d in (0, -128, 128, -(1<<31), (1<<31)-1)]
cases += [add(b, i, s, DISPS[(REG.index(b)+REG.index(i)*3+s) % len(DISPS)])
          for b in REG for i in LEGAL_INDEX for s in (1, 2, 4, 8)]
cases += [add(b, i, 1 if i is None else 8, d, force)
          for b in ("rax", "rsp", "rbp", "r12", "r13")
          for i in (None, "r12")
          for d in (0, -128, 127) for force in (1, 4)]
cases += [add(None, i, s, 0, 4) for i in ("rax", "r12", "r13") for s in (1, 8)]
cases += [Case("{disp32} leaq ext_array+9(%rip),%r11", 7,
               relocation=(3, "R_X86_64_PC32", "ext_array", 5))]

with tempfile.TemporaryDirectory(prefix="assemblair-memory-") as tmp:
    wd = Path(tmp)
    log = wd/"external-as-called"
    poison = wd/"as"
    poison.write_text(f"#!/bin/sh\necho hit >> '{log}'\nexit 99\n")
    poison.chmod(0o755)
    guarded = dict(os.environ, AIRCC_AS=str(poison),
                   PATH=str(wd)+os.pathsep+os.environ.get("PATH", ""))

    def run(*cmd, fail=False, env=None):
        p = sp.run(cmd, cwd=wd, env=env, text=True, capture_output=True, timeout=60)
        if p.returncode != (1 if fail else 0):
            raise AssertionError((cmd, p.returncode, p.stdout, p.stderr))
        if fail:
            assert p.stderr.strip() in ("malformed instruction","unsupported instruction"), (cmd,p.stderr)
        return p.stdout

    def insn(dialect, text):
        data, kind, offset, addend, name = run(probe, dialect, text).rstrip("\n").split("\t")
        kind, offset, addend = int(kind), int(offset), int(addend)
        assert kind in (0, 1), (dialect, text, kind)
        if not kind:
            assert not offset and not addend and not name, (dialect, text, offset, addend, name)
        return bytes.fromhex(data), ((offset,"R_X86_64_PC32",name,addend) if kind else ())

    def labels(pairs, path, builder):
        parts = [".text"]
        for n, body in pairs:
            s = f"mem{n:04d}"
            parts += [f".globl {s}\n.type {s},@function\n{s}:", builder(body), f".size {s},.-{s}"]
        parts += ['.section .note.GNU-stack,"",@progbits']
        (wd/path).write_text("\n".join(parts)+"\n")

    def info(obj, raw):
        run(tools["objcopy"], "-O", "binary", "-j", ".text", obj, raw)
        text = (wd/raw).read_bytes()
        symbols = {}
        for line in run(tools["nm"], "--defined-only", "-S", obj).splitlines():
            m = re.fullmatch(r"([0-9a-f]+)\s+([0-9a-f]+)\s+T\s+mem(\d+)", line)
            if m:
                a, n, k = m.groups()
                symbols[int(k)] = (int(a,16), int(n,16))
        rel = []
        for line in run(tools["readelf"], "-Wr", obj).splitlines():
            m = re.fullmatch(r"\s*([0-9a-f]+)\s+[0-9a-f]+\s+(R_X86_64_\w+)\s+"
                             r"[0-9a-f]+\s+(\S+)\s+([+-])\s+([0-9a-f]+)\s*", line)
            if m:
                a, typ, name, sign, addend = m.groups()
                rel.append((int(a,16),typ,name,(-1 if sign=="-" else 1)*int(addend,16)))
        return text, symbols, sorted(rel)

    def verify(pairs, obj, raw):
        text, symbols, rel = info(obj, raw)
        by_case = {}
        expected = []
        assert set(symbols) == {n for n, _ in pairs}, symbols
        for n, c in pairs:
            a, count = symbols[n]
            if count != c.length:
                asm = run(tools["objdump"], "-drw", f"--disassemble=mem{n:04d}", obj)
                raise AssertionError((obj, c, count, asm))
            by_case[n] = (text[a:a+count], c.relocation)
            if c.relocation:
                off, kind, name, addend = c.relocation
                expected.append((a+off,kind,name,addend))
        assert rel == sorted(expected), (obj, rel, expected)
        return by_case

    enum = list(enumerate(cases))
    labels(enum, "gas.s", lambda c: c.att)
    run(tools["as"], "--64", "-o", "gas.o", "gas.s")
    reference = verify(enum, "gas.o", "gas.text")
    if gas_only:
        print(f"GNU as reference: {len(cases)} x86-64 addressing cases with independent sizes/fixups")
        sys.exit(0)

    typed = {}
    for n, c in enum:
        got = insn("att",c.att)
        assert got == reference[n], (c, got, reference[n])
        if c.holyc:
            got_holyc = insn("holyc",c.holyc)
            assert got_holyc == got, (c, got_holyc, got)
        typed[c] = got

    def bytes_and_reloc(enc):
        code, fix = enc
        def row(data):
            return ".byte " + ",".join(hex(b) for b in data) if data else ""
        if not fix:
            return row(code)
        off, kind, symbol, addend = fix
        return "\n".join((row(code[:off]),f".reloc ., {kind}, {symbol}{addend:+d}", row(code[off:])))

    old_text = [(n,c) for n,c in enum if not c.att.startswith("{")]
    labels(old_text, "air.s", lambda c: c.att)
    run(aircc, "-fintegrated-as", "-c", "air.s", "-o", "air.o", env=guarded)
    actual = verify(old_text, "air.o", "air.text")
    assert all(v == reference[n] for n,v in actual.items()), next(
        ((cases[n],v,reference[n]) for n,v in actual.items() if v != reference[n]), None)
    labels(enum, "typed.s", lambda c: bytes_and_reloc(typed[c]))
    run(aircc, "-fintegrated-as", "-c", "typed.s", "-o", "typed.o", env=guarded)
    assert verify(enum, "typed.o", "typed.text") == reference
    assert not log.exists()

    # Segment overrides are valid x64 memory operands; this was admitted
    # before the native-default IAS work. Compare the actual encoding to
    # GNU as instead of retaining the historical unsupported-form assertion.
    segmented = "movq %gs:0(%rax),%r11"
    (wd/"segment.s").write_text(".text\n"+segmented+"\n")
    run(tools["as"], "--64", "-o", "segment.o", "segment.s")
    run(tools["objcopy"], "-O", "binary", "-j", ".text", "segment.o", "segment.bin")
    code, reloc = insn("att", segmented)
    assert code == (wd/"segment.bin").read_bytes() and not reloc

    for dialect, text in (
        ("att","movq 0(%rax,%rsp,4),%r11"), ("att","movq 0(%eax),%r11"),
        ("att","movq 0(%rax,%r12,3),%r11"), ("att","movq 0(%rip,%rcx,2),%r11"),
        ("att","movq 0(,%rsp,1),%r11"), ("att","movq 42,%r11"),
        ("att","movq 2147483648(%rax),%r11"), ("att","movq -2147483649(%rax),%r11"),
        ("att","{disp8} movq 128(%rax),%r11"), ("att","{disp8} movq -129(%rax),%r11"),
        ("att","{disp8} movq 0(,%r12,8),%r11"), ("att","{disp8} movq ext_array(%rip),%r11"),
        ("att","{disp8} movq %rax,%r11"), ("att","movq ext_array@GOTPCREL(%rip),%r11"),
        ("att","movq ext_array(%rdi),%r11"),
        ("att","movq (%rax),(%r11)"), ("att","mov $1,(%rax)"),
        ("att","movq $0x80000000,(%rax)"), ("att","movb $0x100,(%rax)"),
        ("att","leab (%rax),%al"), ("att","lea (%rax),(%rdi)"),
        ("holyc","MOV R11,[RAX+RSP*8]"), ("holyc","MOV [RAX],0xa6"),
        ("holyc","MOV R11,[RAX+RDX+RCX]"), ("holyc","MOV R11,[RIP+7]"),
        ("holyc","MOV R11,[RIP]"), ("holyc","MOV R11,[RIP-ext_array]"),
        ("holyc","MOV R11,[RIP+RAX]"), ("holyc","MOV R11,[RIP+RIP]"),
        ("holyc","MOV R11,[RIP+ext_array+RAX]"), ("holyc","MOV R11,[RIP+ext_array*2]"),
        ("holyc","MOV R11,[RIP+ext_array+4+8]"), ("holyc","MOV R11,[RIP+ext_array+2147483648]"),
        ("holyc","MOV R11,[RIP+ext_array-2147483649]"), ("holyc","MOV R11,[RIP+ext_array@GOTPCREL]"),
        ("holyc","MOV [RIP+ext_array],1"), ("holyc","LEA AL,[RIP+ext_array]"),
        ("holyc","MOV [RIP+a],[RIP+b]"), ("holyc","ADD RAX,[RIP+ext_array]"),
        ("holyc","MOV R11,[RAX+2147483648]"), ("holyc","MOV R11,U8 [RAX]"),
    ):
        assert not run(probe,dialect,text,fail=True), (dialect,text)

    unit = where/"memory_validation.c"
    run(host, "-std=c11", "-O2", str(unit), "-I"+str(where), str(where/"assemblair.c"),
        str(where/"x64_encode.c"), "-o", "validate")
    run(str(wd/"validate"))

    def function(name, dialect, *seq):
        machine = "\n".join(bytes_and_reloc(insn(dialect,s)) for s in (*seq,"ret"))
        return f".globl {name}\n.type {name},@function\n{name}:\n{machine}\n.size {name},.-{name}\n"
    body = ".text\n"
    body += function("get_word","holyc","MOV RAX,[RDI+RSI*8-16]")
    body += function("put_word","holyc","MOV [RDI+RSI*8],RDX")
    body += function("put_byte","holyc","MOV U8 [RDI+RSI*2+3],0xa6")
    body += function("get_addr","holyc","LEA RAX,[RDI+RSI*4+7]")
    body += function("get_absolute","att","movq 0(,%rdi,8),%rax")
    body += function("get_global","att","movl ext_array+4(%rip),%eax")
    body += function("put_global","att","movl $0x12345678,ext_array+4(%rip)")
    (wd/"native.s").write_text(body+'.section .note.GNU-stack,"",@progbits\n')
    run(aircc,"-fintegrated-as","-c","native.s","-o","native.o",env=guarded)
    (wd/"oracle.c").write_text("""
#include <stdint.h>
#include <stddef.h>
extern uint64_t get_word(const uint64_t *, size_t);
extern void put_word(uint64_t *, size_t, uint64_t);
extern void put_byte(unsigned char *, size_t);
extern unsigned char *get_addr(unsigned char *, size_t);
extern uint64_t get_absolute(uintptr_t);
extern uint32_t get_global(void);
extern void put_global(void);
uint32_t ext_array[3]={0x30,0x76543210u,0x61};
int main(void) {
    uint64_t v[48];
    unsigned char bytes[128]={0};
    for(size_t j=0;j<48;j++) v[j]=0x5234abcd56908888ull+j*39521;
    for(size_t j=0;j<24;j++) {
        if(get_word(v+8,j)!=v[6+j] || get_absolute((uintptr_t)(v+j)/8)!=v[j])
            return 1;
        if(get_addr(bytes,j)!=bytes+7+j*4) return 2;
    }
    put_word(v,7,0x4abcde987u);
    if(v[7]!=0x4abcde987u || v[6]!=0x5234abcd56908888ull+6*39521 ||
       v[8]!=0x5234abcd56908888ull+8*39521) return 3;
    put_byte(bytes,7);
    for(size_t j=0;j<sizeof bytes;j++) if(bytes[j]!=(j==17?0xa6:0)) return 4;
    if(get_global()!=0x76543210u) return 5;
    put_global();
    if(get_global()!=0x12345678u || ext_array[0]!=0x30 || ext_array[2]!=0x61) return 6;
    return 0;
}
""")
    run(host,"-O2","oracle.c","native.o","-o","oracle")
    run(str(wd/"oracle"))
    assert not log.exists()

print(f"{len(cases)} Assemblair addressing cases: GNU/AIR ELF bytes, sizes, fixups, negatives and native runtime")
