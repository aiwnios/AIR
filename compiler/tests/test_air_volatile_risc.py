"""Decode actual AIR bytes and execute the same AArch64/RV64/s390x Linux ELFs."""
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile


def find(env, default):
    name = os.environ.get(env, default)
    path = shutil.which(name)
    if path is None:
        print(f"native volatile qualification requires {name}", file=sys.stderr)
        sys.exit(77)
    return path


emit = str(Path(sys.argv[1]).resolve())
target = sys.argv[2]
clang = find("CLANG", "clang")
linker = find("LD_LLD", "ld.lld")
objdump = find("LLVM_OBJDUMP", "llvm-objdump")
if target == "aarch64":
    qemu = find("QEMU_AARCH64", "qemu-aarch64")
    triple, flags = "aarch64-linux-gnu", []
    asm = "bl test\nmov x8,#93\nsvc #0"
elif target == "rv64":
    qemu = find("QEMU_RISCV64", "qemu-riscv64")
    triple, flags = "riscv64-linux-gnu", ["-march=rv64gc", "-mabi=lp64d"]
    asm = "call test\nli a7,93\necall"
elif target == "s390x":
    qemu = find("QEMU_S390X", "qemu-s390x")
    triple, flags = "s390x-linux-gnu", ["-march=z10"]
    asm = "brasl %r14,test\nlghi %r1,1\nsvc 0"
else:
    raise SystemExit(f"unknown architecture: {target}")


def run(*cmd):
    p = sp.run(cmd, check=False, capture_output=True, text=True, timeout=30)
    if p.returncode:
        raise AssertionError((cmd, p.returncode, p.stdout, p.stderr))
    return p.stdout


def instructions(disasm, name):
    block = re.search(rf"(?m)^[0-9a-f]+ <{name}>:\n((?:(?!\n\s*\n).)*)", disasm, re.S)
    if block is None:
        raise AssertionError(f"missing executable label {name}")
    return re.findall(r"(?m)^[ \t]*[0-9a-f]+:[ \t]+([a-z0-9.]+)[ \t]*([^\n]*)", block[1])


def memory_events(decoded):
    out=[]
    for op, args in decoded:
        if target == "aarch64":
            found = re.search(r"^([xw](?:\d+|zr)|[ds]\d+),\s*\[([^]]+)\]", args)
            if not found or not (op.startswith("str") or op.startswith("ldr")
                                 or op.startswith("stur") or op.startswith("ldur")):
                continue
            reg, addr = found.groups()
            width = (1 if op.endswith(("b", "sb")) else 2 if op.endswith(("h", "sh")) else
                     4 if op.endswith("sw") or reg[0] in "ws" else 8)
            signed = op.endswith(("sb", "sh", "sw"))
            kind = "read" if op.startswith("ld") else "write"
        elif target == "s390x":
            reads = {"lgb":1,"llgc":1,"lgh":2,"llgh":2,"lgf":4,"llgf":4,
                     "lg":8,"le":4,"ley":4,"ld":8,"ldy":8}
            writes = {"stcy":1,"sthy":2,"sty":4,"stg":8,"ste":4,"stey":4,"std":8,"stdy":8}
            found = re.search(r"^[^,]+,\s*([^\n]+\([^()]+\))", args)
            if not found or (op not in reads and op not in writes):
                continue
            kind = "read" if op in reads else "write"
            width, addr = (reads if op in reads else writes)[op], found[1]
            signed = op in ("lgb","lgh","lgf")
        else:
            rv = {"sb":1,"sh":2,"sw":4,"sd":8,"fsw":4,"fsd":8,
                  "lb":1,"lbu":1,"lh":2,"lhu":2,"lw":4,"lwu":4,"ld":8,"flw":4,"fld":8}
            found = re.search(r"^[^,]+,\s*([^\n]+\([^()]+\))", args)
            if op not in rv or not found:
                continue
            width, addr = rv[op], found[1]
            signed = op in ("lb","lh","lw")
            kind = "write" if op in ("sb","sh","sw","sd","fsw","fsd") else "read"
        stack = (addr.startswith("sp") if target=="aarch64" else
                 addr.endswith("(%r15)") if target=="s390x" else addr.endswith("(sp)"))
        out.append((kind,width,signed,stack,addr))
    return out


names = {
    "access_u8": (1, False), "access_s16": (2, True),
    "access_u32": (4, False), "access_u64": (8, False),
    "access_f32": (4, False), "access_f64": (8, False),
}
with tempfile.TemporaryDirectory(prefix=f"air-volatile-{target}-") as tmp:
    wd=Path(tmp)
    body = wd/"air.s"
    body.write_text(run(emit, target))
    start = wd/"start.s"
    start.write_text(f".text\n.globl _start\n_start:\n{asm}\n")
    exe = wd/"volatile.elf"
    run(clang, "-target", triple, *flags, "-ffreestanding", "-fno-stack-protector",
        "-O2", "-nostdlib", "-static", f"--ld-path={linker}",
        Path(__file__).with_name("test_air_volatile_risc_payload.c"), body, start,
        "-o", exe)
    disasm=run(objdump, "-d", "--no-show-raw-insn", exe)
    for mode in (0,1):
        for name,(width,signed) in names.items():
            decoded=instructions(disasm,f"{name}_{mode}")
            events=memory_events(decoded)
            want=[("write",width,False),("read",width,signed),("read",width,signed)]
            got=[e[:3] for e in events if not e[3]]
            if got!=want:
                raise AssertionError((target,name,mode,got,want,decoded))
            if any(op in ("dmb","dsb","fence") or
                   (op == "bcr" and re.match(r"(?:14|15),\s*%r0\b", args))
                   for op,args in decoded):
                raise AssertionError("ordinary volatile access cannot acquire an implicit hardware fence")
        decoded=instructions(disasm,f"pure_across_{mode}")
        events=memory_events(decoded)
        if [e[:3] for e in events if not e[3]] != [("read",8,False),("write",8,False)]:
            raise AssertionError((target,mode,"pure/control access order",decoded))
        expected_return={
            "aarch64":("mov",r"x0, #0x2a\b"), "rv64":("li",r"a0, 0x2a\b"),
            "s390x":("lghi",r"%r2,\s*(?:42|0x2a)\b"),
        }[target]
        if not any(op==expected_return[0] and re.match(expected_return[1],args)
                   for op,args in decoded):
            raise AssertionError((target,mode,"constant slot expression not optimized",decoded))
        decoded=instructions(disasm,f"frame_accesses_{mode}")
        homes={}
        for kind,width,_sign,stack,addr in memory_events(decoded):
            if stack:
                homes.setdefault(addr,[]).append((kind,width))
        if list(homes.values()).count([(kind,8) for kind in
                ("write","read","read","write","read")])!=1:
            raise AssertionError((target,mode,"volatile frame accesses",homes))
        decoded=instructions(disasm,f"trap_order_{mode}")
        wanted_div={"aarch64":"sdiv","s390x":"dsgr","rv64":"div"}[target]
        divisions=[j for j,(op,_) in enumerate(decoded) if op==wanted_div]
        if len(divisions)!=1:
            raise AssertionError((target,mode,"expected one division",decoded))
        divide=divisions[0]
        for side in (decoded[:divide],decoded[divide+1:]):
            if [e[:3] for e in memory_events(side) if not e[3]] != [("read",8,False)]:
                raise AssertionError((target,mode,"volatile/division order",decoded))
    run(qemu, exe)
print(f"{target}: 18 decoded/executed FAST/AOT probes, exact access/division order and slot fold")
