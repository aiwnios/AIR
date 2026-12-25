#!/usr/bin/env python3
"""Unified multi-target parity tests for tools/assemblair (CLI --gas / --elf),
aircc -fintegrated-as, and GNU binutils across x86-64, AArch64, and RV64."""
import argparse
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess as sp
import sys
import tempfile

EM_X86_64 = 62
EM_AARCH64 = 183
EM_RISCV = 243

R_X86_64_PLT32 = 4
R_AARCH64_CALL26 = 283
R_RISCV_JAL = 17


def run(cmd, env=None, check=True):
    return sp.run([str(x) for x in cmd], env=env, text=True,
                  capture_output=True, check=check)


def parse_elf64(path):
    """Return (e_machine, sections_dict, rela_text_list)."""
    data = Path(path).read_bytes()
    assert data[:4] == b"\x7fELF", f"{path}: not ELF"
    assert data[4] == 2 and data[5] == 1, f"{path}: expected ELF64 little-endian"
    e_machine = struct.unpack_from("<H", data, 18)[0]
    shoff = struct.unpack_from("<Q", data, 40)[0]
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 58)
    shdrs = [
        struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * shentsize)
        for i in range(shnum)
    ]

    def read_str(strtab_hdr, off):
        base = strtab_hdr[4] + off
        end = data.index(b"\0", base)
        return data[base:end].decode()

    shstr = shdrs[shstrndx]
    secs = {}
    rela_text = []
    for h in shdrs:
        name = read_str(shstr, h[0])
        sh_type, _, _, off, size, link, _, _, entsize = h[1:]
        secs[name] = b"" if sh_type == 8 else data[off:off + size]
        if name == ".rela.text" and entsize:
            symtab = shdrs[link]
            symstr = shdrs[symtab[6]]
            for p in range(off, off + size, entsize):
                r_off, r_info, r_addend = struct.unpack_from("<QQq", data, p)
                sym_idx = r_info >> 32
                r_type = r_info & 0xffffffff
                st_name = struct.unpack_from("<I", data, symtab[4] + sym_idx * symtab[9])[0]
                rela_text.append((r_off, r_type, read_str(symstr, st_name), r_addend))
    return e_machine, secs, rela_text


def make_poisoned_env(work):
    poison_dir = work / "poison-bin"
    poison_dir.mkdir(exist_ok=True)
    sentinel = work / "external-as-invoked"
    for tool in ("as", "aarch64-linux-gnu-as", "riscv64-linux-gnu-as"):
        script = poison_dir / tool
        script.write_text(f"#!/bin/sh\necho '{tool}' >> '{sentinel}'\nexit 99\n")
        script.chmod(script.stat().st_mode | stat.S_IXUSR)
    env = dict(os.environ)
    env["PATH"] = f"{poison_dir}:{env.get('PATH', '')}"
    return env, sentinel


