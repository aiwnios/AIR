"""Differential and execution check for the private Assemblair adapter."""
import os
import pathlib
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

probe, aircc, host = map(os.path.abspath, sys.argv[1:4])
if not all(shutil.which(x) for x in ("readelf","objcopy","nm","as")):
    sys.exit(77)

def run(*cmd, env=None):
    p = subprocess.run(cmd,text=True,capture_output=True,timeout=60,env=env)
    if p.returncode:
        raise AssertionError((cmd,p.returncode,p.stdout,p.stderr))
    return p.stdout

def encode(dialect,text):
    encoded,kind,offset,addend,name = run(probe,dialect,text).rstrip("\n").split("\t")
    return bytes.fromhex(encoded),int(kind),int(offset),int(addend),name

# First eight entries are actual no-memory HolyC examples from
# Aiwnios 44cdac77, Src/UAsmX64.HC. The GAS side is the semantic translation,
# not a claim that the old encoder chooses the same instruction length.
pairs = (
    ("ADD AL,0xfe","addb $0xfe,%al"),
    ("ADD RAX,0xf00f1e","addq $0xf00f1e,%rax"),
    ("AND RAX,0xf00f1e","andq $0xf00f1e,%rax"),
    ("CMP AL,0xfe","cmpb $0xfe,%al"),
    ("MOV DIL,1","movb $1,%dil"),
    ("MOV RDI,1","movq $1,%rdi"),
    ("OR RBX,0x112233","orq $0x112233,%rbx"),
    ("SUB EAX,1","subl $1,%eax"),
    # New stress cases for register order, negative immediates and fixups.
    ("MOV R9,R12","movq %r12,%r9"),
    ("XOR R15D,R8D","xorl %r8d,%r15d"),
    ("ADD R10,-1","addq $-1,%r10"),
    ("CALL external_helper+7","call external_helper@PLT+7"),
    ("JNZ external_branch-3","jne external_branch-3"),
    ("JMP external_jump","jmp external_jump"),
    ("RET","ret"),
)

# Real legacy AsmBuf (Aiwnios 44cdac77) accepted these forms and produced
# these exact bytes except its redundant REX.W prefix on the U8 store and
# its fixed disp32 for the SIB+8 case (see forced-width assertions below).
memory_pairs = (
    ("LEA R15,[R14+R15*8]","leaq (%r14,%r15,8),%r15","4f 8d 3c fe"),
    ("MOV RBX,[RAX]","movq (%rax),%rbx","48 8b 18"),
    ("MOV [RAX],RBX","movq %rbx,(%rax)","48 89 18"),
    ("MOV U8 [RAX],1","movb $1,(%rax)","c6 00 01"),
    ("MOV U64[ RAX],0x112233","movq $0x112233,(%rax)","48 c7 00 33 22 11 00"),
    ("MOV RCX,[RBP]","movq (%rbp),%rcx","48 8b 4d 00"),
    ("MOV RCX,[R13]","movq (%r13),%rcx","49 8b 4d 00"),
    ("MOV RBX,[RSP+8]","movq 8(%rsp),%rbx","48 8b 5c 24 08"), # AUTO, not legacy
    ("LEA AX,[RBX+R12*4-128]","leaw -128(%rbx,%r12,4),%ax",None),
    ("MOV [RDI+RSI*8+8],RDX","movq %rdx,8(%rdi,%rsi,8)",None),
    ("MOV RAX,[RDI+RSI*8+8]","movq 8(%rdi,%rsi,8),%rax",None),
    ("LEA RAX,[RDI+RSI*8+8]","leaq 8(%rdi,%rsi,8),%rax",None),
)
memory_att = (
    "movq -2147483648(%rbx),%r11", "movq 2147483647(%rbx),%r11",
    "movl (,%r12,1),%edi", "movb 31(,%rax,8),%spl",
    "movw %r8w,127(%rsp,%rbx,4)", "movb %dil,128(%rax)",
    "movq (%r12),%rcx", "movq 0(%rip),%r11",
    "leal external_object-17(%rip),%edx", "movq external_object+7(%rip),%r15",
    "movq $1, external_object+5(%rip)", "movw $3, external_object-3(%rip)",
    "{disp8} movq 0(%rax),%r11", "{disp32} movq 0(%rax),%r11",
    "{disp8} movq -128(%rsp,%r12,4),%rax", "{disp8} movq 127(%r13),%rax",
    "{disp32} movq 8(%rsp),%rbx", "{disp32} movq -8(%r13),%rax",
    "{disp32} leaq 0(,%r12,8),%rax", "{disp32} leaq external_object+23(%rip),%rax",
)

