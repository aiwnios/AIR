"""Portable CLI tests plus independent LLVM and optional real QEMU execution."""
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

tool=Path(sys.argv[1]).resolve()

def line(arch, text, expect=True):
    p=sp.run([tool,arch,text],capture_output=True,timeout=10)
    if expect:
        assert not p.returncode and re.fullmatch(rb"[0-9a-f]{8}\n",p.stdout), (arch,text,p)
        return bytes.fromhex(p.stdout.decode())
    assert p.returncode and not p.stdout, (arch,text,p)

a64 = [
    "nop","ret","ret x12","br x7","blr x9",
    "mov x0,x30","mov w30,w0","mov sp,x7","mov w8,wsp","mov xzr,x0",
    "movz x3,#4660,lsl #48","movz wzr,#0",
    "movk w4,#65535,lsl #16","cmp sp,#1","cmp x3,x8",
    "add sp,sp,#0","adds xzr,sp,#4095,lsl #12","subs wzr,wsp,#4095",
    "ldr x2,[sp]","str xzr,[x30,#32760]","ldr w7,[x15,#16380]","str w0,[sp,#4]",
]
for op in ("add","sub","adds","subs","and","orr","eor"):
    a64 += [f"{op} {r}1,{r}2,{r}30" for r in ("x","w")]
for op in ("b","bl"):
    a64 += [f"{op} #{n}" for n in (-134217728,-4,0,4,134217724)]
for op in ("b.eq","b.ne","b.cs","b.lo","b.ge","b.lt","b.mi","b.nv","cbz w7,","cbnz x30,"):
    a64 += [f"{op} #{n}" for n in (-1048576,-4,0,4,1048572)]

rv = [
    "nop","ret","lui t6,0xfffff","auipc x31,0","jalr zero,0(ra)",
    "ld x31,0(x30)","sd x1,0(fp)","addi a7,a0,-2048","addi x0,x0,2047",
]
rv += [f"{op} t6,s0,x31" for op in ("add","sub","and","or","xor","sll","srl","sra","slt","sltu")]
for imm in (-2048,0,2047):
    rv += [f"{op} a0,fp,{imm}" for op in ("addi","andi","ori","xori","slti","sltiu")]
    rv += [f"{op} a3,{imm}(a1)" for op in ("lb","lbu","lh","lhu","lw","lwu","ld","sb","sh","sw","sd")]
rv += [f"{op} t0,t5,{imm}" for op in ("slli","srli","srai") for imm in (0,31,32,63)]
for op in ("beq","bne","blt","bge","bltu","bgeu"):
    rv += [f"{op} a0,zero,{imm}" for imm in (-4096,-2,0,2,4094)]
rv += [f"jal ra,{imm}" for imm in (-1048576,-2,0,2,1048574)]

bad_a64 = [
    "add x31,x0,x1","add x0,x0,w0","add x0,xzr,#1","add xzr,x0,#1",
    "subs sp,sp,#1","cmp x0,#4096","add sp,sp,x1","add x0,x1,#1,lsl #8",
    "and x0,x1,#1","ldr x0,[xzr]","str w0,[w1]","ldr x0,[x1,#7]",
    "str x0,[sp,#32768]","ldr w0,[x1,#-4]","str x0,[x1],#8",
    "movz w0,#1,lsl #32","movk x0,#65536","mov sp,xzr","ret lr","br sp",
    "b #134217728","b #-134217732","b #2","b.eq #-1048580",
    "b.ne #1048576","b.not #4","cbnz w0,# six","bl symbol","ret;ret",
]
bad_rv = [
    "add x32,x0,x1","add a9,a0,a1","add zero,w0,x30","add x00,x0,a1",
    "addi a0,a1,2048","addi a0,a1,-2049","srai x0,x1,64","srli x0,x1,-1",
    "ld x0,4096(a1)","sd x1,-2049(x2)","sw x0,0(x32)","lw x0,(x1",
    "lui a0,-1","auipc a0,0x100000","bne x1,x2,4096","beq x1,x2,-4098",
    "blt x1,x2,1","jal x1,1048576","jal x1,-1048578","jal x1,symbol",
    "jalr x0,0(x1),4","li t0,20","c.nop",
]
for arch, triple, good, bad in [
    ("aarch64","aarch64",a64,bad_a64),("rv64","riscv64",rv,bad_rv)
]:
    emitted=[line(arch,s) for s in good]
    for s in bad+["", "nop\nret", "dummy: nop", "a"*70, "nop # comment"]:
        line(arch,s,False)
    oracle=shutil.which("llvm-mc")
    if oracle:
        p=sp.run([oracle,"-triple="+triple,"-show-encoding"],input=("\n".join(good)+"\n").encode(),
                 check=True,capture_output=True,timeout=30)
        ref=[bytes(int(x,16) for x in re.findall(rb"0x[0-9a-f]+", enc)) for enc in
             re.findall(rb"encoding: \[([^\]]+)\]",p.stdout)]
        assert len(ref)==len(emitted),(p.stdout,p.stderr)
        for text,have,want in zip(good,emitted,ref):
            assert have==want,(arch,text,have.hex(),want.hex())
        print(arch,len(good),"LLVM byte comparisons")
    else:
        print(arch,"LLVM byte comparison skipped (llvm-mc not installed)")
    # Fixed independent known encodings still run in environments without LLVM.
    assert emitted[0]==bytes.fromhex("1f2003d5" if arch=="aarch64" else "13000000")
    assert emitted[1]==bytes.fromhex("c0035fd6" if arch=="aarch64" else "67800000")

with tempfile.TemporaryDirectory(prefix="assemblair-target-") as tmp:
    wd=Path(tmp)
    for arch,triple,qemu,pre,body,control in [
        ("aarch64","aarch64-linux-gnu","qemu-aarch64",
         "bl body\nmov x8,#93\nsvc #0",
         ["sub sp,sp,#16","movz x0,#38","str x0,[sp]","ldr x1,[sp]","add x0,x1,#4",
          "add sp,sp,#16","cmp x0,#42","b.eq #8","movz x0,#99","ret"],"b.ne #8"),
        ("rv64","riscv64-linux-gnu","qemu-riscv64",
         "call body\nli a7,93\necall",
         ["addi sp,sp,-16","addi a0,zero,38","sd a0,0(sp)","ld a1,0(sp)","addi a0,a1,4",
          "addi sp,sp,16","addi a1,zero,42","beq a0,a1,8","addi a0,zero,99","ret"],"bne a0,a1,8"),
    ]:
        clang=shutil.which("clang")
        if not (clang and shutil.which("ld.lld") and shutil.which(qemu)):
            print(arch,"execution skipped (need Clang, LLD and target QEMU)")
            continue
        (wd/"wrapper.s").write_text(".text\n.globl _start\n_start:\n"+pre+
                                    '\n.p2align 2\nbody:\n.incbin "body.bin"\n')
        for variant,code in [(42,body),(99,body[:7]+[control]+body[8:])]:
            # Only the small Linux startup wrapper is externally assembled.
            (wd/"body.bin").write_bytes(b"".join(line(arch,s) for s in code))
            sp.run([clang,"--target="+triple,"-fuse-ld=lld","-nostdlib","-static",
                    "wrapper.s","-o","run"],cwd=wd,check=True,capture_output=True,timeout=30)
            p=sp.run([qemu,"./run"],cwd=wd,capture_output=True,timeout=30)
            assert p.returncode==variant,(arch,variant,p)
        print(arch,"emitted arithmetic/memory/branch body returned 42; inverted branch returned 99")
