"""Public AIR 3.1 CLI: decode and execute marked scalar memory on Linux."""
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess as sp
import sys
import tempfile

airc = Path(sys.argv[1]).resolve()
producer = Path(sys.argv[2]).resolve()
target = sys.argv[3]


def find(env, default):
    name = os.environ.get(env, default)
    path = shutil.which(name)
    if path is None:
        print(f"AIR 3.1 execution needs {name}", file=sys.stderr)
        sys.exit(77)
    return path


clang = find("CLANG", "clang")
linker = find("LD_LLD", "ld.lld")
objdump = find("LLVM_OBJDUMP", "llvm-objdump")
flags = []
if target == "x64-sysv":
    triple, asm = "x86_64-linux-gnu", "call test\nmovl %eax,%edi\nmovl $60,%eax\nsyscall"
    runner = [] if platform.machine() == "x86_64" else [find("QEMU_X86_64", "qemu-x86_64")]
elif target == "aarch64":
    triple, asm = "aarch64-linux-gnu", "bl test\nmov x8,#93\nsvc #0"
    runner = [find("QEMU_AARCH64", "qemu-aarch64")]
elif target == "rv64":
    triple, asm = "riscv64-linux-gnu", "call test\nli a7,93\necall"
    flags = ["-march=rv64gc", "-mabi=lp64d"]
    runner = [find("QEMU_RISCV64", "qemu-riscv64")]
elif target == "s390x":
    triple, asm = "s390x-linux-gnu", "brasl %r14,test\nlghi %r1,1\nsvc 0"
    flags = ["-march=z10"]
    runner = [find("QEMU_S390X", "qemu-s390x")]
else:
    raise SystemExit(f"unknown architecture: {target}")


def run(*cmd, diagnostic=None):
    p = sp.run(cmd, check=False, capture_output=True, text=True, timeout=30)
    bad = p.returncode != 0 if diagnostic is None else not p.returncode or diagnostic not in p.stderr
    if bad:
        raise AssertionError((cmd, p.returncode, p.stdout, p.stderr, diagnostic))
    return p.stdout


def numbered(name, width, marked):
    mode = width | (64 if marked else 0)
    return f"""fn {name} u64 u64 u64
flags 0 1 0 0
block 0
0 = arg u64 0 0 0 0 0
1 = arg u64 0 0 0 0 1
2 = imm u64 0 0 0 0 19
3 = store u64 0 2 0 {mode} 0
4 = load u64 0 0 0 {mode} 0
5 = load u64 0 0 0 {mode} 0
6 = imm u64 0 0 0 0 23
7 = store u64 1 6 0 {mode} 0
8 = load u64 1 0 0 {mode} 0
9 = add u64 5 8 0 0 0
ret 9
"""


def named(name, width):
    suffix = f"u{8*width}"
    # This producer deliberately uses *both* named load/store paths and
    # the explicit register opcode escape for the discarded read.
    return f"""fn {name} u64 u64 %lhs u64 %rhs
flags 0 1 0 0
.reg .{suffix} %a,%b;
.reg .u64 %x,%y;
st.volatile.{suffix} %lhs,19;
ir.load.{suffix} _,%lhs,0,0,{width|64},0;
ld.volatile.{suffix} %a,%lhs;
st.volatile.{suffix} %rhs,23;
ld.volatile.{suffix} %b,%rhs;
cvt.u64.{suffix} %x,%a;
cvt.u64.{suffix} %y,%b;
add.u64 %x,%x,%y;
ret %x;
"""


def machine_events(output, name):
    block = re.search(rf"(?m)^[0-9a-f]+ <{name}>:\n((?:(?!\n\s*\n).)*)", output, re.S)
    if block is None:
        raise AssertionError(f"missing executable label {name}")
    events = []
    for op,args in re.findall(r"(?m)^[ \t]*[0-9a-f]+:[ \t]+([a-z0-9.]+)[ \t]*([^\n]*)", block[1]):
        if target == "x64-sysv":
            if op.startswith("nop"):
                continue
            for j,arg in enumerate(args.lower().split(",")):
                m = re.fullmatch(r"\s*(byte|word|dword|qword) ptr \[([^\]]+)\]\s*", arg)
                if m and not m[2].startswith(("rbp","rsp","rip")):
                    if not op.startswith("mov"):
                        raise AssertionError((name,op,args))
                    events.append(("read" if j else "write", {"byte":1,"word":2,"dword":4,"qword":8}[m[1]]))
        elif target == "aarch64":
            m = re.search(r"^([xw](?:\d+|zr)),\s*\[([^]]+)\]", args)
            if m and not m[2].startswith("sp") and op.startswith(("ldr","str")):
                width=1 if op.endswith("b") else 2 if op.endswith("h") else 4 if m[1][0]=="w" else 8
                events.append(("read" if op.startswith("ld") else "write",width))
        elif target == "s390x":
            reads = {"llgc":1,"llgh":2,"llgf":4,"lg":8}
            writes = {"stcy":1,"sthy":2,"sty":4,"stg":8}
            if "(" in args and not args.endswith("(%r15)"):
                if op in reads:
                    events.append(("read", reads[op]))
                elif op in writes:
                    events.append(("write", writes[op]))
        else:
            rv = {"sb":1,"sh":2,"sw":4,"sd":8,"lbu":1,"lhu":2,"lwu":4,"ld":8}
            if op in rv and "(" in args and not args.endswith("(sp)"):
                events.append(("read" if op.startswith("l") else "write",rv[op]))
    return events


