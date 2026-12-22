#!/usr/bin/env python3
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def run(cmd, **kwargs):
    return subprocess.run(cmd, capture_output=True, text=True, **kwargs)


def run_bytes(cmd, input_bytes=None):
    return subprocess.run(cmd, input=input_bytes, capture_output=True)


def assemble_file(tool, mode, src_text, tmp, name="in.s", flag_first=False, stdin=False):
    out = tmp / (name + ".bin")
    if stdin:
        cmd = [tool, mode, "-", "-o", str(out)]
        r = run_bytes(cmd, input_bytes=src_text.encode("utf-8"))
        return r, out
    src = tmp / name
    src.write_bytes(src_text.encode("utf-8"))
    if flag_first:
        cmd = [tool, mode, "-o", str(out), str(src)]
    else:
        cmd = [tool, mode, str(src), "-o", str(out)]
    r = run(cmd)
    return r, out


def extract_text_llvm(obj_path, bin_path):
    r = run(["llvm-objcopy", "-O", "binary", "-j", ".text", str(obj_path), str(bin_path)])
    assert r.returncode == 0, f"llvm-objcopy failed: {r.stderr}"
    return bin_path.read_bytes()


def test_single_statement_cli(tool):
    r = run([tool, "holyc", "MOV RAX,[RDI+RSI*8]"])
    assert r.returncode == 0 and "488b04f7" in r.stdout, (r.returncode, r.stdout, r.stderr)
    r = run([tool, "att", "movq (%rdi,%rsi,8),%rax"])
    assert r.returncode == 0 and "488b04f7" in r.stdout, (r.returncode, r.stdout, r.stderr)
    r = run([tool, "att", "call helper@PLT+7"])
    assert r.returncode == 0 and "plt32 offset=1 symbol=helper addend=3" in r.stdout, (r.returncode, r.stdout, r.stderr)
    r = run([tool, "aarch64", "nop"])
    assert r.returncode == 0 and r.stdout.strip(), (r.returncode, r.stdout, r.stderr)
    r = run([tool, "rv64", "nop"])
    assert r.returncode == 0 and r.stdout.strip(), (r.returncode, r.stdout, r.stderr)
    r = run([tool, "aarch64", "b loop"])
    assert r.returncode != 0, "single-stmt aarch64 should reject label"
    r = run([tool, "rv64", "jal ra, loop"])
    assert r.returncode != 0, "single-stmt rv64 should reject label"
    print("PASS: single-statement CLI preservation")


def test_multiline_basic(tool, tmp):
    for mode, nop in [("att", "nop"), ("holyc", "NOP"), ("aarch64", "nop"), ("rv64", "nop")]:
        # Empty / comment-only -> 0-byte output
        comment = "// only comment\n\n" if mode in ("holyc", "aarch64") else "# only comment\n// another\n\n"
        r, out = assemble_file(tool, mode, comment, tmp, name=f"empty_{mode}.s")
        assert r.returncode == 0, f"{mode} empty failed: {r.stderr}"
        assert out.read_bytes() == b"", f"{mode} empty not 0 bytes"

        # CRLF, multiple labels on one line, label: insn, trailing label, stdin, -o first
        src = (
            f"a: b: {nop}\r\n"
            f"Loop_A$1: {nop}\r\n"
            f".Ltail:\r\n"
        )
        r1, out1 = assemble_file(tool, mode, src, tmp, name=f"crlf_{mode}.s", flag_first=False)
        r2, out2 = assemble_file(tool, mode, src, tmp, name=f"crlf2_{mode}.s", flag_first=True)
        r3, out3 = assemble_file(tool, mode, src, tmp, name=f"stdin_{mode}.s", stdin=True)
        assert r1.returncode == 0, f"{mode} crlf failed: {r1.stderr}"
        assert r2.returncode == 0, f"{mode} -o first failed: {r2.stderr}"
        assert r3.returncode == 0, f"{mode} stdin failed: {r3.stderr}"
        assert out1.read_bytes() == out2.read_bytes() == out3.read_bytes()
        assert len(out1.read_bytes()) > 0
    print("PASS: multiline basic (empty, CRLF, multi-label, -o order, stdin)")