def check_x64(work, assemblair, aircc, cc, poison_env, sentinel):
    # Shared source valid for --elf (source.c), --gas (ias.c), aircc, and GNU as.
    # No local branch so all 4 routes must emit identical .text bytes without
    # short-vs-near relaxation divergence, plus a separate loop test below.
    src_exact = (
        ".text\n"
        "x64_exact:\n"
        "  movq (%rdi,%rsi,8), %rax\n"
        "  addq $7, %rax\n"
        "  movq %rax, %rdi\n"
        "  call ext_add\n"
        "  ret\n"
    )
    gas_src = ".globl x64_exact\n.type x64_exact,@function\n" + src_exact + ".size x64_exact,.-x64_exact\n"
    f_src = work / "x64_exact.s"
    f_gas = work / "x64_exact_gas.s"
    f_src.write_text(src_exact)
    f_gas.write_text(gas_src)

    o_elf = work / "x64_elf.o"
    o_gas = work / "x64_gas.o"
    run([assemblair, "att", f_src, "--elf", "--export", "x64_exact", "--extern", "ext_add", "-o", o_elf])
    run([assemblair, "att", f_gas, "--gas", "-o", o_gas])

    m_elf, s_elf, r_elf = parse_elf64(o_elf)
    m_gas, s_gas, r_gas = parse_elf64(o_gas)
    assert m_elf == EM_X86_64 and m_gas == EM_X86_64
    assert s_elf[".text"] == s_gas[".text"], (s_elf[".text"].hex(), s_gas[".text"].hex())
    assert r_elf == r_gas, (r_elf, r_gas)
    assert any(rt == R_X86_64_PLT32 and sym == "ext_add" for _, rt, sym, _ in r_gas), r_gas

    if aircc:
        o_air = work / "x64_aircc.o"
        run([aircc, "-fintegrated-as", "-c", f_gas, "-o", o_air], env=poison_env)
        assert not sentinel.exists(), f"external assembler called: {sentinel.read_text()}"
        assert o_air.read_bytes() == o_gas.read_bytes(), "aircc -fintegrated-as != assemblair att --gas"

    if shutil.which("as"):
        o_gnu = work / "x64_gnu.o"
        run(["as", "--64", f_gas, "-o", o_gnu])
        _, s_gnu, r_gnu = parse_elf64(o_gnu)
        assert s_gas[".text"] == s_gnu[".text"], (s_gas[".text"].hex(), s_gnu[".text"].hex())
        assert r_gas == r_gnu, (r_gas, r_gnu)

    # Runtime execution test with local branch loop via both --gas and --elf
    loop_src = (
        ".text\n"
        "x64_sum:\n"
        "  xorq %rax, %rax\n"
        ".Lloop:\n"
        "  cmpq $0, %rdi\n"
        "  je .Ldone\n"
        "  addq %rdi, %rax\n"
        "  subq $1, %rdi\n"
        "  jmp .Lloop\n"
        ".Ldone:\n"
        "  movq %rax, %rdi\n"
        "  call ext_add\n"
        "  ret\n"
    )
    loop_gas = ".globl x64_sum\n.type x64_sum,@function\n" + loop_src + ".size x64_sum,.-x64_sum\n"
    f_lsrc = work / "x64_loop.s"
    f_lgas = work / "x64_loop_gas.s"
    f_lsrc.write_text(loop_src)
    f_lgas.write_text(loop_gas)

    lo_elf = work / "x64_loop_elf.o"
    lo_gas = work / "x64_loop_gas.o"
    run([assemblair, "att", f_lsrc, "--elf", "--export", "x64_sum", "--extern", "ext_add", "-o", lo_elf])
    run([assemblair, "att", f_lgas, "--gas", "-o", lo_gas])
    objs = [("elf", lo_elf), ("gas", lo_gas)]
    if aircc:
        lo_air = work / "x64_loop_air.o"
        run([aircc, "-fintegrated-as", "-c", f_lgas, "-o", lo_air], env=poison_env)
        assert lo_air.read_bytes() == lo_gas.read_bytes()
        objs.append(("aircc", lo_air))

    if cc:
        drv = work / "x64_drv.c"
        drv.write_text(
            "extern long x64_sum(long n);\n"
            "long ext_add(long x) { return x + 100; }\n"
            "int main(void) { return x64_sum(10) == 155 ? 0 : 1; }\n"
        )
        for tag, obj in objs:
            exe = work / f"x64_run_{tag}"
            run([cc, drv, obj, "-o", exe])
            run([exe])
    print("ok parity x86_64 (assemblair --elf / --gas / aircc / GNU as / exec)")