with tempfile.TemporaryDirectory(prefix=f"air-3.1-{target}-") as tmp:
    wd=Path(tmp)
    src, raw, binfile = (wd/n for n in ("input.air","out.bin","probe"))
    forms = [(f"{kind}_{w}", w, make) for kind, make in
             (("num", lambda _name,w: run(producer,"--emit",str(w))),
              ("named",lambda name,w: "air 3.1\n"+named(name,w))) for w in (1,2,4,8)]
    assembly=[".text", ".globl _start", "_start:", asm]
    declarations=[]
    checks=[]
    for name,w,make in forms:
        src.write_text(make(name,w))
        run(airc, "check", src)
        run(airc, "emit", target, src, raw)
        machine=raw.read_bytes()
        raw.unlink()
        assembly.extend([".p2align 2",f".globl {name}",f".type {name},@function",f"{name}:"])
        if target in ("x64-sysv", "s390x"):
            assembly.append(".byte "+",".join(str(b) for b in machine))
        else:
            if len(machine)%4:
                raise AssertionError("AArch64/RV64 emitted a nonword fixture")
            for i in range(0,len(machine),4):
                v=int.from_bytes(machine[i:i+4],"little")
                assembly.append(f".inst {v}" if target=="aarch64" else f".insn 4, {v}")
        assembly.append(f".size {name},.-{name}")
        declarations.append(f"extern unsigned long {name}(void *,void *);")
        checks.append(f"if(check({name},{w})) return {3+len(checks)};")
    valid=numbered("legacy",8,False)
    outputs=[]
    for header in ("","air 3\n","air 3.1\n"):
        src.write_text(header+valid)
        run(airc,"emit",target,src,raw)
        outputs.append(raw.read_bytes())
        raw.unlink()
    if not outputs[0] or outputs[0]!=outputs[1] or outputs[1]!=outputs[2]:
        raise AssertionError("unmarked AIR bytes changed with a text header")
    plain=numbered("legacy_reject",8,True)
    for header in ("","air 3\n"):
        for bad in (plain,named("legacy_reject",8)):
            src.write_text(header+bad)
            run(airc,"check",src,diagnostic="requires explicit 'air 3.1'")
    src.write_text("air 3.1\n"+plain)
    run(airc,"emit","wasm64",src,raw,diagnostic="volatile")
    run(airc,"emit","jvm-unsafe",src,wd/"Probe.class",diagnostic="unsupported AIR memory mode")
    body = wd/"code.s"
    body.write_text("\n".join(assembly)+"\n")
    wrapper = wd/"wrapper.c"
    wrapper.write_text("\n".join(declarations)+r"""
typedef unsigned long (*F)(void *,void *);
static int check(F f,unsigned width) {
    unsigned long backing[2]={~0UL,~0UL};
    unsigned char *a=(unsigned char *)backing,*b=(unsigned char *)(backing+1);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    unsigned low=width-1;
#else
    unsigned low=0;
#endif
    if(f(a,b)!=42) return 1;
    for(unsigned j=0;j<8;++j)
        if(a[j]!=(j==low?19:j<width?0:255) || b[j]!=(j==low?23:j<width?0:255)) return 1;
    backing[0]=backing[1]=~0UL;
    if(f(a,a)!=42 || backing[1]!=~0UL) return 1;
    for(unsigned j=0;j<8;++j) if(a[j]!=(j==low?23:j<width?0:255)) return 1;
    return 0;
}
int test(void) {
"""+ "\n".join(checks)+"\nreturn 0;\n}\n")
    run(clang,"-target",triple,*flags,"-ffreestanding","-fno-stack-protector","-O2",
        "-nostdlib","-static",f"--ld-path={linker}",wrapper,body,"-o",binfile)
    ins=[objdump,"-d","--no-show-raw-insn"]
    if target=="x64-sysv":
        ins.append("--x86-asm-syntax=intel")
    output=run(*ins,binfile)
    for name,w,_ in forms:
        got=machine_events(output,name)
        want=[(op,w) for op in ("write","read","read","write","read")]
        if got!=want:
            raise AssertionError((target,name,got,want,output))
    run(*runner,binfile)
print(f"{target}: 8 AIR 3.1 reader/native width and order fixtures, alias/nonalias execution")