def test_oracle_aarch64(tool, tmp):
    if not (shutil.which("llvm-mc") and shutil.which("llvm-objcopy")):
        print("SKIP: oracle aarch64 (llvm-mc/llvm-objcopy missing)")
        return
    src = """\
    b start
start:
    movz x0, #0
    cbz x0, skip
    nop
skip:
    bl helper
    cbnz x1, loop
loop:
    b.eq done
    b.ne start
    nop
done:
    ret
helper:
    add x0, x0, #1
    ret
"""
    r, out = assemble_file(tool, "aarch64", src, tmp, name="oracle_a64.s")
    assert r.returncode == 0, f"aarch64 assemble failed: {r.stderr}"
    asm_bytes = out.read_bytes()

    s_path = tmp / "oracle_a64.s"
    obj = tmp / "oracle_a64.o"
    ref_bin = tmp / "oracle_a64.ref.bin"
    rmc = run(["llvm-mc", "-triple=aarch64", "-filetype=obj", str(s_path), "-o", str(obj)])
    assert rmc.returncode == 0, f"llvm-mc aarch64 failed: {rmc.stderr}"
    ref_bytes = extract_text_llvm(obj, ref_bin)
    assert asm_bytes == ref_bytes, f"aarch64 mismatch:\n got: {asm_bytes.hex()}\n ref: {ref_bytes.hex()}"
    print("PASS: oracle AArch64 vs llvm-mc byte-for-byte")


def test_oracle_rv64(tool, tmp):
    src = """\
    jal zero, start
start:
    beq a0, a1, eq_lbl
    bne a0, a1, ne_lbl
eq_lbl:
    blt a0, a1, lt_lbl
ne_lbl:
    bge a0, a1, ge_lbl
lt_lbl:
    bltu a0, a1, ltu_lbl
ge_lbl:
    bgeu a0, a1, start
ltu_lbl:
    jal ra, helper
    ret
helper:
    addi a0, a0, 1
    ret
"""
    r, out = assemble_file(tool, "rv64", src, tmp, name="oracle_rv64.s")
    assert r.returncode == 0, f"rv64 assemble failed: {r.stderr}"
    asm_bytes = out.read_bytes()
    s_path = tmp / "oracle_rv64.s"

    ran_any = False
    if shutil.which("llvm-mc") and shutil.which("llvm-objcopy"):
        obj = tmp / "oracle_rv64_llvm.o"
        ref_bin = tmp / "oracle_rv64_llvm.bin"
        rmc = run(["llvm-mc", "-triple=riscv64", "-mattr=-c,-relax", "-filetype=obj", str(s_path), "-o", str(obj)])
        assert rmc.returncode == 0, f"llvm-mc rv64 failed: {rmc.stderr}"
        ref_bytes = extract_text_llvm(obj, ref_bin)
        assert asm_bytes == ref_bytes, f"rv64 llvm mismatch:\n got: {asm_bytes.hex()}\n ref: {ref_bytes.hex()}"
        ran_any = True
        print("PASS: oracle RV64 vs llvm-mc byte-for-byte")
    else:
        print("SKIP: oracle RV64 llvm-mc")

    if shutil.which("riscv64-linux-gnu-as") and shutil.which("llvm-objcopy"):
        obj = tmp / "oracle_rv64_gnu.o"
        ref_bin = tmp / "oracle_rv64_gnu.bin"
        ras = run(["riscv64-linux-gnu-as", "-march=rv64i", "-mno-relax", str(s_path), "-o", str(obj)])
        assert ras.returncode == 0, f"gnu as rv64 failed: {ras.stderr}"
        ref_bytes = extract_text_llvm(obj, ref_bin)
        assert asm_bytes == ref_bytes, f"rv64 gnu mismatch:\n got: {asm_bytes.hex()}\n ref: {ref_bytes.hex()}"
        ran_any = True
        print("PASS: oracle RV64 vs riscv64-linux-gnu-as byte-for-byte")
    else:
        print("SKIP: oracle RV64 riscv64-linux-gnu-as")

    if not ran_any:
        print("SKIP: no RV64 oracle tools available")