def assembled_data(path,raw):
    run("objcopy","-O","binary","-j",".text",str(path),str(raw))
    relocs=[]
    for line in run("readelf","-Wr",str(path)).splitlines():
        match = re.match(r"\s*([0-9a-f]+)\s+[0-9a-f]+\s+(R_X86_64_[A-Z0-9]+)\s+[0-9a-f]+\s+(\S+)\s+([-+])\s+([0-9a-f]+)",line)
        if match:
            addr,kind,name,sign,addend=match.groups()
            relocs.append((int(addr,16),kind,name,(-1 if sign=="-" else 1)*int(addend,16)))
    return raw.read_bytes(),relocs

def sequence_data(instructions):
    expected,relocs=bytearray(),[]
    for instruction in instructions:
        code,kind,offset,addend,name = encode("att",instruction)
        if kind:
            relocs.append((len(expected)+offset,{1:"R_X86_64_PC32",2:"R_X86_64_PLT32"}[kind],name,addend))
        expected.extend(code)
    return bytes(expected),relocs

with tempfile.TemporaryDirectory(prefix="assemblair-") as directory:
    d = pathlib.Path(directory)
    run(probe)
    # This translation unit must have no dependency on the old text entry
    # or instruction-formatting functions. Parsers can still parse numbers.
    adapter = d/"adapter.o"
    run(host,"-std=c11","-c",str(pathlib.Path(__file__).with_name("assemblair.c")),"-o",str(adapter))
    refs = {line.split()[-1] for line in run("nm","-u",str(adapter)).splitlines() if line.strip()}
    assert "air_ias_x64_encode_typed" in refs and "air_ias_x64_encode" not in refs, refs
    assert not ({"snprintf","sprintf","vsnprintf","vsprintf"} & refs), refs
    for holyc,att in pairs:
        left,right = encode("holyc",holyc),encode("att",att)
        assert left==right,(holyc,att,left,right)
    for holyc,att,exact in memory_pairs:
        left,right = encode("holyc",holyc),encode("att",att)
        assert left==right,(holyc,att,left,right)
        if exact:
            assert left[0]==bytes.fromhex(exact),(holyc,left,exact)
    instructions=[att for _,att in pairs]+[att for _,att,_ in memory_pairs]
    instructions.extend(text for text in memory_att if not text.startswith("{"))
    asm,obj,raw = d/"reference.s",d/"reference.o",d/"reference.bin"
    asm.write_text(".text\n"+"\n".join(instructions)+"\n")
    poison,log = d/"as",d/"external-called"
    poison.write_text(f"#!/bin/sh\ntouch {shlex.quote(str(log))}\nexit 91\n")
    poison.chmod(0o700)
    env = dict(os.environ,AIRCC_AS=str(poison))
    run(aircc,"-fintegrated-as","-c",str(asm),"-o",str(obj),env=env)
    actual=assembled_data(obj,raw)
    assert actual==sequence_data(instructions),actual
    assert not log.exists()

    gas=[att for _,att,_ in memory_pairs]+list(memory_att)
    asm.write_text(".text\n"+"\n".join(gas)+"\n")
    run("as","--64",str(asm),"-o",str(obj))
    actual=assembled_data(obj,raw)
    assert actual==sequence_data(gas),actual
    assert encode("att","{disp32} movq 8(%rsp),%rbx")[0]==bytes.fromhex("48 8b 9c 24 08 00 00 00")
    assert encode("att","movq $1, external_object+5(%rip)")[1:]==(1,3,-3,"external_object")
    for dname,invalid in (
        ("att","{disp8} leaq external_object(%rip),%rax"),
        ("att","{disp8} movq (,%r12,8),%rax"),
        ("att","{disp8} movq 128(%rax),%rbx"),
        ("att","{disp8} movq -129(%rax),%rbx"),
        ("att","{disp32} movq %rax,%rcx"),
        ("att","movq (%rax,%rsp,2),%rcx"),
        ("att","movq (%rax,%eax,2),%rcx"),
        ("att","movq (%rax,%rbx,16),%rcx"),
        ("att","movq loc(%rax),%rcx"),
        ("att","movq loc@GOTPCREL(%rip),%rcx"),
        ("att","movq loc@PLT(%rip),%rcx"),
        ("att","movq .(%rip),%rcx"),
        ("att","movq 2147483648(%rax),%rcx"),
        ("att","movq -2147483649(%rax),%rcx"),
        ("att","movq %rax,(%rdi,,4)"),
        ("att","movq %rax,(%rdi"),
        ("att","movq (%rax),(%rbx)"),
        ("att","mov $1,(%rbx)"),
        ("att","movq $0x80000000,(%rbx)"),
        ("att","leab (%rbx),%al"),
        ("att","leaq (%rbx),(%rsi)"),
        ("holyc","MOV RAX,[0x40]"),
        ("holyc","MOV RAX,[RAX+RSP*2]"),
        ("holyc","MOV RAX,[RAX+RBX*3]"),
        ("holyc","MOV RAX,[RAX+1+2]"),
        ("holyc","MOV RAX,U32 [RAX]"),
        ("holyc","MOV RAX,[FS:RBX]"),
        ("holyc","MOV [RAX],1"),
        ("holyc","MOV QWORD PTR [RAX],1"),
    ):
        p=subprocess.run((probe,dname,invalid),text=True,capture_output=True,timeout=60)
        assert p.returncode==1 and not p.stdout,(dname,invalid,p.returncode,p.stdout,p.stderr)

    # Supply the adapter's actual bytes, not its AT&T spelling, to the
    # native object writer for a function called across the C SysV ABI.
    def bytes_for(instructions):
        return b"".join(encode("holyc",text)[0] for text in instructions)
    def function(name,body):
        return (f".globl {name}\n.type {name},@function\n{name}:\n.byte "
                + ",".join(hex(b) for b in body) + f"\n.size {name},.-{name}\n")

    short = bytes_for(("MOV RAX,35","ADD RAX,7","RET"))
    # Measured actual AsmBuf output from Aiwnios 44cdac77. The longer
    # sequence can use an equivalent ModRM encoding of the register moves.
    assert short==bytes.fromhex("48 c7 c0 23 00 00 00 48 83 c0 07 c3")
    moves=("MOV RAX,35","ADD RAX,7","MOV R10,RAX","SUB R10,3","MOV RAX,R10","RET")
    legacy_moves=bytes.fromhex("48 c7 c0 23 00 00 00 48 83 c0 07 4c 8b d0 49 83 ea 03 49 8b c2 c3")
    asm.write_text(".text\n"
                   + function("from_assemblair",bytes_for(("MOV RAX,RDI","ADD RAX,42","XOR RAX,3","RET")))
                   + function("legacy_constant",short)
                   + function("assemblair_moves",bytes_for(moves))
                   + function("legacy_moves",legacy_moves)
                   + function("indexed_mem",bytes_for(("MOV [RDI+RSI*8+8],RDX","MOV RAX,[RDI+RSI*8+8]","RET")))
                   + function("indexed_lea",bytes_for(("LEA RAX,[RDI+RSI*8+8]","RET")))
                   + '.section .note.GNU-stack,"",@progbits\n')
    run(aircc,"-fintegrated-as","-c",str(asm),"-o",str(obj),env=env)
    oracle,exe=d/"oracle.c",d/"oracle"
    oracle.write_text("extern unsigned long from_assemblair(unsigned long);\n"
                      "extern unsigned long legacy_constant(void);\n"
                      "extern unsigned long assemblair_moves(void),legacy_moves(void);\n"
                      "extern long indexed_mem(long *,long,long);\n"
                      "extern long *indexed_lea(long *,long);\n"
                      "int main(void){long area[16]={0};for(long i=0;i<15;i++)"
                      "if(indexed_mem(area,i,i+4)!=i+4||area[i+1]!=i+4||indexed_lea(area,i)!=&area[i+1])return 2;"
                      "if(area[0]!=0)return 3;for(unsigned long i=0;i!=256;i++)"
                      "if(from_assemblair(i)!=((i+42)^3))return 1;"
                      "return legacy_constant()!=42||assemblair_moves()!=39||legacy_moves()!=39;}\n")
    run(host,str(oracle),str(obj),"-o",str(exe))
    run(str(exe))
    assert not log.exists()

print("Assemblair typed checks, real HolyC examples, GNU as and AIRcc bytes/ELF fixups and execution passed")