def check_aarch64(work, assemblair, aircc, poison_env, sentinel):
    # Uses ALU, movz/movk, ldr/str, conditional + unconditional local branches,
    # and external call (bl ext_add -> R_AARCH64_CALL26).
    body = (
        ".text\n"
        "a64_sum:\n"
        "  mov x2, x30\n"
        "  movz x1, #0\n"
        ".Lloop:\n"
        "  cbz x0, .Ldone\n"
        "  add x1, x1, x0\n"
        "  sub x0, x0, #1\n"
        "  b .Lloop\n"
        ".Ldone:\n"
        "  mov x0, x1\n"
        "  sub sp, sp, #16\n"
        "  str x2, [sp]\n"
        "  bl ext_add\n"
        "  ldr x2, [sp]\n"
        "  add sp, sp, #16\n"
        "  mov x30, x2\n"
        "  ret\n"
    )
    gas_body = ".globl a64_sum\n.type a64_sum,@function\n" + body + ".size a64_sum,.-a64_sum\n"
    f_src = work / "a64_sum.s"
    f_gas = work / "a64_sum_gas.s"
    f_src.write_text(body)
    f_gas.write_text(gas_body)

    o_elf = work / "a64_elf.o"
    o_gas = work / "a64_gas.o"
    run([assemblair, "aarch64", f_src, "--elf", "--export", "a64_sum", "--extern", "ext_add", "-o", o_elf])
    run([assemblair, "aarch64", f_gas, "--gas", "-o", o_gas])

    m_elf, s_elf, r_elf = parse_elf64(o_elf)
    m_gas, s_gas, r_gas = parse_elf64(o_gas)
    assert m_elf == EM_AARCH64 and m_gas == EM_AARCH64
    assert s_elf[".text"] == s_gas[".text"], (s_elf[".text"].hex(), s_gas[".text"].hex())
    assert r_elf == r_gas, (r_elf, r_gas)
    assert r_gas == [(36, R_AARCH64_CALL26, "ext_add", 0)], r_gas

    objs = [("elf", o_elf), ("gas", o_gas)]
    if aircc:
        o_air = work / "a64_aircc.o"
        run([aircc, "--target=aarch64-linux-gnu", "-fintegrated-as", "-c", f_gas, "-o", o_air],
            env=poison_env)
        assert not sentinel.exists(), f"external assembler called: {sentinel.read_text()}"
        assert o_air.read_bytes() == o_gas.read_bytes(), "aircc aarch64 -fintegrated-as != assemblair aarch64 --gas"
        objs.append(("aircc", o_air))

    if shutil.which("aarch64-linux-gnu-as"):
        o_gnu = work / "a64_gnu.o"
        run(["aarch64-linux-gnu-as", f_gas, "-o", o_gnu])
        _, s_gnu, r_gnu = parse_elf64(o_gnu)
        assert s_gas[".text"] == s_gnu[".text"], (s_gas[".text"].hex(), s_gnu[".text"].hex())
        assert r_gas == r_gnu, (r_gas, r_gnu)

    if shutil.which("aarch64-linux-gnu-gcc") and shutil.which("qemu-aarch64"):
        drv = work / "a64_drv.c"
        drv.write_text(
            "extern long a64_sum(long n);\n"
            "long ext_add(long x) { return x + 100; }\n"
            "int main(void) { return a64_sum(10) == 155 ? 0 : 1; }\n"
        )
        for tag, obj in objs:
            exe = work / f"a64_run_{tag}"
            run(["aarch64-linux-gnu-gcc", "-static", drv, obj, "-o", exe])
            run(["qemu-aarch64", exe])
    print("ok parity aarch64 (assemblair --elf / --gas / aircc / GNU as / qemu)")


def check_rv64(work, assemblair, aircc, poison_env, sentinel):
    # Uses ALU, stack save/restore, conditional branch (beq), local loop (jal zero),
    # and external call (jal ra, ext_add -> R_RISCV_JAL).
    body = (
        ".text\n"
        "rv64_sum:\n"
        "  addi sp, sp, -16\n"
        "  sd ra, 0(sp)\n"
        "  addi t0, zero, 0\n"
        ".Lloop:\n"
        "  beq a0, zero, .Ldone\n"
        "  add t0, t0, a0\n"
        "  addi a0, a0, -1\n"
        "  jal zero, .Lloop\n"
        ".Ldone:\n"
        "  addi a0, t0, 0\n"
        "  jal ra, ext_add\n"
        "  ld ra, 0(sp)\n"
        "  addi sp, sp, 16\n"
        "  ret\n"
    )
    gas_body = ".globl rv64_sum\n.type rv64_sum,@function\n" + body + ".size rv64_sum,.-rv64_sum\n"
    f_src = work / "rv64_sum.s"
    f_gas = work / "rv64_sum_gas.s"
    f_src.write_text(body)
    f_gas.write_text(gas_body)

    o_elf = work / "rv64_elf.o"
    o_gas = work / "rv64_gas.o"
    run([assemblair, "rv64", f_src, "--elf", "--export", "rv64_sum", "--extern", "ext_add", "-o", o_elf])
    run([assemblair, "rv64", f_gas, "--gas", "-o", o_gas])

    m_elf, s_elf, r_elf = parse_elf64(o_elf)
    m_gas, s_gas, r_gas = parse_elf64(o_gas)
    assert m_elf == EM_RISCV and m_gas == EM_RISCV
    assert s_elf[".text"] == s_gas[".text"], (s_elf[".text"].hex(), s_gas[".text"].hex())
    assert r_elf == r_gas, (r_elf, r_gas)
    assert r_gas == [(32, R_RISCV_JAL, "ext_add", 0)], r_gas

    objs = [("elf", o_elf), ("gas", o_gas)]
    if aircc:
        o_air = work / "rv64_aircc.o"
        run([aircc, "--target=riscv64-linux-gnu", "-fintegrated-as", "-c", f_gas, "-o", o_air],
            env=poison_env)
        assert not sentinel.exists(), f"external assembler called: {sentinel.read_text()}"
        assert o_air.read_bytes() == o_gas.read_bytes(), "aircc rv64 -fintegrated-as != assemblair rv64 --gas"
        objs.append(("aircc", o_air))

    if shutil.which("riscv64-linux-gnu-as"):
        o_gnu = work / "rv64_gnu.o"
        run(["riscv64-linux-gnu-as", "-march=rv64imafd", "-mabi=lp64d", "-mno-relax", f_gas, "-o", o_gnu])
        _, s_gnu, r_gnu = parse_elf64(o_gnu)
        # Mask the 20-bit J-immediate at RELA-relocated R_RISCV_JAL sites (GAS pre-fills
        # -site in the placeholder word; RELA overwrites the immediate at link time).
        assert len(s_gas[".text"]) == len(s_gnu[".text"])
        for off in range(0, len(s_gas[".text"]), 4):
            w_gas = struct.unpack_from("<I", s_gas[".text"], off)[0]
            w_gnu = struct.unpack_from("<I", s_gnu[".text"], off)[0]
            if any(ro == off and rt == R_RISCV_JAL for ro, rt, _, _ in r_gas):
                assert (w_gas & 0xfff) == (w_gnu & 0xfff), (off, hex(w_gas), hex(w_gnu))
            else:
                assert w_gas == w_gnu, (off, hex(w_gas), hex(w_gnu))
        assert r_gas == r_gnu, (r_gas, r_gnu)

    if shutil.which("riscv64-linux-gnu-gcc") and shutil.which("qemu-riscv64"):
        drv = work / "rv64_drv.c"
        drv.write_text(
            "extern long rv64_sum(long n);\n"
            "long ext_add(long x) { return x + 100; }\n"
            "int main(void) { return rv64_sum(10) == 155 ? 0 : 1; }\n"
        )
        for tag, obj in objs:
            exe = work / f"rv64_run_{tag}"
            run(["riscv64-linux-gnu-gcc", "-static", drv, obj, "-o", exe])
            run(["qemu-riscv64", exe])
    print("ok parity rv64 (assemblair --elf / --gas / aircc / GNU as / qemu)")