def test_oracle_x64(tool, tmp):
    att_src = """\
    xorq %rax, %rax
    movq $1, %rcx
loop:
    addq %rcx, %rax
    addq $1, %rcx
    cmpq $10, %rcx
    jne loop
    call helper
    jmp done
helper:
    ret
done:
    ret
"""
    holyc_src = """\
    XOR RAX, RAX
    MOV RCX, 1
loop:
    ADD RAX, RCX
    ADD RCX, 1
    CMP RCX, 10
    JNE loop
    CALL helper
    JMP done
helper:
    RET
done:
    RET
"""
    r_att, out_att = assemble_file(tool, "att", att_src, tmp, name="x64_loop.s")
    r_hc, out_hc = assemble_file(tool, "holyc", holyc_src, tmp, name="x64_loop.hc")
    assert r_att.returncode == 0, f"att failed: {r_att.stderr}"
    assert r_hc.returncode == 0, f"holyc failed: {r_hc.stderr}"
    assert out_att.read_bytes() == out_hc.read_bytes(), "att and holyc bytes differ!"
    print("PASS: x86-64 ATT vs HolyC byte-for-byte equality")

    # Verify disassembly of short-distance loop program cleanly resolves targets
    if shutil.which("objdump"):
        rd = run(["objdump", "-D", "-b", "binary", "-m", "i386:x86-64", str(out_att)])
        assert rd.returncode == 0, f"objdump failed: {rd.stderr}"
        assert "jne" in rd.stdout and ("call" in rd.stdout), rd.stdout
        print("PASS: x86-64 objdump disassembly check")
    elif shutil.which("llvm-mc"):
        hex_input = " ".join(f"0x{b:02x}" for b in out_att.read_bytes()) + "\n"
        rd = run(["llvm-mc", "--disassemble", "-triple=x86_64"], input=hex_input)
        assert rd.returncode == 0, f"llvm-mc --disassemble failed: {rd.stderr}"
        assert "jne" in rd.stdout and "call" in rd.stdout, rd.stdout
        print("PASS: x86-64 llvm-mc --disassemble check")
    else:
        print("SKIP: x86-64 disassembly check")

    # Long-distance (>127 bytes) oracle comparison against GNU as and llvm-mc
    nops = "\n".join(["    nop"] * 140)
    long_src = (
        "    jmp fwd\n"
        "    je fwd\n"
        "    jne fwd\n"
        "    call helper\n"
        "    lea helper(%rip), %rax\n"
        "back:\n"
        f"{nops}\n"
        "fwd:\n"
        "    jmp back\n"
        "    je back\n"
        "    jne back\n"
        "helper:\n"
        "    ret\n"
    )
    r_long, out_long = assemble_file(tool, "att", long_src, tmp, name="x64_long.s")
    assert r_long.returncode == 0, f"x64 long failed: {r_long.stderr}"
    asm_bytes = out_long.read_bytes()
    s_path = tmp / "x64_long.s"

    if shutil.which("llvm-mc") and shutil.which("llvm-objcopy"):
        obj = tmp / "x64_long_llvm.o"
        ref_bin = tmp / "x64_long_llvm.bin"
        rmc = run(["llvm-mc", "-triple=x86_64", "-filetype=obj", str(s_path), "-o", str(obj)])
        assert rmc.returncode == 0, f"llvm-mc x64 failed: {rmc.stderr}"
        ref_bytes = extract_text_llvm(obj, ref_bin)
        assert asm_bytes == ref_bytes, f"x64 llvm mismatch:\n got: {asm_bytes.hex()}\n ref: {ref_bytes.hex()}"
        print("PASS: oracle x86-64 long-distance vs llvm-mc byte-for-byte")
    else:
        print("SKIP: oracle x86-64 llvm-mc")

    if shutil.which("as") and shutil.which("llvm-objcopy"):
        obj = tmp / "x64_long_gnu.o"
        ref_bin = tmp / "x64_long_gnu.bin"
        ras = run(["as", str(s_path), "-o", str(obj)])
        assert ras.returncode == 0, f"gnu as x64 failed: {ras.stderr}"
        ref_bytes = extract_text_llvm(obj, ref_bin)
        assert asm_bytes == ref_bytes, f"x64 gnu mismatch:\n got: {asm_bytes.hex()}\n ref: {ref_bytes.hex()}"
        print("PASS: oracle x86-64 long-distance vs GNU as byte-for-byte")
    else:
        print("SKIP: oracle x86-64 GNU as")

    # HolyC explicit [RIP+label+signed_addend] vs AT&T vs GNU as / llvm-mc
    rip_att = """\
    leaq fwd+4(%rip), %r9
    movq fwd(%rip), %r11
    movb fwd-1(%rip), %dil
    movw fwd+2(%rip), %ax
    movl fwd(%rip), %ecx
    movq %r11, fwd(%rip)
    movb $0x5a, fwd+1(%rip)
    movw $0x1234, fwd+2(%rip)
    movl $0x12345678, fwd+4(%rip)
    movq $-1, fwd+8(%rip)
back:
    nop
    nop
    leaq back(%rip), %rax
    movb back+1(%rip), %al
    movq %rax, back-2(%rip)
    movl $0xabcdef01, back(%rip)
fwd:
    ret
"""
    rip_hc = """\
    LEA R9, [RIP+fwd+4]
    MOV R11, [RIP+fwd]
    MOV DIL, [RIP+fwd-1]
    MOV AX, [RIP+fwd+2]
    MOV ECX, [RIP+fwd]
    MOV [RIP+fwd], R11
    MOV U8 [RIP+fwd+1], 0x5a
    MOV U16 [RIP+fwd+2], 0x1234
    MOV U32 [RIP+fwd+4], 0x12345678
    MOV I64 [RIP+fwd+8], -1
back:
    NOP
    NOP
    LEA RAX, [RIP+back]
    MOV AL, [RIP+back+1]
    MOV [RIP+back-2], RAX
    MOV U32 [RIP+back], 0xabcdef01
fwd:
    RET
"""
    r_ra, out_ra = assemble_file(tool, "att", rip_att, tmp, name="x64_rip.s")
    r_rh, out_rh = assemble_file(tool, "holyc", rip_hc, tmp, name="x64_rip.hc")
    assert r_ra.returncode == 0, f"att rip failed: {r_ra.stderr}"
    assert r_rh.returncode == 0, f"holyc rip failed: {r_rh.stderr}"
    rip_bytes = out_rh.read_bytes()
    assert rip_bytes == out_ra.read_bytes(), "att and holyc RIP-mem bytes differ!"
    if shutil.which("llvm-mc") and shutil.which("llvm-objcopy"):
        obj = tmp / "x64_rip_llvm.o"
        ref_bin = tmp / "x64_rip_llvm.bin"
        rmc = run(["llvm-mc", "-triple=x86_64", "-filetype=obj", str(tmp / "x64_rip.s"), "-o", str(obj)])
        assert rmc.returncode == 0, f"llvm-mc x64 rip failed: {rmc.stderr}"
        assert rip_bytes == extract_text_llvm(obj, ref_bin), "x64 rip llvm-mc mismatch"
        print("PASS: oracle x86-64 HolyC RIP-mem vs llvm-mc byte-for-byte")
    if shutil.which("as") and shutil.which("llvm-objcopy"):
        obj = tmp / "x64_rip_gnu.o"
        ref_bin = tmp / "x64_rip_gnu.bin"
        ras = run(["as", str(tmp / "x64_rip.s"), "-o", str(obj)])
        assert ras.returncode == 0, f"gnu as x64 rip failed: {ras.stderr}"
        assert rip_bytes == extract_text_llvm(obj, ref_bin), "x64 rip GNU as mismatch"
        print("PASS: oracle x86-64 HolyC RIP-mem vs GNU as byte-for-byte")


def test_exec_x64(tool, tmp):
    if not shutil.which("clang"):
        print("SKIP: exec x86-64 (clang missing)")
        return
    # Sum 1..9 = 45 if rdi==0, else return 77
    att_src = """\
    cmpq $0, %rdi
    jne alt
    xorq %rax, %rax
    movq $1, %rcx
loop:
    addq %rcx, %rax
    addq $1, %rcx
    cmpq $10, %rcx
    jne loop
    call helper
    ret
alt:
    movq $77, %rax
    ret
helper:
    ret
"""
    holyc_src = """\
    CMP RDI, 0
    JNE alt
    XOR RAX, RAX
    MOV RCX, 1
loop:
    ADD RAX, RCX
    ADD RCX, 1
    CMP RCX, 10
    JNE loop
    CALL helper
    RET
alt:
    MOV RAX, 77
    RET
helper:
    RET
"""
    for mode, src in [("att", att_src), ("holyc", holyc_src)]:
        r, prog_bin = assemble_file(tool, mode, src, tmp, name=f"exec_x64_{mode}.s")
        assert r.returncode == 0, f"exec x64 {mode} assemble failed: {r.stderr}"
        for arg, expected in [(0, 45), (1, 77)]:
            wrap = tmp / f"wrap_x64_{mode}_{arg}.s"
            wrap.write_text(f"""\
.text
.globl _start
_start:
    movq ${arg}, %rdi
    call guest
    movq %rax, %rdi
    movq $60, %rax
    syscall
guest:
    .incbin "{prog_bin}"
""")
            exe = tmp / f"run_x64_{mode}_{arg}"
            rc = run(["clang", "-fuse-ld=lld", "-nostdlib", "-static", str(wrap), "-o", str(exe)])
            assert rc.returncode == 0, f"clang link x64 failed: {rc.stderr}"
            rr = run([str(exe)])
            assert rr.returncode == expected, f"x64 {mode} arg={arg}: got {rr.returncode}, want {expected}"
            if shutil.which("qemu-x86_64"):
                rq = run(["qemu-x86_64", str(exe)])
                assert rq.returncode == expected, f"qemu-x86_64 {mode} arg={arg}: got {rq.returncode}, want {expected}"
    print("PASS: exec x86-64 (att & holyc, native + qemu-x86_64, 45 & 77)")

    # Executable read-only RIP-relative LEA + MOV load fixture (forward & backward + addends)
    rip_exec_hc = """\
    CMP RDI, 0
    JNE load_fwd
    LEA RAX, [RIP+fwd_data+1]
    LEA RCX, [RIP+back_data]
    SUB RAX, RCX
    RET
load_fwd:
    CMP RDI, 1
    JNE load_back
    LEA RDX, [RIP+fwd_data]
    MOV RAX, [RIP+fwd_data]
    MOV RCX, [RDX]
    XOR RAX, RCX
    ADD RAX, 42
    RET
load_back:
    JMP entry_back
back_data:
    NOP
    NOP
    NOP
    NOP
    NOP
    NOP
    NOP
    NOP
entry_back:
    LEA RDX, [RIP+back_data]
    MOV RAX, [RIP+back_data]
    MOV RCX, [RDX]
    XOR RAX, RCX
    ADD RAX, 55
    RET
fwd_data:
    NOP
    NOP
    NOP
    NOP
    NOP
    NOP
    NOP
    NOP
"""
    r, rip_bin = assemble_file(tool, "holyc", rip_exec_hc, tmp, name="exec_x64_rip.hc")
    assert r.returncode == 0, f"exec x64 rip assemble failed: {r.stderr}"
    # back_data is 8 NOPs; entry_back is lea(7)+mov(7)+mov(3)+xor(3)+add(4)+ret(1) = 25 -> fwd_data+1-back_data = 34
    for arg, expected in [(0, 34), (1, 42), (2, 55)]:
        wrap = tmp / f"wrap_x64_rip_{arg}.s"
        wrap.write_text(f"""\
.text
.globl _start
_start:
    movq ${arg}, %rdi
    call guest
    movq %rax, %rdi
    movq $60, %rax
    syscall
guest:
    .incbin "{rip_bin}"
""")
        exe = tmp / f"run_x64_rip_{arg}"
        rc = run(["clang", "-fuse-ld=lld", "-nostdlib", "-static", str(wrap), "-o", str(exe)])
        assert rc.returncode == 0, f"clang link x64 rip failed: {rc.stderr}"
        rr = run([str(exe)])
        assert rr.returncode == expected, f"x64 rip arg={arg}: got {rr.returncode}, want {expected}"
    print("PASS: exec x86-64 HolyC RIP-relative LEA/load (31, 42, 55)")