def check_target_isolation(work, assemblair, aircc, poison_env):
    x64_file = work / "only_x64.s"
    x64_file.write_text(".text\nf:\n  movq %rdi, %rax\n  ret\n")
    a64_file = work / "only_a64.s"
    a64_file.write_text(".text\nf:\n  movz x0, #42\n  ret\n")
    rv64_file = work / "only_rv64.s"
    rv64_file.write_text(".text\nf:\n  addi a0, zero, 42\n  ret\n")

    for target, bad_file in (
        ("aarch64", x64_file),
        ("aarch64", rv64_file),
        ("rv64", x64_file),
        ("rv64", a64_file),
        ("att", a64_file),
        ("att", rv64_file),
    ):
        out = work / f"reject_{target}_{bad_file.stem}.o"
        r = run([assemblair, target, bad_file, "--gas", "-o", out], check=False)
        assert r.returncode != 0, f"expected {target} --gas to reject {bad_file.name}"
        assert not out.exists(), f"partial output left behind: {out}"

    if aircc:
        for triple in ("aarch64-linux-gnu", "riscv64-linux-gnu"):
            out = work / f"reject_aircc_{triple}.o"
            r = run([aircc, f"--target={triple}", "-fintegrated-as", "-c", x64_file, "-o", out],
                    env=poison_env, check=False)
            assert r.returncode != 0, f"expected aircc --target={triple} -fintegrated-as to reject x64 asm"
            assert not out.exists(), f"partial output left behind: {out}"
    print("ok target isolation & negative rejection")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--assemblair", required=True, type=Path)
    ap.add_argument("--aircc", type=Path, default=None)
    ap.add_argument("--cc", default="cc")
    args = ap.parse_args()

    assemblair = args.assemblair.resolve()
    aircc = args.aircc.resolve() if args.aircc else None

    with tempfile.TemporaryDirectory(prefix="assemblair-unified-parity-") as td:
        work = Path(td)
        poison_env, sentinel = make_poisoned_env(work)
        check_x64(work, assemblair, aircc, args.cc, poison_env, sentinel)
        check_aarch64(work, assemblair, aircc, poison_env, sentinel)
        check_rv64(work, assemblair, aircc, poison_env, sentinel)
        check_target_isolation(work, assemblair, aircc, poison_env)
        assert not sentinel.exists(), f"external assembler was invoked: {sentinel.read_text()}"


if __name__ == "__main__":
    main()