def test_exec_aarch64(tool, tmp):
    if not (shutil.which("clang") and shutil.which("qemu-aarch64")):
        print("SKIP: exec aarch64 (clang/qemu-aarch64 missing)")
        return
    src = """\
    cbz x0, main_path
    movz x0, #77
    ret
main_path:
    sub sp, sp, #16
    str x30, [sp]
    movz x0, #0
    movz x1, #1
    movz x2, #10
loop:
    add x0, x0, x1
    add x1, x1, #1
    cmp x1, x2
    b.eq done
    b loop
done:
    bl helper
    ldr x30, [sp]
    add sp, sp, #16
    ret
helper:
    ret
"""
    r, prog_bin = assemble_file(tool, "aarch64", src, tmp, name="exec_a64.s")
    assert r.returncode == 0, f"exec aarch64 assemble failed: {r.stderr}"
    for arg, expected in [(0, 45), (1, 77)]:
        wrap = tmp / f"wrap_a64_{arg}.s"
        wrap.write_text(f"""\
.text
.globl _start
_start:
    mov x0, #{arg}
    bl guest
    mov x8, #93
    svc #0
guest:
    .incbin "{prog_bin}"
""")
        exe = tmp / f"run_a64_{arg}"
        rc = run(["clang", "--target=aarch64-linux-gnu", "-fuse-ld=lld", "-nostdlib", "-static", str(wrap), "-o", str(exe)])
        if rc.returncode != 0:
            print(f"SKIP: exec aarch64 link failed: {rc.stderr.strip()}")
            return
        rq = run(["qemu-aarch64", str(exe)])
        assert rq.returncode == expected, f"qemu-aarch64 arg={arg}: got {rq.returncode}, want {expected}"
    print("PASS: exec AArch64 (qemu-aarch64, 45 & 77)")


def test_exec_rv64(tool, tmp):
    if not (shutil.which("clang") and shutil.which("qemu-riscv64")):
        print("SKIP: exec rv64 (clang/qemu-riscv64 missing)")
        return
    src = """\
    beq a0, zero, main_path
    addi a0, zero, 77
    ret
main_path:
    addi sp, sp, -16
    sd ra, 0(sp)
    addi a0, zero, 0
    addi t0, zero, 1
    addi t1, zero, 10
loop:
    add a0, a0, t0
    addi t0, t0, 1
    bge t0, t1, done
    jal zero, loop
done:
    jal ra, helper
    ld ra, 0(sp)
    addi sp, sp, 16
    ret
helper:
    ret
"""
    r, prog_bin = assemble_file(tool, "rv64", src, tmp, name="exec_rv64.s")
    assert r.returncode == 0, f"exec rv64 assemble failed: {r.stderr}"
    for arg, expected in [(0, 45), (1, 77)]:
        wrap = tmp / f"wrap_rv64_{arg}.s"
        wrap.write_text(f"""\
.text
.globl _start
_start:
    li a0, {arg}
    call guest
    li a7, 93
    ecall
guest:
    .incbin "{prog_bin}"
""")
        exe = tmp / f"run_rv64_{arg}"
        rc = run(["clang", "--target=riscv64-linux-gnu", "-fuse-ld=lld", "-nostdlib", "-static", str(wrap), "-o", str(exe)])
        if rc.returncode != 0:
            print(f"SKIP: exec rv64 link failed: {rc.stderr.strip()}")
            return
        rq = run(["qemu-riscv64", str(exe)])
        assert rq.returncode == expected, f"qemu-riscv64 arg={arg}: got {rq.returncode}, want {expected}"
    print("PASS: exec RV64 (qemu-riscv64, 45 & 77)")


def assert_diag(tool, mode, src_text, tmp, name, expected_line, expected_substr):
    r, out = assemble_file(tool, mode, src_text, tmp, name=name)
    assert r.returncode != 0, f"{name}: expected failure, got 0"
    assert not out.exists(), f"{name}: output file should not be created"
    pattern = rf"{re.escape(name)}:{expected_line}:"
    assert re.search(pattern, r.stderr), f"{name}: expected '{name}:{expected_line}:' in stderr:\n{r.stderr}"
    assert expected_substr.lower() in r.stderr.lower(), f"{name}: expected '{expected_substr}' in stderr:\n{r.stderr}"


def test_diagnostics_and_boundaries(tool, tmp):
    assert_diag(tool, "att", "nop\njmp missing\n", tmp, "undef.s", 2, "undefined")
    assert_diag(tool, "att", "dup:\nnop\ndup:\n", tmp, "dup.s", 3, "duplicate")
    for idx, bad in enumerate(["123:\n", ".:\n", "bad-name:\n", ":\n"]):
        assert_diag(tool, "att", bad, tmp, f"badlbl_{idx}.s", 1, "label")
    assert_diag(tool, "att", ".text\n", tmp, "dir_text.s", 1, "directive")
    assert_diag(tool, "att", ".byte 0\n", tmp, "dir_byte.s", 1, "directive")
    for idx, d in enumerate([
        ".rodata\n",
        ".data\n",
        ".bss\n",
        ".section .data\n",
        ".zero 4\n",
        ".balign 4\n",
        ".p2align 2\n",
        ".quad 1\n",
    ]):
        assert_diag(tool, "att", d, tmp, f"dir_sec_raw_{idx}.s", 1, "directive")
    assert_diag(tool, "att", "nop\nmov %bogus, %rax\n", tmp, "malformed.s", 2, "malformed")
    assert_diag(tool, "att", "call foo@PLT\n", tmp, "plt.s", 1, "@plt")

    # Embedded NUL byte
    nul_src = tmp / "nul.s"
    nul_out = tmp / "nul.bin"
    nul_src.write_bytes(b"nop\n\x00nop\n")
    rn = run([tool, "att", str(nul_src), "-o", str(nul_out)])
    assert rn.returncode != 0 and not nul_out.exists(), "NUL byte should fail without creating output"
    assert "nul" in rn.stderr.lower(), f"expected nul diagnostic, got: {rn.stderr}"

    # Raw stdin must not treat a DOS EOF byte as the physical end of input.
    protected=tmp/"protected.bin"
    protected.write_bytes(b"existing file")
    r=run_bytes([tool,"att","-","-o",str(protected)],input_bytes=b"nop\r\n\x1a\r\n")
    assert r.returncode!=0 and b"<stdin>:2:" in r.stderr,(r.returncode,r.stderr)
    assert protected.read_bytes()==b"existing file"
    # Preserve the existing operand grammar instead of reinterpreting a
    # HolyC register as a direct label or quietly dropping RISC addends.
    assert_diag(tool,"holyc","JMP RAX\nRAX: RET\n",tmp,"reglabel.hc",1,"unsupported")
    assert_diag(tool,"holyc","MOV RAX, [RIP+missing]\n",tmp,"rip_undef.hc",1,"undefined")
    assert_diag(tool,"holyc","MOV RAX, [RIP+7]\n",tmp,"rip_num.hc",1,"unsupported")
    assert_diag(tool,"holyc","lbl:\nMOV RAX, [RIP-lbl]\n",tmp,"rip_minus.hc",2,"unsupported")
    assert_diag(tool,"aarch64","b .Lend+4\n.Lend: ret\n",tmp,"a64_addend.s",1,"trailing")
    assert_diag(tool,"rv64","jal zero, .Lend+4\n.Lend: ret\n",tmp,"rv_addend.s",1,"trailing")

    # Bad CLI usage -> exit code 2
    rb = run([tool])
    assert rb.returncode == 2, f"bad CLI usage should exit 2, got {rb.returncode}"

    # Raw mode rejects .extern directive and --extern flag without touching output
    assert_diag(tool, "att", ".extern foo\ncall foo\n", tmp, "raw_extern_dir.s", 1, "extern")
    ext_src = tmp / "raw_extern_flag.s"
    ext_src.write_text("call foo\n")
    ext_new = tmp / "raw_extern_new.bin"
    rext1 = run([tool, "att", str(ext_src), "--extern", "foo", "-o", str(ext_new)])
    assert rext1.returncode == 2, f"--extern in raw mode should exit 2, got {rext1.returncode}"
    assert not ext_new.exists(), "--extern in raw mode should not create output"
    rext2 = run([tool, "att", str(ext_src), "--extern", "foo", "-o", str(protected)])
    assert rext2.returncode == 2, f"--extern in raw mode should exit 2, got {rext2.returncode}"
    assert protected.read_bytes() == b"existing file", "--extern in raw mode should not overwrite output"

    # Real source-file RV64 beq boundaries
    rv_fwd_ok = "beq a0, a1, target\n" + ("nop\n" * 1022) + "target:\n"
    r, _ = assemble_file(tool, "rv64", rv_fwd_ok, tmp, name="rv_fwd_ok.s")
    assert r.returncode == 0, f"rv64 beq +4092 failed: {r.stderr}"

    rv_fwd_bad = "beq a0, a1, target\n" + ("nop\n" * 1023) + "target:\n"
    assert_diag(tool, "rv64", rv_fwd_bad, tmp, "rv_fwd_bad.s", 1, "range")

    rv_back_ok = "target:\n" + ("nop\n" * 1024) + "beq a0, a1, target\n"
    r, _ = assemble_file(tool, "rv64", rv_back_ok, tmp, name="rv_back_ok.s")
    assert r.returncode == 0, f"rv64 beq -4096 failed: {r.stderr}"

    rv_back_bad = "target:\n" + ("nop\n" * 1025) + "beq a0, a1, target\n"
    assert_diag(tool, "rv64", rv_back_bad, tmp, "rv_back_bad.s", 1027, "range")

    # Real source-file AArch64 b.eq boundaries
    a64_fwd_ok = "b.eq target\n" + ("nop\n" * 262142) + "target:\n"
    r, _ = assemble_file(tool, "aarch64", a64_fwd_ok, tmp, name="a64_fwd_ok.s")
    assert r.returncode == 0, f"aarch64 b.eq +1048572 failed: {r.stderr}"

    a64_fwd_bad = "b.eq target\n" + ("nop\n" * 262143) + "target:\n"
    assert_diag(tool, "aarch64", a64_fwd_bad, tmp, "a64_fwd_bad.s", 1, "range")

    print("PASS: diagnostics & real source-file branch boundaries")


def main():
    if len(sys.argv) != 2:
        print("usage: test_source.py <assemblair>", file=sys.stderr)
        return 2
    tool = sys.argv[1]
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        test_single_statement_cli(tool)
        test_multiline_basic(tool, tmp)
        test_oracle_aarch64(tool, tmp)
        test_oracle_rv64(tool, tmp)
        test_oracle_x64(tool, tmp)
        test_exec_x64(tool, tmp)
        test_exec_aarch64(tool, tmp)
        test_exec_rv64(tool, tmp)
        test_diagnostics_and_boundaries(tool, tmp)
    return 0


if __name__ == "__main__":
    sys.exit(main())
